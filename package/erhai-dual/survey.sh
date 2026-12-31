# SPDX-License-Identifier: BSD-2-Clause-Patent
# RAM-only, fixed OPD2413. Read exactly the protective MBR, GPT headers
# and the two four-block entry tables. Never open a partition.
locate() {
    disk=
    for d in /sys/class/block/sd?; do
        [ -d "$d" ] || continue
        case "$(readlink -f "$d/device")" in
            */[0-9]*:[0-9]*:[0-9]*:0) ;;
            *) continue ;;
        esac
        [ "$(cat "$d/queue/logical_block_size")" = 4096 ] || continue
        [ "$(cat "$d/size")" = "$((124196864 * 8))" ] || continue
        [ -b "/dev/${d##*/}" ] || continue
        [ -z "$disk" ] || return 2
        disk=/dev/${d##*/}
    done
    [ -n "$disk" ]
}

headers() {
    dd if="$disk" of=/run/primary bs=4096 count=6 || return 1
    dd if="$disk" of=/run/backup bs=4096 skip=124196859 count=5 || return 1
    [ "$(wc -c </run/primary)" = 24576 ] && [ "$(wc -c </run/backup)" = 20480 ] || return 1
    cat /run/primary /run/backup >"/run/$1" || return 1
}

snapshot() {
    i=0
    while :; do
        locate && break
        [ "$?" = 1 ] || { error=AMBIGUOUS; return; }
        i=$((i + 1))
        [ "$i" -lt 40 ] || { error=GEOMETRY; return; }
        sleep 1
    done
    headers first && headers again || { error=READ; return; }
    h=$(sha256sum /run/first) || { error=HASH; return; }
    h2=$(sha256sum /run/again) || { error=HASH; return; }
    [ "${h%% *}" = "${h2%% *}" ] || { error=CHANGED; return; }
    # Only device-tree DRAM address/size pairs. No /chosen, bootargs or identifiers.
    : >/run/ram
    for p in /sys/firmware/devicetree/base/memory*/reg; do
        [ -r "$p" ] || continue
        grep -q '^memory' "${p%/reg}/device_type" || continue
        head -c 4096 "$p" >/run/ram
        break
    done
    cat /run/first /run/ram >/run/answer || { error=JOIN; return; }
    digest=$(sha256sum /run/answer) || { error=HASH; return; }
    digest=${digest%% *}
    length=$(wc -c </run/answer)
}

serve() {
    stty raw -echo || return
    while :; do
        printf '\nERHAIGPT READY\n' || return
        IFS= read -r -t 2 -n 96 token || continue
        [ "$token" = 'GET ERHAIGPT' ] || continue
        if [ -n "$error" ]; then
            printf 'ERHAIGPT ERROR %s\n' "$error"
            sleep 2
            finish
        fi
        printf 'ERHAIGPT DATA %s %s\n' "$length" "$digest" || return
        cat /run/answer || return
        printf '\nERHAIGPT END\n' || return
        IFS= read -r -t 45 -n 96 token || continue
        if [ "$token" = "ACK $digest" ]; then
            printf 'ERHAIGPT RETURN\n'
            sleep 1
            finish
        fi
    done
}
