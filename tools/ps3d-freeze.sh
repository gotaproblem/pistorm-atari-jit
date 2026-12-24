#!/bin/sh
# ps3d-freeze.sh - run from a second (SSH) shell WHILE the emulator is
# frozen, before stopping it. Writes everything about the emulator and the
# ps3d renderer to one file on the share:
#   - every thread of both, its state and where the kernel has it waiting
#   - their kernel stacks
#   - the kernel log's last lines (a GPU hang or reset shows there)
#   - each thread's call stack, from gdb, if gdb is installed
# Usage: sh tools/ps3d-freeze.sh   (asks for sudo once)
OUT=/home/pistorm/atari-share/ps3d-freeze.txt
EMU=$(pgrep -x emulator | head -1)
P3D=$(pgrep -f 'ps3d/ps3d' | head -1)
{
	echo "== $(date)  emulator pid=${EMU:-none}  ps3d pid=${P3D:-none}"
	echo "== threads"
	ps -eLo pid,tid,stat,pcpu,psr,wchan:32,comm | awk -v a="$EMU" -v b="$P3D" 'NR==1 || $1==a || $1==b'
	for p in $EMU $P3D; do
		echo "== kernel stacks of $p"
		for t in /proc/$p/task/*; do
			echo "-- $(basename $t) $(cat $t/comm 2>/dev/null) $(cat $t/wchan 2>/dev/null)"
			sudo cat $t/stack 2>/dev/null
		done
	done
	echo "== ps3d shared memory"
	ls -l /dev/shm/ps3d-* 2>/dev/null
	echo "== dmesg"
	sudo dmesg | tail -60
	if command -v gdb >/dev/null 2>&1; then
		for p in $P3D $EMU; do
			echo "== gdb $p"
			sudo timeout 60 gdb -p $p -batch -ex 'set pagination off' -ex 'thread apply all bt 25' 2>&1 | grep -v '^\[New LWP'
		done
	else
		echo "== no gdb (sudo apt-get install -y gdb for call stacks)"
	fi
} > "$OUT" 2>&1
echo "written $OUT ($(wc -l < "$OUT") lines)"
