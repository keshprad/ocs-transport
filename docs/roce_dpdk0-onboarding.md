# `roce_dpdk0` onboarding

`roce_dpdk0` is the lab’s software RDMA device. An application opens it through libibverbs and registers its buffers with `ibv_reg_mr()`. The DPDK worker uses those buffers and handles RoCEv2 packet processing on the ConnectX-7 data port. See [memfd vs. `roce_dpdk0`](memfd-vs-roce_dpdk0.md) for how the two benchmark paths differ.

## 1. Set up the four Sparks

An administrator needs SSH and sudo access. The boot console is needed when a Spark has yet to enroll the signing certificate. The four Sparks shared the same running kernel at verification.

| SSH alias | Hostname | Running kernel |
| --- | --- | --- |
| `spark-01` | `spark-28a3` | `7.0.0-1025-nvidia` |
| `spark-02` | `spark-4ed9` | `7.0.0-1025-nvidia` |
| `spark-03` | `spark-016e` | `7.0.0-1025-nvidia` |
| `spark-04` | `spark-7e64` | `7.0.0-1025-nvidia` |

### Select and stage a signed module bundle

Run the staging and loading commands from an interactive Bash terminal on Spark-04. For the bundle staged on November 28, 2026, select the directory below. If you just [rebuilt the modules](#rebuild-and-sign-after-a-module-change), use the `roce_stage` value from that build. Retain the variables in the same terminal for the load step.

```bash
roce_sparks=(spark-01 spark-02 spark-03 spark-04)
roce_stage=7.0.0-1025-nvidia-20261128
```

The bundle lives under `~/roce-module-setup/` on Spark-04. This copies it to the other Sparks and checks the module release and file checksums on all four. Reuse the command when deploying a new bundle or restaging one. Set `roce_sparks=(spark-04)`, for example, to act on a single host.

```bash
(
  set -euo pipefail
  : "${roce_sparks[0]:?Set the Spark list first}"
  bundle="$HOME/roce-module-setup/${roce_stage:?Select a signed module bundle first}"
  cd "$bundle"
  sha256sum -c SHA256SUMS

  for spark in "${roce_sparks[@]}"; do
    running=$(ssh "$spark" uname -r)
    for module in roce_mr roce_uverbs; do
      vermagic=$(modinfo -F vermagic "./$module.ko")
      if [[ "${vermagic%% *}" != "$running" ]]; then
        printf '%s does not match %s kernel %s\n' "$module" "$spark" "$running" >&2
        exit 1
      fi
    done
    if [[ "$spark" != spark-04 ]]; then
      ssh "$spark" "install -d -m 0700 $(printf '%q' "$bundle")"
      scp roce_mr.ko roce_uverbs.ko roce-module-signing.der SHA256SUMS "$spark:$bundle/"
    fi
    printf '\n%s\n' "$spark"
    ssh "$spark" "cd $(printf '%q' "$bundle") && sha256sum -c SHA256SUMS"
  done
)
```

### Enroll the certificate once per Spark

Use the boot console for initial enrollment, when switching to a certificate the Spark does not already trust, or when its enrollment was cleared. Module rebuilds and kernel upgrades can use the existing enrollment as long as you sign the new modules with the same private key. [Ubuntu Secure Boot key management](https://documentation.ubuntu.com/security/security-features/platform-protections/secure-boot/#machine-owner-keys-mok-management)

On the Spark you’re enrolling, set `roce_stage` to the staged directory name and check whether its public certificate is already enrolled.

```bash
roce_stage=7.0.0-1025-nvidia-20261128
cert="$HOME/roce-module-setup/$roce_stage/roce-module-signing.der"
sudo mokutil --test-key "$cert"
```

If it reports the certificate is already enrolled, proceed to device permissions. For a new enrollment, connect an HDMI display and wired USB keyboard. Import the certificate, set the one-time password when prompted, then reboot.

```bash
sudo mokutil --import "$cert" && sudo reboot
```

At the boot console, press a key if prompted for MOK management. Choose **Enroll MOK → Continue → Yes**, enter the password, then choose **Reboot**. The November 28 certificate subject is `OCS RoCEv2 Spark benchmark 2026-11-28` and its SHA-1 fingerprint is `CC:BC:B5:B1:06:54:5C:83:E5:AC:17:3A:C0:6A:E5:D4:CF:9F:18:BA`. After Ubuntu starts, run the `mokutil --test-key` check again. [Ubuntu Secure Boot enrollment menu](https://documentation.ubuntu.com/security/security-features/platform-protections/secure-boot/#key-management)

### Set device permissions

The managed benchmark runs as the dedicated `ocs-roce-native` account, which was present on all four Sparks. On a rebuilt Spark, create the system group and account if needed.

```bash
getent group ocs-roce-native >/dev/null || sudo groupadd --system ocs-roce-native
getent passwd ocs-roce-native >/dev/null || \
  sudo useradd --system --gid ocs-roce-native --home-dir /nonexistent \
    --no-create-home --shell /usr/sbin/nologin ocs-roce-native
```

Check `/etc/udev/rules.d/99-ocs-roce-native.rules` on each Spark. It was present on Spark-02 and Spark-04 at verification. Where it is missing, install it as follows. The two rules give the group read and write access to `/dev/roce_mr` and the `/dev/infiniband/uverbsN` node for `roce_dpdk0`.

```bash
sudo tee /etc/udev/rules.d/99-ocs-roce-native.rules >/dev/null <<'RULES'
SUBSYSTEM=="misc", KERNEL=="roce_mr", OWNER:="root", GROUP:="ocs-roce-native", MODE:="0660"
SUBSYSTEM=="infiniband_verbs", KERNEL=="uverbs[0-9]*", ATTR{ibdev}=="roce_dpdk0", OWNER:="root", GROUP:="ocs-roce-native", MODE:="0660"
RULES
sudo udevadm control --reload-rules
sudo udevadm trigger --action=change --settle --subsystem-match=misc --sysname-match=roce_mr
sudo udevadm trigger --action=change --settle --subsystem-match=infiniband_verbs --attr-match=ibdev=roce_dpdk0
```

### Load and verify on each Spark

Run this in the Spark-04 terminal after staging the bundle and setting device permissions. Set `roce_module_action=load` for initial setup or after a reboot. To replace modules already loaded, stop the benchmark apps and DPDK workers using `roce_dpdk0` on the selected Sparks, then set `roce_module_action=reload`. The SSH sessions allocate a terminal for sudo prompts. If an operation fails, the loop stops at that Spark.

All four Sparks had `ibv_devinfo`, `rdma`, and the provider in `8c5058a-aggregate` at verification. For a different release, set `ROCE_PROVIDER` to its prefix ending in `libroce_dpdk`, without the `-rdmav34.so` suffix.

```bash
(
  set -euo pipefail
  : "${roce_sparks[0]:?Set the Spark list first}"
  provider=${ROCE_PROVIDER:-/opt/ocs-roce-app-bw/8c5058a-aggregate/provider/libroce_dpdk}
  remote_script=$(cat <<'REMOTE'
set -euo pipefail
cd "$HOME/roce-module-setup/$1"
action=$2
provider=$3
sha256sum -c SHA256SUMS

running=$(uname -r)
for module in roce_mr roce_uverbs; do
  vermagic=$(modinfo -F vermagic "./$module.ko")
  if [[ "${vermagic%% *}" != "$running" ]]; then
    printf '%s does not match kernel %s\n' "$module" "$running" >&2
    exit 1
  fi
done

sudo -v
if [[ "$action" == reload ]]; then
  for module in roce_mr roce_uverbs; do
    refcount="/sys/module/$module/refcnt"
    if [[ -r "$refcount" && $(cat "$refcount") != 0 ]]; then
      printf '%s is still in use\n' "$module" >&2
      exit 1
    fi
  done
  for module in roce_uverbs roce_mr; do
    if [[ -d "/sys/module/$module" ]]; then
      sudo rmmod "$module"
    fi
  done
fi

sudo modprobe ib_uverbs
[[ -d /sys/module/roce_mr ]] || sudo insmod ./roce_mr.ko
[[ -d /sys/module/roce_uverbs ]] || sudo insmod ./roce_uverbs.ko
sudo udevadm settle

rdma dev show roce_dpdk0
sudo -u ocs-roce-native test -r /dev/roce_mr
sudo -u ocs-roce-native test -w /dev/roce_mr
sudo -u ocs-roce-native env RDMAV_DRIVERS="$provider" ibv_devinfo -d roce_dpdk0
REMOTE
  )

  case "${roce_module_action:-load}" in
    load|reload) ;;
    *) printf 'Set roce_module_action to load or reload\n' >&2; exit 1 ;;
  esac
  printf -v remote_command 'bash -c %q _ %q %q %q' "$remote_script" \
    "${roce_stage:?Select a signed module bundle first}" "${roce_module_action:-load}" "$provider"
  for spark in "${roce_sparks[@]}"; do
    printf '\n%s\n' "$spark"
    ssh -t "$spark" "$remote_command"
  done
)
```

The check passes when `ibv_devinfo` opens and reports `roce_dpdk0` as `ocs-roce-native`. The software device’s port can report `PORT_DOWN` during discovery. `rdma link show` checks the physical ConnectX-7 link state, and a transfer verifies the datapath. Use `nvidia-smi` separately to check the GPU driver before GPU-backed workloads.

Repeat the load and discovery checks after a reboot. If the running kernel changed, follow [the recovery steps](#5-after-a-reboot-or-kernel-upgrade) first.

### Rebuild and sign after a module change

Build on Spark-04 from the `rocev2-dpdk` checkout that contains your changes. The command uses the headers and compiler for `7.0.0-1025-nvidia`. For a different kernel release, set `ROCE_KERNEL_RELEASE` and use the matching headers and compiler by setting `ROCE_KERNEL_CC`. Set `ROCE_SOURCE` if your changes are in another checkout. [Linux external module build documentation](https://docs.kernel.org/kbuild/modules.html)

On Spark-04, `ROCE_SIGNING_DIR` defaults to `/home/rkp64/.local/share/ocs-roce/module-signing/spark-benchmark-20261128.Zalsa3CR`. It contains `signing-key.pem` and the corresponding public `roce-module-signing.der`. Keep the private key on Spark-04. Every rebuild gets a fresh signature and a new bundle directory, so the previous bundle remains available. [Linux kernel module signing](https://docs.kernel.org/admin-guide/module-signing.html#manually-signing-modules)

```bash
roce_sparks=(spark-01 spark-02 spark-03 spark-04)
roce_stage=$(
  set -euo pipefail
  release=${ROCE_KERNEL_RELEASE:-7.0.0-1025-nvidia}
  compiler=${ROCE_KERNEL_CC:-aarch64-linux-gnu-gcc-13}
  source=${ROCE_SOURCE:-$HOME/.codex/worktrees/rocev2-dpdk/ocs-transport-live/rocev2-dpdk}
  signing=${ROCE_SIGNING_DIR:-$HOME/.local/share/ocs-roce/module-signing/spark-benchmark-20261128.Zalsa3CR}
  headers="/lib/modules/$release/build"
  build=$(mktemp -d /tmp/ocs-roce-build.XXXXXXXX)

  rsync -a --include='*/' --include='Makefile' --include='Kbuild' \
    --exclude='*.mod.c' --include='*.c' --include='*.h' --exclude='*' \
    "$source/kernel/" "$build/" >&2
  make -C "$headers" M="$build" CC="$compiler" modules >&2

  for module in roce_mr.ko roce_uverbs.ko; do
    "$headers/scripts/sign-file" sha256 "$signing/signing-key.pem" \
      "$signing/roce-module-signing.der" "$build/$module" >&2
    modinfo -F signer "$build/$module" >&2
  done

  install -d -m 0700 "$HOME/roce-module-setup"
  bundle=$(mktemp -d "$HOME/roce-module-setup/$release-rebuild.XXXXXXXX")
  cp "$build/"{roce_mr.ko,roce_uverbs.ko} "$signing/roce-module-signing.der" "$bundle/"
  cd "$bundle"
  sha256sum roce_mr.ko roce_uverbs.ko roce-module-signing.der > SHA256SUMS
  printf '%s\n' "${bundle##*/}"
)
printf 'New bundle: %s\n' "${roce_stage:?Build or signing failed}"
```

Keep `roce_stage` set to the new bundle and run the second code block in [Select and stage a signed module bundle](#select-and-stage-a-signed-module-bundle). If you used a certificate the Sparks already trust, you can reload during the current boot. Otherwise, [enroll the certificate](#enroll-the-certificate-once-per-spark) on the affected Sparks first.

Stop any apps and workers using the device. In the Spark-04 terminal, set the action below, then run [load and verify](#load-and-verify-on-each-spark) on all four Sparks. If the change alters the kernel-to-userspace interface, use a matching provider and worker build for verification.

```bash
roce_module_action=reload
```

## 2. Give another user access

On each Spark the person will use, an administrator can grant an existing login access to the two device nodes. If that host needs the paired benchmark installer from section 3, run the installer first. The current installer requires the `ocs-roce-native` group to have zero supplementary members. On future installs, coordinate temporarily removing those memberships and restoring them afterward.

```bash
sudo usermod -aG ocs-roce-native USERNAME
```

Replace `USERNAME` and have the person start a fresh SSH login. They can verify access under their own login.

```bash
id -nG
test -r /dev/roce_mr && test -w /dev/roce_mr
RDMAV_DRIVERS=/opt/ocs-roce-app-bw/8c5058a-aggregate/provider/libroce_dpdk \
  ibv_devinfo -d roce_dpdk0
```

Group membership grants device access. The worker checks the app’s UID when accepting local connections and registrations, so someone running an app under their login needs a worker under the same login. The managed benchmark runs both processes as `ocs-roce-native`. The runner uses separately delegated permissions to start its services.

## 3. Run the paired native-verbs benchmark

The paired runner uses Spark-04 as controller and TX endpoint, and Spark-02 as RX. Run it from the `rocev2-dpdk` source checkout on Spark-04 with the benchmark operator login. The staged installer delegates the required service and journal commands to `rkp64`. Have both hosts idle and complete the device checks first.

The staged `c5c8dd9` bundle contains the app, worker, provider, patched DPDK runtime, service definitions, and `APP_SHA256SUMS`. If the temporary bundle is gone, set `REVISION` and `PINNED_INPUTS` to the approved build. The input directory contains `spark-02` and `spark-04`, each with `SHA256SUMS`. Run `ROCE_BENCH_BUNDLE=$(python3 tests/stage_spark_app_bandwidth.py "$REVISION" --inputs "$PINNED_INPUTS")` and set `ROCE_BENCH_REVISION=$REVISION` in the same shell. If the matching services are already installed, set the variables and skip the copy and install commands.

```bash
bench_bundle=${ROCE_BENCH_BUNDLE:-/tmp/ocs-roce-app-bw-hv2fotnp}
bench_revision=${ROCE_BENCH_REVISION:-c5c8dd9}
bench_destination=/opt/ocs-roce-app-bw/$bench_revision

test -r "$bench_bundle/APP_SHA256SUMS" &&
  ssh spark-02 'install -d -m 0700 "$HOME/roce-app-bw-staging"' &&
  scp -r "$bench_bundle/spark-02/"* spark-02:roce-app-bw-staging/ &&
  ssh -t spark-02 'sudo /bin/bash "$HOME/roce-app-bw-staging/install.sh"' &&
  sudo /bin/bash "$bench_bundle/spark-04/install.sh"
```

Run the short scatter/gather test first. It exercises registration, `ibv_post_send()`, and `ibv_poll_cq()`. Then run the four-worker bandwidth profile. Select the Ethernet MTU configured on the reserved link.

```bash
python3 tests/check_spark_bandwidth.py --app-bench mr-gather --profile short \
  --mtu 1500 --samples 1 --destination "$bench_destination" \
  --app-bundle "$bench_bundle"

python3 tests/check_spark_bandwidth.py --app-bench mr-gather --profile multi-4 \
  --mtu 1500 --samples 3 --destination "$bench_destination" \
  --app-bundle "$bench_bundle"
```

Save `results.json` and the endpoint logs from the printed `Benchmark output` directory. The bandwidth run reports `median_payload_gbps` for TX and RX, and each trial records `elapsed_ns` for the measured datapath interval. The runner checks application WRITE completions and verifies the received payload. When recording completion or registration latency, label the interval explicitly.

The three-Spark full-duplex ring runner, `tests/check_spark_peer_ring.py`, currently fixes the mode to `memfd-gather` on Spark-01, Spark-02, and Spark-04. A matched `roce_dpdk0` ring run still needs a native ring profile.

## 4. Start a worker under your own login

Use an idle, reserved test link and a matching installed release on both endpoints. This example uses the paired `c5c8dd9` installation from section 3 and assumes an Ethernet MTU of at least 1500. For a different pair, have the administrator provision the matching worker, app, provider, and DPDK runtime on both hosts. Use that link’s IPs, PCI addresses, and a reserved CPU and TCP port.

Open a shell as the application user on each endpoint. On Spark-02 set `role=rx`, `data_ip=10.61.0.1`, and `pci=0000:01:00.1`. On Spark-04 set `role=tx`, `data_ip=10.61.0.2`, and `pci=0000:01:00.0`. Set `control_ip` on both to an IP on Spark-02 that Spark-04 can reach over the trusted lab network.

Run the following on both hosts. `sudo systemd-run` requires administrator permission. It starts the worker as your login UID with the NIC capabilities. The two sockets live in a directory owned by your login.

```bash
release=/opt/ocs-roce-app-bw/c5c8dd9
run_dir=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/roce-user.XXXXXX")
unit=${run_dir##*/}
port=29030
tx_opts=()
if [[ "$role" == tx ]]; then
  tx_opts=(--verbs-queues --scatter-gather --app-post-batch 1)
fi

sudo systemd-run --unit="$unit" --uid="$(id -un)" \
  -p 'CapabilityBoundingSet=CAP_NET_RAW CAP_NET_ADMIN' \
  -p 'AmbientCapabilities=CAP_NET_RAW CAP_NET_ADMIN' \
  -p NoNewPrivileges=yes -p LimitMEMLOCK=20G -p RuntimeMaxSec=120 \
  --setenv="LD_LIBRARY_PATH=$release/lib" --setenv="XDG_RUNTIME_DIR=$run_dir" \
  "$release/roce_write" -l 5 --iova-mode=va --no-huge --no-telemetry \
  --file-prefix="$unit" -d "$release/lib/librte_mempool_ring.so.24" \
  -d "$release/lib/librte_net_mlx5.so.24" -a "$pci,max_dump_files_num=1" -- \
  "$role" 1024 "$control_ip" "$port" "$data_ip" 1024 "$pci" \
  --writes 4 --app-socket "$run_dir/app.sock" --mr-socket "$run_dir/mr.sock" \
  "${tx_opts[@]}"
```

Check `sudo journalctl -u "$unit" -n 20 --no-pager` for `application listener ready`. Start the app on RX, then promptly start it on TX. Use the same shell that set up the local worker. For larger buffers, check the app’s locked-memory limit with `ulimit -l`.

```bash
LD_LIBRARY_PATH="$release/lib" RDMAV_DRIVERS="$release/provider/libroce_dpdk" \
  ROCE_DPDK_MR_SOCKET="$run_dir/mr.sock" ROCE_DPDK_MR_REQUIRE_NETLINK=1 \
  "$release/roce_app_write" "$run_dir/app.sock"
```

Check that both apps exit successfully and the receiver verifies the data. If the run stalls, inspect each worker journal and stop the transient units with `sudo systemctl stop "$unit"`. Remove each private run directory after its worker and app exit.

## 5. After a reboot or kernel upgrade

1. Run `uname -r` on the affected Spark. After an ordinary reboot, select the matching bundle, set `roce_module_action=load`, and repeat [load and verify](#load-and-verify-on-each-spark). After an upgrade, [build, sign, and stage](#rebuild-and-sign-after-a-module-change) a pair for the new kernel if a matching bundle is unavailable. The udev rules and MOK enrollment persist. Reuse the enrolled signing key when signing the new pair.
2. Run `rdma link show` and look for `ACTIVE` and `LINK_UP` on the ConnectX-7 port the run uses. Run `ibv_devinfo -d roce_dpdk0` with the release provider under the app’s UID, as shown in sections 1 and 2. Discovery confirms device access. Use the short transfer in section 3 or the worker example in section 4 to check registration, data transfer, and completions on the selected pair.
3. If the workload uses GPU memory or CUDA, run `nvidia-smi` before launching it. The host-memory DPDK benchmark uses the CPU and ConnectX-7. The physical links can remain active while the GPU driver is unavailable.

### `nvidia-smi` fails and `modinfo` cannot find `nvidia`

Spark-01 reported this after booting `7.0.0-1025-nvidia`. It means the running kernel cannot find the GPU module in its module tree. Find which open NVIDIA driver branch and flavor the host has installed, then check for the signed module package for that exact kernel.

```bash
kver=$(uname -r)
modinfo -k "$kver" -F filename nvidia
dpkg-query -W -f='${db:Status-Abbrev} ${Package} ${Version}\n' 'nvidia-driver-*' | awk '$1 == "ii"'
apt-cache search --names-only '^linux-modules-nvidia-.*-open-' | grep -F -- "-$kver "
```

For example, if the installed driver is `nvidia-driver-580-open`, check the `580-open` package and preview the install. Use the corresponding package flavor if the host has a different open driver installed.

```bash
gpu_modules=linux-modules-nvidia-580-open-$kver
apt-cache policy "$gpu_modules"
apt-get -s install "$gpu_modules"
```

Review the preview for driver updates and any proposed removal of GPU modules for older kernels you may want to boot. Once you have confirmed the package plan, install the signed modules, refresh the initramfs for the running kernel, and check that the signer is present. [NVIDIA’s signed GPU driver repair procedure](https://docs.nvidia.com/dgx/dgx-spark/boot-repair.html#scenario-3-install-signed-nvidia-driver-packages)

```bash
sudo apt-get install "$gpu_modules" &&
  sudo update-initramfs -u -k "$kver" &&
  modinfo -k "$kver" -F signer nvidia
```

Once `modinfo` prints the signer, schedule the reboot. After reboot, confirm `uname -r` and `nvidia-smi`, then repeat RoCE device discovery.

If the module exists and `nvidia-smi` still fails, check the current boot log for signature rejection, an API version mismatch, or an initialization error.

```bash
lsmod | grep '^nvidia'
sudo journalctl -k -b --no-pager -g 'NVRM|Lockdown|Key was rejected|nvidia([_-][[:alnum:]_]+)?:' -n 40
```
