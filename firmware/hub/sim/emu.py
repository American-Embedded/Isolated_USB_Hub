"""Run the real firmware binary (isolated_usb_hub.elf) on an emulated CH32X035 with a model of the board.

The CPU is Unicorn's RV32IMAC. Peripherals the firmware touches (GPIO, USBPD CC comparators,
RCC, IWDG, SysTick, the SWIO debug-printf mailbox) are modelled in Python, and so is the board
around U4: the port enable pull-ups and OR gates, the WUSB3801 attach outputs, the CH217 switches
and their ~FLAG, the CH338F hub's ~RESET/~PWREN/~OVCUR, and the J2 source's Rp on CC1/CC2.

Usage: sim/.venv/bin/python -I sim/emu.py isolated_usb_hub.elf [scenario ...]
"""
import struct
import sys
import time

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UcError, UC_ARCH_RISCV, UC_MODE_RISCV32, UC_HOOK_INTR, UC_PROT_ALL
from unicorn.riscv_const import UC_RISCV_REG_PC, UC_RISCV_REG_MSTATUS, UC_RISCV_REG_MEPC, UC_RISCV_REG_MCAUSE

import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import usb as usbsim

HCLK = 48_000_000
CHUNK = 1200  # instructions per emulation slice (1 instruction ~ 1 cycle)

# ---- addresses (ch32x03xhw.h) ----
PERIPH = 0x40000000
GPIOA, GPIOB, GPIOC = 0x40010800, 0x40010C00, 0x40011000
AFIO = 0x40010000
IWDG = 0x40003000
RCC = 0x40021000
USBPD = 0x40027000
CORE = 0xE0000000
DMDATA0, DMDATA1 = 0xE0000380, 0xE0000384
SYSTICK = 0xE000F000
PFIC = 0xE000E000
PWR = 0x40007000
FLASH_REGS = 0x40022000
USBFS = usbsim.USBFS_BASE
AFIO_UDP_PUE, AFIO_UDP_PUE_1K5, AFIO_USB_PHY_V33, AFIO_USB_IOEN = 0x0C, 0x0C, 0x40, 0x80

# USBPD register offsets / bits
USBPD_CONFIG, USBPD_PORT_CC1, USBPD_PORT_CC2 = 0x00, 0x0C, 0x0E
PA_CC_AI, CC_PD, CC_PU_MASK, CC_CMP_SHIFT = 1 << 0, 1 << 1, 3 << 2, 5
CC_THRESH = {0: None, 1: None, 2: 0.22, 3: 0.45, 4: 0.55, 5: 0.66, 6: 0.95, 7: 1.23}
AFIO_USBPD_PHY_V33 = 1 << 8

# Rp source voltages seen across the 5.1k Rd (Type-C spec, middle of each range).
RP_VOLTS = {"none": 0.0, "default": 0.42, "1.5A": 0.92, "3.0A": 1.68}


def pin(port, n):
    return (port, n)


PB = lambda n: pin("B", n)
PA = lambda n: pin("A", n)
PC = lambda n: pin("C", n)

EN_PINS = [PB(1), PB(0), PB(3), PB(4)]
FLAG_PINS = [PB(7), PB(6), PB(8), PB(9)]
PORT_NAMES = ["J9", "J5", "J11", "J7"]


class SimError(Exception):
    pass


class Gpio:
    def __init__(self, name):
        self.name = name
        self.cfg = [0x44444444, 0x44444444, 0x44444444]  # CFGLR, CFGHR, CFGXR: floating input at reset
        self.outdr = 0

    def mode(self, n):
        reg = self.cfg[n // 8]
        return (reg >> (4 * (n % 8))) & 0xF

    def is_output(self, n):
        return (self.mode(n) & 3) != 0

    def is_open_drain(self, n):
        return self.is_output(n) and (self.mode(n) & 0x4)

    def pull(self, n):
        """None, 'up' or 'down' for inputs."""
        m = self.mode(n)
        if m & 3:
            return None
        if (m >> 2) == 2:
            return "up" if (self.outdr >> n) & 1 else "down"
        return None

    def drive(self, n):
        """0/1 if the MCU actively drives the pin, else None."""
        if not self.is_output(n):
            return None
        v = (self.outdr >> n) & 1
        if self.is_open_drain(n) and v:
            return None
        return v


class Board:
    """Everything outside the MCU."""

    def __init__(self, scenario):
        self.sc = scenario
        self.t = 0.0                    # seconds
        self.rp = scenario.get("rp", "3.0A")
        self.rp_on_cc2 = scenario.get("flip", False)
        self.attached = list(scenario.get("attached", [True] * 4))
        self.short = [False] * 4
        self.host_wants_power = True
        self.host_config_t = scenario.get("host_config_s", 0.30)  # host configures the hub this long after reset release
        self.hub_reset_released_t = None
        self.hub_reset_assert_count = 0
        self.port_on_since = [None] * 4
        self.events = []
        self.violations = []
        self.oc_seen = False
        self.max_simultaneous_turnon = 0

    # hub ~RESET: MCU-driven, else hub internal pull-up
    def hub_reset_low(self, gpio):
        d = gpio["A"].drive(7)
        return d == 0

    def hub_drives_pwren(self, now):
        if self.hub_reset_released_t is None:
            return None  # in reset: not driving, R17 pulls low
        if now - self.hub_reset_released_t < self.host_config_t:
            return 1  # running, host has not turned port power on
        return 0 if self.host_wants_power else 1

    def port_power(self, i, gpio):
        """CH217 on? enable (with R24..R27 pull-up) OR attach_n -> ~EN."""
        port, n = EN_PINS[i]
        d = gpio[port].drive(n)
        en_high = 1 if d is None else d
        attach_n = 0 if self.attached[i] else 1
        return not (en_high or attach_n)

    def flag_low(self, i, now):
        on = self.port_on_since[i]
        if on is None:
            return False
        if self.short[i]:
            return True
        # inrush into the 47 uF output cap trips ~FLAG for ~3 ms after turn-on
        return (now - on) < self.sc.get("inrush_flag_s", 0.003)

    def pin_input(self, gpio, port, n, now):
        g = gpio[port]
        d = g.drive(n)
        ext = None
        if port == "B" and (port, n) in EN_PINS:
            ext = 1  # 51k pull-up
        elif port == "B" and (port, n) in FLAG_PINS:
            i = FLAG_PINS.index((port, n))
            ext = 0 if self.flag_low(i, now) else 1
        elif port == "A" and n == 0:
            hd = self.hub_drives_pwren(now)
            ext = 0 if hd is None else hd
        elif port == "A" and n == 1:
            ext = None  # ~OVCUR: hub input, no external pull
        elif port == "A" and n == 7:
            ext = None
        elif port == "B" and n in (10, 11):
            ext = 1  # 5.1k pull-ups
        elif port == "B" and n == 5:
            # bonded with PB1
            d1 = gpio["B"].drive(1)
            ext = 1 if d1 is None else d1
        if d is not None:
            return d
        if ext is not None:
            return ext
        p = g.pull(n)
        return 1 if p == "up" else 0

    def cc_volts(self, which):
        v = RP_VOLTS[self.rp]
        on2 = self.rp_on_cc2
        if which == 1:
            return 0.0 if on2 else v
        return v if on2 else 0.0


class Emu:
    def __init__(self, elf_path, scenario):
        self.sc = scenario
        self.board = Board(scenario)
        self.gpio = {"A": Gpio("A"), "B": Gpio("B"), "C": Gpio("C")}
        self.cycles = 0
        self.systick = {"CTLR": 0, "SR": 0, "CMP": 0, "base": 0, "base_cycles": 0}
        self.dmdata = [0, 0]
        self.text = ""
        self.lines = []
        self.usbpd = {USBPD_CONFIG: 0, USBPD_PORT_CC1: 0, USBPD_PORT_CC2: 0}
        self.afio_ctlr = 0
        self.rcc = {}
        self.iwdg = {"running": False, "pr": 0, "rlr": 0xFFF, "unlocked": False, "counter": 0xFFF, "last_cycles": 0}
        self.mem_other = {}
        self.irq_enabled = set()
        self.irq_count = 0
        self.flash_keys = []
        self.boot_mode = False       # FLASH_STATR.BOOT_MODE set: next reset starts the bootloader
        self.reset = None            # set when the firmware resets the chip: {"t", "bootloader", ...}
        self.uc = Uc(UC_ARCH_RISCV, UC_MODE_RISCV32)
        self.usb = usbsim.UsbDev(self)
        self.host = usbsim.UsbHost(self, scenario["usb_host"]) if "usb_host" in scenario else None
        self.usb_was_attached = False
        self._load(elf_path)

    # ---- loading ----
    def _load(self, path):
        uc = self.uc
        uc.mem_map(0x00000000, 0x10000, UC_PROT_ALL)   # flash (aliased at 0)
        uc.mem_map(0x08000000, 0x10000, UC_PROT_ALL)
        uc.mem_map(0x20000000, 0x8000, UC_PROT_ALL)    # RAM
        uc.mmio_map(PERIPH, 0x30000, self._pread, None, self._pwrite, None)
        uc.mmio_map(CORE, 0x10000, self._cread, None, self._cwrite, None)
        uc.mem_map(0x1FFF0000, 0x10000, UC_PROT_ALL)   # system flash / ESIG
        with open(path, "rb") as f:
            elf = ELFFile(f)
            for seg in elf.iter_segments():
                if seg["p_type"] != "PT_LOAD":
                    continue
                data = seg.data()
                uc.mem_write(seg["p_paddr"], data)
                uc.mem_write(0x08000000 + seg["p_paddr"], data) if seg["p_paddr"] < 0x10000 else None
            self.entry = elf.header["e_entry"]
            sym = elf.get_section_by_name(".symtab")
            self.vectors = sym.get_symbol_by_name("InterruptVector")[0]["st_value"]
        # ESIG unique ID
        uc.mem_write(0x1FFFF7E8, struct.pack("<III", 0x12345678, 0x9ABCDEF0, 0x0BADF00D))
        uc.hook_add(UC_HOOK_INTR, self._intr)

    def now_s(self):
        return self.cycles / HCLK

    # ---- exceptions: skip WCH custom CSRs, catch faults ----
    def _intr(self, uc, intno, user):
        pc = uc.reg_read(UC_RISCV_REG_PC)
        raise SimError(f"CPU exception {intno} at pc=0x{pc:08x}")

    # ---- peripheral bus ----
    def _gpio_of(self, addr):
        for name, base in (("A", GPIOA), ("B", GPIOB), ("C", GPIOC)):
            if base <= addr < base + 0x400:
                return self.gpio[name], addr - base, name
        return None, None, None

    def _pread(self, uc, off, size, user):
        addr = PERIPH + off
        g, o, name = self._gpio_of(addr)
        now = self.now_s()
        if g is not None:
            if o == 0x00: return g.cfg[0]
            if o == 0x04: return g.cfg[1]
            if o == 0x08:
                v = 0
                for n in range(16):
                    v |= self.board.pin_input(self.gpio, name, n, now) << n
                return v
            if o == 0x0C: return g.outdr
            if o == 0x1C: return g.cfg[2]
            return 0
        if USBPD <= addr < USBPD + 0x40:
            o = addr - USBPD
            if o in (USBPD_PORT_CC1, USBPD_PORT_CC2):
                v = self.usbpd[o]
                th = CC_THRESH[(v >> CC_CMP_SHIFT) & 7]
                volts = self.board.cc_volts(1 if o == USBPD_PORT_CC1 else 2)
                if th is not None and volts > th:
                    v |= PA_CC_AI
                else:
                    v &= ~PA_CC_AI
                return v
            return self.usbpd.get(o, 0)
        if RCC <= addr < RCC + 0x40:
            o = addr - RCC
            v = self.rcc.get(o, 0)
            if o == 0x00:
                v |= (1 << 1) | (1 << 25) | (1 << 17)  # HSIRDY, PLLRDY, HSERDY
            if o == 0x04:
                v = (v & ~0xC) | ((v & 3) << 2)  # SWS mirrors SW
            return v
        if IWDG <= addr < IWDG + 0x10:
            o = addr - IWDG
            if o == 0x0C: return 0  # STATR: no update in progress
            return 0
        if USBFS <= addr < USBFS + 0x80:
            return self.usb.read(addr - USBFS, size)
        if addr == PWR + 0x04:
            return 0x04  # PVDO: supply below the 4 V threshold (3.3 V board)
        if addr == AFIO + 0x18 or addr == AFIO + 0x04:
            return self.afio_ctlr if addr == AFIO + 0x18 else 0
        return self.mem_other.get(addr, 0)

    def _pwrite(self, uc, off, size, value, user):
        addr = PERIPH + off
        g, o, name = self._gpio_of(addr)
        if g is not None:
            if o in (0x00, 0x04):
                g.cfg[o // 4] = value
            elif o == 0x1C:
                g.cfg[2] = value
            elif o == 0x0C:
                g.outdr = value & 0xFFFF
            elif o == 0x10:  # BSHR
                g.outdr = (g.outdr | (value & 0xFFFF)) & ~(value >> 16) & 0xFFFF
            elif o == 0x14:  # BCR
                g.outdr &= ~value & 0xFFFF
            self._check_pins()
            return
        if USBPD <= addr < USBPD + 0x40:
            o = addr - USBPD
            if size == 4 and o == USBPD_PORT_CC1:
                self.usbpd[USBPD_PORT_CC1] = value & 0xFFFF
                self.usbpd[USBPD_PORT_CC2] = (value >> 16) & 0xFFFF
            else:
                self.usbpd[o] = value
            for r in (USBPD_PORT_CC1, USBPD_PORT_CC2):
                if self.usbpd.get(r, 0) & (CC_PD | CC_PU_MASK):
                    self.violation("internal CC pull enabled on J2 (external 5.1k Rd present)")
            return
        if RCC <= addr < RCC + 0x40:
            self.rcc[addr - RCC] = value
            return
        if IWDG <= addr < IWDG + 0x10:
            self._iwdg_write(addr - IWDG, value)
            return
        if addr == AFIO + 0x18:
            self.afio_ctlr = value
            if value & AFIO_USB_IOEN:
                if not value & AFIO_USB_PHY_V33:
                    self.violation("USB PHY set for a 5 V supply (board is 3.3 V)")
                if (value & AFIO_UDP_PUE) != AFIO_UDP_PUE_1K5:
                    self.violation("USB D+ pull-up is not the 1.5k setting for 3.3 V")
            return
        if USBFS <= addr < USBFS + 0x80:
            self.usb.write(addr - USBFS, size, value)
            return
        if addr == FLASH_REGS + 0x28:
            self.flash_keys = (self.flash_keys + [value])[-2:]
            return
        if addr == FLASH_REGS + 0x0C:
            if self.flash_keys == [0x45670123, 0xCDEF89AB]:
                self.boot_mode = bool(value & (1 << 14))
            return
        self.mem_other[addr] = value

    # ---- IWDG ----
    def _iwdg_write(self, o, v):
        w = self.iwdg
        if o == 0x00:
            if v == 0x5555: w["unlocked"] = True
            elif v == 0xAAAA:
                w["counter"] = w["rlr"]; w["last_cycles"] = self.cycles
            elif v == 0xCCCC:
                w["running"] = True; w["counter"] = w["rlr"]; w["last_cycles"] = self.cycles
        elif o == 0x04 and w["unlocked"]: w["pr"] = v & 7
        elif o == 0x08 and w["unlocked"]: w["rlr"] = v & 0xFFF

    def _iwdg_check(self):
        w = self.iwdg
        if not w["running"]:
            return
        lsi = 128_000 / (4 << w["pr"])
        elapsed = (self.cycles - w["last_cycles"]) / HCLK
        if elapsed * lsi > w["counter"]:
            raise SimError(f"watchdog reset at {self.now_s():.3f}s (not fed for {elapsed*1000:.0f} ms)")

    # ---- core: SysTick, debug mailbox ----
    def _systick_cnt(self):
        st = self.systick
        if not (st["CTLR"] & 1):
            return st["base"]
        div = 1 if (st["CTLR"] & 4) else 8
        return st["base"] + (self.cycles - st["base_cycles"]) // div

    def _cread(self, uc, off, size, user):
        addr = CORE + off
        if addr == DMDATA0: return self.dmdata[0]
        if addr == DMDATA1: return self.dmdata[1]
        if addr == 0xE0000388: return 0  # debugger attached
        if SYSTICK <= addr < SYSTICK + 0x20:
            o = addr - SYSTICK
            cnt = self._systick_cnt()
            if o == 0x00: return self.systick["CTLR"]
            if o == 0x04: return self.systick["SR"]
            if o == 0x08: return cnt & 0xFFFFFFFF if size == 4 else cnt & ((1 << (8 * size)) - 1)
            if o == 0x0C: return (cnt >> 32) & 0xFFFFFFFF
            if o == 0x10: return self.systick["CMP"] & 0xFFFFFFFF
            if o == 0x14: return self.systick["CMP"] >> 32
            return 0
        return self.mem_other.get(addr, 0)

    def usb_io_enabled(self):
        return bool(self.afio_ctlr & AFIO_USB_IOEN) and (self.afio_ctlr & AFIO_UDP_PUE) != 0

    def _cwrite(self, uc, off, size, value, user):
        addr = CORE + off
        if PFIC + 0x100 <= addr < PFIC + 0x120:   # IENR: set-enable
            base = (addr - PFIC - 0x100) * 8
            self.irq_enabled |= {base + i for i in range(32) if value >> i & 1}
            return
        if PFIC + 0x180 <= addr < PFIC + 0x1A0:   # IRER: clear-enable
            base = (addr - PFIC - 0x180) * 8
            self.irq_enabled -= {base + i for i in range(32) if value >> i & 1}
            return
        if addr == PFIC + 0xD10 and value & (1 << 31):  # SCTLR: system reset
            b = self.board
            self.reset = {"t": self.now_s(), "bootloader": self.boot_mode,
                          "ports_on": [PORT_NAMES[i] for i in range(4) if b.port_power(i, self.gpio)],
                          "hub_in_reset": b.hub_reset_low(self.gpio), "usb_pullup": self.usb.pullup()}
            uc.emu_stop()
            return
        if addr == DMDATA1:
            self.dmdata[1] = value
            return
        if addr == DMDATA0:
            self.dmdata[0] = value
            b0 = value & 0xFF
            if b0 & 0x80 and (b0 & 0x7F) >= 4:
                n = (b0 & 0x7F) - 4
                raw = struct.pack("<II", value, self.dmdata[1])
                chars = (raw[1:4] + raw[4:8])[:n]
                self._out(chars.decode("latin-1"))
                self.dmdata[0] = 0  # debugger acknowledges
            elif value == 0x80:
                self.dmdata[0] = 0
            return
        if SYSTICK <= addr < SYSTICK + 0x20:
            o = addr - SYSTICK
            st = self.systick
            if o == 0x00:
                cnt = self._systick_cnt()
                st["CTLR"] = value
                st["base"] = cnt; st["base_cycles"] = self.cycles
                if value & (1 << 5):  # INIT: reload counter
                    st["base"] = 0
            elif o == 0x04: st["SR"] = value
            elif o == 0x08: st["base"] = (st["base"] & ~0xFFFFFFFF) | value; st["base_cycles"] = self.cycles
            elif o == 0x0C: st["base"] = (st["base"] & 0xFFFFFFFF) | (value << 32); st["base_cycles"] = self.cycles
            elif o == 0x10: st["CMP"] = (st["CMP"] & ~0xFFFFFFFF) | value
            elif o == 0x14: st["CMP"] = (st["CMP"] & 0xFFFFFFFF) | (value << 32)
            return
        self.mem_other[addr] = value

    def _out(self, s):
        self.text += s
        while "\n" in self.text:
            line, self.text = self.text.split("\n", 1)
            self.lines.append((self.now_s(), line))
            if self.sc.get("verbose", True):
                print(f"    fw {self.now_s()*1000:9.1f} ms | {line}")

    # ---- invariants on pin configuration ----
    def violation(self, msg):
        msg = f"{self.now_s()*1000:.1f} ms: {msg}"
        if msg not in self.board.violations:
            self.board.violations.append(msg)

    def _check_pins(self):
        A, B = self.gpio["A"], self.gpio["B"]
        if B.is_output(5):
            self.violation("PB5 driven (bonded to PB1 on pin 16)")
        if A.is_output(0):
            self.violation("PA0 driven (hub ~PWREN is an output/strap)")
        if A.is_output(1) and not A.is_open_drain(1) and A.drive(1) == 1:
            self.violation("PA1 ~OVCUR driven high push-pull")
        for n in (6, 7, 8, 9, 10, 11):
            if B.is_output(n):
                self.violation(f"PB{n} driven (input-only net)")
        C = self.gpio["C"]
        for n in (14, 15):
            if C.is_output(n) and C.drive(n) == 0:
                self.violation(f"PC{n} pulling J2 CC low")
        for n in (10, 11, 16, 17):
            if C.is_output(n):
                self.violation(f"PC{n} driven as GPIO (USB D+/D- pins 26/27: PC10/PC17 and PC11/PC16 are bonded)")

    # ---- board time step ----
    def _board_step(self):
        b, now = self.board, self.now_s()
        # scripted events
        for ev in self.sc.get("events", []):
            if not ev.get("_done") and now >= ev["t"]:
                ev["_done"] = True
                ev["do"](b)
                b.events.append((now, ev.get("what", "")))
        # hub reset
        low = b.hub_reset_low(self.gpio)
        if low and b.hub_reset_released_t is not None:
            b.hub_reset_released_t = None
            b.hub_reset_assert_count += 1
        if not low and b.hub_reset_released_t is None:
            b.hub_reset_released_t = now
            b.events.append((now, "hub reset released"))
        # port switches
        turned_on = 0
        for i in range(4):
            on = b.port_power(i, self.gpio)
            if on and b.port_on_since[i] is None:
                b.port_on_since[i] = now
                turned_on += 1
                b.events.append((now, f"{PORT_NAMES[i]} VBUS on"))
                if b.hub_reset_released_t is None:
                    self.violation(f"{PORT_NAMES[i]} powered while hub in reset")
            elif not on and b.port_on_since[i] is not None:
                b.port_on_since[i] = None
                b.events.append((now, f"{PORT_NAMES[i]} VBUS off"))
        b.max_simultaneous_turnon = max(b.max_simultaneous_turnon, turned_on)
        oc = self.gpio["A"].drive(1) == 0
        if oc != b.oc_seen:
            b.events.append((now, "hub ~OVCUR " + ("asserted" if oc else "released")))
            b.oc_seen = oc
            if oc and self.sc.get("host_latches_off_on_oc"):
                b.host_wants_power = False  # host reacts by switching ganged port power off and leaving it off
        # U4's own USB port (hub port 6)
        att = self.usb.attached()
        if att != self.usb_was_attached:
            self.usb_was_attached = att
            b.events.append((now, "U4 USB attached" if att else "U4 USB detached"))
        if self.host:
            self.host.tick(now)

    def _irq(self, pc):
        """Enter the USBFS interrupt handler if it is pending, enabled and interrupts are on."""
        if not self.usb.irq_pending() or usbsim.IRQ_USBFS not in self.irq_enabled:
            return pc
        uc = self.uc
        ms = uc.reg_read(UC_RISCV_REG_MSTATUS)
        if not ms & 0x8:
            return pc
        uc.reg_write(UC_RISCV_REG_MEPC, pc)
        uc.reg_write(UC_RISCV_REG_MCAUSE, 0x80000000 | usbsim.IRQ_USBFS)
        uc.reg_write(UC_RISCV_REG_MSTATUS, (ms & ~0x88) | 0x80 | 0x1800)  # MPIE=1, MIE=0, MPP=M
        self.irq_count += 1
        return struct.unpack("<I", uc.mem_read(self.vectors + 4 * usbsim.IRQ_USBFS, 4))[0]

    def run(self, seconds):
        uc = self.uc
        pc = self.entry
        end = int(seconds * HCLK)
        while self.cycles < end and not self.reset:
            pc = self._irq(pc)
            try:
                uc.emu_start(pc, 0xFFFFFFFF, 0, CHUNK)
            except UcError as e:
                pc = uc.reg_read(UC_RISCV_REG_PC)
                raise SimError(f"emulation error {e} at pc=0x{pc:08x}")
            pc = uc.reg_read(UC_RISCV_REG_PC)
            self.cycles += CHUNK
            self._board_step()
            self._iwdg_check()
        return self.board


# ---------------- scenarios ----------------

def ev(t, what, fn):
    return {"t": t, "what": what, "do": fn}


def set_attr(**kw):
    def f(b):
        for k, v in kw.items():
            setattr(b, k, v)
    return f


def set_short(i, v):
    def f(b):
        b.short[i] = v
    return f


def first(events, what, after=0.0):
    for t, w in events:
        if w == what and t >= after:
            return t
    return None


SCENARIOS = {}


def scenario(fn):
    SCENARIOS[fn.__name__] = fn
    return fn


def expect(cond, msg, fails):
    print(f"    {'ok  ' if cond else 'FAIL'} {msg}")
    if not cond:
        fails.append(msg)


@scenario
def boot_3a_all_ports(elf):
    sc = {"rp": "3.0A", "attached": [True] * 4}
    b = Emu(elf, sc).run(1.0)
    f = []
    # Until the firmware's first instructions have run, PA7 floats and the hub's own power-on
    # reset is in charge; the board model shows that as a "released" event at 0 ms.
    rels = [t for t, w in b.events if w == "hub reset released"]
    rel = rels[-1] if rels else None
    expect(rel is not None and 0.015 <= rel <= 0.03, f"hub reset released at ~20 ms ({rel and rel*1000:.1f} ms)", f)
    expect(b.hub_reset_assert_count <= 1 and len(rels) <= 2, "hub reset asserted once, at start-up", f)
    ons = [first(b.events, f"{p} VBUS on") for p in PORT_NAMES]
    expect(all(ons), "all four ports powered on a 3 A source", f)
    if all(ons):
        expect(min(ons) >= rel + b.host_config_t, f"no port before the host turns hub port power on ({min(ons)*1000:.0f} ms)", f)
        s = sorted(ons)
        gaps = [s[i + 1] - s[i] for i in range(3)]
        expect(min(gaps) >= 0.029, f"turn-ons staggered (min gap {min(gaps)*1000:.1f} ms)", f)
    expect(b.max_simultaneous_turnon <= 1, "never two ports switched on at once", f)
    expect(not any("~OVCUR asserted" in w for _, w in b.events), "no overcurrent reported (inrush flag blanked)", f)
    return b, f


@scenario
def default_source_one_port(elf):
    b = Emu(elf, {"rp": "default"}).run(1.0)
    f = []
    on = [p for p in PORT_NAMES if first(b.events, f"{p} VBUS on")]
    expect(on == ["J9"], f"default USB source powers only J9 ({on})", f)
    return b, f


@scenario
def flipped_cable_1a5(elf):
    b = Emu(elf, {"rp": "1.5A", "flip": True}).run(1.0)
    f = []
    on = [p for p in PORT_NAMES if first(b.events, f"{p} VBUS on")]
    expect(on == ["J9", "J5"], f"1.5 A on CC2 (flipped plug) powers J9, J5 ({on})", f)
    return b, f


@scenario
def unattached_ports_stay_dark(elf):
    b = Emu(elf, {"rp": "3.0A", "attached": [True, False, True, False]}).run(1.0)
    f = []
    on = [p for p in PORT_NAMES if first(b.events, f"{p} VBUS on")]
    expect(on == ["J9", "J11"], f"only attached ports get VBUS ({on})", f)
    return b, f


@scenario
def source_drops_to_1a5(elf):
    sc = {"rp": "3.0A", "events": [ev(0.8, "source lowers Rp to 1.5A", set_attr(rp="1.5A"))]}
    b = Emu(elf, sc).run(1.2)
    f = []
    t3 = first(b.events, "J11 VBUS off", 0.8)
    t4 = first(b.events, "J7 VBUS off", 0.8)
    expect(t3 is not None and t4 is not None, "J11 and J7 shed after Rp drop", f)
    if t3 and t4:
        expect(max(t3, t4) - 0.8 <= 0.060, f"shed within tSinkAdj 60 ms ({(max(t3, t4)-0.8)*1000:.1f} ms)", f)
    expect(first(b.events, "J5 VBUS off") is None and first(b.events, "J9 VBUS off") is None, "J5, J9 stay on", f)
    return b, f


@scenario
def short_on_j11(elf):
    sc = {"rp": "3.0A", "events": [ev(0.8, "short on J11", set_short(2, True)),
                                    ev(2.5, "short removed", set_short(2, False))]}
    b = Emu(elf, sc).run(5.0)
    f = []
    off = first(b.events, "J11 VBUS off", 0.8)
    expect(off is not None and off - 0.8 <= 0.012, f"J11 cut after short ({off and (off-0.8)*1000:.1f} ms)", f)
    oc = first(b.events, "hub ~OVCUR asserted", 0.8)
    expect(oc is not None, "overcurrent reported to hub", f)
    retry = first(b.events, "J11 VBUS on", 0.81)
    expect(retry is not None and 0.45 <= retry - off <= 0.6, f"retry after ~500 ms ({retry and (retry-off)*1000:.0f} ms)", f)
    expect(all(first(b.events, f"{p} VBUS off", 0.8) is None for p in ("J5", "J9", "J7")), "other ports unaffected", f)
    on_ts = [t for t, w in b.events if w == "J11 VBUS on" and t > 0.8]
    gaps = [round((on_ts[i] - on_ts[i - 1]) * 1000) for i in range(1, len(on_ts))]
    expect(len(gaps) >= 2 and gaps[1] > gaps[0], f"retry interval backs off ({gaps} ms between tries)", f)
    final = [p for p in PORT_NAMES if b.port_on_since[PORT_NAMES.index(p)] is not None]
    expect(final == PORT_NAMES, f"J11 back on after short removed ({final})", f)
    expect(not b.oc_seen, "~OVCUR released at end", f)
    return b, f


@scenario
def host_turns_power_off(elf):
    sc = {"rp": "3.0A", "events": [ev(1.0, "host: port power off", set_attr(host_wants_power=False)),
                                    ev(1.5, "host: port power on", set_attr(host_wants_power=True))]}
    b = Emu(elf, sc).run(2.0)
    f = []
    offs = [first(b.events, f"{p} VBUS off", 1.0) for p in PORT_NAMES]
    expect(all(o is not None and o - 1.0 <= 0.010 for o in offs), "all ports off within 10 ms of host request", f)
    ons = [first(b.events, f"{p} VBUS on", 1.5) for p in PORT_NAMES]
    expect(all(ons), "ports back when host turns power on", f)
    return b, f


@scenario
def short_with_strict_host(elf):
    # Informational: with ganged power, a host that turns port power off on overcurrent and
    # waits for the user (Windows "power surge" behaviour) takes all four ports down.
    sc = {"rp": "3.0A", "host_latches_off_on_oc": True,
          "events": [ev(0.8, "short on J11", set_short(2, True))]}
    b = Emu(elf, sc).run(1.5)
    f = []
    dark = all(b.port_on_since[i] is None for i in range(4))
    expect(dark, "ganged OC report: strict host powers off all ports (expected with HUB_OC_REPORT=1)", f)
    return b, f


@scenario
def long_run_watchdog(elf):
    b = Emu(elf, {"rp": "3.0A", "verbose": False}).run(12.0)
    f = []
    expect(True, "12 s run without a watchdog reset or CPU fault", f)
    return b, f


# ---- USB control panel: the real firmware against a scripted USB host ----

def usb_script(body, ip=True):
    def script(h):
        yield from usbsim.enumerate_ncm(h)
        if ip:
            yield from usbsim.bring_up_ip(h)
        yield from body(h)
    return script


def usb_report(e, f):
    h = e.host
    for ok, msg in h.checks:
        expect(ok, msg, f)
    expect(h.error is None, f"no USB/network protocol error ({h.error})", f)
    expect(h.done, "host script ran to the end", f)
    st = e.usb.stats
    print(f"      usb: {st['setup']} SETUP, {st['in']} IN, {st['out']} OUT transactions, {st['nak']} NAKs, {e.irq_count} interrupts")


def page_body(elf):
    """The dashboard as the firmware should serve it (from the generated src/page.h)."""
    text = open(os.path.join(os.path.dirname(os.path.abspath(elf)), "src", "page.h")).read()
    data = bytes(int(x) for x in text[text.index("{") + 1:text.index("}")].replace("\n", "").split(",") if x.strip())
    return data.partition(b"\r\n\r\n")[2]


def until(h, t):
    while h.now() < t:
        yield from h.sleep(0.005)


@scenario
def usb_control_panel(elf):
    want_page = page_body(elf)

    def body(h):
        b = h.emu.board
        for port in (443, 8443, 8080):
            dt = yield from usbsim.probe_closed_port(h, port)
            h.check(dt is not None and dt < 0.005, f"SYN to closed port {port}: RST after {dt and dt*1000:.2f} ms (HTTPS probe falls back at once)")
        st, hd, page, dt = yield from h.http("GET", "/")
        h.check(st == 200 and hd.get("content-type", "").startswith("text/html") and page == want_page,
                f"GET http://usb.hub/ -> dashboard, {len(page)} bytes byte-for-byte in {dt*1000:.0f} ms")
        st, hd, page2, dt2 = yield from h.http("GET", "/", ack_every=2)
        h.check(page2 == want_page, f"same with delayed ACKs ({dt2*1000:.0f} ms)")
        st, hd, page3, _ = yield from h.http("GET", "/index.html", host="192.168.7.1")
        h.check(page3 == want_page, "by address: http://192.168.7.1/index.html")
        yield from until(h, 0.60)
        js = yield from h.status()
        h.check(js["cc"] == 3 and js["cc1"] == 3 and js["cc2"] == 0 and js["ma"] == 3000 and js["budget"] == 4, f"status: 3.0 A charger on CC1, budget 4 ports ({js['ma']} mA)")
        h.check([p["on"] for p in js["ports"]] == [1, 1, 1, 1] and all(x is not None for x in b.port_on_since), "status: all four ports on, as on the board")
        h.check(js["hub_pwr"] == 1 and js["hub_oc"] == 0 and js["follow_pwren"] == 1 and js["oc_report"] == 1 and js["boot"] == 0, "status: hub request, settings")
        h.check(abs(js["up"] / 1000 - h.now()) < 0.05, f"status: uptime {js['up']} ms")
        # Port 2 (J5) off and on again from the panel.
        t0 = h.now()
        st, js = yield from h.post("/api/port?port=2&on=0")
        yield from h.sleep(0.003)
        off = first(b.events, "J5 VBUS off", t0)
        h.check(st == 200 and js["ports"][1]["en"] == 0 and off is not None, f"POST /api/port?port=2&on=0 -> J5 VBUS off {off and (off-t0)*1000:.1f} ms after the click")
        h.check(all(b.port_on_since[i] is not None for i in (0, 2, 3)), "the other ports stay on")
        t0 = h.now()
        st, js = yield from h.post("/api/port?port=2&on=1")
        yield from h.sleep(0.040)
        h.check(st == 200 and b.port_on_since[1] is not None, "POST /api/port?port=2&on=1 -> J5 back on")
        # Settings.
        st, js = yield from h.post("/api/config?follow_pwren=0&oc_report=0")
        h.check(st == 200 and js["follow_pwren"] == 0 and js["oc_report"] == 0, "POST /api/config: both settings off")
        b.host_wants_power = False  # host turns hub port power off: ports must now stay on
        yield from h.sleep(0.050)
        h.check(all(x is not None for x in b.port_on_since), "follow_pwren off: ports stay powered when the host drops its request")
        st, js = yield from h.post("/api/config?follow_pwren=1")
        yield from h.sleep(0.020)
        h.check(st == 200 and all(x is None for x in b.port_on_since), "follow_pwren on again: ports follow the host and switch off")
        b.host_wants_power = True
        st, js = yield from h.post("/api/config?oc_report=1")
        # Things a web page on another site could try.
        st, _, _, _ = yield from h.http("POST", "/api/port?port=1&on=0", "Content-Length: 0\r\n")
        h.check(st == 403, "POST without the X-Hub header refused (403)")
        st, _, _, _ = yield from h.http("POST", "/api/port?port=1&on=0", "X-Hub: 1\r\n", host="evil.example")
        h.check(st == 403, "request with a foreign Host refused (403)")
        st, _, _, _ = yield from h.http("OPTIONS", "/api/port")
        h.check(st == 405, "CORS preflight refused (405)")
        st, _, _, _ = yield from h.http("GET", "/nope")
        h.check(st == 404, "unknown path 404")
        yield from h.sleep(0.2)
        js = yield from h.status()
        h.check([p["en"] for p in js["ports"]] == [1, 1, 1, 1] and [p["on"] for p in js["ports"]] == [1, 1, 1, 1], "refused requests changed nothing; ports back on")
        # The dashboard polling once a second costs this much:
        t0 = h.now()
        for _ in range(10):
            yield from h.status()
        h.marks["poll"] = (h.now() - t0) / 10

    e = Emu(elf, {"rp": "3.0A", "usb_host": usb_script(body), "verbose": False})
    b = e.run(2.6)
    f = []
    usb_report(e, f)
    m = e.host.marks
    if "link" in m and "dhcp" in m:
        print(f"      attach {m['attach']*1000:.0f} ms, link up {m['link']*1000:.0f} ms, address by DHCP {m['dhcp']*1000:.0f} ms after power-on; one status poll {m.get('poll', 0)*1000:.1f} ms")
    ons = [first(b.events, f"{p} VBUS on") for p in PORT_NAMES]
    s = sorted(t for t in ons if t)
    expect(len(s) == 4 and min(s[i + 1] - s[i] for i in range(3)) >= 0.029, "port turn-on still staggered 30 ms with USB running", f)
    return b, f


@scenario
def usb_fault_while_polling(elf):
    def body(h):
        b = h.emu.board
        n = 0
        while h.now() < 1.5:           # hammer the status API while the short happens at 1.0 s
            yield from h.status()
            n += 1
        h.marks["polls"] = n
        js = yield from h.status()
        p = js["ports"][2]
        h.check(p["st"] == 2 and p["on"] == 0 and p["fc"] >= 1 and p["bo"] > 0 and js["hub_oc"] == 1, f"status shows J11 in fault: {p}")
        h.check([q["on"] for q in js["ports"]] == [1, 1, 0, 1], "other ports unaffected")
        t0 = h.now()
        st, js = yield from h.post("/api/clear")
        yield from h.sleep(0.004)
        on = first(b.events, "J11 VBUS on", t0)
        h.check(st == 200 and on is not None, f"POST /api/clear -> J11 retried {on and (on-t0)*1000:.1f} ms later")
        yield from h.sleep(0.060)
        off = first(b.events, "J11 VBUS off", t0)
        h.check(off is not None and on is not None and off - on <= 0.040, f"short still there: cut again after {off and on and (off-on)*1000:.1f} ms (protection not bypassed)")
        js = yield from h.status()
        h.check(js["ports"][2]["st"] == 2 and js["ports"][2]["fc"] == 1, "fault counter restarted after the clear")

    sc = {"rp": "3.0A", "usb_host": usb_script(body), "verbose": False,
          "events": [ev(1.0, "short on J11", set_short(2, True))]}
    e = Emu(elf, sc)
    b = e.run(1.9)
    f = []
    usb_report(e, f)
    off = first(b.events, "J11 VBUS off", 1.0)
    expect(off is not None and off - 1.0 <= 0.012, f"J11 cut {off and (off-1.0)*1000:.1f} ms after the short, during {e.host.marks.get('polls', 0)} back-to-back status requests", f)
    expect(first(b.events, "hub ~OVCUR asserted", 1.0) is not None, "overcurrent reported to hub", f)
    return b, f


@scenario
def usb_interface_restart(elf):
    def body(h):
        js = yield from h.status()
        h.check("ports" in js, "status before the restart")
        for round_ in (1, 2):
            # A host disabling and enabling the network interface: alternate 0, then 1.
            # Both sides start again from DATA0.
            ok0 = yield from h.control(0x01, 11, 0, 1)
            yield from h.sleep(0.02)
            ok1 = yield from h.control(0x01, 11, 1, 1)
            h.tog_in.pop(3, None); h.tog_out.pop(2, None)
            h.rxq.clear(); h.in_partial = b""
            yield from usbsim.wait_link(h)
            js = yield from h.status()
            h.check(ok0 and ok1 and "ports" in js, f"interface restart {round_}: link notified again, traffic resumes without a lost packet")
        # The host stops reading in the middle of a page (driver unloaded, interface down).
        h.port += 1
        sport, seq = h.port, 1000
        yield from h.send(usbsim.eth(h.dev_mac, h.mac, 0x0800, usbsim.ipv4(usbsim.HOST_IP, usbsim.DEV_IP, 6, usbsim.tcp(usbsim.HOST_IP, usbsim.DEV_IP, sport, 80, seq, 0, 0x02, mss=1460))))
        fr = yield from h.recv(0.5, lambda f: f.proto == 6 and f.dport == sport)
        req = b"GET / HTTP/1.1\r\nHost: usb.hub\r\n\r\n"
        yield from h.send(usbsim.eth(h.dev_mac, h.mac, 0x0800, usbsim.ipv4(usbsim.HOST_IP, usbsim.DEV_IP, 6, usbsim.tcp(usbsim.HOST_IP, usbsim.DEV_IP, sport, 80, seq + 1, fr.seq + 1, 0x18, req))))
        h.reading = False
        first64 = yield from h._in(3, timeout=0.2)
        h.check(first64 is not None and len(first64) == 64, "device starts sending the page")
        yield from h.sleep(1.6)   # nobody reads
        h.reading = True
        ok0 = yield from h.control(0x01, 11, 0, 1)
        ok1 = yield from h.control(0x01, 11, 1, 1)
        h.tog_in.pop(3, None); h.tog_out.pop(2, None)
        h.rxq.clear(); h.in_partial = b""
        yield from usbsim.wait_link(h)
        js = yield from h.status()
        h.check("ports" in js and [p["on"] for p in js["ports"]] == [1, 1, 1, 1], "after 1.6 s of the host not reading: panel answers again, ports untouched")
        # Bus reset (hub port reset / re-enumeration) and a full second enumeration.
        yield from usbsim.enumerate_ncm(h)
        yield from usbsim.bring_up_ip(h)
        js = yield from h.status()
        h.check("ports" in js, "after a bus reset and re-enumeration: panel answers")

    e = Emu(elf, {"rp": "3.0A", "usb_host": usb_script(body), "verbose": False})
    b = e.run(5.0)
    f = []
    # The checks of the two enumerations are the same lines twice; show each once.
    seen, uniq = set(), []
    for c in e.host.checks:
        if c not in seen:
            seen.add(c); uniq.append(c)
    e.host.checks = uniq
    usb_report(e, f)
    expect(all(first(b.events, f"{p} VBUS off") is None for p in PORT_NAMES), "no port ever lost power through all of this", f)
    return b, f


@scenario
def usb_bootloader_button(elf):
    def body(h):
        yield from until(h, 0.6)
        h.marks["req"] = h.now()
        st, js = yield from h.post("/api/bootloader")
        h.check(st == 200 and js["boot"] == 1, "POST /api/bootloader answered (reply delivered before the jump)")
        yield from h.sleep(2.0)

    e = Emu(elf, {"rp": "3.0A", "usb_host": usb_script(body), "verbose": False})
    b = e.run(3.0)
    f = []
    usb_report_partial = [c for c in e.host.checks]
    for ok, msg in usb_report_partial:
        expect(ok, msg, f)
    expect(e.host.error is None, f"no USB/network protocol error ({e.host.error})", f)
    r = e.reset
    expect(r is not None, "firmware reset the chip", f)
    if r:
        dt = r["t"] - e.host.marks.get("req", 0)
        expect(r["bootloader"], "BOOT_MODE set with the unlock keys before the reset: the chip restarts in its USB bootloader", f)
        expect(0.25 <= dt <= 0.45, f"jump {dt*1000:.0f} ms after the request", f)
        expect(r["ports_on"] == [], f"all downstream ports switched off before the reset ({r['ports_on']})", f)
        expect(not r["hub_in_reset"], "hub left running (not in reset), so it can enumerate the bootloader", f)
        expect(not r["usb_pullup"], "USB pull-up released before the reset (clean detach)", f)
        det = first(b.events, "U4 USB detached")
        expect(det is not None and r["t"] - det >= 0.015, f"host sees the detach {det and (r['t']-det)*1000:.0f} ms before the reset", f)
    return b, f


def main():
    elf = sys.argv[1]
    names = sys.argv[2:] or list(SCENARIOS)
    total_fail = 0
    for name in names:
        print(f"== {name}")
        t0 = time.time()
        try:
            b, f = SCENARIOS[name](elf)
            for v in b.violations:
                print(f"    FAIL invariant: {v}")
            f += b.violations
            if "-v" in sys.argv or f:
                for t, w in b.events:
                    print(f"      board {t*1000:9.1f} ms  {w}")
        except SimError as e:
            print(f"    FAIL {e}")
            f = [str(e)]
        print(f"    ({time.time()-t0:.1f} s wall)")
        total_fail += len(f)
    print("PASS" if not total_fail else f"FAIL: {total_fail} problems")
    return 1 if total_fail else 0


if __name__ == "__main__":
    sys.exit(main())
