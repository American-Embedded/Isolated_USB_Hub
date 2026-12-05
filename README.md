# Isolated USB Hub

4-port galvanically isolated USB 2.0 hub with intelligent Type-C power budgeting, per-port overcurrent protection, hardware attach gating, and a built-in browser control panel at **`http://usb.hub/`**.

Designed by **American Embedded**.

## Quick Start

- **DATA (`J1`, bottom-left):** Connect to your host computer via USB-C.
- **PWR (`J2`, top-left):** Connect a 5 V USB-C power supply to power the isolated downstream ports. The controller reads the supply's Type-C CC advertisement and allocates ports automatically:
  - Default USB (`0.5 A`): **1 port**
  - `1.5 A` source: **2 ports**
  - `3.0 A` source: **4 ports**
- **Ports 1–4 (`J9`, `J5`, `J11`, `J7`, right side top-to-bottom):** Galvanically isolated USB 2.0 downstream ports with independent overcurrent protection and Type-C sink detection. Each port's green LED turns on when the port is enabled **and** a USB-C sink is attached.
- **Control Panel:** The hub enumerates an onboard CDC-NCM network interface (`192.168.7.1`, host DHCP `192.168.7.2`, built-in `.hub` DNS responder — no default route, so your internet connection is untouched). Open **`http://usb.hub/`** (or **`http://192.168.7.1/`**) in any browser to:
  - Toggle ports `1–4` individually
  - Inspect Type-C charger current advertisement (`CC1` / `CC2`) and port budget
  - Monitor and clear overcurrent faults
  - Enter the USB bootloader for firmware updates

## Repository Layout

| Path | Contents |
|---|---|
| `hardware/` | KiCad schematics (`Isolated_USB_Hub.kicad_sch`, `sch/USB_Output.kicad_sch`), 4-layer PCB layout (`Isolated_USB_Hub.kicad_pcb`), and project-local symbol/footprint/3D libraries |
| `firmware/hub/` | CH32X035G8U6 (`U4`) firmware (built on `ch32fun`), embedded web control panel (`web/index.html`), host unit tests, schematic pin-map checker, Unicorn emulator, and `tools/batch_bringup.py` |
| `firmware/ch32fun/` | `ch32fun` submodule |
| `mech/` | Parametric FreeCAD scripts (`case_geom.py`, `case_top.py`, `case_base.py`, `case_assembly.py`) and ready-to-print STL/STEP files for the two-piece enclosure (`M2 × 8 mm` thread-forming screws) |
| `docs/` | Printable 10-up black-and-white US Letter insert card (`isolated_usb_hub_card_10up.pdf`) and generator script (`make_card.py`) |

## Building & Updating Firmware

Clone with submodules:

```bash
git clone --recursive https://github.com/American-Embedded/Isolated_USB_Hub.git
cd Isolated_USB_Hub/firmware/hub
make            # builds isolated_usb_hub.elf and isolated_usb_hub.bin
make test       # runs host unit tests + schematic pin-map check
```

To update firmware over USB using [`wchisp`](https://github.com/ch32-rs/wchisp):

1. Click **Enter bootloader** in `http://usb.hub/` (or run `curl -X POST -H 'X-Hub: 1' http://usb.hub/api/bootloader`).
2. Flash immediately when the `1a86:55e0` bootloader appears:

```bash
until lsusb -d 1a86:55e0 >/dev/null; do sleep 0.1; done
wchisp flash isolated_usb_hub.bin
```

For full firmware architecture, HTTP API, and testing details, see [`firmware/hub/README.md`](firmware/hub/README.md).

## License

Hardware and documentation are released under the **CERN Open Hardware Licence Version 2 - Permissive (CERN-OHL-P)** — see [`LICENSE`](LICENSE).
