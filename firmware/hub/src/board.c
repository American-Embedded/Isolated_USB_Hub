#include "ch32fun.h"
#include "board.h"
#include "app.h"

// Port table, index = physical top-to-bottom port number (0..3 -> Ports 1..4: J9, J5, J11, J7).
static const uint8_t k_en_pin[HUB_NUM_PORTS] = { PB1, PB0, PB3, PB4 };
static const uint8_t k_flag_pin[HUB_NUM_PORTS] = { PB7, PB6, PB8, PB9 };

#define PIN_HUB_PWR_N PA0
#define PIN_HUB_OC_N PA1
#define PIN_HUB_RESET PA7
#define PIN_PB5_BONDED PB5
#define PIN_SCL PB10
#define PIN_SDA PB11
#define PIN_AUX_CC1 PC14
#define PIN_AUX_CC2 PC15

static uint32_t s_ms;
static uint32_t s_last_tick;
static uint32_t s_tick_rem;

void board_init(void)
{
	funGpioInitAll();

	// Port enables: latch high (off) before switching to output so there is no low glitch.
	// The R24..R27 pull-ups already hold them high while the pins are inputs.
	for (int i = 0; i < HUB_NUM_PORTS; i++) {
		funDigitalWrite(k_en_pin[i], FUN_HIGH);
		funPinMode(k_en_pin[i], GPIO_CFGLR_OUT_10Mhz_PP);
		funPinMode(k_flag_pin[i], GPIO_CFGLR_IN_FLOAT); // R20..R23 pull-ups
	}
	// PB5 shares QFN pin 16 with PB1: never drive it. Likewise PC10/PC11, bonded to the USB
	// pins PC17/PC16.
	funPinMode(PIN_PB5_BONDED, GPIO_CFGLR_IN_FLOAT);
	funPinMode(PC10, GPIO_CFGLR_IN_FLOAT);
	funPinMode(PC11, GPIO_CFGLR_IN_FLOAT);

	// Hub held in reset.
	funDigitalWrite(PIN_HUB_RESET, FUN_LOW);
	funPinMode(PIN_HUB_RESET, GPIO_CFGLR_OUT_10Mhz_PP);

	// ~PWREN is a reset strap with a 6.8k pull-down: no MCU pull.
	funPinMode(PIN_HUB_PWR_N, GPIO_CFGLR_IN_FLOAT);
	// ~OVCUR released: input with pull-up (OUTDR=1 selects pull-up).
	funDigitalWrite(PIN_HUB_OC_N, FUN_HIGH);
	funPinMode(PIN_HUB_OC_N, GPIO_CFGLR_IN_PUPD);

	// SMBus to the hub is not used; R28/R29 pull it up.
	funPinMode(PIN_SCL, GPIO_CFGLR_IN_FLOAT);
	funPinMode(PIN_SDA, GPIO_CFGLR_IN_FLOAT);

	// J2 CC pins: high impedance, read through the USBPD comparators. The 5.1k Rd are external,
	// so the internal CC_PD pull-downs stay off.
	funPinMode(PIN_AUX_CC1, GPIO_CFGLR_IN_FLOAT);
	funPinMode(PIN_AUX_CC2, GPIO_CFGLR_IN_FLOAT);
	RCC->AHBPCENR |= RCC_USBPD;
	AFIO->CTLR |= USBPD_PHY_V33; // VDD is 3.3 V
	USBPD->PORT_CC1 = 0;
	USBPD->PORT_CC2 = 0;

	s_last_tick = SysTick->CNTL;
}

uint32_t board_millis(void)
{
	uint32_t t = SysTick->CNTL;
	uint32_t d = t - s_last_tick + s_tick_rem;
	s_last_tick = t;
	s_ms += d / DELAY_MS_TIME;
	s_tick_rem = d % DELAY_MS_TIME;
	return s_ms;
}

void board_set_permit(uint8_t mask)
{
	for (int i = 0; i < HUB_NUM_PORTS; i++)
		funDigitalWrite(k_en_pin[i], ((mask >> i) & 1) ? FUN_LOW : FUN_HIGH);
}

uint8_t board_read_faults(void)
{
	uint8_t m = 0;
	for (int i = 0; i < HUB_NUM_PORTS; i++)
		if (!funDigitalRead(k_flag_pin[i])) m |= 1u << i;
	return m;
}

bool board_hub_pwr_req(void)
{
	return !funDigitalRead(PIN_HUB_PWR_N);
}

void board_set_hub_oc(bool assert)
{
	if (assert) {
		funDigitalWrite(PIN_HUB_OC_N, FUN_LOW);
		funPinMode(PIN_HUB_OC_N, GPIO_CFGLR_OUT_10Mhz_OD);
	} else {
		funDigitalWrite(PIN_HUB_OC_N, FUN_HIGH);
		funPinMode(PIN_HUB_OC_N, GPIO_CFGLR_IN_PUPD);
	}
}

void board_set_hub_reset(bool assert)
{
	funDigitalWrite(PIN_HUB_RESET, assert ? FUN_LOW : FUN_HIGH);
}

// One CC pin against one comparator threshold.
static bool cc_above(volatile uint16_t *port, uint32_t sel, uint16_t cmp)
{
	if (sel) USBPD->CONFIG |= CC_SEL; else USBPD->CONFIG &= ~CC_SEL;
	*port = (*port & ~(CC_CMP_MASK | CC_PD | CC_PU_MASK)) | cmp;
	Delay_Us(5);
	return (*port & PA_CC_AI) != 0;
}

static uint8_t cc_level(volatile uint16_t *port, uint32_t sel)
{
	uint8_t lv = CC_NONE;
	if (cc_above(port, sel, CC_CMP_123)) lv = CC_3A0;
	else if (cc_above(port, sel, CC_CMP_66)) lv = CC_1A5;
	else if (cc_above(port, sel, CC_CMP_22)) lv = CC_DEFAULT;
	*port &= ~CC_CMP_MASK;
	return lv;
}

uint8_t board_read_cc(uint8_t *cc1, uint8_t *cc2)
{
	uint8_t a = cc_level((volatile uint16_t *)&USBPD->PORT_CC1, 0);
	uint8_t b = cc_level((volatile uint16_t *)&USBPD->PORT_CC2, 1);
	if (cc1) *cc1 = a;
	if (cc2) *cc2 = b;
	return a > b ? a : b;
}

void board_wdt_start(void)
{
	// LSI ~128 kHz / 64 = 2 kHz; reload 2000 -> ~1 s.
	IWDG->CTLR = 0x5555;
	IWDG->PSCR = 4; // /64
	IWDG->RLDR = 2000;
	IWDG->CTLR = 0xAAAA;
	IWDG->CTLR = 0xCCCC;
}

void board_wdt_feed(void)
{
	IWDG->CTLR = 0xAAAA;
}

void board_enter_bootloader(void)
{
	__disable_irq();
	// Ports off first. After the reset the enable pins float and R24..R27 keep them off; the
	// hub's ~RESET pin floats high, so the hub keeps running and can enumerate the bootloader.
	board_set_permit(0);
	board_wdt_feed();
	Delay_Ms(20); // long enough for the hub to see the detach
	funRebootToBootloader();
	while (1) {}
}
