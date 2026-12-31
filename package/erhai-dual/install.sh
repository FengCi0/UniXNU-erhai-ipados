# SPDX-License-Identifier: BSD-2-Clause-Patent
# Geometry is independent of letter assignment. UFS LUN 0 and the two
# intended Linux partition nodes must agree with the pinned on-disk GPT.
part_ok() {
    p=/sys/class/block/${disk##*/}$1
    [ -b "${disk}$1" ] &&
    [ "$(cat "$p/partition")" = "$1" ] &&
    [ "$(readlink -f "$p/..")" = "$(readlink -f "/sys/class/block/${disk##*/}")" ] &&
    grep -qx "PARTNAME=$2" "$p/uevent" &&
    grep -qx 'DEVTYPE=partition' "$p/uevent" &&
    [ "$(cat "$p/start")" = "$(($3 * 8))" ] &&
    [ "$(cat "$p/size")" = "$(($4 * 8))" ]
}
layout_ok() {
    if [ "$purpose" = gpt ];then
        part_ok 15 userdata 3617586 120579273 && [ ! -b "${disk}16" ]
    else
        part_ok 15 userdata 3617586 60290254 && part_ok 16 ipados_userdata 63907840 60289019
    fi
}
i=0
while :; do
    if locate && layout_ok;then break;fi
    i=$((i+1))
    [ "$i" -lt 40 ] || finish
    sleep 1
done
ln -s "$disk" /run/lun || finish
if [ "$purpose" != gpt ];then
    ln -s "${disk}16" /run/ipad || finish
fi
if [ "$purpose" = android ];then
    ln -s "${disk}15" /run/android || finish
fi
if [ "$purpose" = root ];then
    n=0
    for z in /sys/class/thermal/thermal_zone*;do
        [ -e "$z/type" ] || continue
        case "$(cat "$z/type")" in
            cpu-*-thermal)
                t=$(printf '%02d' "$n")
                ln -s "$z/temp" "/run/cpu-$t" || finish
                n=$((n+1))
                [ "$n" -lt 16 ] || break ;;
        esac
    done
fi
gadget || finish
while [ ! -c /dev/ttyGS0 ];do sleep 1;done
run_once() {
    stty raw -echo || return
    /bin/provision
}
run_once </dev/ttyGS0 >/dev/ttyGS0
sleep 1
finish
