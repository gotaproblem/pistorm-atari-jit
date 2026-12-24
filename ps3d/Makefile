# ps3d - Crowd Runner's frames on the Pi's GPU (doc/PS3D.md).
#
#   sudo apt-get install -y libgbm-dev libegl-dev libgles-dev zlib1g-dev
#   make            (the emulator's Makefile builds it too: make ps3d)

CFLAGS ?= -O2 -g -Wall -Wextra
LDLIBS += -lgbm -lEGL -lGLESv2 -lz -lm

ps3d: ps3d.c ps3d_list.h ps3d_proto.h
	$(CC) $(CFLAGS) -o $@ ps3d.c $(LDLIBS)

clean:
	rm -f ps3d
.PHONY: clean
