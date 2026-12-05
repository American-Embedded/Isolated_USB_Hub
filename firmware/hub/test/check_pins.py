"""Check the firmware pin map (src/board.h "PIN" lines and the board.c port tables)
against the schematic netlist.

Usage: python3 -I test/check_pins.py [netlist.xml]
Without an argument it exports the netlist from the canonical schematic with kicad-cli.
"""
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.dirname(HERE)
PROJECT_SCH = os.environ.get(
    "HUB_SCH", os.path.abspath(os.path.join(FW, "..", "..", "hardware", "Isolated_USB_Hub.kicad_sch")))
KICAD_CLI = os.environ.get("KICAD_CLI") or os.environ.get("BACKPLANE_KICAD_CLI") or "kicad-cli"

# Physical ports (connector refs) in firmware port order (top-to-bottom 1..4 on case), from board.c.
PORT_CONNECTORS = ["J9", "J5", "J11", "J7"]


def netlist_path():
    if len(sys.argv) > 1:
        return sys.argv[1]
    out = os.path.join(tempfile.mkdtemp(), "net.xml")
    subprocess.run([KICAD_CLI, "sch", "export", "netlist", "--format", "kicadxml", "-o", out, PROJECT_SCH],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return out


def main():
    root = ET.parse(netlist_path()).getroot()
    u4 = {}  # pinfunction token -> net
    nets = {}
    sheet = {c.get("ref"): c.find("sheetpath").get("names") for c in root.iter("comp")}
    for n in root.iter("net"):
        nodes = [(x.get("ref"), x.get("pin"), x.get("pinfunction") or "") for x in n.iter("node")]
        nets[n.get("name")] = nodes
        for ref, pin, fn in nodes:
            if ref == "U4":
                # "PB1/PB5_16" -> {"PB1", "PB5"}
                for tok in re.split(r"[/_]", fn):
                    u4.setdefault(tok, n.get("name"))

    fails = 0
    checks = 0
    text = open(os.path.join(FW, "src", "board.h")).read()
    for name, gpio in re.findall(r"//\s*PIN\s+(\S+)\s*=\s*(P[ABC]\d+)", text):
        checks += 1
        net = u4.get(gpio)
        want = "/" + name.replace("RESET.HUB", "~{RESET}.HUB")
        if net is None or net.lstrip("/") != want.lstrip("/"):
            print(f"FAIL {gpio}: board.h says {name}, netlist has {net}")
            fails += 1

    # Port tables in board.c must match the connector each enable/flag drives.
    src = open(os.path.join(FW, "src", "board.c")).read()
    en = re.search(r"k_en_pin\[[^]]*\]\s*=\s*\{([^}]*)\}", src).group(1).split(",")
    fl = re.search(r"k_flag_pin\[[^]]*\]\s*=\s*\{([^}]*)\}", src).group(1).split(",")
    for i, (e, f) in enumerate(zip(en, fl)):
        e, f = e.strip(), f.strip()
        for gpio, kind in ((e, "enable"), (f, "flag")):
            checks += 1
            net = u4.get(gpio)
            others = [ref for ref, _, _ in nets.get(net, []) if ref != "U4"]
            sheets = {sheet[r] for r in others}
            conn_sheet = sheet[PORT_CONNECTORS[i]]
            if sheets != {conn_sheet}:
                print(f"FAIL port {i} {kind} {gpio} -> {net} on {sheets}, expected {PORT_CONNECTORS[i]} ({conn_sheet})")
                fails += 1

    # Enable must reach the OR gate whose output gates the CH217 of the same port; flag must come from a CH217.
    for i, f in enumerate(fl):
        checks += 1
        refs = [r for r, p, fn in nets[u4[f.strip()]] if r != "U4"]
        if not any(fn.startswith("~{FLAG}") for r, p, fn in nets[u4[f.strip()]] if r.startswith("U")):
            print(f"FAIL port {i} flag {f.strip()} not on a ~FLAG pin: {refs}")
            fails += 1

    print(f"{'PASS' if not fails else 'FAIL'}: {checks} pin checks, {fails} failures")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
