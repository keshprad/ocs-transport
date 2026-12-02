#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: bash allreduce/run_spark_nccl.sh BACKEND STAGED_BUNDLE NEW_OUTPUT_DIR [OPTIONS]

Backends:
  control    TCP correctness check over the management network.
  hardware   Native RoCEv2 with temporary port setup on all four Sparks.
  software   OCS NCCL Net plugin posting through libibverbs.
  memfd      OCS NCCL Net plugin posting to the DPDK shared queue.
  dpdk       Run software RoCE and memfd sequentially under one lock.
  plugin     External NCCL net plugin, staged at the same path on all four Sparks.

Options:
  --sizes BYTES [BYTES ...]    Buffer sizes for hardware and plugin runs.
  --repetitions N              Trial count per size for hardware and plugin runs.
  --interface NAME             Bootstrap interface (default enP7s7).
  --bootstrap-port PORT        Bootstrap port (default 29760).
  --net-name NAME              Registered NCCL transport name for plugin mode.
  --net-plugin PATH            Absolute path to the plugin library for plugin mode.
  --dpdk-send-windows N [...]   Run each DPDK send window under the same lock.
  --nccl-buffer-mib N [...]     Interleave DPDK trials at each NCCL buffer size.
  --dpdk-variants JSON         Interleave named DPDK settings from a JSON array.
  --dpdk-jumbo                 Use the tuned jumbo DPDK profile; requires --dpdk-sudo.
  --dpdk-sudo                  Start the OCS DPDK ranks as transient systemd services.
  --two-way                    Use one clockwise and one counterclockwise NCCL channel.
  --tune-minutes MINUTES       Keep a dpdk session open for sequential tuning jobs.
EOF
}

for arg in "$@"; do
    if [[ "$arg" == -h || "$arg" == --help ]]; then
        usage
        exit 0
    fi
done
if (( $# < 3 )); then
    usage >&2
    exit 2
fi

backend=$1
case "$backend" in
    control|hardware|software|memfd|dpdk|plugin) ;;
    *)
        printf 'Unknown backend: %s\n' "$backend" >&2
        usage >&2
        exit 2
        ;;
esac
bundle=$(realpath -e -- "$2")
output=$(realpath -m -- "$3")
shift 3
script_dir=$(cd -- "$(dirname -- "$0")" && pwd -P)

if [[ "$backend" == hardware ]]; then
    exec bash "$script_dir/run_spark_nccl_hardware.sh" "$bundle" "$output" "$@"
fi
if [[ "$backend" == dpdk ]]; then
    exec python3 "$script_dir/nccl_ring.py" "$script_dir/spark-ring.example.json" "$output" \
        --dpdk-profile "$bundle/dpdk/profile.json" "$@" --transport dpdk --dpdk-lib-dir "$bundle/dpdk" \
        --binary "$bundle/bin/all_reduce_perf" --lib-dir "$bundle/lib"
fi
case "$backend" in
    software) set -- "$@" --net-name OCSRoceDpdk --net-plugin "$bundle/dpdk/libnccl-net-ocs-verbs.so" ;;
    memfd) set -- "$@" --net-name OCSMemfd --net-plugin "$bundle/dpdk/libnccl-net-ocs-memfd.so" ;;
esac
if [[ "$backend" == software || "$backend" == memfd ]]; then
    set -- --dpdk-profile "$bundle/dpdk/profile.json" "$@"
    backend=plugin
fi
exec python3 "$script_dir/nccl_ring.py" "$script_dir/spark-ring.example.json" \
    "$output/measurements" "$@" --transport "$backend" \
    --binary "$bundle/bin/all_reduce_perf" --lib-dir "$bundle/lib"
