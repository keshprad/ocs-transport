#!/usr/bin/env bash
set -euo pipefail
umask 077

if (( $# < 2 )); then
    printf 'Usage: %s STAGED_BUNDLE NEW_OUTPUT_DIR [--lock-fd FD] [--two-way] [--sizes BYTES ...] [--repetitions N]\n' "$0" >&2
    exit 2
fi
if [[ $(hostname -s) != spark-7e64 ]] || [[ ! -t 0 ]]; then
    printf 'Use a terminal on Spark-04 so sudo can prompt on all four Sparks.\n' >&2
    exit 1
fi

bundle=$(realpath -e "$1")
if [[ ! "$bundle" =~ ^/tmp/ocs-nccl-ring\.[[:alnum:]]{8}$ ]]; then
    printf 'Use the staged bundle under /tmp/ocs-nccl-ring.XXXXXXXX.\n' >&2
    exit 2
fi
output=$(realpath -m "$2")
shift 2
script_dir=$(cd -- "$(dirname -- "$0")" && pwd -P)
guard="${OCS_HW_RING_TOOLS:-$HOME/roce-module-setup/spark04-four-spark-hardware}/port_hold.py"
test -r "$guard"
test -x "$bundle/bin/all_reduce_perf"
test -r "$bundle/lib/libnccl.so.2"
guard_hash=$(sha256sum "$guard" | cut -d ' ' -f1)

lock_path="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/ocs-hw-four-spark.lock"
if [[ ${1:-} == --lock-fd ]]; then
    [[ ${2:-} =~ ^[0-9]+$ && "$lock_path" -ef "/proc/$$/fd/$2" ]] || {
        printf 'The inherited descriptor must refer to the shared Spark benchmark lock.\n' >&2
        exit 1
    }
    exec 9<&"$2"
    shift 2
else
    exec 9>>"$lock_path"
fi
flock -n 9 || { printf 'The Spark benchmark lock is held.\n' >&2; exit 1; }
mkdir -- "$output"
scratch=$(mktemp -d /tmp/ocs-hw-ring.XXXXXXXX)
token=ocs-hw-ring-${scratch##*.}
printf '%s\n' "$token" > "$output/run-unit"
hosts=(spark-01 spark-02 spark-03 spark-04)
ssh_options=(-o BatchMode=yes -o ConnectTimeout=8 -o ServerAliveInterval=5 -o ServerAliveCountMax=2)
stages=()
started=()

cleanup() {
    local status=$? i host probe_status
    trap - EXIT
    trap '' INT TERM
    set +e
    for i in "${started[@]}"; do
        ssh -T "${ssh_options[@]}" "${hosts[i]}" "touch -- '${stages[i]}/finish'" </dev/null 9>&-
    done
    for i in "${started[@]}"; do
        host=${hosts[i]}
        mkdir -- "$output/$host"
        ssh -T "${ssh_options[@]}" "$host" "bash -s -- '$token'" 9>&- <<'REMOTE'
set -eu
state="/run/$1"
for ((attempt=0; attempt<50; ++attempt)); do
    if [[ -e "$state/restored" ]]; then
        cmp -- "$state/before.json" "$state/after.json"
        exit
    fi
    active=$(systemctl show "$1" -p ActiveState --value)
    if [[ ! -s "$state/before.json" && ( "$active" == inactive || "$active" == failed ) ]]; then
        exit 88
    fi
    sleep 1
done
exit 1
REMOTE
        probe_status=$?
        case "$probe_status" in
            0)
                for file in before.json after.json ready-1500.json; do
                    ssh -T "${ssh_options[@]}" "$host" "cat '/run/$token/$file'" </dev/null 9>&- \
                        > "$output/$host/$file" || status=1
                done
                printf '%s: recorded restored port settings.\n' "$host"
                ;;
            88) printf '%s: the temporary port setup did not start.\n' "$host" ;;
            *)
                printf '%s: restoration check failed for %s.\n' "$host" "$token" >&2
                status=1
                ;;
        esac
    done
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

for i in "${!hosts[@]}"; do
    host=${hosts[i]}
    if [[ "$host" == spark-04 ]]; then
        stages[i]=$scratch
    else
        stages[i]=$(ssh -T "${ssh_options[@]}" "$host" 'mktemp -d /tmp/ocs-hw-ring.XXXXXXXX' </dev/null 9>&-)
    fi
    path=${stages[i]}
    [[ "$path" =~ ^/tmp/ocs-hw-ring\.[[:alnum:]]{8}$ ]]
    scp -q "${ssh_options[@]}" "$guard" "$host:$path/port_hold.py" 9>&-
    ssh -T "${ssh_options[@]}" "$host" \
        "test -x '$bundle/bin/all_reduce_perf' && test -r '$bundle/lib/libnccl.so.2' &&
         printf '%s  %s\\n' '$guard_hash' '$path/port_hold.py' | sha256sum --check --quiet" </dev/null 9>&-
done

for i in "${!hosts[@]}"; do
    host=${hosts[i]}
    path=${stages[i]}
    printf 'Starting temporary native RoCE setup on %s.\n' "$host"
    started+=("$i")
    ssh -tt "${ssh_options[@]}" -o StdinNull=no -o ControlPath=none "$host" \
        "sudo -p '[sudo] password for %p on $host: ' -- /usr/bin/systemd-run --quiet --unit='$token' \
        --property=RuntimeMaxSec=950 --property=TimeoutStopSec=90 --setenv=LC_ALL=C \
        /usr/bin/python3 -I '$path/port_hold.py' '$token' '$path'" </dev/tty 9>&-
done

for host in "${hosts[@]}"; do
    ssh -T "${ssh_options[@]}" "$host" "bash -s -- '$token'" 9>&- <<'REMOTE'
set -eu
for ((attempt=0; attempt<60; ++attempt)); do
    if [[ -s "/run/$1/ready-1500.json" ]]; then exit 0; fi
    sleep 1
done
printf 'Timed out waiting for %s to enable native RoCE.\n' "$1" >&2
exit 1
REMOTE
done

python3 "$script_dir/nccl_ring.py" "$script_dir/spark-ring.example.json" "$output/measurements" "$@" \
    --binary "$bundle/bin/all_reduce_perf" --lib-dir "$bundle/lib" \
    --transport hardware --lock-fd 9
