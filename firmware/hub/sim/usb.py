"""USB for the emulator: a model of the CH32X035 USBFS device controller (register level, as the
firmware's fsusb driver uses it) and a scripted USB host that enumerates the device, speaks
CDC-NCM and runs a small IPv4/TCP client over it.

The controller model follows ch32x03xhw.h and the CH32X035 reference manual: one 64-byte DMA
buffer per endpoint direction, handshake/toggle bits in UEPn_CTRL_H, a transfer-complete flag
that makes the device NAK everything until the interrupt handler clears it (UC_INT_BUSY).
"""
import json
import random
import struct

USBFS_BASE = 0x40023400
IRQ_USBFS = 45

# register offsets
BASE_CTRL, UDEV_CTRL, INT_EN, DEV_ADDR, MIS_ST, INT_FG, INT_ST, RX_LEN = 0x00, 0x01, 0x02, 0x03, 0x05, 0x06, 0x07, 0x08
UEP4_1_MOD, UEP2_3_MOD = 0x0C, 0x0D
UIF_BUS_RST, UIF_TRANSFER, UIF_SUSPEND = 0x01, 0x02, 0x04
UC_DEV_PU_EN, UC_INT_BUSY, UC_RESET_SIE, UC_CLR_ALL = 0x20, 0x08, 0x04, 0x02
TOKEN_OUT, TOKEN_IN, TOKEN_SETUP = 0, 2, 3
T_TOG, R_TOG, AUTO_TOG = 0x40, 0x80, 0x10

XACT_S = 75e-6  # one transaction per 75 us: about what full-speed bulk manages


class HostError(Exception):
    pass


def ep_reg(ep):
    """Offset of UEPn_TX_LEN; CTRL_H is two bytes further."""
    return 0x20 + 4 * ep if ep <= 4 else 0x64 + 4 * (ep - 5)


def ep_dma(ep):
    return 0x10 + 4 * ep if ep <= 3 else 0x54 + 4 * (ep - 5)


class UsbDev:
    def __init__(self, emu):
        self.emu = emu
        self.r = bytearray(0x80)
        self.stats = {"setup": 0, "in": 0, "out": 0, "nak": 0}

    # ---- register access from the firmware ----
    def read(self, off, size):
        v = 0
        for i in range(size):
            b = self.r[off + i] if off + i < len(self.r) else 0
            if off + i == MIS_ST:
                b = 0x20 | (0x01 if self.attached() else 0)
            v |= b << (8 * i)
        return v

    def write(self, off, size, value):
        for i in range(size):
            o, b = off + i, (value >> (8 * i)) & 0xFF
            if o >= len(self.r):
                continue
            if o == INT_FG:
                self.r[o] &= ~b & 0xFF  # write 1 to clear
            elif o == BASE_CTRL:
                if b & (UC_RESET_SIE | UC_CLR_ALL):
                    self.r[INT_FG] = 0
                self.r[o] = b
            else:
                self.r[o] = b

    # ---- state ----
    def pullup(self):
        return bool(self.r[BASE_CTRL] & UC_DEV_PU_EN) and bool(self.r[UDEV_CTRL] & 1) and self.emu.usb_io_enabled()

    def attached(self):
        return self.pullup() and self.emu.board.hub_reset_released_t is not None

    def busy(self):
        return bool(self.r[INT_FG] & UIF_TRANSFER)

    def irq_pending(self):
        return bool(self.r[INT_FG] & self.r[INT_EN] & (UIF_BUS_RST | UIF_TRANSFER | UIF_SUSPEND))

    def _ctrl(self, ep):
        return self.r[ep_reg(ep) + 2]

    def _set_ctrl(self, ep, v):
        self.r[ep_reg(ep) + 2] = v

    def _buf(self, ep, tx):
        if ep == 0:
            off = 0
        else:
            mod = self.r[UEP4_1_MOD] >> 4 if ep == 1 else self.r[UEP2_3_MOD] if ep == 2 else self.r[UEP2_3_MOD] >> 4
            rx_en, tx_en = bool(mod & 8), bool(mod & 4)
            if not (tx_en if tx else rx_en):
                raise HostError(f"EP{ep} {'IN' if tx else 'OUT'} used but not enabled in UEPn_MOD")
            off = 64 if (tx and rx_en) else 0
        dma = struct.unpack_from("<H", self.r, ep_dma(ep))[0]
        return 0x20000000 + dma + off

    def _done(self, token, ep, tog_ok):
        self.r[INT_ST] = (0x40 if tog_ok else 0) | (token << 4) | ep | (0x80 if token == TOKEN_SETUP else 0)
        self.r[INT_FG] |= UIF_TRANSFER

    # ---- bus events from the host ----
    def bus_reset(self):
        self.r[INT_FG] |= UIF_BUS_RST

    def addressed(self, addr):
        return (self.r[DEV_ADDR] & 0x7F) == addr

    def setup(self, data):
        self.stats["setup"] += 1
        self.emu.uc.mem_write(self._buf(0, False), bytes(data))
        struct.pack_into("<H", self.r, RX_LEN, 8)
        self._done(TOKEN_SETUP, 0, True)

    def out(self, ep, data, tog):
        res = (self._ctrl(ep) >> 2) & 3
        if res == 2:
            self.stats["nak"] += 1
            return "NAK"
        if res == 3:
            return "STALL"
        if res == 1:
            return "NONE"
        self.stats["out"] += 1
        if len(data) > 64:
            raise HostError("OUT packet longer than 64 bytes")
        self.emu.uc.mem_write(self._buf(ep, False), bytes(data))
        struct.pack_into("<H", self.r, RX_LEN, len(data))
        ok = bool(self._ctrl(ep) & R_TOG) == bool(tog)
        if ok and ep in (1, 2, 3) and self._ctrl(ep) & AUTO_TOG:
            self._set_ctrl(ep, self._ctrl(ep) ^ R_TOG)
        self._done(TOKEN_OUT, ep, ok)
        return "ACK"

    def in_(self, ep):
        res = self._ctrl(ep) & 3
        if res == 2:
            self.stats["nak"] += 1
            return None
        if res == 3:
            return "STALL"
        if res == 1:
            return None
        self.stats["in"] += 1
        n = self.r[ep_reg(ep)]
        if n > 64:
            raise HostError(f"EP{ep} TX_LEN {n} > 64")
        data = bytes(self.emu.uc.mem_read(self._buf(ep, True), n))
        tog = 1 if self._ctrl(ep) & T_TOG else 0
        if ep in (1, 2, 3) and self._ctrl(ep) & AUTO_TOG:
            self._set_ctrl(ep, self._ctrl(ep) ^ T_TOG)
        self._done(TOKEN_IN, ep, True)
        return (tog, data)


# ---------------- packet helpers ----------------

def csum(data, acc=0):
    if len(data) & 1:
        data += b"\0"
    acc += sum(struct.unpack(f">{len(data)//2}H", data))
    while acc >> 16:
        acc = (acc & 0xFFFF) + (acc >> 16)
    return ~acc & 0xFFFF


def ip4(s):
    return bytes(int(x) for x in s.split("."))


DEV_IP, HOST_IP = ip4("192.168.7.1"), ip4("192.168.7.2")
BCAST = b"\xff" * 6


def eth(dst, src, etype, payload):
    return dst + src + struct.pack(">H", etype) + payload


def ipv4(src, dst, proto, payload):
    h = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), random.getrandbits(16), 0x4000, 64, proto, 0, src, dst)
    h = h[:10] + struct.pack(">H", csum(h)) + h[12:]
    return h + payload


def udp(src, dst, sport, dport, payload):
    h = struct.pack(">HHHH", sport, dport, 8 + len(payload), 0)
    c = csum(src + dst + struct.pack(">HH", 17, 8 + len(payload)) + h + payload) or 0xFFFF
    return h[:6] + struct.pack(">H", c) + payload


def tcp(src, dst, sport, dport, seq, ack, flags, payload=b"", mss=None, wnd=65535):
    opts = struct.pack(">BBH", 2, 4, mss) if mss else b""
    h = struct.pack(">HHIIBBHHH", sport, dport, seq & 0xFFFFFFFF, ack & 0xFFFFFFFF, (5 + len(opts) // 4) << 4, flags, wnd, 0, 0) + opts
    c = csum(src + dst + struct.pack(">HH", 6, len(h) + len(payload)) + h + payload)
    return h[:16] + struct.pack(">H", c) + h[18:] + payload


class Frame:
    """A parsed Ethernet frame from the device; checksums verified."""

    def __init__(self, raw):
        self.raw = raw
        self.dst, self.src = raw[0:6], raw[6:12]
        self.etype = struct.unpack(">H", raw[12:14])[0]
        self.proto = None
        if self.etype == 0x0800:
            ip = raw[14:]
            ihl = (ip[0] & 15) * 4
            total = struct.unpack(">H", ip[2:4])[0]
            if csum(ip[:ihl]) != 0:
                raise HostError("bad IP header checksum from device")
            if total != len(ip):
                raise HostError(f"IP total length {total} != frame payload {len(ip)}")
            self.proto, self.ip_src, self.ip_dst = ip[9], ip[12:16], ip[16:20]
            self.l4 = ip[ihl:total]
            if self.proto in (6, 17):
                if csum(self.ip_src + self.ip_dst + struct.pack(">HH", self.proto, len(self.l4)) + self.l4) != 0:
                    raise HostError("bad TCP/UDP checksum from device")
            if self.proto == 17:
                self.sport, self.dport = struct.unpack(">HH", self.l4[:4])
                self.data = self.l4[8:]
            if self.proto == 6:
                self.sport, self.dport, self.seq, self.ack, off, self.flags, self.wnd = struct.unpack(">HHIIBBH", self.l4[:16])
                self.opts = self.l4[20:(off >> 4) * 4]
                self.data = self.l4[(off >> 4) * 4:]


def ntb_build(frames, seq, ndp_last):
    """An NCM transfer block. ndp_last: datagram pointers after the frames (as Linux does)."""
    ndp_len = 8 + 4 * (len(frames) + 1)
    pos = 12 if ndp_last else 12 + ndp_len
    pos = (pos + 3) & ~3
    body, entries = b"", []
    base = pos
    for f in frames:
        pad = (-(base + len(body))) & 3
        body += b"\0" * pad
        entries.append((base + len(body), len(f)))
        body += f
    if ndp_last:
        body += b"\0" * ((-(base + len(body))) & 3)
        ndp_at = base + len(body)
    else:
        ndp_at = 12
    ndp = b"NCM0" + struct.pack("<HH", ndp_len, 0) + b"".join(struct.pack("<HH", o, l) for o, l in entries) + struct.pack("<HH", 0, 0)
    total = (ndp_at + ndp_len) if ndp_last else (base + len(body))
    hdr = b"NCMH" + struct.pack("<HHHH", 12, seq & 0xFFFF, total, ndp_at)
    blob = bytearray(total)
    blob[0:12] = hdr
    blob[base:base + len(body)] = body
    blob[ndp_at:ndp_at + ndp_len] = ndp
    return bytes(blob)


def ntb_parse(blob):
    if blob[:4] != b"NCMH":
        raise HostError("device NTB: bad signature")
    hlen, _seq, total, ndp = struct.unpack("<HHHH", blob[4:12])
    if hlen != 12 or total != len(blob):
        raise HostError(f"device NTB: header length {hlen}, wBlockLength {total}, transfer {len(blob)}")
    if total % 64 == 0:
        raise HostError("device NTB is a multiple of 64 bytes (transfer would not terminate)")
    if blob[ndp:ndp + 4] != b"NCM0" or ndp % 4:
        raise HostError("device NTB: bad NDP")
    frames = []
    nlen = struct.unpack("<H", blob[ndp + 4:ndp + 6])[0]
    for e in range(ndp + 8, ndp + nlen, 4):
        o, l = struct.unpack("<HH", blob[e:e + 4])
        if o == 0 or l == 0:
            break
        if o % 4 or o + l > total:
            raise HostError("device NTB: datagram misaligned or out of range")
        frames.append(blob[o:o + l])
    return frames


# ---------------- the host ----------------

class UsbHost:
    """Runs a script (a generator) one bus transaction at a time."""

    def __init__(self, emu, script):
        self.emu, self.dev = emu, emu.usb
        self.gen = script(self)
        self.result = None
        self.wake = 0.0
        self.done = False
        self.error = None
        self.addr = 0
        self.tog_in, self.tog_out = {}, {}
        self.ntb_seq = 0
        self.ndp_last = False
        self.rxq = []
        self.in_partial = b""
        self.reading = True   # False: the host is not reading the bulk IN pipe
        self.port = 49152
        self.mac = None
        self.dev_mac = None
        self.checks = []   # (ok, text)
        self.marks = {}

    def now(self):
        return self.emu.now_s()

    def check(self, cond, msg):
        self.checks.append((bool(cond), msg))
        return cond

    def tick(self, now):
        if self.done or now < self.wake or self.dev.busy():
            return
        try:
            req = self.gen.send(self.result)
        except StopIteration:
            self.done = True
            return
        except HostError as e:
            self.error = f"{now*1000:.1f} ms: {e}"
            self.done = True
            return
        self.wake = now + XACT_S
        kind = req[0]
        self.result = None
        if kind == "sleep":
            self.wake = now + req[1]
        elif kind == "reset":
            self.dev.bus_reset()
            self.addr = 0
            self.tog_in, self.tog_out = {}, {}
            self.in_partial = b""
        elif kind in ("setup", "out", "in"):
            if not self.dev.attached() or not self.dev.addressed(self.addr):
                self.result = "GONE"
            elif kind == "setup":
                self.dev.setup(req[1])
                self.result = "ACK"
            elif kind == "out":
                self.result = self.dev.out(req[1], req[2], req[3])
            else:
                self.result = self.dev.in_(req[1])

    # ---- transactions ----
    def sleep(self, s):
        yield ("sleep", s)

    def wait_attach(self, timeout=1.0):
        t0 = self.now()
        while not self.dev.attached():
            if self.now() - t0 > timeout:
                raise HostError("device never attached (no D+ pull-up)")
            yield ("sleep", 0.0005)

    def _in(self, ep, timeout=0.5, expect=None):
        t0 = self.now()
        while True:
            r = yield ("in", ep)
            if r == "GONE":
                raise HostError(f"EP{ep} IN: device not there")
            if r == "STALL":
                return "STALL"
            if r is None:
                if self.now() - t0 > timeout:
                    return None
                continue
            tog, data = r
            want = expect if expect is not None else self.tog_in.get(ep, 0)
            if tog != want and ep == 0:
                # fsusb answers the first IN of a descriptor read with an empty DATA0 packet and
                # sends the data, as DATA1, on the next one. A host drops the wrong-toggle packet
                # and asks again, so do the same here.
                self.ep0_dropped = getattr(self, "ep0_dropped", 0) + 1
                if len(data) or self.ep0_dropped > 200:
                    raise HostError(f"EP0 IN: DATA{tog} with {len(data)} bytes where DATA{want} was due")
                continue
            if tog != want:
                raise HostError(f"EP{ep} IN: DATA{tog} but the host expects DATA{want} (a real host drops this packet)")
            if expect is None:
                self.tog_in[ep] = want ^ 1
            return data

    def _out(self, ep, data, tog=None, timeout=0.5):
        t0 = self.now()
        t = tog if tog is not None else self.tog_out.get(ep, 0)
        while True:
            r = yield ("out", ep, data, t)
            if r == "ACK":
                if tog is None:
                    self.tog_out[ep] = t ^ 1
                return True
            if r == "STALL":
                return False
            if r == "GONE":
                raise HostError(f"EP{ep} OUT: device not there")
            if self.now() - t0 > timeout:
                raise HostError(f"EP{ep} OUT: NAK for {timeout*1000:.0f} ms")
            if ep == 2 and self.reading:
                # The device holds off OUT while it is busy sending. A host's bulk IN pipe runs
                # on its own, so keep reading meanwhile.
                yield from self._pump_in()

    def control(self, bm, req, val, idx, data=b"", length=0):
        """A control transfer. Returns the data (IN), True (OUT), or None when stalled."""
        if bm & 0x80:
            r = yield ("setup", struct.pack("<BBHHH", bm, req, val, idx, length))
            if r != "ACK":
                raise HostError("SETUP: device not there")
            got, tog = b"", 1
            while len(got) < length:
                pkt = yield from self._in(0, expect=tog)
                if pkt is None:
                    raise HostError(f"control IN {req:#x}: no data")
                if pkt == "STALL":
                    return None
                got += pkt
                tog ^= 1
                if len(pkt) < 64:
                    break
            ok = yield from self._out(0, b"", tog=1)
            if not ok:
                raise HostError(f"control IN {req:#x}: status stage stalled")
            return got[:length]
        r = yield ("setup", struct.pack("<BBHHH", bm, req, val, idx, len(data)))
        if r != "ACK":
            raise HostError("SETUP: device not there")
        tog = 1
        for i in range(0, len(data), 64):
            ok = yield from self._out(0, data[i:i + 64], tog=tog)
            if not ok:
                return None
            tog ^= 1
        st = yield from self._in(0, expect=1)
        if st == "STALL":
            return None
        if st is None:
            raise HostError(f"control OUT {req:#x}: no status")
        if st != b"":
            raise HostError(f"control OUT {req:#x}: status stage carried data")
        return True

    # ---- NCM ----
    def send_frames(self, frames):
        self.ndp_last = not self.ndp_last  # alternate the two block layouts hosts use
        blob = ntb_build(frames, self.ntb_seq, self.ndp_last)
        self.ntb_seq += 1
        if len(blob) > 2048:
            raise HostError("host NTB over dwNtbOutMaxSize")
        for i in range(0, len(blob), 64):
            yield from self._out(2, blob[i:i + 64])
        if len(blob) % 64 == 0:
            yield from self._out(2, b"")

    def send(self, frame):
        yield from self.send_frames([frame])

    def _pump_in(self):
        """One IN on the bulk endpoint, as a host's always-pending read does. True if a packet came."""
        r = yield ("in", 3)
        if r == "GONE":
            raise HostError("EP3 IN: device not there")
        if r == "STALL":
            raise HostError("bulk IN stalled")
        if r is None:
            return False
        tog, data = r
        want = self.tog_in.get(3, 0)
        if tog != want:
            raise HostError(f"EP3 IN: DATA{tog} but the host expects DATA{want} (a real host drops this packet)")
        self.tog_in[3] = want ^ 1
        self.in_partial += data
        if len(data) < 64:
            self.rxq += ntb_parse(self.in_partial)
            self.in_partial = b""
        return True

    def recv_ntb(self, timeout):
        """Read until at least one frame is queued. False on timeout."""
        t0 = self.now()
        while not self.rxq:
            got = yield from self._pump_in()
            if not got and self.now() - t0 > (0.05 if self.in_partial else timeout):
                if self.in_partial:
                    raise HostError(f"bulk IN stopped in the middle of a block ({len(self.in_partial)} bytes)")
                return False
        return True

    def recv(self, timeout=0.5, want=None):
        """Next frame from the device (matching `want`, others are dropped), or None."""
        t0 = self.now()
        while True:
            while self.rxq:
                f = Frame(self.rxq.pop(0))
                if f.dst not in (self.mac, BCAST):
                    raise HostError("frame from device to a MAC that is not the host's")
                if want is None or want(f):
                    return f
            left = timeout - (self.now() - t0)
            if left <= 0:
                return None
            ok = yield from self.recv_ntb(left)
            if not ok:
                return None

    # ---- IP client ----
    def http(self, method, path, extra="", host="usb.hub", ack_every=1):
        """One HTTP request over a fresh TCP connection. Returns (status, headers, body, seconds)."""
        t0 = self.now()
        self.port += 1
        sport, seq = self.port, random.getrandbits(32)
        mine = lambda f: f.proto == 6 and f.dport == sport
        tx = lambda fl, s, a, d=b"", mss=None: self.send(eth(self.dev_mac, self.mac, 0x0800, ipv4(HOST_IP, DEV_IP, 6, tcp(HOST_IP, DEV_IP, sport, 80, s, a, fl, d, mss))))
        yield from tx(0x02, seq, 0, mss=1460)
        f = yield from self.recv(1.0, mine)
        if f is None or f.flags != 0x12 or f.ack != (seq + 1) & 0xFFFFFFFF:
            raise HostError(f"{method} {path}: no SYN-ACK")
        rcv = (f.seq + 1) & 0xFFFFFFFF
        req = f"{method} {path} HTTP/1.1\r\nHost: {host}\r\nUser-Agent: emu\r\nAccept: */*\r\n{extra}\r\n".encode()
        seq += 1
        yield from tx(0x18, seq, rcv, req)
        seq += len(req)
        body, fin, pending = b"", False, 0
        while not fin:
            f = yield from self.recv(2.0, mine)
            if f is None:
                raise HostError(f"{method} {path}: response stalled after {len(body)} bytes")
            if f.flags & 0x04:
                raise HostError(f"{method} {path}: connection reset")
            if f.seq != rcv:
                raise HostError(f"{method} {path}: segment out of order")
            body += f.data
            rcv = (rcv + len(f.data)) & 0xFFFFFFFF
            pending += 1
            if f.flags & 0x01:
                fin = True
                rcv = (rcv + 1) & 0xFFFFFFFF
            elif pending >= ack_every:
                pending = 0
                yield from tx(0x10, seq, rcv)
        yield from tx(0x11, seq, rcv)
        f = yield from self.recv(1.0, mine)
        if f is None or f.flags != 0x10 or f.ack != (seq + 1) & 0xFFFFFFFF:
            raise HostError(f"{method} {path}: our FIN was not acknowledged")
        head, _, content = body.partition(b"\r\n\r\n")
        lines = head.decode("latin-1").split("\r\n")
        status = int(lines[0].split()[1])
        headers = {k.lower(): v.strip() for k, v in (l.split(":", 1) for l in lines[1:])}
        if int(headers.get("content-length", -1)) != len(content):
            raise HostError(f"{method} {path}: Content-Length {headers.get('content-length')} but {len(content)} body bytes")
        return status, headers, content, self.now() - t0

    def status(self):
        st, hd, body, dt = yield from self.http("GET", "/api/status")
        if st != 200:
            raise HostError(f"/api/status -> {st}")
        return json.loads(body)

    def post(self, path):
        st, hd, body, dt = yield from self.http("POST", path, "X-Hub: 1\r\nContent-Length: 0\r\n")
        return st, (json.loads(body) if st == 200 else None)


# ---------------- script pieces shared by the scenarios ----------------

def enumerate_ncm(h):
    """What a host does when the device shows up, checking the descriptors on the way."""
    yield from h.wait_attach()
    h.marks["attach"] = h.now()
    yield from h.sleep(0.010)
    yield ("reset",)
    yield from h.sleep(0.010)
    dd = yield from h.control(0x80, 6, 0x0100, 0, length=64)
    h.check(dd is not None and len(dd) == 18 and dd[1] == 1, "device descriptor (18 bytes)")
    h.check(dd[4:7] == b"\xef\x02\x01" and dd[7] == 64, "device class: interface association, EP0 64 bytes")
    yield ("reset",)
    yield from h.sleep(0.010)
    ok = yield from h.control(0x00, 5, 5, 0)
    h.check(ok, "SET_ADDRESS")
    h.addr = 5
    yield from h.sleep(0.002)
    dd = yield from h.control(0x80, 6, 0x0100, 0, length=18)
    h.check(dd is not None and len(dd) == 18, "device answers at its new address")
    cd = yield from h.control(0x80, 6, 0x0200, 0, length=9)
    total = struct.unpack("<H", cd[2:4])[0]
    cd = yield from h.control(0x80, 6, 0x0200, 0, length=total)
    h.check(len(cd) == total, f"configuration descriptor ({total} bytes, sent in two packets)")
    # walk it
    i, itf, eps, func = 0, [], {}, {}
    while i < len(cd):
        l, t = cd[i], cd[i + 1]
        if l < 2 or i + l > len(cd):
            raise HostError("configuration descriptor does not parse")
        d = cd[i:i + l]
        if t == 4:
            itf.append((d[2], d[3], d[4], d[5], d[6], d[7]))
        elif t == 5:
            eps[d[2]] = (d[3] & 3, struct.unpack("<H", d[4:6])[0], itf[-1][0], itf[-1][1])
        elif t == 0x24:
            func[d[2]] = d
        i += l
    h.check(i == len(cd) and cd[4] == 2, "descriptor lengths add up, two interfaces")
    h.check((0, 0, 1, 2, 0x0D, 0) in itf, "communications interface: CDC, NCM")
    h.check((1, 0, 0, 0x0A, 0, 1) in itf and (1, 1, 2, 0x0A, 0, 1) in itf, "data interface: alternate 0 empty, alternate 1 with two endpoints")
    h.check(eps == {0x81: (3, 64, 0, 0), 0x02: (2, 64, 1, 1), 0x83: (2, 64, 1, 1)}, f"endpoints: interrupt IN 1, bulk OUT 2, bulk IN 3 ({len(eps)} + EP0)")
    h.check(0x0F in func and 0x1A in func and 0x06 in func and func[0x06][3:5] == b"\x00\x01", "CDC functional descriptors: union, Ethernet, NCM")
    seg = struct.unpack("<H", func[0x0F][8:10])[0]
    h.check(seg == 1514, "wMaxSegmentSize 1514")
    lang = yield from h.control(0x80, 6, 0x0300, 0, length=255)
    h.check(lang == b"\x04\x03\x09\x04", "string languages")
    names = []
    for idx in (1, 2):
        s = yield from h.control(0x80, 6, 0x0300 | idx, 0x0409, length=255)
        names.append(s[2:].decode("utf-16-le"))
    macs = yield from h.control(0x80, 6, 0x0300 | func[0x0F][3], 0x0409, length=255)
    mac = macs[2:].decode("utf-16-le")
    h.check(len(mac) == 12 and all(c in "0123456789ABCDEF" for c in mac), f"MAC address string {mac} ({names[0]} / {names[1]})")
    h.mac = bytes.fromhex(mac)
    h.check(h.mac[0] & 3 == 2, "MAC is locally administered, unicast")
    q = yield from h.control(0x80, 6, 0x0600, 0, length=10)
    h.check(q is None, "device qualifier stalled (full speed only)")
    ok = yield from h.control(0x00, 9, 1, 0)
    h.check(ok, "SET_CONFIGURATION")
    # NCM set-up, in the order Linux cdc_ncm does it
    ok = yield from h.control(0x01, 11, 0, 1)
    h.check(ok, "SET_INTERFACE data alternate 0")
    p = yield from h.control(0xA1, 0x80, 0, 0, length=28)
    h.check(p is not None and len(p) == 28, "GET_NTB_PARAMETERS")
    wl, fmt, in_max, in_div, in_rem, in_al, _, out_max, out_div, out_rem, out_al, out_n = struct.unpack("<HHIHHHHIHHHH", p)
    h.check(wl == 28 and fmt & 1 and in_max >= 2048 and out_max >= 2048, f"NTB sizes: in {in_max}, out {out_max}, 16-bit format")
    h.check(in_div == 4 and in_al == 4 and out_div == 4 and out_al == 4 and in_rem == 0 and out_rem == 0, "NTB alignment 4")
    ok = yield from h.control(0x21, 0x86, 0, 0, data=struct.pack("<I", in_max))
    h.check(ok, "SET_NTB_INPUT_SIZE (control transfer with a data stage)")
    ok = yield from h.control(0x21, 0x8A, 0, 0)
    ok2 = yield from h.control(0x21, 0x84, 0, 0)
    h.check(ok and ok2, "SET_CRC_MODE none, SET_NTB_FORMAT 16-bit")
    bad = yield from h.control(0x21, 0x84, 1, 0)
    unknown = yield from h.control(0xA1, 0x99, 0, 0, length=4)
    h.check(bad is None and unknown is None, "32-bit NTB format and unknown class requests stalled")
    ok = yield from h.control(0x01, 11, 1, 1)
    h.check(ok, "SET_INTERFACE data alternate 1")
    h.tog_in.pop(3, None); h.tog_out.pop(2, None)
    ok = yield from h.control(0x21, 0x43, 0x000E, 0)
    h.check(ok, "SET_ETHERNET_PACKET_FILTER")
    yield from wait_link(h)
    h.marks["link"] = h.now()


def wait_link(h, timeout=1.5):
    got = []
    t0 = h.now()
    while h.now() - t0 < timeout:
        n = yield from h._in(1, timeout=0.05)
        if n is None:
            yield from h.sleep(0.01)
            continue
        got.append(n)
        if len(n) == 8 and n[:4] == b"\xa1\x00\x01\x00":
            break
    speed = [n for n in got if len(n) == 16 and n[1] == 0x2A]
    h.check(bool(speed) and struct.unpack("<II", speed[0][8:]) == (12_000_000, 12_000_000), "notification: ConnectionSpeedChange 12 Mbit/s")
    h.check(bool(got) and got[-1] == b"\xa1\x00\x01\x00\x00\x00\x00\x00", "notification: NetworkConnection connected")
    h.check(not speed or got.index(speed[0]) < len(got) - 1, "speed notification before link notification")


def dhcp_msg(h, mtype, extra=b""):
    xid = random.getrandbits(32)
    b = struct.pack(">BBBBIHH4s4s4s4s", 1, 1, 6, 0, xid, 0, 0, b"\0" * 4, b"\0" * 4, b"\0" * 4, b"\0" * 4)
    b += h.mac + b"\0" * 10 + b"\0" * 192 + b"\x63\x82\x53\x63"
    b += bytes([53, 1, mtype]) + extra + bytes([55, 5, 1, 3, 6, 15, 121, 255])
    b += b"\0" * (300 - len(b))
    return xid, eth(BCAST, h.mac, 0x0800, ipv4(b"\0" * 4, b"\xff" * 4, 17, udp(b"\0" * 4, b"\xff" * 4, 68, 67, b)))


def dhcp_opts(data):
    o, i = {}, 240
    while i < len(data) and data[i] != 255:
        if data[i] == 0:
            i += 1
            continue
        o[data[i]] = data[i + 2:i + 2 + data[i + 1]]
        i += 2 + data[i + 1]
    return o


def bring_up_ip(h):
    """DHCP, ARP and DNS, as a host does after the link comes up."""
    xid, f = dhcp_msg(h, 1)
    yield from h.send(f)
    r = yield from h.recv(1.0, lambda f: f.proto == 17 and f.dport == 68)
    h.check(r is not None, "DHCP OFFER received")
    o = dhcp_opts(r.data)
    h.check(o.get(53) == b"\x02" and r.data[16:20] == HOST_IP and struct.unpack(">I", r.data[4:8])[0] == xid, "DHCP offers 192.168.7.2")
    h.check(o.get(1) == ip4("255.255.255.0") and o.get(54) == DEV_IP and o.get(6) == DEV_IP, "DHCP: /24, DNS server 192.168.7.1")
    h.check(3 not in o and 121 not in o and 249 not in o, "DHCP: no default gateway, no routes (host internet untouched)")
    xid, f = dhcp_msg(h, 3, bytes([50, 4]) + HOST_IP + bytes([54, 4]) + DEV_IP)
    yield from h.send(f)
    r = yield from h.recv(1.0, lambda f: f.proto == 17 and f.dport == 68)
    o = dhcp_opts(r.data) if r else {}
    h.check(o.get(53) == b"\x05" and 3 not in o, "DHCP ACK")
    h.marks["dhcp"] = h.now()
    arp = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 1) + h.mac + HOST_IP + b"\0" * 6 + DEV_IP
    yield from h.send(eth(BCAST, h.mac, 0x0806, arp))
    r = yield from h.recv(0.5, lambda f: f.etype == 0x0806)
    h.check(r is not None and r.raw[20:22] == b"\x00\x02" and r.raw[28:32] == DEV_IP, "ARP: 192.168.7.1 answers")
    h.dev_mac = r.raw[22:28]
    h.check(h.dev_mac != h.mac and h.dev_mac[0] & 3 == 2, "device MAC differs from the host's")
    icmp = struct.pack(">BBHHH", 8, 0, 0, 1, 1) + bytes(range(56))
    icmp = icmp[:2] + struct.pack(">H", csum(icmp)) + icmp[4:]
    yield from h.send(eth(h.dev_mac, h.mac, 0x0800, ipv4(HOST_IP, DEV_IP, 1, icmp)))
    r = yield from h.recv(0.5, lambda f: f.proto == 1)
    h.check(r is not None and r.l4[0] == 0 and r.l4[8:] == bytes(range(56)) and csum(r.l4) == 0, "ping 192.168.7.1")
    ip = yield from dns(h, "usb.hub", 1)
    h.check(ip == (0, DEV_IP), "DNS: usb.hub -> 192.168.7.1")
    ip = yield from dns(h, "usb.hub", 28)
    h.check(ip == (0, None), "DNS: usb.hub AAAA -> empty answer at once")
    ip = yield from dns(h, "example.com", 1)
    h.check(ip == (5, None), "DNS: other names REFUSED (resolver moves on to the host's own servers)")


def dns(h, name, qtype):
    qid = random.getrandbits(16)
    q = struct.pack(">HHHHHH", qid, 0x0100, 1, 0, 0, 0) + b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\0" + struct.pack(">HH", qtype, 1)
    yield from h.send(eth(h.dev_mac, h.mac, 0x0800, ipv4(HOST_IP, DEV_IP, 17, udp(HOST_IP, DEV_IP, 5353, 53, q))))
    r = yield from h.recv(0.5, lambda f: f.proto == 17 and f.sport == 53)
    if r is None:
        raise HostError(f"DNS query for {name}: no reply")
    rid, flags, qd, an = struct.unpack(">HHHH", r.data[:8])
    if rid != qid or not flags & 0x8000:
        raise HostError("DNS reply does not match the query")
    return flags & 15, (r.data[-4:] if an else None)


def probe_closed_port(h, port):
    """SYN to a closed port. Returns seconds until the RST (None: no answer)."""
    h.port += 1
    t0 = h.now()
    seq = random.getrandbits(32)
    yield from h.send(eth(h.dev_mac, h.mac, 0x0800, ipv4(HOST_IP, DEV_IP, 6, tcp(HOST_IP, DEV_IP, h.port, port, seq, 0, 0x02, mss=1460))))
    r = yield from h.recv(1.0, lambda f: f.proto == 6 and f.dport == h.port)
    if r is None or r.sport != port or r.flags != 0x14 or r.ack != (seq + 1) & 0xFFFFFFFF:
        return None
    return h.now() - t0
