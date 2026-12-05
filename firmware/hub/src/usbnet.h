// USB side of the control panel: CDC-NCM on the CH32X035 USBFS (hub port 6), feeding net.c.
#ifndef HUB_USBNET_H
#define HUB_USBNET_H

#include <stdint.h>
#include <stdbool.h>
#include "web.h"

// Start the USB device (attaches to the hub). Call once, after the hub is out of reset.
void usbnet_init(web_t *web);
// Call as often as possible from the main loop. Never blocks; handles at most one frame.
void usbnet_poll(uint32_t now_ms);
// Detach from the bus (before jumping to the bootloader).
void usbnet_detach(void);
bool usbnet_configured(void);

#endif
