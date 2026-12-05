// Host unit tests for src/app.c. Build and run: make test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct {
	app_t a;
	app_in_t in;
	app_out_t out;
	uint32_t t0;
} sim_t;

static void sim_init(sim_t *s, uint32_t t0, uint8_t cc)
{
	memset(s, 0, sizeof *s);
	app_init(&s->a);
	s->t0 = t0;
	s->in.now_ms = t0;
	s->in.cc_level = cc;
	s->in.hub_pwr_req = true;
}

// Advance n ms, one step per ms.
static void run(sim_t *s, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		s->out = app_step(&s->a, &s->in);
		s->in.now_ms++;
	}
}

static int popcount(uint8_t m) { int n = 0; while (m) { n += m & 1; m >>= 1; } return n; }
static uint32_t t(sim_t *s) { return s->in.now_ms - s->t0; }

static void test_budget(void)
{
	CHECK(app_budget_ports(CC_NONE) == 1, "none -> 1");
	CHECK(app_budget_ports(CC_DEFAULT) == 1, "default -> 1 (MIN_PORTS)");
	CHECK(app_budget_ports(CC_1A5) == 2, "1.5A -> 2");
	CHECK(app_budget_ports(CC_3A0) == 4, "3A -> 4");
}

static void test_boot_sequence(void)
{
	sim_t s;
	sim_init(&s, 1000, CC_3A0);
	run(&s, 1);
	CHECK(s.out.hub_reset, "hub in reset at boot");
	CHECK(s.out.permit_mask == 0, "no ports at boot");
	run(&s, HUB_RESET_MS - 2);
	CHECK(s.out.hub_reset, "hub still in reset at %u ms", t(&s));
	run(&s, 2);
	CHECK(!s.out.hub_reset, "hub released by %u ms", t(&s));
	// Nothing until both the CC level (150 ms) and the hub (120 ms) are valid.
	while (t(&s) < CC_UP_DEBOUNCE_MS) {
		run(&s, 1);
		CHECK(s.out.permit_mask == 0, "port on too early at %u ms", t(&s));
	}
	while (!s.out.permit_mask && t(&s) < CC_UP_DEBOUNCE_MS + 5) run(&s, 1);
	CHECK(popcount(s.out.permit_mask) == 1, "first port at ~150 ms, mask=%x", s.out.permit_mask);
	// Staggered turn-on: one more port per PORT_STAGGER_MS.
	uint32_t first = t(&s);
	int last = 1;
	uint32_t last_t = first;
	while (t(&s) < first + 200) {
		run(&s, 1);
		int n = popcount(s.out.permit_mask);
		if (n != last) {
			CHECK(n == last + 1, "one port at a time");
			CHECK(t(&s) - last_t >= PORT_STAGGER_MS, "stagger %u ms", t(&s) - last_t);
			last = n;
			last_t = t(&s);
		}
	}
	CHECK(s.out.permit_mask == 0xf, "all 4 ports on 3A, mask=%x", s.out.permit_mask);
	CHECK(!s.out.hub_oc, "no OC");
}

static void test_levels(void)
{
	const struct { uint8_t cc; uint8_t mask; } cases[] = {
		{ CC_NONE, 0x1 }, { CC_DEFAULT, 0x1 }, { CC_1A5, 0x3 }, { CC_3A0, 0xf },
	};
	for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		sim_t s;
		sim_init(&s, 0, cases[i].cc);
		run(&s, 1000);
		CHECK(s.out.permit_mask == cases[i].mask, "cc=%s mask=%x want %x", app_cc_name(cases[i].cc),
			s.out.permit_mask, cases[i].mask);
	}
}

static void test_pwren(void)
{
	sim_t s;
	sim_init(&s, 0, CC_3A0);
	s.in.hub_pwr_req = false;
	run(&s, 1000);
	CHECK(s.out.permit_mask == 0, "no ports without hub request");
	s.in.hub_pwr_req = true;
	run(&s, HUB_PWREN_DEGLITCH_MS - 1);
	CHECK(s.out.permit_mask == 0, "pwren deglitch");
	run(&s, 200);
	CHECK(s.out.permit_mask == 0xf, "ports follow hub request");
	// A 2 ms glitch high must not drop ports.
	s.in.hub_pwr_req = false;
	run(&s, 2);
	s.in.hub_pwr_req = true;
	run(&s, 10);
	CHECK(s.out.permit_mask == 0xf, "pwren glitch ignored");
	s.in.hub_pwr_req = false;
	run(&s, HUB_PWREN_DEGLITCH_MS + 1);
	CHECK(s.out.permit_mask == 0, "host turned port power off");
}

static void test_cc_downgrade_fast(void)
{
	sim_t s;
	sim_init(&s, 0, CC_3A0);
	run(&s, 1000);
	CHECK(s.out.permit_mask == 0xf, "4 ports");
	s.in.cc_level = CC_DEFAULT;
	uint32_t t_change = t(&s);
	while (s.out.permit_mask != 0x1 && t(&s) < t_change + 100) run(&s, 1);
	CHECK(s.out.permit_mask == 0x1, "downgrade to 1 port");
	CHECK(t(&s) - t_change <= 60, "downgrade within tSinkAdj (60 ms): %u ms", t(&s) - t_change);
	// Upgrade waits for the long debounce.
	s.in.cc_level = CC_1A5;
	run(&s, CC_UP_DEBOUNCE_MS - 5);
	CHECK(s.out.permit_mask == 0x1, "upgrade debounced");
	run(&s, 100);
	CHECK(s.out.permit_mask == 0x3, "upgrade to 2 ports");
	// Brief CC noise does not drop ports.
	s.in.cc_level = CC_DEFAULT;
	run(&s, CC_DOWN_DEBOUNCE_MS - 5);
	s.in.cc_level = CC_1A5;
	run(&s, 50);
	CHECK(s.out.permit_mask == 0x3, "short CC dip ignored");
}

static void test_inrush_blanking(void)
{
	sim_t s;
	sim_init(&s, 0, CC_DEFAULT);
	// Run until port 0 turns on, then pull its flag low for most of the blanking window.
	while (!(s.out.permit_mask & 1)) run(&s, 1);
	s.in.fault_mask = 1;
	run(&s, PORT_BLANK_MS - 2);
	s.in.fault_mask = 0;
	run(&s, 100);
	CHECK(s.out.permit_mask == 1 && s.a.port[0].faults_total == 0, "inrush flag ignored");
	// Short glitch after blanking is ignored too.
	s.in.fault_mask = 1;
	run(&s, FAULT_DEGLITCH_MS - 1);
	s.in.fault_mask = 0;
	run(&s, 10);
	CHECK(s.out.permit_mask == 1 && s.a.port[0].faults_total == 0, "glitch ignored");
}

static void test_fault_backoff(void)
{
	sim_t s;
	sim_init(&s, 0, CC_3A0);
	run(&s, 1000);
	CHECK(s.out.permit_mask == 0xf, "4 ports");
	// Port 2 shorted permanently.
	s.in.fault_mask = 1u << 2;
	uint32_t expect = BACKOFF_BASE_MS;
	for (int k = 0; k < 7; k++) {
		while (s.out.permit_mask & 4) run(&s, 1);
		uint32_t off = t(&s);
		CHECK(s.out.hub_oc, "OC reported to hub");
		CHECK((s.out.permit_mask & 0xb) == 0xb, "other ports unaffected");
		while (!(s.out.permit_mask & 4)) run(&s, 1);
		uint32_t gap = t(&s) - off;
		CHECK(gap >= expect && gap <= expect + PORT_STAGGER_MS + 2, "retry %d after %u ms want ~%u", k, gap, expect);
		CHECK(!s.out.hub_oc, "OC released while retrying");
		expect = expect * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : expect * 2;
	}
	// Short cleared: port stays on and fault count resets after HEALTHY_RESET_MS.
	s.in.fault_mask = 0;
	run(&s, HEALTHY_RESET_MS + 10);
	CHECK(s.out.permit_mask == 0xf, "recovered");
	CHECK(s.a.port[2].fault_count == 0, "fault count reset");
	s.in.fault_mask = 1u << 2;
	while (s.out.permit_mask & 4) run(&s, 1);
	uint32_t off = t(&s);
	s.in.fault_mask = 0;
	while (!(s.out.permit_mask & 4)) run(&s, 1);
	CHECK(t(&s) - off <= BACKOFF_BASE_MS + PORT_STAGGER_MS + 2, "backoff restarted at base");
}

static void test_fault_ignored_when_off(void)
{
	sim_t s;
	sim_init(&s, 0, CC_DEFAULT);
	s.in.fault_mask = 0xe; // ports 1..3 are off on a default source
	run(&s, 3000);
	CHECK(s.a.port[1].faults_total == 0 && s.a.port[3].faults_total == 0, "flags on off ports ignored");
	CHECK(!s.out.hub_oc, "no OC");
}

static void test_wraparound(void)
{
	sim_t s;
	sim_init(&s, 0xffffff00u, CC_3A0);
	run(&s, 2000);
	CHECK(s.out.permit_mask == 0xf, "works across millis wrap");
	s.in.fault_mask = 1;
	run(&s, 100);
	CHECK(!(s.out.permit_mask & 1), "fault across wrap");
	s.in.fault_mask = 0;
	run(&s, 600);
	CHECK(s.out.permit_mask & 1, "retry across wrap");
}

// Runtime settings from the control panel.
static void test_user_mask(void)
{
	sim_t s;
	sim_init(&s, 0, CC_3A0);
	run(&s, 1000);
	CHECK(s.out.permit_mask == 0xf, "4 ports");
	s.a.cfg.user_mask = 0xd; // user switches port 1 (J9) off
	run(&s, 1);
	CHECK(s.out.permit_mask == 0xd, "user-disabled port off at once, mask=%x", s.out.permit_mask);
	s.a.cfg.user_mask = 0xf;
	run(&s, 1);
	CHECK(s.out.permit_mask == 0xf, "one port may come back at once when the stagger gap has passed");
	// Two ports re-enabled together still come up staggered.
	s.a.cfg.user_mask = 0x3;
	run(&s, 100);
	CHECK(s.out.permit_mask == 0x3, "two off");
	s.a.cfg.user_mask = 0xf;
	run(&s, 1);
	CHECK(popcount(s.out.permit_mask) == 3, "first of two back");
	run(&s, PORT_STAGGER_MS - 2);
	CHECK(popcount(s.out.permit_mask) == 3, "second waits for the stagger gap");
	run(&s, 5);
	CHECK(s.out.permit_mask == 0xf, "both back");

	// The budget goes to the ports the user left on, in priority order.
	sim_init(&s, 0, CC_DEFAULT); // 1 port
	run(&s, 1000);
	CHECK(s.out.permit_mask == 0x1, "default source: J5 only");
	s.a.cfg.user_mask = 0xe;
	run(&s, 100);
	CHECK(s.out.permit_mask == 0x2, "J5 switched off: the one-port budget moves to J9, mask=%x", s.out.permit_mask);
	s.a.cfg.user_mask = 0x8;
	run(&s, 100);
	CHECK(s.out.permit_mask == 0x8, "only J7 allowed, mask=%x", s.out.permit_mask);
	s.a.cfg.user_mask = 0;
	run(&s, 100);
	CHECK(s.out.permit_mask == 0, "all switched off");
	s.a.cfg.user_mask = 0xf;
	run(&s, 100);
	CHECK(s.out.permit_mask == 0x1, "the mask can never add ports beyond the budget");
}

static void test_runtime_config(void)
{
	sim_t s;
	sim_init(&s, 0, CC_3A0);
	CHECK(s.a.cfg.follow_pwren == FOLLOW_HUB_PWREN && s.a.cfg.oc_report == HUB_OC_REPORT && s.a.cfg.user_mask == 0xf, "defaults from config.h");
	s.in.hub_pwr_req = false;
	run(&s, 1000);
	CHECK(s.out.permit_mask == 0, "following the hub: no request, no ports");
	s.a.cfg.follow_pwren = false;
	run(&s, 200);
	CHECK(s.out.permit_mask == 0xf, "not following: ports on by budget alone");
	s.a.cfg.follow_pwren = true;
	run(&s, 2);
	CHECK(s.out.permit_mask == 0, "following again: ports off");
	s.in.hub_pwr_req = true;
	run(&s, 500);
	// Overcurrent reporting off: the port is still cut, the hub is just not told.
	s.a.cfg.oc_report = false;
	s.in.fault_mask = 1;
	run(&s, 100);
	CHECK(!(s.out.permit_mask & 1) && !s.out.hub_oc, "fault cuts the port without ~OVCUR when reporting is off");
	s.a.cfg.oc_report = true;
	run(&s, 1);
	CHECK(s.out.hub_oc, "reporting on again while in backoff");
}

static void test_clear_faults(void)
{
	sim_t s;
	sim_init(&s, 0, CC_3A0);
	run(&s, 1000);
	s.in.fault_mask = 4;
	// Let it fault a few times so the backoff is long.
	run(&s, 6000);
	s.in.fault_mask = 0;
	while (s.a.port[2].state != PORT_BACKOFF) { s.in.fault_mask = 4; run(&s, 1); }
	s.in.fault_mask = 0;
	CHECK(s.a.port[2].backoff_ms >= 2000, "long backoff reached (%u)", s.a.port[2].backoff_ms);
	run(&s, 50);
	CHECK(!(s.out.permit_mask & 4), "still backing off");
	app_clear_faults(&s.a, s.in.now_ms);
	run(&s, 2);
	CHECK(s.out.permit_mask == 0xf && !s.out.hub_oc, "clear: port retried at once, ~OVCUR released");
	CHECK(s.a.port[2].fault_count == 0 && s.a.port[2].faults_total == 0, "counters cleared");
	// A fault that is still there trips again just as fast: clearing does not disable protection.
	s.in.fault_mask = 4;
	uint32_t t0 = t(&s);
	while (s.out.permit_mask & 4) run(&s, 1);
	CHECK(t(&s) - t0 <= PORT_BLANK_MS + FAULT_DEGLITCH_MS + 2, "cut again %u ms after a clear with the short still present", t(&s) - t0);
	CHECK(s.a.port[2].backoff_ms == BACKOFF_BASE_MS, "backoff restarts at the base");
	// Clearing right after a turn-on of another port keeps the stagger.
	s.in.fault_mask = 0;
	s.a.cfg.user_mask = 0xb; run(&s, 600);
	s.a.cfg.user_mask = 0xf;
	s.in.fault_mask = 1;
	while (s.a.port[0].state != PORT_BACKOFF) run(&s, 1);
	s.in.fault_mask = 0;
	uint8_t before = s.out.permit_mask;
	app_clear_faults(&s.a, s.in.now_ms);
	run(&s, 1);
	CHECK(popcount(s.out.permit_mask & ~before) <= 1, "clear never switches two ports on in one step");
}

// Random inputs for a long time; check invariants every step.
static void test_fuzz(void)
{
	srand(12345);
	for (int run_i = 0; run_i < 20; run_i++) {
		sim_t s;
		sim_init(&s, (uint32_t)rand() * 7919u, (uint8_t)(rand() % 4));
		uint32_t last_on[HUB_NUM_PORTS] = {0};
		uint32_t last_any_on = 0;
		bool had_on = false;
		uint8_t prev = 0;
		uint32_t pwren_false_since = 0;
		bool pwren_prev = true;
		for (uint32_t step = 0; step < 200000; step++) {
			int r = rand() % 1000;
			if (r < 2) s.in.cc_level = (uint8_t)(rand() % 4);
			if (r >= 10 && r < 12) s.in.hub_pwr_req = !s.in.hub_pwr_req;
			if (r >= 20 && r < 26) s.in.fault_mask ^= (uint8_t)(1u << (rand() % 4));
			// Control-panel actions, in the runs that use them (the others keep the defaults throughout).
			if (run_i % 2) {
				if (r >= 30 && r < 32) s.a.cfg.user_mask ^= (uint8_t)(1u << (rand() % 4));
				if (r == 40) s.a.cfg.follow_pwren = !s.a.cfg.follow_pwren;
				if (r == 41) s.a.cfg.oc_report = !s.a.cfg.oc_report;
				if (r == 42) app_clear_faults(&s.a, s.in.now_ms);
			}
			uint8_t user_mask = s.a.cfg.user_mask;
			bool follow = s.a.cfg.follow_pwren, report = s.a.cfg.oc_report;
			if (!s.in.hub_pwr_req && pwren_prev) pwren_false_since = s.in.now_ms;
			pwren_prev = s.in.hub_pwr_req;
			uint32_t now = s.in.now_ms;
			s.out = app_step(&s.a, &s.in);
			s.in.now_ms++;
			uint8_t m = s.out.permit_mask;
			CHECK(!(s.out.hub_reset && m), "ports on during hub reset");
			CHECK(popcount(m) <= app_budget_ports(s.a.cc_stable), "over budget");
			CHECK(!(m & 0xf0), "bad bits");
			CHECK(!(m & ~user_mask), "port on that the user switched off");
			CHECK(report || !s.out.hub_oc, "~OVCUR asserted with reporting off");
			uint8_t rising = m & ~prev;
			CHECK(popcount(rising) <= 1, "two ports turned on in one step");
			if (rising) {
				CHECK(!had_on || (int32_t)(now - last_any_on) >= PORT_STAGGER_MS, "stagger violated");
				had_on = true;
				last_any_on = now;
				for (int i = 0; i < 4; i++) if (rising & (1u << i)) last_on[i] = now;
			}
			if (follow && !s.in.hub_pwr_req && (int32_t)(now - pwren_false_since) > HUB_PWREN_DEGLITCH_MS + 1)
				CHECK(m == 0, "ports on while hub requests off");
			for (int i = 0; i < 4; i++)
				if (s.a.port[i].state == PORT_BACKOFF) CHECK(!(m & (1u << i)), "backoff port on");
			if (g_fail > 20) return;
			prev = m;
		}
		(void)last_on;
	}
}

int main(void)
{
	test_budget();
	test_boot_sequence();
	test_levels();
	test_pwren();
	test_cc_downgrade_fast();
	test_inrush_blanking();
	test_fault_backoff();
	test_fault_ignored_when_off();
	test_wraparound();
	test_user_mask();
	test_runtime_config();
	test_clear_faults();
	test_fuzz();
	printf("%s: %d checks, %d failures\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
	return g_fail != 0;
}
