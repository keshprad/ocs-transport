#!/usr/bin/env bash
# Measure one unloaded Spark-04 -> Spark-01 link using the installed raw Ethernet profile.
set -euo pipefail

if (( $# < 1 || $# > 4 )); then
    echo "Usage: $0 NEW_OUTPUT_DIRECTORY [WRITE_BYTES [SAMPLES [WARMUP]]]" >&2
    exit 2
fi
size=${2:-64}
samples=${3:-1000}
warmup=${4:-100}
[[ $size =~ ^[1-9][0-9]*$ && $samples =~ ^[1-9][0-9]*$ && $warmup =~ ^(0|[1-9][0-9]*)$ ]]
[[ $(hostname -s) == spark-7e64 ]] || { echo 'Run on Spark-04.' >&2; exit 1; }
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
bin=${ROCE_LATENCY_BIN_DIR:-$here/..}
output=$(realpath -m -- "$1")
lib=/opt/ocs-roce-app-bw/8c5058a-aggregate/lib
remote=spark-01
# Keep the management TCP handshake on loopback at both ends.
port=29782
exec 9>"${XDG_RUNTIME_DIR:?}/ocs-latency-spark04-spark01.lock"
flock -n 9 || { echo 'This latency pair is in use.' >&2; exit 1; }
mkdir -p -- "$(dirname -- "$output")"
mkdir -m 700 -- "$output"
scratch=$(mktemp -d /tmp/ocs-lat-XXXXXXXX)
stage=$(ssh -T -o BatchMode=yes "$remote" 'mktemp -d /tmp/ocs-lat-XXXXXXXX')
[[ $stage =~ ^/tmp/ocs-lat-[[:alnum:]]+$ ]]
remote_run="$stage/result"
unit=ocs-memfd-lat-${scratch##*/}
ssh_opts=(-o BatchMode=yes -o ConnectTimeout=8)
finish() {
    status=$?
    ssh -S "$scratch/tunnel" -O exit "$remote" >/dev/null 2>&1 || :
    if ssh "${ssh_opts[@]}" "$remote" "test -d '$remote_run'"; then
        scp -qr "$remote:$remote_run" "$output/receiver" || status=1
    fi
    if (( status != 0 )); then
        echo "Incomplete run. Inspect $output and $remote:$stage." >&2
    fi
    exit "$status"
}
trap finish EXIT
[[ -x $bin/roce_write && -x $bin/roce_app_write ]]
bin=$(realpath -- "$bin")
if ! grep -aFq -- '--report-latency' "$bin/roce_write"; then
    echo 'Rebuild roce_write with memfd latency support before running.' >&2
    exit 1
fi
# Both endpoints access a dedicated NIC as the login user inside a bounded transient unit.
idle='systemctl list-units --state=active,activating,deactivating --no-legend --plain "ocs-roce*.service" "ocs-mrc*.service" "ocs-memfd-lat*.service"'
active=$(bash -c "$idle")
remote_active=$(ssh "${ssh_opts[@]}" "$remote" "$idle")
[[ -z $active && -z $remote_active ]] || { echo 'Benchmark services are already active.' >&2; exit 1; }
check_port='test "$(cat "$1/carrier")" = 1 && test "$(cat "$1/speed")" = 100000 && test "$(cat "$1/mtu")" = 1500 && test "$(cat "$1/device/sriov_numvfs")" = 0'
bash -c "$check_port" bash /sys/class/net/enP2p1s0f1np1
ssh "${ssh_opts[@]}" "$remote" "bash -c '$check_port' bash /sys/class/net/enp1s0f0np0"
scp -q "$bin/roce_write" "$bin/roce_app_write" "$here/memfd_latency.py" "$remote:$stage/"
ssh -fNT "${ssh_opts[@]}" -o ExitOnForwardFailure=yes -o ControlMaster=yes -S "$scratch/tunnel" \
    -L "127.0.0.1:$port:127.0.0.1:$port" "$remote"
sudo -v
identity=$(id -un)
[[ $identity =~ ^[a-zA-Z0-9._-]+$ ]]
service=(systemd-run --quiet --collect --service-type=exec "--uid=$identity"
    "--property=AmbientCapabilities=CAP_NET_ADMIN CAP_NET_RAW"
    "--property=CapabilityBoundingSet=CAP_NET_ADMIN CAP_NET_RAW"
    --property=NoNewPrivileges=yes --property=LimitMEMLOCK=21474836480 --property=RuntimeMaxSec=120
    "--setenv=LD_LIBRARY_PATH=$lib")
args=(--size "$size" --samples "$samples" --warmup "$warmup" --pmtu 1024 --control-port "$port" --pmd-dir "$lib")
# ssh passes the login shell a command string. Quote every parameter for that shell.
printf -v rx '%q ' sudo "${service[@]}" "--unit=$unit-rx" "--setenv=XDG_RUNTIME_DIR=$stage" \
    /usr/bin/python3 "$stage/memfd_latency.py" rx "$remote_run" --bin-dir "$stage" \
    --pci 0000:01:00.0 --cpu 10 "${args[@]}"
ssh -t "$remote" "$rx"
ssh "${ssh_opts[@]}" "$remote" "for i in {1..100}; do
    grep -qx 'control listener ready' '$remote_run/rx-worker.log' 2>/dev/null && exit 0
    systemctl is-active --quiet '$unit-rx.service' || exit 1
    sleep 0.1
done; exit 1"
sudo "${service[@]}" --wait "--unit=$unit-tx" "--setenv=XDG_RUNTIME_DIR=$scratch" \
    /usr/bin/python3 "$here/memfd_latency.py" tx "$output/sender" --bin-dir "$bin" \
    --pci 0002:01:00.1 --cpu 0 "${args[@]}"
# The sender's control handshake includes byte verification on Spark-01.
ssh "${ssh_opts[@]}" "$remote" "for i in {1..100}; do
    test -f '$remote_run/success.json' && exit 0
    sleep 0.1
done; exit 1"
cat "$output/sender/summary.json"
