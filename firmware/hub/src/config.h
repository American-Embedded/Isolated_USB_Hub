// Policy constants for the port power manager. All times in milliseconds,
// all currents in milliamps at 5 V on the isolated (aux input) side.
#ifndef HUB_CONFIG_H
#define HUB_CONFIG_H

#define HUB_NUM_PORTS 4

// Hub reset: held low this long after the MCU starts, then released.
#define HUB_RESET_MS 20
// After reset release the hub's PWREN pin is a strap / undriven (R17 pulls it
// low), so it is ignored until this much time has passed.
#define HUB_SETTLE_MS 100

// Follow the hub's ganged ~PWREN request (host configured / port power on).
// 0 = ignore it and power ports purely by budget.
#define FOLLOW_HUB_PWREN 1
#define HUB_PWREN_DEGLITCH_MS 5

// Report port faults to the hub on ~OVCUR (ganged overcurrent).
#define HUB_OC_REPORT 1

// Aux input (J2) current advertised by the source's Rp, read on CC1/CC2.
// "Default USB power" is 500 mA for a USB 2.0 source.
#define INPUT_DEFAULT_MA 500
#define INPUT_1A5_MA 1500
#define INPUT_3A0_MA 3000
// Hub, isolator downstream side, MCU, four CC detectors, LEDs.
#define SYSTEM_RESERVE_MA 200
// Budget per enabled port (USB 2.0 port, CH217 limit is about 600 mA).
#define PORT_BUDGET_MA 500
// Always permit at least this many ports, even when the budget says 0.
#define MIN_PORTS 1

// CC level must be stable this long before it is used. Downgrades act faster
// (a source lowering Rp expects the sink to adapt within tSinkAdj = 60 ms).
#define CC_UP_DEBOUNCE_MS 150
#define CC_DOWN_DEBOUNCE_MS 15

// Port switching.
#define PORT_STAGGER_MS 30      // gap between successive port turn-ons
#define PORT_BLANK_MS 30        // ignore ~FLAG this long after turn-on (inrush)
#define FAULT_DEGLITCH_MS 5     // ~FLAG must stay low this long to count
#define BACKOFF_BASE_MS 500     // first retry delay after a fault
#define BACKOFF_MAX_MS 16000    // retry delay cap (doubles each fault)
#define HEALTHY_RESET_MS 5000   // fault-free on-time that clears the fault count

// Port priority, as indices into the physical port table (0 = J9, 1 = J5, 2 = J11, 3 = J7; see board.c).
// The first N ports in this list are the ones the budget permits.
#define PORT_PRIORITY { 0, 1, 2, 3 }

// ---- USB control panel (CDC-NCM network interface on hub port 6) ----
#define HUB_FW_VERSION "1.1"
// The hub's own address. The host gets NET_HOST_IP by DHCP, with this address as its DNS server
// and no default gateway, so the host's internet route is left alone.
#define NET_IP        0xC0A80701u  // 192.168.7.1
#define NET_HOST_IP   0xC0A80702u  // 192.168.7.2
#define NET_MASK      0xFFFFFF00u  // /24
#define NET_LEASE_S   86400u
// DNS: "usb.hub" resolves to NET_IP. With NET_DNS_WILDCARD every name under ".hub" does too.
// Names outside ".hub" are answered REFUSED so the host's resolver uses its other servers.
#define NET_DNS_TLD   "hub"
#define NET_DNS_NAME  "usb"
#define NET_DNS_WILDCARD 1
// DHCP option 15 (domain name). Makes macOS and systemd-resolved send ".hub" lookups to this
// interface. Set to 0 to leave it out.
#define NET_DHCP_DOMAIN 1
// Delay between the "bootloader" request and the jump, so the HTTP reply gets out first.
#define BOOTLOADER_DELAY_MS 300

#endif
