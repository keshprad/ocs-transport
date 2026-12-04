# RoCEv2 DPDK in-network compute PoC

Two native verbs workers use a DPDK service as a virtual switch for the pull allreduce in Klenk §IV.B. After an input-ready barrier, each worker requests its own shard with `REDUCE_LOAD`. The service reads the shard from both inputs, reduces it, and streams the result to its owner. The owners then upload their reduced bytes in a separate allgather. The service forwards each upload to the other worker and writes `DONE` after both outputs are complete.

Spark4 creates separate input and output multicast regions (MCRs) at bootstrap. Each entry records its ID, logical start address, size, target ranks, and expected pull responses. Each range fits the smallest registered buffer for that range. Spark4 resolves a logical address and target rank to its registered address, remote key, and QP before sending a data READ or WRITE. The input MCR expects two responses. The output MCR is used for WRITEs, whose acknowledgments are tracked by their QPs.

The service uses ordinary RC RoCEv2 READs and WRITEs to implement the logical reduction load and multicast store. It serializes shard windows and grants each upload only after it can reuse the scratch buffer. Compare with commit `f19d9186` for the earlier fused delivery baseline.

## Build and verify

```sh
make -C rocev2-inc-dpdk check
make -C rocev2-inc-dpdk all
```

`check` builds with a C compiler and runs standalone `ld-reduce`, broadcast, and two-phase allreduce tests with the shared RC requester, responder, and wire codec. The allreduce test checks owner-only output before allgather and verifies that forwarding uses the bytes the owner uploads. It covers packet and ACK loss, PSN wraparound, an uneven split, and a one-element input. To build the service and the hardware component worker, make `libdpdk` and `libibverbs` available through `pkg-config`.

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
# Each worker, with RANK set to 0 or 1
MODE=ld-reduce
./build/inc_component_worker "$MODE" "$RANK" "$VERBS_DEVICE" "$VERBS_PORT" "$GID_INDEX" \
  "$WORKER_DATA_IP" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 262147 2
```

For `ld-reduce`, the service checks the reduced data after the READs and each worker checks that its output remains at the sentinel value. Repeat the commands with `MODE=broadcast` to check that both workers receive the pattern seeded by the service. The service handles repeated operations for the same two ranks and exits once both workers disconnect. Restart it between modes.

The [four-Spark hardware runs](../rocev2-dpdk/results/ring/2026-11-30/full-duplex-four-spark-hardware/results.json) used these links at RoCE PMTU 1024. Provision the corresponding test addresses and confirm the live GID indices before launch.

| PoC rank | Worker interface and address | Spark4 interface and address | Spark4 PCI device |
| --- | --- | --- | --- |
| 0 | Spark1 `enp1s0f0np0`, `198.18.125.18/30` | `enP2p1s0f1np1`, `198.18.125.17/30` | `0002:01:00.1` |
| 1 | Spark3 `enP2p1s0f1np1`, `198.18.125.37/30` | `enp1s0f0np0`, `198.18.125.38/30` | `0000:01:00.0` |

## Run `ncclAllReduce` through MSCCL++

Build MSCCL++ with its CUDA and NCCL interfaces and make its shared libraries available at runtime. The adapter builds against MSCCL++ revision `2204e65434af1ed5f2a628c213e9bc471bb61800`. Build the smoke program on the worker machines with CUDA and MPI installed.

```sh
make -C rocev2-inc-dpdk mscclpp MSCCLPP_PREFIX="$MSCCLPP_PREFIX"
export LD_LIBRARY_PATH="$MSCCLPP_PREFIX/lib:${LD_LIBRARY_PATH:-}"
```

Start the service with `MODE=allreduce`. Use matching worker and service binaries for bootstrap protocol v2. Launch `inc_nccl_smoke` with two MPI ranks, one per worker host. Pass the local device, port, GID, and data IP to each rank. When the workers use different settings, give each rank its own argument list.

```sh
mpirun -x LD_LIBRARY_PATH \
  -np 1 --host "$WORKER0" /path/to/inc_nccl_smoke "$VERBS0" "$PORT0" "$GID0" "$DATA0" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 524291 2 \
  : -np 1 --host "$WORKER1" /path/to/inc_nccl_smoke "$VERBS1" "$PORT1" "$GID1" "$DATA1" "$CONTROL_IP" "$TCP_PORT" "$PMTU" 524291 2
```

Verify that both workers report the correct result and the service reports two completed collectives. With a multi-packet window, look for the service's streaming message.

Applications register `inc_register_mscclpp` before creating the PoC communicator, then call `ncclAllReduce` with distinct FP32 input and output GPU buffers and `ncclSum`. The selector targets a dedicated process per rank with one two-host communicator. The adapter stages both directions on the caller's stream and waits for completion on the calling thread. Run outside CUDA Graph capture. Each worker allocates two full-size host staging buffers. The INC host uses three scratch buffers of `WINDOW_BYTES` each while allreduce is running.

See [the PoC design](../docs/spark-inc-poc.md) for the multi-rack design goal.
