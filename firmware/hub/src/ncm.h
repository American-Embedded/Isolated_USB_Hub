// CDC-NCM transfer blocks (16-bit NTB format): pure code, unit-tested on the host.
#ifndef HUB_NCM_H
#define HUB_NCM_H

#include <stdint.h>
#include <stdbool.h>

#define NCM_NTB_MAX 2048   // largest block either way (the NCM minimum)
#define NCM_TX_HDR 28      // NTH16 + one-entry NDP16; the Ethernet frame follows
#define NCM_FRAME_MAX 1514
#define NCM_TX_BUF (NCM_TX_HDR + NCM_FRAME_MAX + 2)

typedef struct {
	uint16_t ndp;     // offset of the current NDP16
	uint16_t idx;     // next entry in it
	uint8_t hops;     // NDPs followed (loop guard)
} ncm_iter_t;

// Check a received block and start walking its datagrams. False: drop the block.
bool ncm_begin(const uint8_t *ntb, uint16_t len, ncm_iter_t *it);
// Next Ethernet frame in the block. False: no more.
bool ncm_next(const uint8_t *ntb, uint16_t len, ncm_iter_t *it, uint16_t *off, uint16_t *dlen);
// Fill the header in front of a frame already at ntb + NCM_TX_HDR. Returns the bytes to send,
// never a multiple of 64, so the transfer always ends with a short packet.
uint16_t ncm_wrap(uint8_t *ntb, uint16_t frame_len, uint16_t seq);

#endif
