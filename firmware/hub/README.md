# isolated-usb-hub firmware (U4, CH32X035G8U6)

Port power manager for the isolated hub, plus a browser control panel at **http://usb.hub** served over the MCU's own USB port (hub port 6). Built on [ch32fun](https://github.com/cnlohr/ch32fun) (submodule at `firmware/ch32fun`).

```
git submodule update --init
make            # isolated_usb_hub.elf / isolated_usb_hub.bin, prints flash and RAM use
make check      # host unit tests + pin check against the schematic + emulator scenarios
make flash      # WCH-LinkE via minichlink (DIO = J3.2, DCK = J3.4)
make flash-usb  # over USB with wchisp, chip in its bootloader (see below)
minichlink -T   # debug printf over SWIO
```

Size: 23.0 KB of 62 KB flash, 4.5 KB of 20 KB RAM (static; the rest is stack).

## Power manager

- **Hub reset:** holds the CH338F in reset for 20 ms after boot, then releases it. Its `~PWREN` pin is ignored for the next 100 ms, because R17 straps it low while the hub isn't driving it.
- **Aux input budget:** reads J2's CC1/CC2 through the USBPD comparators (0.22/0.66/1.23 V) and takes the higher pin, so either plug orientation works. The external 5.1 k Rd are the only pull; the internal ones stay off. A higher level must hold for 150 ms before it's used; a lower one takes effect after 15 ms (Type-C allows 60 ms).
  - Default: 1 port (500 mA minus a 200 mA system reserve leaves 0, so `MIN_PORTS` keeps 1)
  - 1.5 A: 2 ports
  - 3 A: 4 ports
  - The budget goes to the ports the user has left on, in `PORT_PRIORITY` order: J9, J5, J11, J7 (physical ports 1..4 top-to-bottom).
- **Host request:** ports follow the hub's ganged `~PWREN` (`FOLLOW_HUB_PWREN`), with a 5 ms deglitch.
- **Turn-on:** one port at a time, 30 ms apart. `~FLAG` is ignored for 30 ms after each turn-on to cover inrush into the 47 µF output cap.
- **Faults:** `~FLAG` low for 5 ms turns the port off and reports `~OVCUR` to the hub. The port retries after 500 ms, then 1, 2, 4, 8 and 16 s. Five fault-free seconds reset the retry delay.
- **Attach gating:** a permitted port only gets VBUS when its WUSB3801 sees a sink. The SN74LVC1G32 enforces this in hardware; the MCU can't see attach state.
- **Fail-safe:** a 1 s watchdog. When the MCU is in reset, in its bootloader or unprogrammed, the enable pins float and R24–R27 hold every port off.

All policy constants are in `src/config.h`. The control panel can only take power away or change the two settings below; budget, stagger, fault cut-off and backoff apply whatever it does.

## Control panel

The MCU enumerates on hub port 6 as one **CDC-NCM** network adapter (class driver built into Linux, macOS and Windows 11; Windows 10 has the driver but may need it picked by hand). No mass-storage interface, so nothing mounts.

| | |
|---|---|
| Hub address | `192.168.7.1/24` |
| Host address | `192.168.7.2` by DHCP, DNS server `192.168.7.1`, domain `hub`, **no router option**, so the host's default route and internet are untouched |
| DNS | `usb.hub` and every name under `.hub` → `192.168.7.1`. AAAA/HTTPS queries for those get an empty answer at once. Any other name is answered REFUSED, so resolvers move on to their other servers |
| TCP | Port 80 only. A SYN to any other port (443 included) gets an immediate RST, so a browser's HTTPS probe falls back to HTTP without waiting |
| Also | ARP, ping |

Open `http://usb.hub/` (type the `http://` and the trailing slash the first time; `.hub` is not a public domain and browsers otherwise search for it). `http://192.168.7.1/` works too.

### API

```
GET  /api/status
POST /api/port?port=1..4&on=0|1               port 1..4 = J9, J5, J11, J7 (physical top-to-bottom)
POST /api/config?follow_pwren=0|1&oc_report=0|1   either or both
POST /api/clear                                forget fault history, retry ports in backoff now
POST /api/bootloader                           restart in the factory USB bootloader
```

Parameters go in the query string; a request body is ignored. Every accepted POST answers with the same JSON as `/api/status`:

```json
{"fw":"1.1","up":605,"cc":3,"cc1":3,"cc2":0,"ma":3000,"budget":4,"hub_pwr":1,"hub_oc":0,
 "follow_pwren":1,"oc_report":1,"boot":0,
 "ports":[{"en":1,"on":1,"st":1,"flt":0,"fc":0,"bo":0}, ...]}
```

`cc`: 0 none, 1 default, 2 1.5 A, 3 3.0 A (`cc1`/`cc2` per pin). `ma`: input current that level stands for. `budget`: ports it can power. Per port: `en` user switch, `on` enable driven, `st` 0 off / 1 on / 2 fault backoff, `flt` `~FLAG` low now, `fc` faults since the last clear, `bo` ms until the next retry.

POSTs need the header `X-Hub: 1`, and every request needs a `Host` of `*.hub` or `192.168.7.1`; anything else gets 403. That keeps other web sites from driving the panel through the browser.

```
curl http://usb.hub/api/status
curl -X POST -H 'X-Hub: 1' 'http://usb.hub/api/port?port=2&on=0'
```

Settings and port switches live in RAM and return to the `config.h` defaults at restart.

### Updating over USB

`wchisp` (`cargo install wchisp`) talks to the factory bootloader, `1a86:55e0` on hub port 6. Non-root access needs a udev rule once:

```
echo 'SUBSYSTEM=="usb", ATTRS{idVendor}=="1a86", ATTRS{idProduct}=="55e0", MODE="0666"' | sudo tee /etc/udev/rules.d/99-wchisp.rules && sudo udevadm control --reload
```

The bootloader only waits a few seconds before it leaves the bus (seen on this board: 2 to 9 s on a blank chip), so start the flash as soon as it shows up.

Blank chip (plug the hub in, then at once):

```
until lsusb -d 1a86:55e0 >/dev/null; do sleep 0.1; done; wchisp flash isolated_usb_hub.bin
```

Chip already running this firmware (the panel's "Enter bootloader" button does the same as the curl):

```
curl -X POST -H 'X-Hub: 1' http://usb.hub/api/bootloader; until lsusb -d 1a86:55e0 >/dev/null; do sleep 0.1; done; wchisp flash isolated_usb_hub.bin
```

On that request the firmware answers, waits 300 ms, switches all four ports off, detaches from USB, sets `BOOT_MODE` and resets. The hub itself keeps running. Downstream ports stay off until new firmware runs, and the hub is reset for 20 ms when it starts. WCH-LinkE on J3 always works as a fallback.

## Layout

| File | Contents |
|---|---|
| `src/app.c` | Power-manager logic, with no hardware access |
| `src/board.c` | Registers, pins, watchdog, bootloader jump |
| `src/net.c` | ARP, IPv4, ICMP echo, DHCP server, DNS responder, TCP. One frame in, at most one frame out; no heap, no buffering |
| `src/web.c` | HTTP request parsing, the API, the responses. Responses are read back by offset, so a TCP retransmission needs no stored copy |
| `src/ncm.c` | CDC-NCM transfer blocks |
| `src/usbnet.c`, `src/usb_config.h` | USB descriptors and the glue to ch32fun's `fsusb` driver: EP1 IN (notifications), EP2 OUT, EP3 IN |
| `web/index.html` | The dashboard. `tools/mkpage.py` turns it into `src/page.h` |
| `isolated_usb_hub.c` | Main loop: 1 ms power-manager step; the network runs in the gaps, one frame per pass, never blocking |
| `test/test_app.c` | Power manager: scenarios plus 4M randomized steps checked against the invariants (budget, stagger, no port during hub reset, none while the host says off, none in backoff, none the user switched off) |
| `test/test_net.c` | Network: NCM, ARP, ping, DHCP, DNS, RST on closed ports, HTTP and the API, connection table, six clients at once, 5–30 % packet loss both ways, 1.5M fuzzed frames. Built with ASan/UBSan |
| `test/check_pins.py` | Exports the netlist from the canonical schematic and checks every pin in `board.h` and the port tables in `board.c` against it |
| `sim/emu.py`, `sim/usb.py` | Runs the real `isolated_usb_hub.elf` on Unicorn RV32IMAC with modelled GPIO, USBPD comparators, RCC, IWDG, SysTick, SWIO printf, interrupts and the USBFS controller, a board model, and a scripted USB host that enumerates the device, brings up NCM, DHCP and DNS and uses the panel over TCP |

## To confirm on hardware

Nothing here has run on the board yet. The emulator's USB controller is a model written from the register definitions and ch32fun's driver, so the first plug-in is the real test.

1. **Enumeration and NCM on real hosts:** `lsusb`, `ip addr` (expect `192.168.7.2`), `ping usb.hub`, the page in a browser. Then macOS and Windows 11.
2. **Bootloader re-entry:** that `POST /api/bootloader` brings up `1a86:55e0`, and that the 1 s watchdog does not survive the reset and cut the bootloader short. Keep the WCH-LinkE at hand for the first try.
3. **USB ID:** `1209:0001` is the pid.codes test ID. Get an ID of your own before the 20 boards ship.
4. **Overcurrent reporting can take down all ports.** The hub is ganged, so `~OVCUR` reports one port's fault against all of them. A host that switches port power off on overcurrent and waits for the user (Windows' "power surge" dialog) will turn off all four ports. Switch "Report overcurrent" off in the panel, or set `HUB_OC_REPORT 0`.
5. **Hub power-enable behaviour:** check whether the CH338F really drives `~PWREN` push-pull, and when it asserts it. If it never asserts it, no port gets power; switch "Follow host" off in the panel, or set `FOLLOW_HUB_PWREN 0`.
6. **CC comparators:** check polarity and settling time (5 µs in the code) by plugging in default, 1.5 A and 3 A sources; the panel shows the result per pin.
7. **Watchdog timing:** the IWDG clock is assumed to be the 128 kHz LSI; check the roughly 1 s timeout.
8. **`*.hub` wildcard with the DHCP domain:** hosts that append the DHCP domain to bare names will resolve any `name` to the hub while it is plugged in. `NET_DNS_WILDCARD 0` in `config.h` limits answers to `usb.hub`.
