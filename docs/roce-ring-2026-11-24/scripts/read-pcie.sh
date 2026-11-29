#!/usr/bin/env bash
set -u
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
host=$(hostname -s)
sudo -v || exit 1

{
    printf '%s\n' "$host"
    for bdf in 0000:00:00.0 0000:01:00.1 0002:00:00.0 0002:01:00.1; do
        printf '\nPCIe %s\n' "$bdf"
        sudo /usr/bin/lspci -Dvv -s "$bdf" |
            awk '/DevCtl:|DevCtl2:|MaxPayload|MaxReadReq|LnkCap:|LnkSta:|LnkCtl:|LnkCtl2:|CESta:|UESta:/'
    done

    for bdf in 0000:01:00.1 0002:01:00.1; do
        printf '\nNIC configuration %s\n' "$bdf"
        sudo /usr/bin/mstconfig -d "$bdf" -e q 2>&1 |
            awk '/Current|Next Boot|Default|FW Version|MAX_ACC_OUT_READ|ADVANCED_PCI_SETTINGS|PCI_WR_ORDERING|PCI_MAX|PCIE|ROCE|[Ee]rror|[Ff]ailed|-E-/'
    done
} | tee "$root/$host-pcie.txt"
