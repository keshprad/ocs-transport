# Spark in-network compute PoC

The initial PoC is a **variable-size FP32 SUM allreduce** called through `ncclAllReduce` and an MSCCL++ custom collective. The example assigns the worker roles to Spark1 and Spark3 and the in-network compute (INC) role to Spark4. Choose the host and network interfaces for each role at launch.

```mermaid
flowchart LR
    A["Spark1 · application rank"] <--> X["Spark2"]
    X <--> B["Spark3 · application rank"]
    A <-->|Collective RoCEv2| S["Spark4 · INC service"]
    B <-->|Collective RoCEv2| S
```

The collective uses the two links adjacent to Spark4. Test direct worker-to-worker traffic when Spark1 and Spark3 have a direct link.

## Implementation layout

Put the INC service, worker client, and MSCCL++ adapter in `rocev2-inc-dpdk/`.

- **INC service.** Run a persistent DPDK process on any Spark with configured DPDK Ethernet ports. The process owns the MCR bindings, reduction table, `READY` and `DONE` handling, and result scheduling. Assign READ and result WRITE roles per queue pair so both can progress in the same service.
- **Worker client.** Run the client on an application host with native `libibverbs` and hardware RC RoCEv2. Select the local RDMA device and INC endpoint at launch. Register host buffers and configure the queue pairs so the NIC can answer READs and accept result WRITEs. On an L40 worker host in the rack design, the ConnectX-6 NIC handles RoCEv2. The MSCCL++ adapter calls the same client and handles CUDA stream ordering and GPU buffer staging. [ConnectX-6 Ethernet adapter](https://networking-docs.nvidia.com/connectx6enhw/introduction)

Reuse the wire codec, reliable connection state, and DPDK I/O helpers from `rocev2-dpdk/`. Build the INC service as a separate executable that links the shared transport code. [RoCEv2 transport](../rocev2-dpdk/README.md)

Keep the transport tests and benchmark archives in `rocev2-dpdk/`. Run the existing tests for shared transport changes and use the archived results as baselines. Put the tests for reduction, broadcast, and the MSCCL++ collective in `rocev2-inc-dpdk/`. [Transport tests](../rocev2-dpdk/README.md#build-and-verify) · [Transport results](../rocev2-dpdk/results/)

## Setup

- Register an MSCCL++ `NativeAlgorithm` for the PoC communicator. Select it for `ncclAllReduce`, validate FP32 SUM in the callback, and have the callback drive the connections to the configured INC service. Point-to-point uses the direct worker-to-worker connection. [MSCCL++ custom collective registration](https://microsoft.github.io/mscclpp/guide/customized-algorithm-with-nccl-api.html)
- Start with one collective group, two ranks, one collective at a time, and registered host buffers. A multicast region (MCR) maps a logical address range to one backing buffer per member. Assign separate ranges to the input and output buffers. Exchange both bindings together over TCP because they share the same members. Each binding includes the worker's address, remote key, and capacity.
- For GPU tensors, use the registered host buffers as staging buffers for the first integrated test. Order input staging and output delivery on the CUDA stream supplied to `ncclAllReduce`.
- Give the INC service separate READ and result WRITE queue pairs to each worker so it can send results while the READs are running. Use one RoCE path MTU across the cluster. Configure the Ethernet MTU on every path to carry the resulting RoCE packets.

The PoC uses out-of-place buffers so the INC service can stream results into the output range while outstanding READs and retries can still access the original input. With full-size host staging, each worker needs one extra registered buffer the size of the tensor. A 1 GiB tensor adds 1 GiB per worker, or 2 GiB across both workers.

## One allreduce

1. **Synchronize inputs.** Each worker sends `READY(seq, count)` after it stages its input. Spark4 checks both counts and the registered buffer capacities, then releases the barrier. The workers hold their inputs stable until completion.
2. **Pull and reduce each shard.** Each worker sends `REDUCE_LOAD(seq, offset, length)` for its assigned shard. Rank 0 owns the extra element for an odd count. Either request can start once the barrier clears and a window is available. Spark4 reserves the window and issues an RDMA READ to each contributor. It pairs the accepted response prefixes by tensor offset and streams the sum to the requesting worker. RC sequence checks prevent retries from contributing twice.
3. **Allgather from the shard owners.** Once both shards reach their owners, Spark4 grants one upload window at a time. The owner WRITEs the reduced bytes from its output buffer into Spark4's inbox. Spark4 forwards the bytes to the other worker and waits for its ACK before granting the next window. This implements the multicast store over RC RoCEv2 on the ring.
4. **Complete.** After allgather delivery is acknowledged, Spark4 sends `DONE(seq)` as a plain WRITE to each worker's polled completion word. The adapter copies the assembled result to the GPU on the caller's CUDA stream.

This is the single-switch version of the two-phase algorithm in Klenk §IV.B. Spark4 serializes windows and uses unicast RC transactions for the logical multicast operations. The fused comparison baseline is commit `f19d9186`. [Klenk et al., §IV.B and Fig. 3](https://dl.acm.org/doi/10.1109/ISCA45697.2020.00085)

## Verification

The shared transport has an RC READ requester with multi-packet responses and retries. The INC service feeds each accepted READ payload into the reducer and sends result WRITEs as contiguous output becomes ready. [RDMA READ support](../rocev2-dpdk/README.md#rdma-read)

Use registered host buffers directly for the component tests. For `ld-reduce`, seed both worker inputs and verify the sum produced by the INC service. For broadcast, seed the result on the INC host and verify both worker output buffers. Use these tests to validate a different Spark in the INC role and an L40 host in the worker role.

Run the end-to-end test through `ncclAllReduce` with the registered MSCCL++ algorithm. Verify that both workers get the correct sum. The service's streaming message indicates that Spark4 queued a reduced packet on its NIC for transmission to the owner while READ responses were pending. The [implementation guide](../rocev2-inc-dpdk/README.md) gives the build and launch commands.

The configured window bounds the READ length. Each READ covers at most the bytes in one output shard, so a single READ for a 1 GiB two-worker tensor covers up to 512 MiB per worker. Bounded windows cap buffering when one worker gets ahead.

## Design goal for multiple racks

Keep the two-worker pull as the first milestone. Design the DPDK service so it can later reduce contributions from local workers or peer Sparks and support both pull and push. Each rack's Spark reaches its local workers through its EPS partition over the fixed attachment. It reaches other Sparks over the EPS uplinks and active inter-rack OCS circuits. Multiple RC queue pairs can share a physical attachment. Configure them for the local workers and the peer Sparks that the collective schedule uses. Worker-to-worker traffic uses its own hardware RoCEv2 connections. [Rack topology](../gpu-rack-topology.excalidraw) · [NVIDIA RC transport](https://networking-docs.nvidia.com/doca/archive/3-6-0/rdma-aware-networks-programming-guide#reliable-connection-rc)

Keep these dependencies explicit in the initial implementation.

- **Peer and region bindings.** Keep the queue pair and packet sequence state with each peer connection. Check that each connection uses the cluster-wide RoCE path MTU. Keep logical ranges and membership with the MCR. Match READ responses by logical byte offset, derived from the READ's starting offset, the peer's packet sequence numbers, and the common path MTU.
- **Reduction state.** Key each active span by group or region, collective sequence, and byte offset. A rack-wide operation also needs to distinguish its stages when they use the same offsets. Derive the expected contributors from the stage's member list. Count each worker once per span in the PoC. When combining rack partials, ensure they cover disjoint rank sets and carry the number of ranks each partial represents. Distinguish a replay from a new partial, including when the same peer sends multiple evictions for one span.
- **Input and result routing.** Feed validated READ responses into the reducer for pull. The future push path feeds incoming reduction WRITEs into the same reducer and routes each address to its assigned owner. Let the collective schedule send a finished span to local output buffers or to a peer Spark as a partial result. Reserve space before issuing pulls and keep the number of active spans bounded. To follow Klenk's push design, let the owner evict a counted partial to a designated endpoint that can finish the reduction. [Klenk et al., §§ IV-B to IV-F](https://dl.acm.org/doi/10.1109/ISCA45697.2020.00085)

The first multi-rack test can pull within two racks, exchange rack partials with plain WRITEs, and return the global result to each rack's workers. If a peer Spark uses RDMA READ to fetch a partial, the source Spark needs a DPDK READ responder and must publish readiness for that span. Verify that the EPS partitions send inter-rack traffic over the configured OCS circuits. Change circuits between collectives after draining affected traffic. Verify that the new paths support the common RoCE path MTU before issuing the next call.
