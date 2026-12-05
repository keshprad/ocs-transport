# Spark in-network compute PoC

The PoC provides standalone **FP32 `ld-reduce` and broadcast** operations. The example assigns the worker roles to Spark1 and Spark3 and the in-network compute (INC) role to Spark4. Choose the host and network interfaces for each role at launch. Either worker can be the root.

```mermaid
flowchart LR
    A["Spark1 · application rank"] <--> X["Spark2"]
    X <--> B["Spark3 · application rank"]
    A <-->|Collective RoCEv2| S["Spark4 · INC service"]
    B <-->|Collective RoCEv2| S
```

The collective uses the two links adjacent to Spark4. Test direct worker-to-worker traffic when Spark1 and Spark3 have a direct link.

## Implementation layout

- **INC service.** [`rocev2-inc-dpdk/service/`](../rocev2-inc-dpdk/service/) builds `inc_service`. Run it on any Spark with configured DPDK Ethernet ports. The process owns the MCR bindings, reduction state, `READY` and `DONE` handling, and result scheduling. Assign READ and WRITE roles per queue pair so both can progress in the same service.
- **Application side.** [`rocev2-inc-dpdk/application/`](../rocev2-inc-dpdk/application/) contains the native `libibverbs` client and the MSCCL++ adapter. Select the local RDMA device and INC endpoint at launch. The client registers host buffers so the NIC can answer READs and accept WRITEs. On an L40 worker host in the rack design, the ConnectX-6 NIC handles RoCEv2. The adapter stages GPU buffers on the caller's CUDA stream. [ConnectX-6 Ethernet adapter](https://networking-docs.nvidia.com/connectx6enhw/introduction)
- **Shared protocol.** [`rocev2-inc-dpdk/protocol/`](../rocev2-inc-dpdk/protocol/) contains TCP bootstrap and the group, READY, and DONE wire definitions used by both builds.

Reuse the wire codec, reliable connection state, and DPDK I/O helpers from `rocev2-dpdk/`. Build the INC service as a separate executable that links the shared transport code. [RoCEv2 transport](../rocev2-dpdk/README.md)

The service directory contains the INC packet tests. The application directory contains the native verbs and MSCCL++ smoke tests. Transport tests and benchmark archives live in `rocev2-dpdk/`. [Transport tests](../rocev2-dpdk/README.md#build-and-verify) · [Transport results](../rocev2-dpdk/results/)

## Setup

- The application defines each communicator. A group registers its ID, rank count, and rank-local buffers and QPs over TCP. The adapter uses the application's existing NCCL or MSCCL++ bootstrap ID for group registration. A multicast region (MCR) maps a logical address range to one backing buffer per member. The service allocates separate ranges for inputs and outputs.
- The service hosts multiple groups and runs one collective at a time. It queues a group once all its members submit matching READY messages and shares scratch space across operations. The service has no application rank.
- Give the INC service separate READ and result WRITE queue pairs to each worker so it can send results while the READs are running. Use one RoCE path MTU across the cluster. Configure the Ethernet MTU on every path to carry the resulting RoCE packets.

Separate input and output buffers let the INC service stream results while outstanding READs and retries can still access the original input. Each worker allocates two full-size registered buffers. A 1 GiB tensor uses 2 GiB of host staging per worker.

## One operation

1. **Synchronize inputs.** The workers send `READY(seq, op, count, root)` after they prepare their buffers. Spark4 checks that all members agree and the buffers cover the requested range.
2. **Pull and deliver a window.** For `ld-reduce`, Spark4 reads every input, matches the accepted response prefixes by tensor offset, and streams the sum to the root. For broadcast, Spark4 reads the root's input and streams the bytes to every output buffer. Both paths use the MCR to resolve logical offsets to worker addresses, remote keys, and QPs.
3. **Complete.** Spark4 waits for the result acknowledgments before reusing the 1 MiB window. It sends `DONE(seq)` to every member after the last window. The MSCCL++ adapter copies the result back to the GPU on the ranks that receive it.

## Verification

The shared transport has an RC READ requester with multi-packet responses and retries. The INC service feeds each accepted READ payload into the reducer and sends result WRITEs as contiguous output becomes ready. [RDMA READ support](../rocev2-dpdk/README.md#rdma-read)

For `ld-reduce`, verify the sum at the root and the sentinel at the other worker. For broadcast, verify that both outputs equal the root's input. Run both tests with native verbs and with the MSCCL++ adapter. The NCCL smoke test calls `ncclCommInitRank`, `ncclReduce`, and `ncclBroadcast` with stock MSCCL++ and one INC preload library. Run both call orders and check the service logs to confirm offload on the same communicator. [Implementation guide](../rocev2-inc-dpdk/README.md)

The 1 MiB window bounds each READ. For an N-rank reduction, the service reserves N input windows and one result window. A broadcast uses one shared window.

## Design goal for multiple racks

Each group currently uses one INC Spark. Keep the rank-to-Spark assignment independent of communicator membership so an operation can later combine local workers and peer Sparks. Each rack's Spark reaches its workers through its EPS partition over the fixed attachment. It reaches peer Sparks over the EPS uplinks and active inter-rack OCS circuits. Multiple RC queue pairs can share a physical attachment. Worker-to-worker traffic uses its own hardware RoCEv2 connections. [Rack topology](../gpu-rack-topology.excalidraw) · [NVIDIA RC transport](https://networking-docs.nvidia.com/doca/archive/3-6-0/rdma-aware-networks-programming-guide#reliable-connection-rc)

Keep these dependencies explicit in the initial implementation.

- **Peer and region bindings.** Keep the queue pair and packet sequence state with each peer connection. Check that each connection uses the cluster-wide RoCE path MTU. Keep logical ranges and membership with the MCR. Match READ responses by logical byte offset, derived from the READ's starting offset, the peer's packet sequence numbers, and the common path MTU.
- **Reduction state.** Key each active span by group or region, collective sequence, and byte offset. A rack-wide operation also needs to distinguish its stages when they use the same offsets. Derive the expected contributors from the stage's member list. Count each worker once per span in the PoC. When combining rack partials, ensure they cover disjoint rank sets and carry the number of ranks each partial represents. Distinguish a replay from a new partial, including when the same peer sends multiple evictions for one span.
- **Input and result routing.** Feed validated READ responses into the reducer for pull. The future push path feeds incoming reduction WRITEs into the same reducer and routes each address to its assigned owner. Let the collective schedule send a finished span to local output buffers or to a peer Spark as a partial result. Reserve space before issuing pulls and keep the number of active spans bounded. To follow Klenk's push design, let the owner evict a counted partial to a designated endpoint that can finish the reduction. [Klenk et al., §§ IV-B to IV-F](https://dl.acm.org/doi/10.1109/ISCA45697.2020.00085)

The first multi-rack test can pull within two racks, exchange rack partials with plain WRITEs, and return the global result to each rack's workers. If a peer Spark uses RDMA READ to fetch a partial, the source Spark needs a DPDK READ responder and must publish readiness for that span. Verify that the EPS partitions send inter-rack traffic over the configured OCS circuits. Change circuits between collectives after draining affected traffic. Verify that the new paths support the common RoCE path MTU before issuing the next call.
