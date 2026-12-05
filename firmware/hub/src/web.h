// HTTP control panel: request parsing, the JSON API and the responses. Pure code (no hardware,
// no sockets): net.c hands it the first data segment of a connection and reads the response
// back by offset, so nothing is buffered per connection.
#ifndef HUB_WEB_H
#define HUB_WEB_H

#include <stdint.h>
#include <stdbool.h>
#include "app.h"

enum {
	WEB_NONE = 0,   // no body: just close
	WEB_PAGE,       // the dashboard
	WEB_STATUS,     // JSON status (also the reply to every accepted POST)
	WEB_400,
	WEB_403,
	WEB_404,
	WEB_405,
	WEB_RES_COUNT,
};

// Every status reply is exactly this long (JSON padded with spaces), and fits the smallest TCP
// segment. A retransmission regenerates it; the fixed size keeps sequence numbers valid.
#define WEB_STATUS_LEN 536

typedef struct {
	app_t *app;
	// Board readings, refreshed by the main loop every millisecond.
	uint32_t now_ms;
	uint8_t cc1, cc2;        // cc_level_t per CC pin
	bool hub_pwr_req;        // raw ~PWREN low
	bool hub_oc;             // ~OVCUR driven low
	uint8_t fault_raw;       // ~FLAG low, per port
	uint8_t permit_mask;     // enable driven low, per port
	// Set by POST /api/bootloader; the main loop does the jump.
	bool bootloader_req;
	uint32_t bootloader_req_ms;
} web_t;

// Handle a request (runs the action of an accepted POST). Returns the response to send.
uint8_t web_request(web_t *w, const uint8_t *req, uint16_t len);
uint32_t web_length(uint8_t res);
void web_read(const web_t *w, uint8_t res, uint32_t off, uint8_t *dst, uint16_t len);

#endif
