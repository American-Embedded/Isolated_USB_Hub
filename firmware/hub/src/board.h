// Board pin map for U4 (CH32X035G8U6, QFN28). Checked against the schematic
// netlist by test/check_pins.py; keep the table format (one "PIN name = PXn" per line).
#ifndef HUB_BOARD_H
#define HUB_BOARD_H

#include <stdint.h>
#include <stdbool.h>

// PIN USB_EN1 = PB0     J5  enable, high = off (via SN74LVC1G32 with attach)
// PIN USB_EN2 = PB1     J9  enable (QFN pin 16, bonded with PB5)
// PIN USB_EN3 = PB3     J11 enable
// PIN USB_EN4 = PB4     J7  enable
// PIN USB_OVC1 = PB6    J5  CH217 ~FLAG
// PIN USB_OVC2 = PB7    J9  ~FLAG
// PIN USB_OVC3 = PB8    J11 ~FLAG
// PIN USB_OVC4 = PB9    J7  ~FLAG
// PIN HUB_PWR_N = PA0   CH338F ~PWREN (input; R17 6.8k strap to GND)
// PIN HUB_OC_N = PA1    CH338F ~OVCUR (open drain, internal pull-up when released)
// PIN RESET.HUB = PA7   CH338F ~RESET
// PIN SCL = PB10        CH338F SMBCLK (unused: left as input)
// PIN SDA = PB11        CH338F SMBDAT (unused: left as input)
// PIN AUX_CC1 = PC14    J2 CC1 (external 5.1k Rd)
// PIN AUX_CC2 = PC15    J2 CC2 (external 5.1k Rd)
// PIN CTRL_D- = PC16    CH338F downstream port 6 D- (USBFS, see usbnet.c; pin 26, bonded with PC11)
// PIN CTRL_D+ = PC17    CH338F downstream port 6 D+ (pin 27, bonded with PC10)

void board_init(void);                 // safe state: ports off, hub in reset
uint32_t board_millis(void);
void board_set_permit(uint8_t mask);   // bit i -> port i enable low
uint8_t board_read_faults(void);       // bit i -> port i ~FLAG low
bool board_hub_pwr_req(void);
void board_set_hub_oc(bool assert);
void board_set_hub_reset(bool assert);
uint8_t board_read_cc(uint8_t *cc1, uint8_t *cc2); // returns max level, cc_level_t
void board_wdt_start(void);
void board_wdt_feed(void);
// Restart in the factory USB bootloader (1a86:55e0). Does not return.
void board_enter_bootloader(void);

#endif
