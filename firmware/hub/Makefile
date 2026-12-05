all : build

TARGET:=isolated_usb_hub
TARGET_MCU:=CH32X035
TARGET_MCU_PACKAGE:=CH32X035G8U6
CH32FUN:=../ch32fun/ch32fun
FSUSB:=../ch32fun/extralibs
SRC:=src/app.c src/board.c src/ncm.c src/net.c src/web.c src/usbnet.c
ADDITIONAL_C_FILES:=$(SRC) $(FSUSB)/fsusb.c
EXTRA_ELF_DEPENDENCIES:=$(wildcard src/*.h) src/page.h funconfig.h
EXTRA_CFLAGS:=-Isrc -I$(FSUSB)

include $(CH32FUN)/ch32fun.mk

build : $(TARGET).bin size

# The dashboard, as a C array (HTTP header included).
src/page.h : web/index.html tools/mkpage.py
	python3 -I tools/mkpage.py web/index.html $@

# Flash and RAM use against the limits (62 KB flash, 20 KB RAM; budget 56 KB / 16 KB).
size : $(TARGET).elf
	@python3 -I tools/size.py $(TARGET).elf

flash : cv_flash
# Over USB, with the chip in its bootloader (1a86:55e0): see README.
flash-usb : $(TARGET).bin
	wchisp flash $(TARGET).bin
clean : cv_clean
	rm -f test/test_app test/test_net src/page.h

# Host-side checks: no hardware needed.
HOST_CC:=cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -Isrc

test : test/test_app test/test_net
	./test/test_app
	./test/test_net
	python3 -I test/check_pins.py

test/test_app : test/test_app.c src/app.c src/app.h src/config.h
	$(HOST_CC) -o $@ test/test_app.c src/app.c

test/test_net : test/test_net.c src/net.c src/web.c src/ncm.c src/app.c $(wildcard src/*.h) src/page.h
	$(HOST_CC) -o $@ test/test_net.c src/net.c src/web.c src/ncm.c src/app.c

sim/.venv :
	python3 -m venv sim/.venv && sim/.venv/bin/pip install -q -r sim/requirements.txt

sim : build sim/.venv
	sim/.venv/bin/python -I sim/emu.py $(TARGET).elf

check : test sim

.PHONY : build test sim check size flash-usb
