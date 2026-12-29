#!/bin/sh
# Host tests for HOSTFS: the path-node table and MiNT writes. Needs nothing from the Pi: the
# test includes atari_natfeat.cpp and calls only the node functions, so the
# rest of the emulator it would link against is left unresolved.
#
#   sh platforms/atari/network/run-hostfs-test.sh
set -e
cd "$(dirname "$0")/../../.."
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
${CXX:-c++} -std=gnu++17 -O2 -w -D_GNU_SOURCE \
    -I. -Igpio -Ithreaddep -Iinclude -Isoftfloat -Ijit -Iplatforms/atari/setup -Ipcem \
    -no-pie -o "$TMP/hostfs-nodes" platforms/atari/network/test_hostfs_nodes.cpp \
    -Wl,--unresolved-symbols=ignore-all -pthread
"$TMP/hostfs-nodes"
${CXX:-c++} -std=gnu++17 -O2 -w -D_GNU_SOURCE \
    -I. -Igpio -Ithreaddep -Iinclude -Isoftfloat -Ijit -Iplatforms/atari/setup -Ipcem \
    -no-pie -o "$TMP/hostfs-rw" platforms/atari/network/test_hostfs_rw.cpp \
    -Wl,--unresolved-symbols=ignore-all -pthread
"$TMP/hostfs-rw"
