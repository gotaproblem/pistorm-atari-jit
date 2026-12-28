#!/bin/bash
# stl-bt.sh - STL's Bluetooth window (F9) talks to BlueZ through this.
# Not meant to be run by hand, but harmless:
#
#   stl-bt.sh list              every device BlueZ knows, one line each
#   stl-bt.sh scan SECS         power on, discover for SECS, then list
#   stl-bt.sh connect MAC
#   stl-bt.sh disconnect MAC
#   stl-bt.sh remove MAC        forget the pairing
#
# Pairing is tools/pair-gamepad.sh MAC (one bluetoothctl session with a
# NoInputNoOutput agent, retries, the stale-key check) - STL runs it as is.
#
# Output, tab separated, one record a line:
#   D <mac> <paired yes|no> <connected yes|no> <icon> <name>
#   E <message>                 something went wrong
# Needs root (STL is root).
set -u

err() { printf 'E\t%s\n' "$*"; }
is_mac() { [[ "${1:-}" =~ ^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$ ]]; }

command -v bluetoothctl >/dev/null || { err "bluetoothctl is not installed (apt install bluez)"; exit 1; }

radio_up() {
    rfkill unblock bluetooth 2>/dev/null
    systemctl is-active --quiet bluetooth || systemctl start bluetooth 2>/dev/null
    for _ in 1 2 3 4 5; do
        bluetoothctl show 2>/dev/null | grep -q '^Controller' && break
        sleep 1
    done
    bluetoothctl show 2>/dev/null | grep -q '^Controller' || { err "no Bluetooth controller (config.txt disable-bt? sudo bash tools/pair-bt.sh checks)"; return 1; }
    bluetoothctl power on >/dev/null 2>&1
    return 0
}

list() {
    bluetoothctl devices 2>/dev/null | while read -r _ mac name; do
        is_mac "$mac" || continue
        info=$(bluetoothctl info "$mac" 2>/dev/null)
        p=$(awk '/^[[:space:]]*Paired:/{print $2; exit}' <<< "$info")
        c=$(awk '/^[[:space:]]*Connected:/{print $2; exit}' <<< "$info")
        i=$(awk '/^[[:space:]]*Icon:/{print $2; exit}' <<< "$info")
        n=$(awk -F': ' '/^[[:space:]]*Name:/{print $2; exit}' <<< "$info")
        # a pad in pairing mode often advertises no name (an Xbox pad sends
        # only "Gamepad" and Microsoft's id): say what it is, not its address
        if [ -z "$n" ] && [ "$i" = "input-gaming" ]; then
            if grep -q 'ManufacturerData.Key: 0x0006' <<< "$info"; then n="Xbox pad (no name yet)"
            else n="Gamepad (no name yet)"; fi
        fi
        printf 'D\t%s\t%s\t%s\t%s\t%s\n' "$mac" "${p:-no}" "${c:-no}" "${i:--}" "${n:-$name}"
    done
}

case "${1:-}" in
list)
    systemctl is-active --quiet bluetooth || { err "the bluetooth service is not running"; exit 1; }
    list ;;
scan)
    secs=${2:-12}
    [[ "$secs" =~ ^[0-9]+$ ]] || secs=12
    radio_up || exit 1
    bluetoothctl --timeout "$secs" scan on >/dev/null 2>&1
    list ;;
connect|disconnect|remove)
    is_mac "${2:-}" || { err "no device given"; exit 1; }
    radio_up || exit 1
    out=$(bluetoothctl --timeout 15 "$1" "$2" 2>&1)
    # "Connection successful", "Successful disconnected", "Device has been removed"
    grep -qiE 'successful|has been removed' <<< "$out" && exit 0
    msg=$(grep -iE 'fail|error|not available|refused' <<< "$out" | tail -1 | tr -d '\r')
    err "${msg:-no answer from BlueZ}"
    exit 1 ;;
*)
    err "usage: stl-bt.sh list|scan SECS|connect MAC|disconnect MAC|remove MAC"
    exit 1 ;;
esac
