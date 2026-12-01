#!/usr/bin/env bash
# Run the archived four-Spark verbs ring with mlx5 TX inlining on every PF and VF.
set -euo pipefail
[[ $(hostname -s) == spark-7e64 ]] || { echo 'Run on Spark-04.' >&2; exit 1; }
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
archive=$here/../results/ring/2026-11-29/full-duplex-four-spark-verbs-sg/controller.tar.gz
hosts=(spark-04 spark-01 spark-02 spark-03)

host_profile() {
    set -euo pipefail
    local action=$1 tag=$2 unit dir file start active tmp cleanup_tmp
    [[ $tag =~ ^[0-9]{8}T[0-9]{6}Z-[0-9]+$ ]] || return 2
    local units=(ocs-roce-ring-verbs-{forward,reverse}-{rx,tx}.service)
    tmp=$(mktemp -d)
    printf -v cleanup_tmp 'rm -f -- %q; rmdir -- %q' "$tmp/override" "$tmp"
    trap "$cleanup_tmp" EXIT
    for unit in "${units[@]}"; do
        active=$(systemctl show -p ActiveState --value "$unit")
        [[ $active == inactive || $active == failed ]] || { echo "$unit is $active" >&2; return 1; }
    done
    sudo -v
    for unit in "${units[@]}"; do
        dir=/run/systemd/system/$unit.d
        file=$dir/90-ocs-inline-$tag.conf
        if [[ $action == restore ]]; then
            if [[ -f $file ]]; then
                sudo unlink "$file"
            fi
            # Only remove a directory this run created, and only if it is empty.
            if [[ -f $dir/.ocs-created-$tag ]]; then
                sudo unlink "$dir/.ocs-created-$tag"
                sudo rmdir --ignore-fail-on-non-empty "$dir"
            fi
            continue
        fi
        [[ $action == apply && ! -e $file ]]
        start=$(grep '^ExecStart=' "/etc/systemd/system/$unit")
        [[ $start == *',max_dump_files_num=1 -- '* && $start == *' --no-telemetry '* ]]
        start=${start/,max_dump_files_num=1 /,max_dump_files_num=1,txqs_min_inline=0 }
        start=${start/ --no-telemetry / --no-telemetry --log-level=pmd.net.mlx5:debug }
        printf '[Service]\nExecStart=\n%s\n' "$start" > "$tmp/override"
        if [[ ! -d $dir ]]; then
            sudo mkdir -- "$dir"
            sudo touch "$dir/.ocs-created-$tag"
        fi
        sudo install -o root -g root -m 0644 "$tmp/override" "$file"
    done
    sudo systemctl daemon-reload
    for unit in "${units[@]}"; do
        start=$(systemctl show -p ExecStart --value "$unit")
        if [[ $action == apply ]]; then
            [[ $start == *',txqs_min_inline=0 '* ]]
        else
            [[ $start != *txqs_min_inline* ]]
        fi
    done
}

remote_profile() {
    local host=$1 action=$2 code cmd
    code="$(declare -f host_profile)"$'\n''host_profile "$@"'
    printf -v cmd 'bash -c %q -- %q %q' "$code" "$action" "$tag"
    printf '%s: %s benchmark profile\n' "$host" "$action"
    if [[ $host == spark-04 ]]; then
        bash -c "$code" -- "$action" "$tag"
    else
        ssh -tt -o BatchMode=yes -o ConnectTimeout=8 "$host" "$cmd"
    fi
}

exec 9>"${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/ocs-hw-four-spark.lock"
flock -n 9 || { echo 'Four-Spark benchmark lock is held.' >&2; exit 1; }
if [[ ${1:-} == --restore && $# == 2 ]]; then
    tag=$2
    for host in "${hosts[@]}"; do remote_profile "$host" restore; done
    exit
fi
[[ $# == 0 ]] || { echo "Usage: $0 [--restore RUN_TAG]" >&2; exit 2; }
tag=$(date -u +%Y%m%dT%H%M%SZ)-$$
out=$HOME/roce-module-setup/benchmark-results/$tag-four-spark-verbs-inline
mkdir -m 700 -- "$out"
printf 'Evidence directory: %s\n' "$out"
tar -xzf "$archive" -C "$out"
python3 "$out/controller/ring4_verbs.py" "$out/trials" --check
touched=()
cleanup() {
    local status=$?
    trap - EXIT
    for host in "${touched[@]}"; do
        remote_profile "$host" restore || status=1
    done
    if (( status )); then printf 'Inspect %s. Recovery command: bash %q --restore %q\n' "$out" "$0" "$tag" >&2; fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
for host in "${hosts[@]}"; do
    touched+=("$host")
    remote_profile "$host" apply
done
python3 - "$out" <<'PY'
from pathlib import Path
import sys
out = Path(sys.argv[1])
sys.path.insert(0, str(out / "controller"))
import ring4_verbs as verbs

stock_argv = verbs.unit_argv
def inline_argv(endpoint, destination, runtime):
    argv = stock_argv(endpoint, destination, runtime)
    argv[argv.index("-a") + 1] += ",txqs_min_inline=0"
    argv.insert(argv.index("--no-telemetry") + 1, "--log-level=pmd.net.mlx5:debug")
    return argv

verbs.unit_argv = inline_argv
verbs.ring.start_group = verbs.start_group
verbs.baseline.MODE = "DPDK roce_dpdk0 scatter/gather, txqs_min_inline=0 on all endpoints"
verbs.baseline.edges = verbs.edges
verbs.baseline.preflight = verbs.preflight
sys.argv = ["ring4_verbs.py", str(out / "trials"), "--samples", "3"]
verbs.baseline.main()
PY
python3 "$out/measure_shared.py" "$out/trials"
