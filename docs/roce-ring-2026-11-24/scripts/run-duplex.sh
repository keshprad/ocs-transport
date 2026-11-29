#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
mtu=${1:-1500}
[[ "$mtu" == 1500 || "$mtu" == 4200 ]] || { printf 'Specify MTU 1500 or 4200.\n' >&2; exit 1; }
mode=${2:-both}
case "$mode" in
    pcie0|pcie2|both) ;;
    *) printf 'Specify pcie0, pcie2, or both.\n' >&2; exit 1 ;;
esac
hosts=(spark-01 spark-02 spark-04)
ssh_opts=(-o BatchMode=yes -o ConnectTimeout=5)
run_id="$(date -u +%Y%m%dT%H%M%SZ)-mtu$mtu-$mode-$$"
logdir="$root/controller/$run_id"
mkdir -p "$logdir"

status=0
for host in "${hosts[@]}"; do
    ssh -T "${ssh_opts[@]}" "$host" bash "$root/roce-ring.sh" check "$mtu" "$mode" > "$logdir/$host.check.log" 2>&1 ||
        { cat "$logdir/$host.check.log" >&2; status=1; }
done
(( status == 0 )) || exit 1

server_pids=()
client_pids=()
trap 'for pid in "${client_pids[@]}" "${server_pids[@]}"; do kill "$pid" 2>/dev/null || true; done' EXIT

for host in "${hosts[@]}"; do
    ssh -tt "${ssh_opts[@]}" "$host" bash "$root/roce-ring.sh" server "$run_id" "$mode" \
        > "$logdir/$host.server.log" 2>&1 < /dev/null &
    server_pids+=("$!")
done
for i in "${!hosts[@]}"; do
    host=${hosts[i]}
    deadline=$((SECONDS + 15))
    until ssh -T "${ssh_opts[@]}" "$host" bash "$root/roce-ring.sh" ready "$mode"; do
        if (( SECONDS >= deadline )) || ! kill -0 "${server_pids[i]}" 2>/dev/null; then
            cat "$logdir/$host.server.log" >&2
            printf '%s listener did not become ready. Logs: %s\n' "$host" "$logdir" >&2
            exit 1
        fi
        sleep 0.2
    done
done
for host in "${hosts[@]}"; do
    ssh -tt "${ssh_opts[@]}" "$host" bash "$root/roce-ring.sh" client "$run_id" "$mode" \
        > "$logdir/$host.client.log" 2>&1 < /dev/null &
    client_pids+=("$!")
done
for pid in "${client_pids[@]}" "${server_pids[@]}"; do
    wait "$pid" || status=1
done
trap - EXIT
printf 'Controller logs: %s\nEndpoint results: %s/results/%s on each Spark\n' "$logdir" "$root" "$run_id"
exit "$status"
