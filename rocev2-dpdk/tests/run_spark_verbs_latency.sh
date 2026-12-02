#!/usr/bin/env bash
# Run the 64-byte completion comparison on Spark-04 and Spark-01.
set -euo pipefail
transport=${1:-verbs}
if (( $# > 2 )) || [[ ! $transport =~ ^(verbs|verbs-sg|verbs-copy|verbs-inline|memfd|memfd-app|read-write)$ ]] ||
        [[ $# == 2 && $2 != --check ]]; then
    printf 'Usage: %s [verbs|verbs-sg|verbs-copy|verbs-inline|memfd|memfd-app|read-write] [--check]\n' "$0" >&2
    exit 2
fi
[[ $(hostname -s) == spark-7e64 ]] || { echo 'Run on Spark-04.' >&2; exit 1; }
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
default_bin=$here/..
trials=(.)
rx_runtime=90
if [[ $transport == verbs-inline ]]; then
    default_bin=$HOME/roce-module-setup/spark04-to-spark01-latency
    # Rotate the order so each configuration appears once in each position.
    trials=(01-default 02-responder 03-both 04-responder 05-both 06-default 07-both 08-default 09-responder)
    rx_runtime=300
fi
if [[ $transport == read-write ]]; then
    trials=()
    for round in 01 02 03 04 05; do
        operations=(write read)
        if (( round % 2 == 0 )); then operations=(read write); fi
        for mode in sg copy inline; do
            for operation in "${operations[@]}"; do
                trials+=("$round-$operation-$mode")
            done
        done
    done
    rx_runtime=480
fi
bin=$(realpath -- "${ROCE_LATENCY_BIN_DIR:-$default_bin}")
peer=spark-01
release=/opt/ocs-roce-app-bw/8c5058a-aggregate
port=29782
[[ -x $bin/roce_write && -x $bin/roce_app_write ]]
provider=$release/provider/libroce_dpdk
if [[ $transport == read-write ]]; then
    provider=$bin/provider/libroce_dpdk
    [[ -r $provider-rdmav34.so ]]
    grep -aFq ROCE_DPDK_APP_READ_LATENCY "$bin/roce_app_write"
    result_label=roce-dpdk0-read-write
elif [[ $transport == verbs* ]]; then
    grep -aFq ROCE_DPDK_APP_WRITE_LATENCY "$bin/roce_app_write"
    result_label=roce-dpdk0${transport#verbs}
else
    result_label=$transport
fi
if [[ $transport == memfd-app ]]; then
    grep -aFq ROCE_DPDK_MEMFD_WRITE_LATENCY "$bin/roce_app_write"
fi

ssh_opts=(-o BatchMode=yes -o ConnectTimeout=8)
exec 9>"${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/ocs-latency-spark04-spark01.lock"
flock -n 9 || { echo 'This latency pair is in use.' >&2; exit 1; }
check='
    set -e
    running=$(systemctl list-units --state=active,activating,deactivating --no-legend --plain "ocs-roce*.service" "ocs-mrc*.service" "ocs-memfd-lat*.service")
    if [[ -n $running ]]; then printf "%s\n" "$running" >&2; exit 1; fi
    if [[ $3 == verbs* || $3 == read-write ]]; then
        rdma dev show roce_dpdk0
        id ocs-roce-native >/dev/null
    fi
    nic=/sys/class/net/$1
    test "$(cat "$nic/carrier")" = 1
    test "$(cat "$nic/speed")" = 100000
    test "$(cat "$nic/mtu")" = 1500
    test "$(cat "$nic/device/sriov_numvfs")" = 0
    devlink dev param show "pci/$2" name enable_roce | grep -Fq "cmode driverinit value false"
'
bash -c "$check" bash enP2p1s0f1np1 0002:01:00.1 "$transport"
printf -v preflight 'bash -c %q bash enp1s0f0np0 0000:01:00.0 %q' "$check" "$transport"
ssh "${ssh_opts[@]}" "$peer" "$preflight"
if [[ ${2:-} == --check ]]; then
    printf 'Preflight passed for %s, %s trials.\n' "$transport" "${#trials[@]}"
    exit 0
fi

scratch=$(mktemp -d /tmp/ocs-verbs-lat-XXXXXXXX)
remote=$(ssh "${ssh_opts[@]}" "$peer" 'mktemp -d /tmp/ocs-verbs-lat-XXXXXXXX')
[[ $remote =~ ^/tmp/ocs-verbs-lat-[[:alnum:]]+$ ]]
out="${ROCE_LATENCY_RESULT_ROOT:-$HOME/roce-module-setup/benchmark-results}/$(date -u +%Y%m%dT%H%M%SZ)-$result_label-spark04-to-01"
mkdir -p -- "$(dirname -- "$out")"
mkdir -m 700 -- "$out"
printf 'Transport: %s\nRun evidence directory: %s\n' "$transport" "$out"
unit=ocs-roce-$transport-lat-${scratch##*-}
finish() {
    status=$?
    ssh -S "$scratch/tunnel" -O exit "$peer" >/dev/null 2>&1 || :
    if [[ -d $scratch/measurements/result ]]; then
        cp -r "$scratch/measurements/result" "$out/sender" || status=1
    fi
    if ssh "${ssh_opts[@]}" "$peer" "test -d '$remote/measurements/result'"; then
        scp -qr "$peer:$remote/measurements/result" "$out/receiver" || status=1
    fi
    if (( status != 0 )); then
        printf 'Incomplete run. Inspect %s, %s and %s:%s.\n' "$out" "$scratch" "$peer" "$remote" >&2
    fi
    exit "$status"
}
trap finish EXIT

chmod 0755 -- "$scratch"
install -m 0755 "$bin/roce_write" "$bin/roce_app_write" "$scratch/"
install -m 0644 "$here/memfd_latency.py" "$scratch/"
scp -q "$scratch"/{roce_write,roce_app_write,memfd_latency.py} "$peer:$remote/"
ssh "${ssh_opts[@]}" "$peer" "chmod 0755 -- '$remote'"
artifacts=(roce_write roce_app_write)
if [[ $transport == read-write ]]; then
    install -m 0644 "$provider-rdmav34.so" "$scratch/"
    scp -qp "$scratch/libroce_dpdk-rdmav34.so" "$peer:$remote/"
    artifacts+=(libroce_dpdk-rdmav34.so)
fi
for name in "${artifacts[@]}"; do
    local_hash=$(sha256sum "$scratch/$name")
    remote_hash=$(ssh "${ssh_opts[@]}" "$peer" "sha256sum '$remote/$name'")
    [[ ${local_hash%% *} == "${remote_hash%% *}" ]]
    printf '%s  %s\n' "${local_hash%% *}" "$name" >> "$out/SHA256SUMS"
done
ssh -fNT "${ssh_opts[@]}" -o ExitOnForwardFailure=yes -o ControlMaster=yes -S "$scratch/tunnel" \
    -L "127.0.0.1:$port:127.0.0.1:$port" "$peer"
sudo -v
service=(/usr/bin/systemd-run --collect --quiet --service-type=exec --uid=ocs-roce-native --gid=ocs-roce-native
    "--property=AmbientCapabilities=CAP_NET_ADMIN CAP_NET_RAW"
    "--property=CapabilityBoundingSet=CAP_NET_ADMIN CAP_NET_RAW"
    --property=NoNewPrivileges=yes --property=LimitMEMLOCK=20G --property=UMask=0022
    "--setenv=LD_LIBRARY_PATH=$release/lib"
    --setenv=ROCE_DPDK_MR_REQUIRE_NETLINK=1)
tx_provider=$provider
rx_provider=$provider
if [[ $transport == read-write ]]; then
    tx_provider=$scratch/libroce_dpdk
    rx_provider=$remote/libroce_dpdk
fi
args=(--size 64 --samples 1000 --warmup 100 --pmtu 1024 --control-port "$port" --pmd-dir "$release/lib")
if [[ $transport == verbs* || $transport == read-write ]]; then args+=(--verbs); fi
if [[ $transport == verbs-sg ]]; then args+=(--verbs-app-tx-mode scatter-gather); fi
if [[ $transport == verbs-copy ]]; then args+=(--verbs-app-tx-mode copy); fi
if [[ $transport == memfd-app ]]; then args+=(--memfd-app-latency); fi

compare_args() {
    local trial=$1
    trial_options=()
    if [[ $trial == *-read-* ]]; then trial_options+=(--read); fi
    case $trial in
        *-copy) trial_options+=(--tx-mode copy --mlx5-tx-inline default) ;;
        *-sg) trial_options+=(--tx-mode scatter-gather --mlx5-tx-inline default) ;;
        *-inline) trial_options+=(--tx-mode scatter-gather --mlx5-tx-inline enabled) ;;
    esac
}

sudo install -d -o ocs-roce-native -g ocs-roce-native -m 0755 -- "$scratch/measurements"
printf -v prepare '%q ' sudo install -d -o ocs-roce-native -g ocs-roce-native -m 0755 -- "$remote/measurements"
# The receiver advances through all trials under one service and one interactive login.
# The controller waits for each new listener before starting the matching sender.
for trial in "${trials[@]}"; do
    rx_args=()
    case $trial in
        *-default) rx_args=(--mlx5-tx-inline default) ;;
        *-responder|*-both) rx_args=(--mlx5-tx-inline enabled) ;;
    esac
    if [[ $transport == read-write ]]; then
        compare_args "$trial"
        rx_args=("${trial_options[@]}")
    fi
    printf '%q ' /usr/bin/python3 "$remote/memfd_latency.py" rx "$remote/measurements/result/$trial" \
        --bin-dir "$remote" --pci 0000:01:00.0 --cpu 10 --app-cpu 11 "${args[@]}" "${rx_args[@]}"
    printf '\n'
done > "$scratch/rx-trials.sh"
chmod 0644 "$scratch/rx-trials.sh"
scp -qp "$scratch/rx-trials.sh" "$peer:$remote/"
printf -v rx '%q ' sudo "${service[@]}" "--unit=$unit-rx" "--property=RuntimeMaxSec=$rx_runtime" \
    "--setenv=RDMAV_DRIVERS=$rx_provider" \
    "--setenv=XDG_RUNTIME_DIR=$remote/measurements" /bin/bash -e "$remote/rx-trials.sh"
ssh -tt -o ConnectTimeout=8 "$peer" "$prepare && $rx"
for trial in "${trials[@]}"; do
    tx_args=()
    case $trial in
        *-default|*-responder) tx_args=(--mlx5-tx-inline default) ;;
        *-both) tx_args=(--mlx5-tx-inline enabled) ;;
    esac
    if [[ $transport == read-write ]]; then
        compare_args "$trial"
        tx_args=("${trial_options[@]}")
    fi
    ssh "${ssh_opts[@]}" "$peer" "for ((i=0; i<100; i++)); do
        grep -qx 'control listener ready' '$remote/measurements/result/$trial/rx-worker.log' 2>/dev/null && exit 0
        systemctl is-active --quiet '$unit-rx.service' || exit 1
        sleep 0.1
    done; exit 1"
    printf 'Trial %s\n' "$trial"
    sudo "${service[@]}" --wait "--unit=$unit-tx${trial%.}" --property=RuntimeMaxSec=90 \
        "--setenv=RDMAV_DRIVERS=$tx_provider" \
        "--setenv=XDG_RUNTIME_DIR=$scratch/measurements" /usr/bin/python3 "$scratch/memfd_latency.py" \
        tx "$scratch/measurements/result/$trial" --bin-dir "$scratch" \
        --pci 0002:01:00.1 --cpu 0 --app-cpu 1 "${args[@]}" "${tx_args[@]}"
    cat "$scratch/measurements/result/$trial/summary.json"
done
ssh "${ssh_opts[@]}" "$peer" "for ((i=0; i<100; i++)); do
    test -f '$remote/measurements/result/$trial/success.json' && exit 0
    sleep 0.1
done; exit 1"
