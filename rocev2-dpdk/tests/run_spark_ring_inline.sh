#!/usr/bin/env bash
# Compare mlx5 TX inlining profiles on the archived four-Spark verbs ring.
set -euo pipefail
usage() {
    echo "Usage: $0 [--driver-default | --check | --restore RUN_TAG]"
}
profile=inline
case ${1:-} in
    -h|--help) usage; exit 0 ;;
    --driver-default) [[ $# == 1 ]] || { usage >&2; exit 2; }; profile=driver-default ;;
    --check) [[ $# == 1 ]] || { usage >&2; exit 2; } ;;
    --restore) [[ $# == 2 ]] || { usage >&2; exit 2; } ;;
    '') [[ $# == 0 ]] || { usage >&2; exit 2; } ;;
    *) usage >&2; exit 2 ;;
esac
[[ $(hostname -s) == spark-7e64 ]] || { echo 'Run on Spark-04.' >&2; exit 1; }
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
results=$here/../results
archive=$results/ring/2026-11-29/full-duplex-four-spark-verbs-sg/controller.tar.gz
hosts=(spark-04 spark-01 spark-02 spark-03)

host_profile() {
    set -euo pipefail
    local action=$1 tag=$2 profile=$3 unit dir file start active tmp cleanup_tmp
    # Limit flow tracing and repeat the startup evidence at shutdown for the journal tail.
    local flow_trace='^mlx5_net: (port [0-9]+ group=|table_level [0-9]+ table_id [0-9]+ tunnel [0-9]+ group [0-9]+ registered[.]$)'
    local startup_evidence='ExecStopPost=-+/usr/bin/journalctl --quiet --no-pager --output=cat --until=now "--grep=^(DPDK port 0: |mlx5_net:[[:space:]]+INLIN [(]inline data[)])" _SYSTEMD_INVOCATION_ID=${INVOCATION_ID}'
    [[ $tag =~ ^[0-9]{8}T[0-9]{6}Z-[0-9]+$ ]] || return 2
    local units=(ocs-roce-ring-verbs-{forward,reverse}-{rx,tx}.service)
    local pending=()
    for unit in "${units[@]}"; do
        dir=/run/systemd/system/$unit.d
        if [[ $action == apply || -e $dir/90-ocs-inline-$tag.conf || -e $dir/.ocs-created-$tag ]]; then
            pending+=("$unit")
        fi
    done
    (("${#pending[@]}")) || return 0
    for unit in "${pending[@]}"; do
        active=$(systemctl show -p ActiveState --value "$unit")
        [[ $active == inactive || $active == failed ]] || { echo "$unit is $active" >&2; return 1; }
    done
    tmp=$(mktemp -d)
    printf -v cleanup_tmp 'rm -f -- %q; rmdir -- %q' "$tmp/override" "$tmp"
    trap "$cleanup_tmp" EXIT
    sudo -v
    for unit in "${pending[@]}"; do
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
        if [[ $profile == inline ]]; then
            start=${start/,max_dump_files_num=1 /,max_dump_files_num=1,txqs_min_inline=0 }
        fi
        start=${start/ --no-telemetry / --no-telemetry --log-level=pmd.net.mlx5:debug }
        printf '[Service]\nExecStart=\n%s\nLogFilterPatterns=~%s\n%s\n' \
            "$start" "$flow_trace" "$startup_evidence" > "$tmp/override"
        if [[ ! -d $dir ]]; then
            sudo mkdir -- "$dir"
            sudo touch "$dir/.ocs-created-$tag"
        fi
        sudo install -o root -g root -m 0644 "$tmp/override" "$file"
    done
    sudo systemctl daemon-reload
    for unit in "${pending[@]}"; do
        start=$(systemctl show -p ExecStart --value "$unit")
        if [[ $action == apply && $profile == inline ]]; then
            [[ $start == *',txqs_min_inline=0 '* ]]
        else
            [[ $start != *txqs_min_inline* ]]
        fi
    done
}

remote_profile() {
    local host=$1 action=$2 code cmd
    code="$(declare -f host_profile)"$'\n''host_profile "$@"'
    printf -v cmd 'bash -c %q -- %q %q %q' "$code" "$action" "$tag" "$profile"
    printf '%s: %s benchmark profile\n' "$host" "$action"
    if [[ $host == spark-04 ]]; then
        bash -c "$code" -- "$action" "$tag" "$profile"
    else
        ssh -tt -o BatchMode=yes -o ConnectTimeout=8 "$host" "$cmd"
    fi
}

exec 9>"${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/ocs-hw-four-spark.lock"
flock -n 9 || { echo 'Four-Spark benchmark lock is held.' >&2; exit 1; }
if [[ ${1:-} == --restore ]]; then
    tag=$2
    status=0
    for host in "${hosts[@]}"; do remote_profile "$host" restore || status=1; done
    exit "$status"
fi
if [[ ${1:-} == --check ]]; then
    scratch=$(mktemp -d)
    trap 'rm -rf -- "$scratch"' EXIT
    tar -xzf "$archive" -C "$scratch"
    python3 "$scratch/controller/ring4_verbs.py" "$scratch/trials" --check
    echo 'Default-profile preflight passed on all four Sparks.'
    exit
fi
[[ -t 0 ]] || { echo 'Run in a Spark-04 terminal for sudo prompts on all four Sparks.' >&2; exit 1; }
tag=$(date -u +%Y%m%dT%H%M%SZ)-$$
out=$HOME/roce-module-setup/benchmark-results/$tag-four-spark-verbs-$profile
mkdir -m 700 -- "$out"
printf 'Evidence directory: %s\n' "$out"
tar -xzf "$archive" -C "$out"
python3 "$out/controller/ring4_verbs.py" "$out/trials" --check
touched=()
cleanup() {
    local status=$? restore_failed=0
    trap - EXIT
    for host in "${touched[@]}"; do
        remote_profile "$host" restore || restore_failed=1
    done
    if (( restore_failed )); then
        printf 'Inspect %s. Recovery command: bash %q --restore %q\n' "$out" "$0" "$tag" >&2
        return 1
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
for host in "${hosts[@]}"; do
    touched+=("$host")
    remote_profile "$host" apply
done
python3 - "$out" "$profile" <<'PY'
from pathlib import Path
import sys
out = Path(sys.argv[1])
sys.path.insert(0, str(out / "controller"))
import ring4_verbs as verbs

profile = sys.argv[2]
stock_argv = verbs.unit_argv
def experiment_argv(endpoint, destination, runtime):
    argv = stock_argv(endpoint, destination, runtime)
    if profile == "inline":
        argv[argv.index("-a") + 1] += ",txqs_min_inline=0"
    argv.insert(argv.index("--no-telemetry") + 1, "--log-level=pmd.net.mlx5:debug")
    return argv

verbs.unit_argv = experiment_argv
verbs.ring.start_group = verbs.start_group
description = {
    "inline": "txqs_min_inline=0 on all endpoints",
    "driver-default": "driver-default TX inlining with benchmark diagnostics",
}
verbs.baseline.MODE = f"DPDK roce_dpdk0 scatter/gather, {description[profile]}"
verbs.baseline.edges = verbs.edges
verbs.baseline.preflight = verbs.preflight
sys.argv = ["ring4_verbs.py", str(out / "trials"), "--samples", "3"]
verbs.baseline.main()
PY
python3 "$out/measure_shared.py" "$out/trials"
python3 "$results/ring/summarize_inline.py" "$out/trials"
if [[ $profile == driver-default ]]; then
    exit 0
fi
plot=(python3 "$results/figures/plot_results.py" --four-spark-ring-inline "$out/trials/inline-comparison.json" --output "$out")
if python3 -c 'import matplotlib' 2>/dev/null && "${plot[@]}"; then
    printf 'Comparison chart: %s/full-duplex-four-spark-inline.png and .pdf\n' "$out"
else
    printf 'Chart command (requires Matplotlib):'
    printf ' %q' "${plot[@]}"
    printf '\n'
fi
