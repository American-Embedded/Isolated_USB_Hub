// USB descriptors and fsusb settings: one CDC-NCM function (USB Ethernet), nothing else.
// Endpoints: EP0 control, EP1 IN interrupt (link notifications), EP2 OUT bulk, EP3 IN bulk.
// The CH32X035 USBFS has EP0..EP7; this uses four of them.
#ifndef _USB_CONFIG_H
#define _USB_CONFIG_H

#include "funconfig.h"
#include "ch32fun.h"

#define FUSB_BUFFERS_NUMBER   4 // EP0, EP1 IN, EP2 OUT, EP3 IN: 64 bytes each
#define FUSB_EP1_MODE         USBFS_EP_MODE_TX
#define FUSB_EP2_MODE         USBFS_EP_MODE_RX
#define FUSB_EP3_MODE         USBFS_EP_MODE_TX
#define FUSB_SUPPORTS_SLEEP   0
#define FUSB_HID_INTERFACES   0
#define FUSB_CURSED_TURBO_DMA 0
#define FUSB_HID_USER_REPORTS 0
#define FUSB_IO_PROFILE       0
#define FUSB_USE_HPE          FUNCONF_ENABLE_HPE
#define FUSB_USER_HANDLERS    1
#define FUSB_USE_DMA7_COPY    0
#define FUSB_VDD_5V           0

#include "usb_defines.h"

// pid.codes test ID: fine on the bench, not for boards that ship. Get an ID of your own first.
#define FUSB_USB_VID 0x1209
#define FUSB_USB_PID 0x0001
#define FUSB_USB_REV 0x0110
#define FUSB_STR_MANUFACTURER u"i2cjak"
#define FUSB_STR_PRODUCT      u"USB hub control panel"

#define USBNET_EP_NOTIFY 1
#define USBNET_EP_OUT    2
#define USBNET_EP_IN     3
#define USBNET_ITF_COMM  0
#define USBNET_ITF_DATA  1

static const uint8_t device_descriptor[] = {
	18, 1,
	0x00, 0x02,       // USB 2.0
	0xEF, 0x02, 0x01, // interface association descriptor is used
	64,               // EP0 packet size
	(uint8_t)(FUSB_USB_VID), (uint8_t)(FUSB_USB_VID >> 8),
	(uint8_t)(FUSB_USB_PID), (uint8_t)(FUSB_USB_PID >> 8),
	(uint8_t)(FUSB_USB_REV), (uint8_t)(FUSB_USB_REV >> 8),
	1, 2, 3,          // manufacturer, product, serial strings
	1,
};

#define USBNET_CONFIG_LEN 94
static const uint8_t config_descriptor[USBNET_CONFIG_LEN] = {
	9, 2, USBNET_CONFIG_LEN, 0, 2, 1, 0, 0x80, 25, // 2 interfaces, bus powered, 50 mA

	8, 0x0B, USBNET_ITF_COMM, 2, 0x02, 0x0D, 0x00, 0,   // association: CDC, NCM

	9, 4, USBNET_ITF_COMM, 0, 1, 0x02, 0x0D, 0x00, 0,   // communications interface: CDC, NCM
	5, 0x24, 0x00, 0x10, 0x01,                          // CDC header, 1.10
	5, 0x24, 0x06, USBNET_ITF_COMM, USBNET_ITF_DATA,    // union
	13, 0x24, 0x0F, 3, 0, 0, 0, 0, 0xEA, 0x05, 0, 0, 0, // Ethernet: MAC in string 3, 1514-byte frames
	6, 0x24, 0x1A, 0x00, 0x01, 0x00,                    // NCM 1.0, no optional requests
	7, 5, 0x80 | USBNET_EP_NOTIFY, 0x03, 64, 0, 50,     // interrupt IN, 50 ms

	9, 4, USBNET_ITF_DATA, 0, 0, 0x0A, 0x00, 0x01, 0,   // data interface, alternate 0: no endpoints
	9, 4, USBNET_ITF_DATA, 1, 2, 0x0A, 0x00, 0x01, 0,   // alternate 1: the two bulk endpoints
	7, 5, USBNET_EP_OUT, 0x02, 64, 0, 0,
	7, 5, 0x80 | USBNET_EP_IN, 0x02, 64, 0, 0,
};

struct usb_string_descriptor_struct {
	uint8_t bLength;
	uint8_t bDescriptorType;
	uint16_t wString[];
};
const static struct usb_string_descriptor_struct language __attribute__((section(".rodata"))) = { 4, 3, { 0x0409 } };
const static struct usb_string_descriptor_struct string1 __attribute__((section(".rodata"))) = { sizeof(FUSB_STR_MANUFACTURER), 3, FUSB_STR_MANUFACTURER };
const static struct usb_string_descriptor_struct string2 __attribute__((section(".rodata"))) = { sizeof(FUSB_STR_PRODUCT), 3, FUSB_STR_PRODUCT };
// String 3: the host-side MAC address as 12 hex digits (also the serial number). Filled in at
// start-up from the chip's unique ID (usbnet.c).
#define USBNET_MAC_STR_LEN (2 + 12 * 2)
extern uint8_t usbnet_mac_string[USBNET_MAC_STR_LEN];

const static struct descriptor_list_struct {
	uint32_t lIndexValue;
	const uint8_t *addr;
	uint8_t length;
} descriptor_list[] = {
	{ 0x00000100, device_descriptor, sizeof(device_descriptor) },
	{ 0x00000200, config_descriptor, sizeof(config_descriptor) },
	{ 0x00000300, (const uint8_t *)&language, 4 },
	{ 0x04090301, (const uint8_t *)&string1, sizeof(FUSB_STR_MANUFACTURER) },
	{ 0x04090302, (const uint8_t *)&string2, sizeof(FUSB_STR_PRODUCT) },
	{ 0x04090303, usbnet_mac_string, USBNET_MAC_STR_LEN },
};
#define DESCRIPTOR_LIST_ENTRIES ((sizeof(descriptor_list)) / (sizeof(struct descriptor_list_struct)))

#endif
