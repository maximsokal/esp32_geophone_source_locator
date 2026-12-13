#!/bin/sh
# This is optional for the file service. The recorder retries the PRU when a
# driver or the board-specific firmware becomes available later.
set -eu

firmware=${2:-pb2_pru1_ad7606_v4.out}
action=${1:-boot}
# The service treats PRU as optional. Bound the default helper invocation
# even if a kernel remoteproc transition takes longer than normal.
if [ "$action" = boot ] && [ "$#" -eq 0 ]; then
    exec timeout --kill-after=1 5 "$0" boot "$firmware" wait-for-device
fi
owned() {
    case "$1" in
        pb2_pru1_ad7606_v4.out|pb2_pru1_ad7606.out) return 0 ;;
        *) return 1 ;;
    esac
}

# Early systemd startup may precede registration of PRU1. Only the bounded
# boot invocation waits for sysfs. Never retry a transition or foreign firmware.
find_pru1() {
    for device in "${PB2_REMOTEPROC_SYSFS:-/sys/class/remoteproc}"/remoteproc*; do
        if [ -r "$device/name" ] && [ "$(cat "$device/name")" = 30078000.pru ]; then
            return 0
        fi
    done
    return 1
}

until find_pru1; do
    [ "${3:-}" = wait-for-device ] && [ "$action" = boot ] || exit 1
    sleep 0.05
done
state=$(cat "$device/state")
active=$(cat "$device/firmware")
# The kernel's default selection is harmless only while offline.
owned "$active" || { [ "$state" = offline ] && [ "$active" = am62x-pru1-fw ]; } || {
    echo "Refusing PRU1 firmware $active ($state)" >&2
    exit 1
}
case "$state" in offline|running) ;; *) exit 1 ;; esac
case "$action" in
    inspect) printf '%s %s\n' "$state" "$active" ;;
    stop|start|select|boot)
        if [ "$action" = boot ] && [ "$state" = running ] && [ "$active" = "$firmware" ]; then
            exit 0
        fi
        if [ "$action" = stop ] || [ "$action" = boot ]; then
            if [ "$state" = running ]; then
                printf '%s\n' stop > "$device/state"
            fi
        fi
        [ "$(cat "$device/state")" = offline ] || exit 1
        printf '%s\n' 'PRU1 state=offline'
        if [ "$action" != stop ]; then
            if [ "$action" != select ] || [ "$firmware" != am62x-pru1-fw ]; then
                owned "$firmware" && test -r "${PB2_FIRMWARE_DIR:-/lib/firmware}/$firmware" || exit 1
            fi
            printf '%s\n' "$firmware" > "$device/firmware"
            if [ "$action" != select ]; then
                printf '%s\n' start > "$device/state"
                [ "$(cat "$device/state")" = running ] || exit 1
                [ "$(cat "$device/firmware")" = "$firmware" ] || exit 1
                printf 'PRU1 state=running firmware=%s\n' "$firmware"
            fi
        fi
        ;;
    *) exit 1 ;;
esac
