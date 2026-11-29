#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
state="$root/original-links.tsv"
host=$(hostname -s)
interfaces=(enp1s0f0np0 enP2p1s0f0np0 enp1s0f1np1 enP2p1s0f1np1)
functions=(0000:01:00.0 0002:01:00.0 0000:01:00.1 0002:01:00.1)
prefix=198.18.61
planes=(PCIe0 PCIe2 PCIe0 PCIe2)

# Within each neighbor pair, path 0 is PCIe0 and path 1 is PCIe2.
# Each host listens on its left links and connects from its right links.
# Both endpoints write on both paths during the bidirectional test.
case "$host" in
    spark-28a3) local_ids=(18 22 1 5);  peer_ids=(17 21 2 6);  listen=18536; connect=18516 ;;
    spark-4ed9) local_ids=(2 6 9 13);   peer_ids=(1 5 10 14);  listen=18516; connect=18526 ;;
    spark-7e64) local_ids=(10 14 17 21); peer_ids=(9 13 18 22); listen=18526; connect=18536 ;;
    *) printf 'Unexpected hostname %s\n' "$host" >&2; exit 1 ;;
esac

fail() {
    printf '%s\n' "$*" >&2
    exit 1
}

select_planes() {
    mode=$1
    case "$mode" in
        both) primary_plane=0; active_interfaces=(0 1 2 3) ;;
        pcie0) primary_plane=0; active_interfaces=(0 2) ;;
        pcie2) primary_plane=1; active_interfaces=(1 3) ;;
        *) fail 'Specify pcie0, pcie2, or both.' ;;
    esac
}

roce_value() {
    devlink dev param show "pci/$1" name enable_roce |
        awk '$1=="cmode" && $2=="driverinit" && $3=="value" {print $4}'
}

set_roce() {
    local bdf=$1 target=$2 current hardware=false reload=false
    current=$(roce_value "$bdf")
    [[ $current == true || $current == false ]] || fail "Cannot read RoCE setting for $bdf"
    if compgen -G "/sys/bus/pci/devices/$bdf/infiniband/*/ports/*/gids" >/dev/null; then
        hardware=true
    fi
    if [[ $current != "$target" ]]; then
        sudo /usr/sbin/devlink dev param set "pci/$bdf" name enable_roce value "$target" cmode driverinit
        reload=true
    fi
    if [[ $reload == true || $hardware != "$target" ]]; then
        sudo /usr/sbin/devlink dev reload "pci/$bdf" action driver_reinit
    fi
}

has_address() {
    ip -o -4 addr show dev "$1" | awk -v addr="$2" '$4==addr {found=1} END {exit !found}'
}

run_bench() {
    local side=$1 index second
    shift
    local -a options
    if [[ $side == server ]]; then
        index=$primary_plane
        options=(--server --control-port "$listen" --connect-timeout 60)
    else
        index=$((2 + primary_plane))
        options=(--client "$prefix.${peer_ids[index]}" --control-port "$connect"
                 --perftest-port "$((connect-1))" --connect-timeout 30 --duration 20
                 --bidirectional-write-bw --sizes 1MiB --repetitions 1)
    fi
    options+=(--interface "${interfaces[index]}" --ip "$prefix.${local_ids[index]}")
    if [[ $mode == both ]]; then
        second=$((index + 1))
        options+=(--path "${interfaces[second]}=$prefix.${local_ids[second]}")
    fi
    python3 "$root/rdma_bench.py" "${options[@]}" "$@"
}

case "${1:-}" in
    setup)
        if [[ ! -f "$state" ]]; then
            original=$(mktemp "$root/original-links.XXXXXXXX")
            for i in "${!interfaces[@]}"; do
                iface=${interfaces[i]}
                bdf=${functions[i]}
                addr="$prefix.${local_ids[i]}/30"
                if has_address "$iface" "$addr"; then
                    fail "$addr already configured on $iface. Original settings are unavailable."
                fi
                roce=$(roce_value "$bdf")
                [[ $roce == true || $roce == false ]] || fail "Cannot read RoCE setting for $bdf"
                flags=$(<"/sys/class/net/$iface/flags")
                printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$iface" "$bdf" "$addr" \
                    "$(cat "/sys/class/net/$iface/mtu")" "$roce" "$((flags & 1))" >> "$original"
            done
            mv -- "$original" "$state"
        fi
        for i in "${!interfaces[@]}"; do
            iface=${interfaces[i]}
            addr="$prefix.${local_ids[i]}/30"
            set_roce "${functions[i]}" true
            sudo /usr/sbin/ip link set dev "$iface" up
            sudo /usr/sbin/ip link set dev "$iface" mtu 1500
            if ! has_address "$iface" "$addr"; then
                sudo /usr/sbin/ip addr add "$addr" dev "$iface"
            fi
        done
        ;;
    mtu)
        [[ -f "$state" ]] || fail 'Run setup first.'
        mtu=${2:-}
        [[ $mtu == 1500 || $mtu == 4200 ]] || fail 'Specify MTU 1500 or 4200.'
        for iface in "${interfaces[@]}"; do
            sudo /usr/sbin/ip link set dev "$iface" mtu "$mtu"
        done
        ;;
    restore)
        [[ -f "$state" ]] || fail 'No saved setup to restore.'
        while IFS=$'\t' read -r iface bdf addr mtu roce was_up; do
            if has_address "$iface" "$addr"; then
                sudo /usr/sbin/ip addr del "$addr" dev "$iface"
            fi
            set_roce "$bdf" "$roce"
            sudo /usr/sbin/ip link set dev "$iface" mtu "$mtu"
            if [[ $was_up == 0 ]]; then
                sudo /usr/sbin/ip link set dev "$iface" down
            else
                sudo /usr/sbin/ip link set dev "$iface" up
            fi
        done < "$state"
        mv -- "$state" "$state.restored.$(date +%s)"
        ;;
    check)
        mtu=${2:-1500}
        select_planes "${3:-both}"
        case "$mtu" in
            1500) rdma_mtu=1024 ;;
            4200) rdma_mtu=4096 ;;
            *) fail 'Specify MTU 1500 or 4200.' ;;
        esac
        for i in "${active_interfaces[@]}"; do
            iface=${interfaces[i]}
            local_ip="$prefix.${local_ids[i]}"
            peer_ip="$prefix.${peer_ids[i]}"
            [[ $(<"/sys/class/net/$iface/mtu") == "$mtu" ]] || fail "Incorrect MTU on $host/$iface"
            has_address "$iface" "$local_ip/30" ||
                fail "Run setup first. $host/$iface is missing $local_ip/30"
            printf '%s %s %s -> %s\n' "${planes[i]}" "$iface" "$local_ip" "$peer_ip"
            ping -n -I "$local_ip" -M do -s "$((mtu-28))" -c 1 -W 2 "$peer_ip" ||
                fail "$host/$iface cannot reach $peer_ip with MTU $mtu"
            device=$(rdma link show | awk -v iface="$iface" '$NF==iface {split($2,p,"/"); print p[1]}')
            [[ -n "$device" ]] || fail "No RDMA device for $host/$iface"
            actual=$(ibv_devinfo -d "$device" | awk '$1=="active_mtu:" {print $2}')
            [[ $actual == "$rdma_mtu" ]] || fail "$host/$iface active RDMA MTU is $actual, expected $rdma_mtu"
        done
        run_bench server --dry-run | sed -n '/^Dry run path/p'
        run_bench client --dry-run | sed -n '/^Dry run path/p'
        ;;
    ready)
        select_planes "${2:-both}"
        ss -H -ltn "sport = :$listen" | awk -v addr="$prefix.${local_ids[primary_plane]}:$listen" \
            '$4==addr {found=1} END {exit !found}'
        ;;
    server|client)
        [[ ${2:-} =~ ^[A-Za-z0-9._-]+$ && ${2:-} != . && ${2:-} != .. ]] || fail 'Specify a run ID.'
        select_planes "${3:-both}"
        run_bench "$1" --output-dir "$root/results/$2"
        ;;
    *) fail 'Usage: roce-ring.sh setup | mtu 1500|4200 | check [MTU] [PLANE] | restore | server RUN_ID [PLANE] | client RUN_ID [PLANE]' ;;
esac
