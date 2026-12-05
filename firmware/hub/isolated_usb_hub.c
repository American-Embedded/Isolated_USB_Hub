// isolated-usb-hub port power manager and USB control panel for U4 (CH32X035G8U6).
// Debug output: printf over SWIO, read with `minichlink -T`.
#include "ch32fun.h"
#include <stdio.h>
#include "app.h"
#include "board.h"
#include "usbnet.h"
#include "web.h"

#define STATUS_PERIOD_MS 5000

static app_t s_app;
static web_t s_web;

static void log_status(uint32_t now, const app_in_t *in, const app_out_t *out, uint8_t cc1, uint8_t cc2)
{
	printf("[%lu] cc1=%s cc2=%s -> %s budget=%u pwren=%u faults=%x permit=%x oc=%u rst=%u usb=%u\n",
		(unsigned long)now, app_cc_name(cc1), app_cc_name(cc2), app_cc_name(s_app.cc_stable),
		s_app.budget_ports, in->hub_pwr_req, in->fault_mask, out->permit_mask, out->hub_oc, out->hub_reset,
		usbnet_configured());
}

int main(void)
{
	SystemInit();
	board_init();
	board_wdt_start();
	app_init(&s_app);
	s_web.app = &s_app;
	printf("isolated-usb-hub fw " HUB_FW_VERSION " start\n");

	app_out_t prev = { .permit_mask = 0xff };
	uint8_t prev_cc = 0xff;
	bool prev_usb = false;
	bool usb_started = false;
	uint32_t last_status = 0;
	uint32_t last_ms = 0xffffffff;

	while (1) {
		uint32_t now = board_millis();
		// The control panel runs in the gaps: it never blocks and handles one frame per call.
		usbnet_poll(now);
		if (now == last_ms) continue; // one power-manager step per millisecond
		last_ms = now;

		uint8_t cc1, cc2;
		app_in_t in = {
			.now_ms = now,
			.cc_level = board_read_cc(&cc1, &cc2),
			.hub_pwr_req = board_hub_pwr_req(),
			.fault_mask = board_read_faults(),
		};
		app_out_t out = app_step(&s_app, &in);

		board_set_hub_reset(out.hub_reset);
		board_set_permit(out.permit_mask);
		board_set_hub_oc(out.hub_oc);
		board_wdt_feed();

		// What the control panel shows.
		s_web.now_ms = now;
		s_web.cc1 = cc1;
		s_web.cc2 = cc2;
		s_web.hub_pwr_req = in.hub_pwr_req;
		s_web.hub_oc = out.hub_oc;
		s_web.fault_raw = in.fault_mask;
		s_web.permit_mask = out.permit_mask;

		// Attach to the hub once it is out of reset.
		if (!usb_started && !out.hub_reset) {
			usb_started = true;
			usbnet_init(&s_web);
		}

		if (s_web.bootloader_req && (int32_t)(now - s_web.bootloader_req_ms) >= BOOTLOADER_DELAY_MS) {
			printf("[%lu] entering USB bootloader\n", (unsigned long)now);
			usbnet_detach();
			board_enter_bootloader();
		}

		bool usb = usbnet_configured();
		if (out.permit_mask != prev.permit_mask || out.hub_oc != prev.hub_oc ||
		    out.hub_reset != prev.hub_reset || s_app.cc_stable != prev_cc || usb != prev_usb ||
		    (int32_t)(now - last_status) >= STATUS_PERIOD_MS) {
			log_status(now, &in, &out, cc1, cc2);
			last_status = now;
			prev = out;
			prev_cc = s_app.cc_stable;
			prev_usb = usb;
		}
	}
}
