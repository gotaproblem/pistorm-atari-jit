# pistormflash - Lib(X)SVF's xsvftool-gpio with a GPIO layer for the PiStorm's
# JTAG pins (GPIO 24-27) on the Pi 3 / Pi 4 (BCM GPIO) and the Pi 5 (RP1),
# chosen at run time. On the Pi:   make        (writes ../pistormflash)
# Elsewhere:  make CC=aarch64-linux-gnu-gcc
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wno-unused-parameter
SRCS     = pistormflash.c tap.c statename.c memname.c svf.c xsvf.c scan.c play.c

../pistormflash: $(SRCS) libxsvf.h
	$(CC) $(CFLAGS) -static -o $@ $(SRCS)

.PHONY: clean
clean:
	rm -f ../pistormflash
