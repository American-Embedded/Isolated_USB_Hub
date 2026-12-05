#include "ch32fun.h"
#include <string.h>
#include "fsusb.h"
#include "usbnet.h"
#include "net.h"
#include "ncm.h"

// NCM class requests (CDC NCM 1.0, table 6-2) and notifications.
#define NCM_SET_ETHERNET_PACKET_FILTER 0x43
#define NCM_GET_NTB_PARAMETERS 0x80
#define NCM_GET_NTB_FORMAT 0x83
#define NCM_SET_NTB_FORMAT 0x84
#define NCM_GET_NTB_INPUT_SIZE 0x85
#define NCM_SET_NTB_INPUT_SIZE 0x86
#define NCM_GET_CRC_MODE 0x89
#define NCM_SET_CRC_MODE 0x8A
#define USB_STD_SET_INTERFACE 0x0B
#define UIS_TOG_OK 0x40 // INT_ST: data toggle of the received packet matched

#define NOTIFY_RETRY_MS 1000
#define TX_STUCK_MS 1000

uint8_t usbnet_mac_string[USBNET_MAC_STR_LEN];

static const uint8_t k_ntb_params[28] = {
	28, 0,                       // wLength
	1, 0,                        // 16-bit NTBs only
	(uint8_t)NCM_NTB_MAX, NCM_NTB_MAX >> 8, 0, 0, // dwNtbInMaxSize
	4, 0, 0, 0, 4, 0,            // IN: divisor, remainder, alignment
	0, 0,
	(uint8_t)NCM_NTB_MAX, NCM_NTB_MAX >> 8, 0, 0, // dwNtbOutMaxSize
	4, 0, 0, 0, 4, 0,            // OUT: divisor, remainder, alignment
	0, 0,                        // wNtbOutMaxDatagrams: no limit
};
static const uint8_t k_ntb_in_size[4] = { (uint8_t)NCM_NTB_MAX, NCM_NTB_MAX >> 8, 0, 0 };
static const uint8_t k_zero2[2] = { 0, 0 };
// ConnectionSpeedChange (12 Mbit/s both ways), then NetworkConnection (connected).
static const uint8_t k_notify_speed[16] = { 0xA1, 0x2A, 0, 0, USBNET_ITF_COMM, 0, 8, 0, 0x00, 0x1B, 0xB7, 0x00, 0x00, 0x1B, 0xB7, 0x00 };
static const uint8_t k_notify_link[8] = { 0xA1, 0x00, 1, 0, USBNET_ITF_COMM, 0, 0, 0 };

static net_t s_net;
static bool s_started;

// Receive: one transfer block, filled by the interrupt, then held (endpoint NAKs) until the
// main loop has walked it.
static uint8_t s_rx[NCM_NTB_MAX] __attribute__((aligned(4)));
static volatile uint16_t s_rx_len;
static volatile uint8_t s_rx_ready, s_rx_skip;
static ncm_iter_t s_rx_it;
static bool s_rx_walking;

// Transmit: one block; the interrupt feeds it to the endpoint 64 bytes at a time.
static uint8_t s_tx[NCM_TX_BUF] __attribute__((aligned(4)));
static volatile uint16_t s_tx_len, s_tx_off;
static volatile uint8_t s_tx_active;
static bool s_tx_pending;
static uint32_t s_tx_start_ms;
static uint16_t s_tx_seq;

static volatile uint8_t s_notify_req;
static uint8_t s_notify_step;       // 0 idle, 1 speed to send, 2 link to send
static uint32_t s_notify_ms;
static bool s_link_seen;            // the host has sent us a block since the last notification
static bool s_was_configured;
static uint32_t s_last_setup;
static bool s_poll_turn;

static char hex(uint8_t v) { return (char)(v < 10 ? '0' + v : 'A' + v - 10); }

// ---- fsusb callbacks (interrupt context) ----

int HandleInRequest(struct _USBState *ctx, int endp, uint8_t *data, int len)
{
	(void)ctx; (void)len;
	if (endp != USBNET_EP_IN || !s_tx_active) return 0;
	uint16_t rem = (uint16_t)(s_tx_len - s_tx_off);
	if (!rem) {
		s_tx_active = 0;
		return 0;
	}
	uint16_t n = rem > 64 ? 64 : rem;
	memcpy(data, s_tx + s_tx_off, n);
	s_tx_off = (uint16_t)(s_tx_off + n);
	return n;
}

void HandleDataOut(struct _USBState *ctx, int endp, uint8_t *data, int len)
{
	if (endp == 0) {
		ctx->USBFS_SetupReqLen = 0; // data stage of a class request: accept it
		return;
	}
	if (endp != USBNET_EP_OUT || s_rx_ready) return;
	// fsusb has already flipped the expected toggle. A packet whose toggle did not match in the
	// middle of a block is a repeat of the previous one (our ACK was lost): undo and drop it.
	// At the start of a block a mismatch means the host reset its toggles: take it and resync.
	if (!(USBFS->INT_ST & UIS_TOG_OK) && s_rx_len) {
		UEP_CTRL_RX(endp) ^= USBFS_UEP_R_TOG;
		return;
	}
	if (!s_rx_skip) {
		if (s_rx_len + len > (int)sizeof s_rx) s_rx_skip = 1; // larger than we said we accept: drop the block
		else {
			memcpy(s_rx + s_rx_len, data, len);
			s_rx_len = (uint16_t)(s_rx_len + len);
		}
	}
	bool end = len < 64;
	if (!end && !s_rx_skip && s_rx_len >= 12) {
		uint16_t block = (uint16_t)(s_rx[8] | (s_rx[9] << 8));
		if (block && s_rx_len >= block) end = true; // exact multiple of 64: no short packet follows
	}
	if (!end) return;
	if (s_rx_skip || s_rx_len == 0) {
		s_rx_len = 0;
		s_rx_skip = 0;
		return;
	}
	s_rx_ready = 1;
	USBFS_SendNAK(USBNET_EP_OUT, 0); // hold the host off until this block is processed
}

int HandleSetupCustom(struct _USBState *ctx, int code)
{
	if ((ctx->USBFS_SetupReqType & USB_REQ_TYP_MASK) != USB_REQ_TYP_CLASS) return 0; // stall
	int wlen = ctx->USBFS_SetupReqLen;
	uint16_t wvalue = (uint16_t)ctx->USBFS_IndexValue;
	const uint8_t *reply = 0;
	int n = 0;
	switch (code) {
	case NCM_GET_NTB_PARAMETERS:
		s_notify_req = 1; // a host driver is binding: tell it (again) that the link is up
		reply = k_ntb_params; n = sizeof k_ntb_params;
		break;
	case NCM_GET_NTB_INPUT_SIZE: reply = k_ntb_in_size; n = sizeof k_ntb_in_size; break;
	case NCM_GET_NTB_FORMAT:
	case NCM_GET_CRC_MODE: reply = k_zero2; n = sizeof k_zero2; break;
	case NCM_SET_NTB_INPUT_SIZE: return wlen ? wlen : -1; // we never send blocks larger than the minimum
	case NCM_SET_NTB_FORMAT:
	case NCM_SET_CRC_MODE: return wvalue == 0 ? -1 : 0;   // 16-bit, no CRC only
	case NCM_SET_ETHERNET_PACKET_FILTER:
		s_notify_req = 1;
		return -1;
	default: return 0;
	}
	if (!(ctx->USBFS_SetupReqType & 0x80) || wlen == 0) return 0;
	ctx->pCtrlPayloadPtr = (uint8_t *)reply;
	return n < wlen ? n : wlen;
}

// ---- main loop side ----

static void irq_off(void) { NVIC_DisableIRQ(USB_IRQn); }
static void irq_on(void) { NVIC_EnableIRQ(USB_IRQn); }

// Drop everything in flight and start both bulk endpoints from DATA0.
static void data_reset(void)
{
	irq_off();
	s_tx_active = 0;
	s_tx_len = s_tx_off = 0;
	s_rx_len = 0;
	s_rx_ready = s_rx_skip = 0;
	UEP_CTRL_TX(USBNET_EP_IN) = USBFS_UEP_T_RES_NAK;
	UEP_CTRL_RX(USBNET_EP_OUT) = USBFS_UEP_R_RES_ACK;
	USBFSCTX.endpoints[USBNET_EP_IN].busy = 0;
	irq_on();
	s_tx_pending = false;
	s_rx_walking = false;
}

static void rx_done(void)
{
	irq_off();
	s_rx_len = 0;
	s_rx_ready = 0;
	USBFS_SendACK(USBNET_EP_OUT, 0);
	irq_on();
	s_rx_walking = false;
}

static void notify_poll(uint32_t now)
{
	if (s_notify_req) {
		s_notify_req = 0;
		s_notify_step = 1;
		s_link_seen = false;
	}
	// Some hosts only start reading notifications later; repeat until the host talks to us.
	if (!s_notify_step && !s_link_seen && (int32_t)(now - s_notify_ms) >= NOTIFY_RETRY_MS) s_notify_step = 1;
	if (!s_notify_step || USBFSCTX.endpoints[USBNET_EP_NOTIFY].busy) return;
	const uint8_t *msg = s_notify_step == 1 ? k_notify_speed : k_notify_link;
	int len = s_notify_step == 1 ? sizeof k_notify_speed : sizeof k_notify_link;
	if (USBFS_SendEndpointNEW(USBNET_EP_NOTIFY, (uint8_t *)msg, len, 1) != 0) return; // control transfer in progress: next time
	s_notify_step = s_notify_step == 1 ? 2 : 0;
	s_notify_ms = now;
}

static void tx_kick(uint32_t now)
{
	uint16_t n = s_tx_len > 64 ? 64 : s_tx_len;
	s_tx_off = n;
	s_tx_active = 1;
	if (USBFS_SendEndpointNEW(USBNET_EP_IN, s_tx, n, 1) != 0) {
		s_tx_active = 0; // control transfer in progress: next time
		return;
	}
	s_tx_pending = false;
	s_tx_start_ms = now;
}

bool usbnet_configured(void)
{
	return s_started && USBFSCTX.USBFS_DevEnumStatus && USBFSCTX.USBFS_DevConfig;
}

void usbnet_poll(uint32_t now)
{
	if (!s_started) return;
	bool configured = usbnet_configured();
	if (!configured) {
		if (s_was_configured) data_reset(); // bus reset or unplugged
		s_was_configured = false;
		return;
	}
	if (!s_was_configured) {
		s_was_configured = true;
		data_reset();
		s_notify_req = 1;
		s_notify_ms = now;
	}

	// fsusb answers SET_INTERFACE itself and has no hook for it, so watch for it here. Selecting
	// an alternate setting of the data interface restarts the function: toggles back to DATA0.
	uint32_t setup = ((uint32_t)USBFSCTX.USBFS_SetupReqType << 24) ^ ((uint32_t)USBFSCTX.USBFS_SetupReqCode << 16) ^ USBFSCTX.USBFS_IndexValue;
	if (setup != s_last_setup) {
		s_last_setup = setup;
		if ((USBFSCTX.USBFS_SetupReqType & 0x7f) == 0x01 && USBFSCTX.USBFS_SetupReqCode == USB_STD_SET_INTERFACE &&
		    (USBFSCTX.USBFS_IndexValue >> 16) == USBNET_ITF_DATA) {
			data_reset();
			if (USBFSCTX.USBFS_IndexValue & 0xffff) s_notify_req = 1;
		}
	}

	notify_poll(now);

	if (s_tx_pending) tx_kick(now);
	if (s_tx_pending || s_tx_active) {
		// The host stopped reading (interface down, driver gone): give the frame up.
		if (s_tx_active && (int32_t)(now - s_tx_start_ms) >= TX_STUCK_MS) {
			irq_off();
			s_tx_active = 0;
			UEP_CTRL_TX(USBNET_EP_IN) = (UEP_CTRL_TX(USBNET_EP_IN) & ~USBFS_UEP_T_RES_MASK) | USBFS_UEP_T_RES_NAK;
			USBFSCTX.endpoints[USBNET_EP_IN].busy = 0;
			irq_on();
		}
		return; // one frame at a time
	}

	// Received frames and the stack's own timers take turns, so neither starves the other.
	uint16_t n = 0;
	s_poll_turn = !s_poll_turn;
	if (s_rx_ready && (s_poll_turn || !(n = net_poll(&s_net, s_tx + NCM_TX_HDR, now)))) {
		if (!s_rx_walking) {
			s_link_seen = true;
			if (!ncm_begin(s_rx, s_rx_len, &s_rx_it)) {
				rx_done();
				return;
			}
			s_rx_walking = true;
		}
		uint16_t off, dlen;
		if (ncm_next(s_rx, s_rx_len, &s_rx_it, &off, &dlen)) n = net_input(&s_net, s_rx + off, dlen, s_tx + NCM_TX_HDR, now);
		else rx_done();
	} else if (!n) {
		n = net_poll(&s_net, s_tx + NCM_TX_HDR, now);
	}
	if (n) {
		s_tx_len = ncm_wrap(s_tx, n, s_tx_seq++);
		s_tx_pending = true;
		tx_kick(now);
	}
}

void usbnet_init(web_t *web)
{
	// Addresses from the chip's unique ID: locally administered, host side ...C0, device side ...C1.
	uint32_t uid = ESIG->UID0 ^ (ESIG->UID1 * 0x9E3779B1u) ^ (ESIG->UID2 * 0x85EBCA77u);
	uint8_t host_mac[6] = { 0x02, 0xAE, 0x10, (uint8_t)(uid >> 16), (uint8_t)(uid >> 8), (uint8_t)uid };
	uint8_t dev_mac[6];
	memcpy(dev_mac, host_mac, 6);
	dev_mac[2] = 0x11;
	usbnet_mac_string[0] = USBNET_MAC_STR_LEN;
	usbnet_mac_string[1] = 3;
	for (int i = 0; i < 6; i++) {
		usbnet_mac_string[2 + i * 4] = (uint8_t)hex(host_mac[i] >> 4);
		usbnet_mac_string[3 + i * 4] = 0;
		usbnet_mac_string[4 + i * 4] = (uint8_t)hex(host_mac[i] & 15);
		usbnet_mac_string[5 + i * 4] = 0;
	}
	net_init(&s_net, dev_mac, web);

	USBFSSetup();
	// fsusb picks the PHY voltage from the supply monitor. This board is 3.3 V: say so outright.
	AFIO->CTLR = (AFIO->CTLR & ~(UDP_PUE_MASK | UDM_PUE_MASK)) | USB_PHY_V33 | UDP_PUE_1K5 | USB_IOEN;
	s_started = true;
}

void usbnet_detach(void)
{
	NVIC_DisableIRQ(USB_IRQn);
	USBFS->BASE_CTRL = USBFS_UC_RESET_SIE | USBFS_UC_CLR_ALL;
	AFIO->CTLR &= ~(UDP_PUE_MASK | USB_IOEN);
	s_started = false;
}
