#include "app.h"

static const uint8_t k_priority[HUB_NUM_PORTS] = PORT_PRIORITY;

// Wrap-safe "a - b" for millisecond timestamps.
static inline int32_t elapsed(uint32_t now, uint32_t then) { return (int32_t)(now - then); }

const char *app_cc_name(uint8_t cc)
{
	switch (cc) {
	case CC_DEFAULT: return "default";
	case CC_1A5: return "1.5A";
	case CC_3A0: return "3.0A";
	default: return "none";
	}
}

static uint32_t input_ma(uint8_t cc)
{
	switch (cc) {
	case CC_1A5: return INPUT_1A5_MA;
	case CC_3A0: return INPUT_3A0_MA;
	default: return INPUT_DEFAULT_MA; // CC_NONE (non-compliant source) and default
	}
}

uint8_t app_budget_ports(uint8_t cc)
{
	uint32_t ma = input_ma(cc);
	uint32_t n = ma > SYSTEM_RESERVE_MA ? (ma - SYSTEM_RESERVE_MA) / PORT_BUDGET_MA : 0;
	if (n < MIN_PORTS) n = MIN_PORTS;
	if (n > HUB_NUM_PORTS) n = HUB_NUM_PORTS;
	return (uint8_t)n;
}

void app_init(app_t *a)
{
	*a = (app_t){0};
	a->cfg.follow_pwren = FOLLOW_HUB_PWREN;
	a->cfg.oc_report = HUB_OC_REPORT;
	a->cfg.user_mask = (1u << HUB_NUM_PORTS) - 1;
}

void app_clear_faults(app_t *a, uint32_t now)
{
	for (int i = 0; i < HUB_NUM_PORTS; i++) {
		port_t *p = &a->port[i];
		p->fault_count = 0;
		p->faults_total = 0;
		if (p->state == PORT_BACKOFF) {
			p->state = PORT_OFF;
			p->since_ms = now;
		}
	}
}

static void set_state(port_t *p, port_state_t s, uint32_t now)
{
	p->state = s;
	p->since_ms = now;
}

static void update_cc(app_t *a, const app_in_t *in)
{
	uint32_t now = in->now_ms;
	if (in->cc_level != a->cc_candidate) {
		a->cc_candidate = in->cc_level;
		a->cc_candidate_ms = now;
	}
	if (!a->cc_valid) {
		if (elapsed(now, a->cc_candidate_ms) >= CC_UP_DEBOUNCE_MS) {
			a->cc_stable = a->cc_candidate;
			a->cc_valid = true;
		}
		return;
	}
	if (a->cc_candidate == a->cc_stable) return;
	int32_t need = a->cc_candidate < a->cc_stable ? CC_DOWN_DEBOUNCE_MS : CC_UP_DEBOUNCE_MS;
	if (elapsed(now, a->cc_candidate_ms) >= need) a->cc_stable = a->cc_candidate;
}

static void update_pwren(app_t *a, const app_in_t *in)
{
	uint32_t now = in->now_ms;
	if (in->hub_pwr_req != a->pwren_raw) {
		a->pwren_raw = in->hub_pwr_req;
		a->pwren_raw_ms = now;
	}
	if (!a->hub_valid) {
		a->pwren = false;
		return;
	}
	if (elapsed(now, a->pwren_raw_ms) >= HUB_PWREN_DEGLITCH_MS) a->pwren = a->pwren_raw;
}

app_out_t app_step(app_t *a, const app_in_t *in)
{
	uint32_t now = in->now_ms;
	app_out_t out = {0};

	if (!a->started) {
		a->started = true;
		a->boot_ms = now;
		a->cc_candidate = in->cc_level;
		a->cc_candidate_ms = now;
		a->pwren_raw = in->hub_pwr_req;
		a->pwren_raw_ms = now;
		for (int i = 0; i < HUB_NUM_PORTS; i++) set_state(&a->port[i], PORT_OFF, now);
	}

	// Hub reset sequencing.
	int32_t up = elapsed(now, a->boot_ms);
	a->hub_running = up >= HUB_RESET_MS;
	a->hub_valid = up >= HUB_RESET_MS + HUB_SETTLE_MS;
	out.hub_reset = !a->hub_running;

	update_cc(a, in);
	update_pwren(a, in);

	// How many ports may be on.
	uint8_t allowed = 0;
	if (a->cc_valid && a->hub_valid && (!a->cfg.follow_pwren || a->pwren))
		allowed = app_budget_ports(a->cc_stable);
	a->budget_ports = a->cc_valid ? app_budget_ports(a->cc_stable) : 0;

	// Fault detection and per-port state.
	for (int i = 0; i < HUB_NUM_PORTS; i++) {
		port_t *p = &a->port[i];
		bool low = (in->fault_mask >> i) & 1;
		if (p->state == PORT_ON) {
			if (low) {
				if (!p->fault_seen) {
					p->fault_seen = true;
					p->fault_low_ms = now;
				}
			} else {
				p->fault_seen = false;
			}
			bool blanked = elapsed(now, p->since_ms) < PORT_BLANK_MS;
			if (p->fault_seen && blanked) p->fault_low_ms = now; // restart deglitch window after blanking
			if (p->fault_seen && !blanked && elapsed(now, p->fault_low_ms) >= FAULT_DEGLITCH_MS) {
				uint32_t b = BACKOFF_BASE_MS;
				for (uint8_t k = 0; k < p->fault_count && b < BACKOFF_MAX_MS; k++) b <<= 1;
				if (b > BACKOFF_MAX_MS) b = BACKOFF_MAX_MS;
				p->backoff_ms = b;
				if (p->fault_count < 255) p->fault_count++;
				p->faults_total++;
				p->fault_seen = false;
				set_state(p, PORT_BACKOFF, now);
			} else if (p->fault_count && elapsed(now, p->since_ms) >= HEALTHY_RESET_MS) {
				p->fault_count = 0;
			}
		} else {
			p->fault_seen = false;
			if (p->state == PORT_BACKOFF && elapsed(now, p->since_ms) >= (int32_t)p->backoff_ms)
				set_state(p, PORT_OFF, now);
		}
	}

	// The budget goes to the ports the user allows, in priority order. Ports outside it turn off
	// at once; eligible ones turn on one per stagger slot.
	uint8_t slot = 0;
	for (int r = 0; r < HUB_NUM_PORTS; r++) {
		port_t *p = &a->port[k_priority[r]];
		bool user_on = (a->cfg.user_mask >> k_priority[r]) & 1;
		if (!user_on || slot >= allowed) {
			if (p->state == PORT_ON) set_state(p, PORT_OFF, now);
			continue;
		}
		slot++;
		if (p->state == PORT_OFF && (!a->any_on_yet || elapsed(now, a->last_on_ms) >= PORT_STAGGER_MS)) {
			set_state(p, PORT_ON, now);
			a->last_on_ms = now;
			a->any_on_yet = true;
		}
	}

	bool any_fault = false;
	for (int i = 0; i < HUB_NUM_PORTS; i++) {
		if (a->port[i].state == PORT_ON) out.permit_mask |= 1u << i;
		if (a->port[i].state == PORT_BACKOFF) any_fault = true;
	}
	out.hub_oc = a->cfg.oc_report && any_fault;
	return out;
}
