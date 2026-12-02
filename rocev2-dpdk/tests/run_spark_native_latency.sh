#!/usr/bin/env bash
# Run one signaled operation at a time on Spark-04's right port to Spark-01's left port.
set -euo pipefail
[[ $(hostname -s) == spark-7e64 ]] || { echo "Run on Spark-04." >&2; exit 1; }
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
base=$(dirname "$here")
label=native
if [[ ${1:-} == --read-write ]]; then
    label=native-read-write
    shift
fi
if (( $# > 1 )); then
    echo "Usage: $0 [--read-write] [NEW_OUTPUT_DIRECTORY]" >&2
    exit 2
fi
result_root=${ROCE_LATENCY_RESULT_ROOT:-$base/results/latency}
out=${1:-"$result_root/$(date -u +%Y%m%dT%H%M%SZ)-$label-spark04-to-01"}
mkdir -p "$(dirname "$out")"
mkdir -m 700 "$out"
out=$(realpath "$out")
exec 9>"${XDG_RUNTIME_DIR:?}/ocs-latency-spark04-spark01.lock"
flock -n 9 || { echo 'The Spark-04 to Spark-01 link is in use.' >&2; exit 1; }
peer=spark-01
scratch=$(mktemp -d /tmp/ocs-native-lat.XXXXXXXX)
token=ocs-native-lat-${scratch##*.}
state=/run/$token
ssh_opts=(-o BatchMode=yes -o ConnectTimeout=6 -o ServerAliveInterval=5 -o ServerAliveCountMax=2)
remote=(ssh "${ssh_opts[@]}" "$peer")
stage=$("${remote[@]}" mktemp -d /tmp/ocs-native-lat.XXXXXXXX)
[[ $stage =~ ^/tmp/ocs-native-lat\.[A-Za-z0-9]{8}$ ]]
make -C "$base" roce_verbs_write
cp "$base/roce_verbs_write" "$out/roce_verbs_write"
scp -q "$out/roce_verbs_write" "$here/native_latency_port.py" "$peer:$stage/"
sha256sum "$out/roce_verbs_write" | cut -d' ' -f1 > "$out/binary.sha256"
[[ $( "${remote[@]}" sha256sum "$stage/roce_verbs_write" | cut -d' ' -f1 ) == "$(cat "$out/binary.sha256")" ]]
local_started=0
remote_started=0
tunnel=$scratch/tunnel
finish() {
    rc=$?
    trap - EXIT INT TERM
    if [[ -S $tunnel ]]; then ssh -S "$tunnel" -O exit "$peer" >/dev/null 2>&1 || true; fi
    if (( local_started )); then touch "$scratch/finish"; fi
    if (( remote_started )); then "${remote[@]}" touch "$stage/finish" || rc=1; fi
    for side in tx rx; do
        runner=()
        if [[ $side == rx ]]; then runner=("${remote[@]}"); (( remote_started )) || continue
        else (( local_started )) || continue; fi
        if ! "${runner[@]}" bash -s -- "$state" "$token" <<'WAIT'
for ((i=0; i<100; i++)); do
    [[ -f "$1/restored" ]] && exit 0
    systemctl is-active --quiet "$2.service" || break
    sleep .5
done
test -f "$1/restored"
WAIT
        then echo "Check $side port restoration in $state and journalctl -u $token" >&2; rc=1; fi
        for name in before.json after.json; do
            "${runner[@]}" cat "$state/$name" > "$out/$side-$name" || rc=1
        done
    done
    if (( rc == 0 && local_started && remote_started )); then
        echo "Verified both endpoints returned to their recorded pre-test port settings."
    fi
    exit "$rc"
}
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
sudo -v
guard=(systemd-run --quiet "--unit=$token" --property=RuntimeMaxSec=330 --property=TimeoutStopSec=75)
ssh -t "${ssh_opts[@]}" "$peer" sudo "${guard[@]}" /usr/bin/python3 -I "$stage/native_latency_port.py" "$token" "$stage/finish"
remote_started=1
sudo "${guard[@]}" /usr/bin/python3 -I "$here/native_latency_port.py" "$token" "$scratch/finish"
local_started=1
for side in tx rx; do
    runner=()
    [[ $side != rx ]] || runner=("${remote[@]}")
    "${runner[@]}" bash -s -- "$state" "$token" <<'WAIT'
for ((i=0; i<110; i++)); do
    [[ -s "$1/endpoint.json" ]] && exit 0
    systemctl is-active --quiet "$2.service" || break
    sleep .4
done
echo "Native endpoint unavailable. Check journalctl -u $2" >&2
exit 1
WAIT
    "${runner[@]}" cat "$state/endpoint.json" > "$out/$side-endpoint.json"
done
port=29783
ssh -fNT "${ssh_opts[@]}" -o ExitOnForwardFailure=yes -o ControlMaster=yes -S "$tunnel" \
    -L "127.0.0.1:$port:127.0.0.1:$port" "$peer"
print_command() {
    local quoted
    printf -v quoted '%q ' "$@"
    printf '%s\n' "${quoted% }"
}
trial() {
    local operation=$1 trial_out=$2 side address device gid receiver i
    local -a args cmd
    for side in rx tx; do
        read -r address device gid < <(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["address"], d["device"], d["gid_index"])' "$out/$side-endpoint.json")
        args=("$side" 64 127.0.0.1 "$port" "$address" 1024 "$device" 1 "$gid" --completion-latency 1100)
        if [[ $operation == read ]]; then args+=(--read); fi
        if [[ $side == rx ]]; then
            cmd=(timeout 65 taskset -c 10 "$stage/roce_verbs_write" "${args[@]}")
            print_command "${cmd[@]}" > "$trial_out/rx-command.txt"
            "${remote[@]}" "${cmd[@]}" >"$trial_out/rx.log" 2>"$trial_out/rx.stderr" &
            receiver=$!
            for ((i=0; i<100; i++)); do
                grep -qx 'control listener ready' "$trial_out/rx.log" && break
                kill -0 "$receiver" || { cat "$trial_out/rx.stderr" >&2; exit 1; }
                sleep .1
            done
            grep -qx 'control listener ready' "$trial_out/rx.log"
        else
            cmd=(timeout 65 taskset -c 0 "$out/roce_verbs_write" "${args[@]}")
            print_command "${cmd[@]}" > "$trial_out/tx-command.txt"
            "${cmd[@]}" >"$trial_out/tx.log" 2>"$trial_out/tx.stderr" || { cat "$trial_out/tx.stderr" >&2; exit 1; }
        fi
    done
    wait "$receiver"
    python3 "$base/results/figures/plot_write_latency.py" --summarize "$trial_out" --operation "$operation"
}

if [[ $label == native-read-write ]]; then
    for round in 01 02 03 04 05; do
        operations=(write read)
        if (( round % 2 == 0 )); then operations=(read write); fi
        for operation in "${operations[@]}"; do
            trial_out=$out/$round-$operation
            mkdir "$trial_out"
            trial "$operation" "$trial_out"
        done
    done
else
    trial write "$out"
fi
echo "Hardware samples and verified summaries saved in $out"
if [[ $label == native ]] && python3 -c 'import matplotlib' 2>/dev/null; then
    python3 "$base/results/figures/plot_write_latency.py" --native "$out" --output "$out"
    echo "Chart saved to $out/write-completion-latency.png"
fi
