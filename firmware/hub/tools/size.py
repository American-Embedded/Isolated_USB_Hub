"""Print flash and RAM use of the firmware ELF and fail when over budget.

Usage: python3 -I tools/size.py isolated_usb_hub.elf
"""
import subprocess
import sys

FLASH, RAM = 62 * 1024, 20 * 1024            # CH32X035G8U6
FLASH_BUDGET, RAM_BUDGET = 56 * 1024, 16 * 1024

out = subprocess.run(["riscv64-unknown-elf-size", "-A", sys.argv[1]], check=True, capture_output=True, text=True).stdout
sec = {}
for line in out.splitlines():
    parts = line.split()
    if len(parts) == 3 and parts[1].isdigit():
        sec[parts[0]] = int(parts[1])
flash = sum(sec.get(s, 0) for s in (".init", ".vector", ".text", ".fini", ".data"))
ram = sec.get(".data", 0) + sec.get(".bss", 0)
stack = RAM - ram
print(f"flash {flash} B = {flash/1024:.1f} KB of {FLASH//1024} KB ({100*flash/FLASH:.0f}%), budget {FLASH_BUDGET//1024} KB")
print(f"ram   {ram} B = {ram/1024:.1f} KB static of {RAM//1024} KB, {stack} B left for the stack, budget {RAM_BUDGET//1024} KB")
if flash > FLASH_BUDGET or ram > RAM_BUDGET:
    sys.exit("over budget")
