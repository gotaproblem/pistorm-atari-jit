# ps3dbench - phase 0 of PS3D: a Crowd Runner frame on the V3D, timed.
#
#   sudo apt-get install -y build-essential libgbm-dev libegl-dev libgles-dev
#   make
#   ./ps3dbench                      1904x1000, 1200 figures, 300 frames
#   PS3D_DUMP=frame.ppm ./ps3dbench  ...and the last frame to look at

CFLAGS ?= -O2 -g -Wall -Wextra
LDLIBS += -lgbm -lEGL -lGLESv2 -lm

ps3dbench: ps3dbench.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f ps3dbench *.ppm
.PHONY: clean
