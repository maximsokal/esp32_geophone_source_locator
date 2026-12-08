#!/bin/sh
# This is optional for the file service. The recorder retries the PRU when a
# driver or the board-specific firmware becomes available later.
set -eu

firmware=pb2_pru1_ad7606_v4.out
test -r "/lib/firmware/$firmware"
for device in /sys/class/remoteproc/remoteproc*; do
    if [ ! -r "$device/name" ] || [ "$(cat "$device/name")" != 30078000.pru ]; then
        continue
    fi
    if [ "$(cat "$device/state")" = running ]; then
        active=$(cat "$device/firmware")
        [ "$active" != "$firmware" ] || exit 0
        [ "$active" = pb2_pru1_ad7606.out ] || exit 1
        printf '%s\n' stop > "$device/state"
    fi
    printf '%s\n' "$firmware" > "$device/firmware"
    printf '%s\n' start > "$device/state"
    exit
done
exit 1
