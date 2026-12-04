# RoCEv2 DPDK in-network compute PoC

Two native verbs workers use a DPDK service as a virtual switch for two independent FP32 operations. Both workers send `READY(seq, count, root)` after staging their inputs and preparing their output buffers. The service starts the selected operation once both requests agree.

- **`ld-reduce`.** The service READs both registered inputs, sums matching spans, and streams the result to the root's output.
- **`broadcast`.** The service READs the root's registered input and streams the same bytes into both workers' outputs.

The service works in windows. It waits for the result WRITE acknowledgments before reusing the scratch buffers, then writes `DONE(seq)` to both workers after the final window.

Spark4 creates separate input and output multicast regions (MCRs) at bootstrap. Each entry records its ID, logical start address, size, target ranks, and expected pull responses. Each range fits the smallest registered buffer for that range. Spark4 resolves a logical address and target rank to its registered address, remote key, and QP before sending a data READ or WRITE. The input MCR expects two responses. The output MCR is used for WRITEs, whose acknowledgments are tracked by their QPs.

## Build and verify

```sh
make -C rocev2-inc-dpdk check
make -C rocev2-inc-dpdk all
```

`check` builds with a C compiler and tests both operations with the shared RC requester, responder, and wire codec. It verifies either root, streaming before the final READ response, packet and ACK loss, PSN wraparound, and short and partial final windows. To build the service and the hardware component worker, make `libdpdk` and `libibverbs` available through `pkg-config`.

## Run the hardware component tests

Choose two DPDK data ports on the INC host or use one port that reaches both workers. Select a native RoCEv2 IPv4 GID on each worker. Each worker's data interface must be able to resolve the service data IP on its link for verbs QP setup. The service uses the workers' Ethernet addresses from bootstrap. Use an existing Ethernet MTU large enough for the chosen common RoCE path MTU and allow sufficient locked memory for the registered buffers. The control IP is reachable over the management network. Use a trusted lab network for the TCP bootstrap.

Run these commands from `rocev2-inc-dpdk/`. Set every variable for the host running the command. `RANK0_PORT` and `RANK1_PORT` are DPDK port IDs from probing the selected PCI devices. When both ranks share a port, pass its PCI address once. `COUNT` is in FP32 elements. A count of 262147 and a 1 MiB window cover multiple windows and a partial final packet.

```sh
# INC host
MODE=ld-reduce
./build/inc_service -l "$CORE" -a "$PCI0" -a "$PCI1" --no-huge --file-prefix=spark-inc -- \
  "$MODE" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 1048576 \
  "$RANK0_PORT" "$INC_DATA_IP0" "$RANK1_PORT" "$INC_DATA_IP1"
```

```sh
# Each worker, with RANK set to 0 or 1 and the same ROOT on both
MODE=ld-reduce
./build/inc_component_worker "$MODE" "$RANK" "$ROOT" "$VERBS_DEVICE" "$VERBS_PORT" "$GID_INDEX" \
  "$WORKER_DATA_IP" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 262147 2
```

For `ld-reduce`, the root checks the sum and the other rank checks its output sentinel. Repeat the commands with `MODE=broadcast` to check that both workers receive the root's input. The service exits after both workers disconnect. Restart it between modes and use matching worker and service binaries for bootstrap protocol v3.

The [four-Spark hardware runs](../rocev2-dpdk/results/ring/2026-11-30/full-duplex-four-spark-hardware/results.json) used these links at RoCE PMTU 1024. Provision the corresponding test addresses and confirm the live GID indices before launch.

| PoC rank | Worker interface and address | Spark4 interface and address | Spark4 PCI device |
| --- | --- | --- | --- |
| 0 | Spark1 `enp1s0f0np0`, `198.18.125.18/30` | `enP2p1s0f1np1`, `198.18.125.17/30` | `0002:01:00.1` |
| 1 | Spark3 `enP2p1s0f1np1`, `198.18.125.37/30` | `enp1s0f0np0`, `198.18.125.38/30` | `0000:01:00.0` |

## Run the MSCCL++ primitive tests

Build MSCCL++ with its CUDA and NCCL interfaces and make its shared libraries available at runtime. The adapter builds against MSCCL++ revision `2204e65434af1ed5f2a628c213e9bc471bb61800`. Build the smoke program on the worker machines with CUDA and MPI installed.

```sh
make -C rocev2-inc-dpdk mscclpp MSCCLPP_PREFIX="$MSCCLPP_PREFIX"
export LD_LIBRARY_PATH="$MSCCLPP_PREFIX/lib:${LD_LIBRARY_PATH:-}"
```

Start the service with `MODE=ld-reduce` and launch the test with the same mode and root on both ranks. The test invokes the custom MSCCL++ `NativeAlgorithm` directly for `ld-reduce`. The pinned NCCL interface delegates `ncclReduce` to its fallback library.

```sh
mpirun -x LD_LIBRARY_PATH \
  -np 1 --host "$WORKER0" /path/to/inc_mscclpp_smoke "$MODE" "$ROOT" "$VERBS0" "$PORT0" "$GID0" "$DATA0" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 262147 2 \
  : -np 1 --host "$WORKER1" /path/to/inc_mscclpp_smoke "$MODE" "$ROOT" "$VERBS1" "$PORT1" "$GID1" "$DATA1" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 262147 2
```

Verify that both ranks pass and the service reports two completed `ld-reduce` operations. Restart the service with `MODE=broadcast` and rerun the MPI command with that mode. The broadcast test registers the custom algorithm before `ncclCommInitRank` and calls `ncclBroadcast`. Verify that both ranks pass and the service reports two completed broadcasts. The adapter stages GPU data through registered host memory on the caller's stream. Run these tests outside CUDA Graph capture.

See [the PoC design](../docs/spark-inc-poc.md) for the multi-rack design goal.
