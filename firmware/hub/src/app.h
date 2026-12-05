// Port power manager: pure logic, no hardware access. Unit-tested on the host.
#ifndef HUB_APP_H
#define HUB_APP_H

#include <stdint.h>
#include <stdbool.h>
#include "config.h"

typedef enum {
	CC_NONE = 0,     // no Rp seen on either CC pin (treated as default)
	CC_DEFAULT = 1,  // vRd 0.22..0.66 V
	CC_1A5 = 2,      // vRd 0.66..1.23 V
	CC_3A0 = 3,      // vRd >= 1.23 V
} cc_level_t;

typedef enum {
	PORT_OFF = 0,
	PORT_ON,
	PORT_BACKOFF,
} port_state_t;

typedef struct {
	uint32_t now_ms;
	uint8_t cc_level;     // cc_level_t, max of CC1 and CC2
	bool hub_pwr_req;     // hub ~PWREN pin is low
	uint8_t fault_mask;   // bit i: port i ~FLAG is low
} app_in_t;

typedef struct {
	uint8_t permit_mask;  // bit i: drive port i enable low (power permitted)
	bool hub_oc;          // drive hub ~OVCUR low
	bool hub_reset;       // drive hub ~RESET low
} app_out_t;

typedef struct {
	port_state_t state;
	uint32_t since_ms;       // entry time of current state
	uint32_t backoff_ms;     // BACKOFF duration
	uint32_t fault_low_ms;   // when ~FLAG went low (valid if fault_seen)
	bool fault_seen;
	uint8_t fault_count;
	uint32_t faults_total;
} port_t;

// Runtime settings (changed from the web panel; defaults from config.h, not stored in flash).
typedef struct {
	bool follow_pwren;       // FOLLOW_HUB_PWREN
	bool oc_report;          // HUB_OC_REPORT
	uint8_t user_mask;       // bit i: the user allows port i (can only take power away, never add)
} app_cfg_t;

typedef struct {
	app_cfg_t cfg;
	bool started;
	uint32_t boot_ms;
	bool hub_running;        // reset released
	bool hub_valid;          // past HUB_SETTLE_MS
	uint8_t cc_stable;
	uint8_t cc_candidate;
	uint32_t cc_candidate_ms;
	bool cc_valid;
	bool pwren;              // deglitched hub request
	bool pwren_raw;
	uint32_t pwren_raw_ms;
	uint32_t last_on_ms;     // last port turn-on (stagger)
	bool any_on_yet;
	uint8_t budget_ports;
	port_t port[HUB_NUM_PORTS];
} app_t;

void app_init(app_t *a);
// Forget fault history: ports in backoff may retry at once (still staggered, still fault-checked).
void app_clear_faults(app_t *a, uint32_t now_ms);
app_out_t app_step(app_t *a, const app_in_t *in);

// Ports the input budget allows for a CC level (before MIN_PORTS clamp too).
uint8_t app_budget_ports(uint8_t cc_level);
const char *app_cc_name(uint8_t cc_level);

#endif
