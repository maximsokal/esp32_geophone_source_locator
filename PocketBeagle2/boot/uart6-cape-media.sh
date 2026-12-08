#!/usr/bin/env bash
# Run on an offline, mounted SD card. Pass the DTB actually selected by extlinux.
set -euo pipefail

if (( $# < 4 || $# > 5 )); then
    echo "Usage: $0 install BOOT_DIR KERNEL_DTB NEW_BACKUP_DIR ARTIFACT_DIR" >&2
    echo "       $0 restore BOOT_DIR KERNEL_DTB BACKUP_DIR" >&2
    exit 2
fi

action=$1
boot=$(realpath -e -- "$2")
dtb=$(realpath -e -- "$3")
backup=$(realpath -m -- "$4")
files=(tiboot3.bin tispl.bin u-boot.img)
test -d "$boot" && test -f "$dtb"
for name in "${files[@]}"; do
    [[ -f "$boot/$name" && ! -L "$boot/$name" ]]
done

replace_file() {
    local source=$1 destination=$2 temporary
    temporary=$(mktemp -- "${destination}.XXXXXX")
    if ! cp -- "$source" "$temporary" || ! chmod --reference="$destination" "$temporary" ||
       ! mv -f -- "$temporary" "$destination"; then
        rm -f -- "$temporary"
        return 1
    fi
}

case "$action" in
    install)
        (( $# == 5 ))
        artifacts=$(realpath -e -- "$5")
        (cd "$artifacts"; sha256sum -c SHA256SUMS)
        for name in "${files[@]}"; do test -s "$artifacts/$name"; done
        node=$(fdtget "$dtb" /__symbols__ main_uart6_pins_default)
        read -r rx rx_config tx tx_config extra <<<"$(fdtget -t x "$dtb" "$node" pinctrl-single,pins)"
        if [[ "$rx" != 1c || "$tx" != 20 || -n "$extra" ||
              "$rx_config" != *3 || "$tx_config" != *3 ]]; then
            echo "The kernel DTB does not have the expected stock UART6 pinmux." >&2
            exit 1
        fi
        mkdir -- "$backup"
        for name in "${files[@]}"; do cp -- "$boot/$name" "$backup/$name"; done
        cp -- "$dtb" "$backup/linux-original.dtb"
        (cd "$backup"; sha256sum "${files[@]}" linux-original.dtb >SHA256SUMS)
        fdtoverlay -i "$backup/linux-original.dtb" -o "$backup/linux-uart6-cape.dtb" \
            "$artifacts/pb2-a1-debug-uart6.dtbo"
        test "$(fdtget -t x "$backup/linux-uart6-cape.dtb" "$node" pinctrl-single,pins)" = 'd8 64004 dc 10004'
        sync
        for name in "${files[@]}"; do replace_file "$artifacts/$name" "$boot/$name"; done
        replace_file "$backup/linux-uart6-cape.dtb" "$dtb"
        ;;
    restore)
        (( $# == 4 ))
        (cd "$backup"; sha256sum -c SHA256SUMS)
        for name in "${files[@]}"; do replace_file "$backup/$name" "$boot/$name"; done
        replace_file "$backup/linux-original.dtb" "$dtb"
        ;;
    *)
        echo "Unknown action: $action" >&2
        exit 2
        ;;
esac
sync
