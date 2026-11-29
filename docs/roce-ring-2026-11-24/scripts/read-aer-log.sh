#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
if [[ $(hostname -s) != spark-28a3 ]]; then
    printf 'Run on spark-01 (spark-28a3).\n' >&2
    exit 1
fi
sudo -v
sudo journalctl -k -b --no-pager -o short-iso |
    awk 'BEGIN {IGNORECASE=1}
         /pcieport (0000|0002):00:00\.0/ && /AER|DPC|SDES|Surprise|link|firmware/ {print; next}
         /mlx5_core (0000|0002):01:00\.[01]/ && /pci|power|health|fatal|recover|reset|link/ {print; next}
         /arm-smmu.*fault|\[Hardware Error\]|BERT:|NETDEV WATCHDOG/ {print}' |
    tee "$root/spark-28a3-aer.log"
