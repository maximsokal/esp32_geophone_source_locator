#!/usr/bin/env bash
# Board-side half of pb2.ps1 deploy-storage. All persistent paths are root-owned.
set -Eeuo pipefail

unit=pb2-storage.service
runtime_dir=/run/pb2-storage
esp_usb_devices=/sys/bus/usb/devices
state_dir=/var/lib/pb2-production-update
dropin=/etc/systemd/system/$unit.d/99-pb2-production-maintenance.conf
storage=/var/lib/geolocator
app=/usr/local/bin/pb2_node
firmware=pb2_pru1_ad7606_v4.out
elf=/lib/firmware/$firmware
helper=/usr/local/libexec/pb2-start-pru
config=/etc/default/pb2-storage
marker=$state_dir/maintenance
boot_file=/proc/sys/kernel/random/boot_id
staged=
pru_script=

fail() { echo "ERROR: $*" >&2; return 1; }

# fsync contents before rename and persistence of the parent after rename.
replace() {
    local source=$1 destination=$2 temp
    temp=$(mktemp "$(dirname "$destination")/.pb2-update.XXXXXX") || return
    cp --preserve=mode,ownership -- "$source" "$temp" &&
        sync "$temp" && mv -fT -- "$temp" "$destination" &&
        sync -f "$(dirname "$destination")" || { rm -f -- "$temp"; return 1; }
}

save() {
    local temp
    temp=$(mktemp "$state_dir/.journal.XXXXXX") || return
    printf '%s\n' "$2" > "$temp" && replace "$temp" "$state_dir/$1" ||
        { rm -f -- "$temp"; return 1; }
    rm -f -- "$temp"
}

dropin_contents() {
    printf '[Unit]\nConditionPathExists=!%s\n' "$marker"
}

board_check() {
    local model
    model=$(tr -d '\0' < /proc/device-tree/model)
    # PB2 A1 uses the four-core AM6254, versus two on A0.
    [[ $(uname -m) = aarch64 && $model =~ PocketBeagle[[:space:]]*2 &&
        $(cat /sys/devices/system/cpu/present) = 0-3 ]] ||
        fail "Expected PocketBeagle 2 A1 (aarch64, four CPU cores), found '$model'"
}

storage_check() {
    local device
    device=$(findmnt -n -o SOURCE --target "$storage") || return
    [[ -d $storage && $device =~ ^/dev/(mmcblk[0-9]+)p[0-9]+$ ]] &&
        [[ $(cat "/sys/class/block/${BASH_REMATCH[1]}/device/type") = SD ]] &&
        findmnt -n -O rw --target "$storage" >/dev/null ||
        fail "Storage root is not on a writable microSD"
}

read_config() {
    local value
    value=$(sed -nE '/^[[:space:]]*PB2_ESP_TTY[[:space:]]*=/ {
        s/^[[:space:]]*PB2_ESP_TTY[[:space:]]*=[[:space:]]*//
        s/[[:space:]]*$/:end-of-value/
        p
    }' "$config") || return
    value=${value%:end-of-value}
    case "$value" in
        \"*\") value=${value:1:-1} ;;
        \'*\') value=${value:1:-1} ;;
    esac
    [[ $value != *$'\n'* && $value =~ ^/dev/serial/by-id/[A-Za-z0-9_.:-]+$ ]] || {
        fail "Expected one valid PB2_ESP_TTY in $config"; return 1;
    }
    esp_tty=$value
}

esp_present() {
    local properties device
    device=$(readlink -e -- "$esp_tty") && [[ $device =~ ^/dev/ttyACM[0-9]+$ && -c $device ]] || return 1
    properties=$(udevadm info --query=property --name="$device") || return
    grep -qx 'ID_VENDOR_ID=303a' <<< "$properties" &&
        grep -qx 'ID_MODEL_ID=1001' <<< "$properties" &&
        grep -qx 'ID_USB_INTERFACE_NUM=00' <<< "$properties" ||
        return 1
}

idle_worker() {
    local unit_state pid rc
    unit_state=$(systemctl show -p ActiveState --value "$unit") || return
    pid=$(systemctl show -p MainPID --value "$unit") || return
    [[ $unit_state = inactive || $unit_state = failed ]] && [[ $pid = 0 ]] || return 1
    if pgrep -x pb2_node >/dev/null; then return 1; else rc=$?; fi
    [[ $rc = 1 ]]
}

preflight() {
    local paths start boot armed_boot
    board_check
    read_config
    if esp_present; then
        echo "Validated configured ESP32 device $esp_tty"
    else
        echo "Optional ESP32 link unavailable at $esp_tty. PB2 update can proceed without it."
    fi
    storage_check
    [[ -x $app && -f $elf && -x $helper ]] || fail "Installed storage profile is incomplete"
    [[ $(systemctl show -p LoadState --value "$unit") = loaded ]] || fail "Storage unit is not loaded"
    start=$(systemctl show -p ExecStart --value "$unit")
    [[ $start = *"argv[]=$app --mode service --storage-root $storage --uart "* ]] ||
        fail "Unexpected production unit command or storage root"

    # A crash after verified commit can leave the marker removed. Finish the
    # post-start checks without entering a new maintenance cycle.
    if [[ ${phase:-} = verified && ! -e $marker ]]; then return 0; fi
    boot=$(cat "$boot_file")
    [[ -n $boot ]] || fail "Cannot read current boot ID"
    if [[ ! -f $dropin ]]; then
        mkdir -p -- "$(dirname "$dropin")"
        dropin_contents > "$state_dir/condition"
        chmod 0644 "$state_dir/condition"
        replace "$state_dir/condition" "$dropin"
    fi
    dropin_contents | cmp -s - "$dropin" || fail "Unexpected maintenance drop-in content"
    systemctl daemon-reload
    paths=$(systemctl show -p DropInPaths --value "$unit")
    [[ " $paths " = *" $dropin " ]] || fail "systemd did not load maintenance condition"
    if [[ ! -f $marker ]]; then
        [[ -z ${phase:-} ]] || fail "Update journal exists without maintenance protection"
        save maintenance "$boot"
    fi
    armed_boot=$(cat "$marker")
    [[ -n $armed_boot ]] || fail "Maintenance marker is missing its boot ID"
    if [[ $armed_boot = "$boot" ]]; then
        echo "MAINTENANCE_PENDING: the installed software and running service are unchanged."
        exit 10
    fi
    idle_worker || fail "A pb2_node instance is still running or starting"
}

require_standalone_usb() {
    [[ ! -c $esp_tty ]] || fail "ESP32 data link is present; shut down the assembled instrument normally" || return
    local usb_status=0
    esp_usb_enumerated || usb_status=$?
    case "$usb_status" in
        1) return 0 ;;
        0) fail "ESP32 data link is present (USB enumerated); shut down the assembled instrument normally" ;;
        *) fail "Cannot determine ESP32 USB presence; automatic reboot blocked" ;;
    esac
}

reboot_standalone() {
    local requested_boot=$1 boot paths
    board_check
    read_config
    storage_check
    boot=$(cat "$boot_file")
    [[ -n $boot && $boot = "$requested_boot" && -f $marker && $(cat "$marker") = "$boot" ]] ||
        fail "Maintenance marker or boot ID changed; rerun the preflight"
    dropin_contents | cmp -s - "$dropin" || fail "Maintenance guard is missing"
    paths=$(systemctl show -p DropInPaths --value "$unit")
    [[ " $paths " = *" $dropin " ]] || fail "systemd did not load maintenance condition"
    require_standalone_usb || return
    stage_transfer "$2"
    (cd "$staged" && sha256sum --strict -c SHA256SUMS)
    check_recordings
    sync -f "$staged"
    require_standalone_usb || return
    echo "MAINTENANCE_REBOOT: requesting an orderly Debian reboot."
    systemctl --no-block reboot
}

stage_transfer() {
    mkdir -p "$staged"
    install -m 0755 -- "$1/pb2_node" "$staged/pb2_node"
    install -m 0644 -- "$1/$firmware" "$1/pb2-start-pru.sh" "$1/SHA256SUMS" "$staged/"
}

check_recordings() {
    timeout 20 "$staged/pb2_node" --mode maintenance-check --storage-root "$storage" ||
        fail "Persistent recording state is active, invalid or unfinished"
}

check_pair() {
    local expected=$1 probe=$2 uio= entry
    (cd / && sha256sum --strict -c "$expected") || return
    timeout 10 "$app" --mode diagnostics || return
    storage_check || return
    for entry in /sys/class/uio/uio*; do
        [[ -r $entry/name && $(cat "$entry/name") = pb2-pru-shared ]] || continue
        [[ -z $uio && $(cat "$entry/maps/map0/addr") =~ ^0x0*30050000$ &&
            $(cat "$entry/maps/map0/size") =~ ^0x0*8000$ &&
            $(cat "$entry/maps/map0/offset") =~ ^0x0+$ ]] || return 1
        uio=${entry##*/}
    done
    [[ -n $uio ]] || { fail "Missing PB2 shared UIO at 0x30050000 / 0x8000"; return 1; }
    timeout 5 "$probe" --mode pru-diag --ack-only --pru-uio "$uio"
}

pru() { sh "$pru_script" "$@"; }

start_installed_pru() { timeout 10 "$helper"; }

make_snapshot() {
    local destination=$1 previous=$2 metadata
    replace "$app" "$destination/pb2_node"
    replace "$elf" "$destination/$firmware"
    replace "$staged/pb2-start-pru.sh" "$destination/controller"
    printf '%s\n' "$previous" > "$destination/pru-before"
    if [[ -L $helper ]]; then
        readlink -- "$helper" > "$destination/helper-link"
        metadata=helper-link
    else
        replace "$helper" "$destination/helper-file"
        metadata=helper-file
    fi
    (cd "$destination" &&
        sha256sum pb2_node "$firmware" controller pru-before "$metadata" > SHA256SUMS &&
        sync -f .)
}

rollback() {
    local former_state former_name snapshot=$state_dir/backup link_temp manifest=$state_dir/pru-before slot
    if [[ -f $state_dir/rollback-snapshot ]]; then
        slot=$(cat "$state_dir/rollback-snapshot") || return
        [[ $slot =~ ^rollback\.[[:alnum:]]{8}$ ]] || return 1
        snapshot=$state_dir/$slot
        manifest=$snapshot/pru-before
        (cd "$snapshot" && sha256sum --strict -c SHA256SUMS) || return
        pru_script=$snapshot/controller
    fi
    echo "Restoring previous app and PRU ELF"
    read -r former_state former_name < "$manifest" || return
    (cd "$snapshot" && sha256sum --strict -c SHA256SUMS) &&
        idle_worker && pru stop &&
        replace "$snapshot/pb2_node" "$app" &&
        replace "$snapshot/$firmware" "$elf" &&
        cmp -s "$snapshot/pb2_node" "$app" &&
        cmp -s "$snapshot/$firmware" "$elf" &&
        timeout 10 "$app" --mode diagnostics || return 1
    if [[ -f $snapshot/helper-file ]]; then
        replace "$snapshot/helper-file" "$helper" || return
    elif [[ -f $snapshot/helper-link ]]; then
        link_temp=$(mktemp -d "$(dirname "$helper")/.pb2-rollback.XXXXXXXX") || return
        ln -s -- "$(cat "$snapshot/helper-link")" "$link_temp/helper" &&
            mv -fT -- "$link_temp/helper" "$helper" &&
            rmdir -- "$link_temp" && sync -f "$(dirname "$helper")" || return
    fi
    if [[ $former_state = running ]]; then
        pru start "$former_name" || return
    else
        pru select "$former_name" || return
    fi
    [[ $(pru inspect) = "$former_state $former_name" ]] || return 1
    save phase restored || return
    echo "ROLLBACK_OK: previous artifacts and PRU state restored. Maintenance remains enabled."
}

diagnostics() {
    systemctl --no-pager status "$unit" || true
    journalctl -b -u "$unit" --no-pager -n 80 || true
    journalctl -b -k --no-pager -n 80 || true
}

esp_tty_identity() { stat -Lc '%d:%i:%r' -- "$esp_tty"; }

esp_usb_enumerated() {
    local device vendor product unreadable=0
    [[ -d $esp_usb_devices && -r $esp_usb_devices && -x $esp_usb_devices ]] || return 2
    for device in "$esp_usb_devices"/*; do
        [[ -f $device/idVendor && -f $device/idProduct ]] || continue
        if read -r vendor 2>/dev/null < "$device/idVendor" &&
            read -r product 2>/dev/null < "$device/idProduct"; then
            [[ $vendor = 303a && $product = 1001 ]] && return 0
        else
            unreadable=1
        fi
    done
    if ((unreadable)); then return 2; fi
    return 1
}

report_esp_storage_unverified() {
    local usb_status=0
    if ! esp_present; then
        esp_usb_enumerated || usb_status=$?
        if [[ $usb_status = 1 ]]; then
            echo "UPDATED_ESP32_UNAVAILABLE: PB2 update verified. ESP32 USB interface unavailable."
            return 12
        fi
        if [[ $usb_status = 0 ]]; then
            echo "UPDATED_ESP32_STORAGE_UNVERIFIED: PB2 update verified. ESP32 enumerated without a usable configured TTY."
        else
            echo "UPDATED_ESP32_STORAGE_UNVERIFIED: PB2 update verified. Cannot determine ESP32 USB presence."
        fi
        return 13
    fi
    echo "UPDATED_ESP32_STORAGE_UNVERIFIED: PB2 update verified. No fresh ESP32 storage INFO round trip."
    return 13
}

verify_esp_storage() {
    local pid=$1 invocation=$2 nonce challenge request reply identity attempt answer worker fd tty extra
    if ! esp_present; then
        report_esp_storage_unverified || return $?
    fi
    request=$runtime_dir/storage-verify.request
    reply=$runtime_dir/storage-verify.reply
    if nonce=$(cat /proc/sys/kernel/random/uuid) &&
        challenge=$(mktemp -- "$runtime_dir/.storage-verify.XXXXXXXX"); then
        if printf '%s %s\n' "$nonce" "$pid" > "$challenge" && mv -fT -- "$challenge" "$request"; then
            for ((attempt=0; attempt<10; ++attempt)); do
                if [[ -f $reply ]] && read -r answer worker fd tty extra 2>/dev/null < "$reply" &&
                    [[ $answer = "$nonce" && $worker = "$pid" && $fd =~ ^[0-9]+$ && -z $extra ]] &&
                    identity=$(esp_tty_identity) && [[ $tty = "$identity" ]] &&
                    [[ $(stat -Lc '%d:%i:%r' -- "/proc/$pid/fd/$fd") = "$identity" ]] &&
                    esp_present && [[ $(systemctl show -p MainPID --value "$unit") = "$pid" ]] &&
                    [[ $(systemctl show -p InvocationID --value "$unit") = "$invocation" ]]; then
                    rm -f -- "$request"
                    echo "PASS: verified local installation and a fresh ESP32 storage INFO round trip"
                    return 0
                fi
                sleep 1
            done
            rm -f -- "$request"
        else
            rm -f -- "$challenge"
        fi
    fi
    report_esp_storage_unverified
}

finish() {
    local pid expected invocation attempt
    (cd / && sha256sum --strict -c "$state_dir/installed.sha256")
    rm -f -- "$marker"
    sync -f "$state_dir"
    # From this point a worker can accept START. Never roll back in this phase.
    if [[ -e /proc/$$/fd/8 ]]; then
        flock -u 8
        exec 8>&-
    fi
    systemctl start "$unit"
    expected=$(awk -v name="$app" '$2 == name { print $1 }' "$state_dir/installed.sha256")
    for ((attempt=0; attempt<10; ++attempt)); do
        pid=$(systemctl show -p MainPID --value "$unit")
        invocation=$(systemctl show -p InvocationID --value "$unit")
        if systemctl is-active --quiet "$unit" &&
            [[ $pid =~ ^[1-9][0-9]*$ && $(readlink "/proc/$pid/exe") = "$app" &&
            $(sha256sum "/proc/$pid/exe" | cut -d ' ' -f 1) = "$expected" ]] &&
            [[ $invocation =~ ^[0-9a-f]{32}$ ]] &&
            journalctl -b "_SYSTEMD_INVOCATION_ID=$invocation" --no-pager -o cat |
            grep -Fx 'PB2 storage worker ready' >/dev/null; then break; fi
        sleep 1
    done
    ((attempt < 10)) || fail "Storage service is not running the verified executable"
    grep -zFx -- "$esp_tty" "/proc/$pid/cmdline" >/dev/null ||
        fail "Storage service did not use the configured ESP32 path"
    echo "Service $unit MainPID=$pid SHA256=$expected"
    save phase complete
    verify_esp_storage "$pid" "$invocation" || exit $?
}

apply_update() {
    local candidate_hash elf_hash helper_hash snapshot original initial
    pru_script=$staged/pb2-start-pru.sh
    (cd "$staged" && sha256sum --strict -c SHA256SUMS)
    if [[ ${phase:-} = verified && ! -e $marker ]]; then finish; return; fi

    idle_worker || fail "A pb2_node instance is still running or starting"
    [[ ! -L $storage/.pb2-record.lock ]]
    exec 8>>"$storage/.pb2-record.lock"
    flock -n -x 8 || fail "Recorder lock is busy"
    idle_worker || fail "A pb2_node instance is still running or starting"
    check_recordings

    if [[ ${phase:-} = verified ]]; then
        (cd / && sha256sum --strict -c "$state_dir/installed.sha256")
        pru stop
        if [[ -f $state_dir/rollback-snapshot ]]; then
            start_installed_pru
        else
            pru start "$firmware"
        fi
        check_pair "$state_dir/installed.sha256" "$app"
        finish
        return
    fi
    if [[ ${phase:-} = installing ]]; then
        rollback || fail "Recovery failed. Maintenance remains enabled."
    fi
    pru_script=$staged/pb2-start-pru.sh
    local previous
    previous=$(pru inspect) || fail "PRU1 is missing, in an unsupported state or runs an unknown image"
    snapshot=$(mktemp -d "$state_dir/rollback.XXXXXXXX")
    make_snapshot "$snapshot" "$previous"
    original=$state_dir/backup
    if [[ ! -e $original && ! -L $original ]]; then
        initial=$(mktemp -d "$state_dir/original.XXXXXXXX")
        cp -a -- "$snapshot/." "$initial/"
        sync -f "$initial"
        mv -T -- "$initial" "$original"
        sync -f "$state_dir"
        if [[ ! -e $state_dir/pru-before ]]; then save pru-before "$previous"; fi
    fi
    candidate_hash=$(sha256sum "$staged/pb2_node" | cut -d ' ' -f 1)
    elf_hash=$(sha256sum "$staged/$firmware" | cut -d ' ' -f 1)
    helper_hash=$(sha256sum "$staged/pb2-start-pru.sh" | cut -d ' ' -f 1)
    save installed.sha256 "$(printf '%s  %s\n%s  %s\n%s  %s' \
        "$candidate_hash" "$app" "$elf_hash" "$elf" "$helper_hash" "$helper")"
    save rollback-snapshot "${snapshot##*/}"
    save phase installing

    # On an ordinary error restore immediately. A power cut or SIGKILL leaves
    # "installing" durable, so the next run restores before writing new files.
    trap 'trap - ERR; rollback || echo "ROLLBACK_FAILED: maintenance remains enabled" >&2; diagnostics; exit 1' ERR
    pru stop
    replace "$staged/$firmware" "$elf"
    printf '%s  %s\n' "$elf_hash" "$elf" | sha256sum --strict -c -
    chmod 0755 -- "$staged/pb2-start-pru.sh"
    replace "$staged/pb2-start-pru.sh" "$helper"
    start_installed_pru
    replace "$staged/pb2_node" "$app"
    check_pair "$state_dir/installed.sha256" "$app"
    [[ $(pru inspect) = "running $firmware" ]]
    # The verified journal is durable before removing the systemd guard.
    trap - ERR
    save phase verified
    finish
}

main() {
    local action=$1
    umask 077
    mkdir -p -m 0700 "$state_dir"
    exec 9>"$state_dir/update.lock"
    flock -n -x 9 || { fail "Another production update is running"; return 1; }
    exec > >(tee -a "$state_dir/update.log") 2>&1
    trap 'diagnostics' ERR
    printf '\n[%s] %s\n' "$(date -Is)" "$action"
    staged=$state_dir/incoming
    phase=
    if [[ -f $state_dir/phase ]]; then
        phase=$(cat "$state_dir/phase")
        case "$phase" in
            complete) phase= ;;
            restored|installing|verified) ;;
            *) fail "Unknown update phase: $phase" ;;
        esac
    fi
    # preflight uses errexit for real failures. Its maintenance result is an
    # explicit exit, so a failed command cannot be mistaken for admission.
    if [[ $action = reboot-standalone ]]; then
        reboot_standalone "$2" "$3"
        return
    fi
    preflight
    if [[ $action = apply ]]; then
        stage_transfer "$2"
        apply_update
    elif [[ $action = apply-staged ]]; then
        [[ $2 =~ ^[a-f0-9]{64}$ ]] || fail "Invalid staged manifest hash"
        printf '%s  %s\n' "$2" "$staged/SHA256SUMS" | sha256sum --strict -c -
        apply_update
    fi
}

if [[ ${BASH_SOURCE[0]:-$0} = "$0" ]]; then
    main "$@"
fi
