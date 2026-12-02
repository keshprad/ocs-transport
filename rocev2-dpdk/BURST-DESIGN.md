# BURST, DPDK, and hardware RoCEv2

`rocev2-dpdk` copies the payload once on each host. BURST removes the
transmit copy and can offload its receive copy to Intel DSA. Native hardware
RoCEv2 reads from and writes to the application buffers directly.

## Where the payload goes

Each diagram follows a plain host-memory RDMA WRITE from a sender to a receiver
running the same implementation. The application buffers and DPDK packet
buffers shown here live in host RAM and are accessible from userspace. A CPU
copy moves bytes between two host buffers. NIC DMA moves bytes between host
memory and the NIC. The diagrams focus on the forward path and show BURST's
separate header read alongside the payload.

### `rocev2-dpdk`

```mermaid
flowchart LR
    subgraph TX[Sender]
        A[Application source] -->|CPU memcpy| B[DPDK TX mbuf]
        B -->|NIC DMA read| C[Ethernet NIC]
    end
    subgraph RX[Receiver]
        D[Ethernet NIC] -->|NIC DMA write| E[DPDK RX mbuf]
        E -->|CPU memcpy| F[Application destination]
    end
    C -->|RoCEv2 over Ethernet| D
```

`roce_write` allocates the application buffer and creates a separate DPDK
packet pool. Both are accessible to the worker threads in that process. On
TX, the wire encoder copies each segment into an mbuf with its headers and
computes the invariant CRC (iCRC). The Ethernet driver sends that packet.
On RX, the worker polls the Ethernet queue, decodes the packet, and passes it
to the Reliable Connected (RC) responder. The responder checks the packet
sequence and, on the first packet, the remote key and address range. It
then copies the accepted payload to the destination buffer before returning
an ACK when requested. [Endpoint](src/roce_write.c), [wire encoder](src/roce_wire.c), [RC responder](src/roce_rc.c)

### BURST

```mermaid
flowchart LR
    subgraph TX[Sender]
        A[Mapped application source] -->|NIC DMA read of payload| C[Ethernet NIC]
        H[BURST header buffer] -->|NIC DMA read of headers| C
    end
    subgraph RX[Receiver]
        D[Ethernet NIC] -->|NIC DMA write| E[DPDK RX mbuf]
        E -->|CPU copy or Intel DSA copy| F[Mapped application destination]
    end
    C -->|RoCEv2 over Ethernet| D
```

BURST supplies the Ethernet NIC with separate descriptors for the headers and
payload using DPDK scatter/gather. The payload stays in the application buffer
until the NIC reads it. The receiver's Ethernet queue still deposits packets in
its RX pool. Once BURST has determined where the payload belongs, the CPU or
Intel Data Streaming Accelerator (DSA) moves it into the application buffer.
On the receiving host, DSA runs that memory-to-memory copy asynchronously,
saving CPU work. [BURST §4.4, Figures 7–8](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=8)

### Native hardware RoCEv2

```mermaid
flowchart LR
    subgraph TX[Sender]
        A[Registered application source] -->|NIC DMA read| C[RDMA NIC]
    end
    subgraph RX[Receiver]
        D[RDMA NIC] -->|NIC DMA write| F[Registered application destination]
    end
    C -->|RoCEv2 over Ethernet| D
```

For a non-inline WRITE, the sender posts a verbs work request with a local
buffer and key plus the remote address and key. The RDMA NIC (RNIC) reads the
source buffer and handles segmentation and transport. The receiving RNIC
validates access to the destination memory region (MR), uses the address and
offset to place the data there, and handles the transport ACK. The receiver
application sets up the region in advance and can read the data from the
destination buffer after the transfer is synchronized. [NVIDIA RDMA Aware Networks Programming User Manual, §§3.3.4 and 3.4](https://docs.nvidia.com/rdma-aware-networks-programming-user-manual-1-7.pdf), [native test peer](src/roce_verbs_write.c)

## How BURST is built

1. **Verbs provider and kernel-assisted registration.** In independent-process
   mode, an application uses `libibverbs` to create queue pairs (QPs) and
   completion queues (CQs) and register application memory. The BURST provider
   forwards those calls to a kernel driver. The driver creates the resources
   and advertises their mapping information over netlink. BURST maps them
   into its own process with `mmap`, so two virtual addresses can refer to the
   same backing pages. Device DMA uses a separate mapping through the IOMMU.
   [BURST §4.1](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=6), [§4.4.1](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=8)
2. **Shared work submission.** Applications post work queue entries (WQEs)
   and notify BURST through a shared software doorbell queue. Each polling
   worker consumes notifications from multiple QPs. Timeout-based reclamation
   lets the queue recover when an application exits mid-enqueue. The paper also
   describes a LibOS mode where an application thread runs the stack itself.
   [BURST §4.2](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=7), [Appendix A.6](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=17)
3. **Software transport.** A requester converts work requests into packets, a
   responder validates and places incoming data, and a completer processes ACKs
   and reports completed work. The responder places WRITE data before
   acknowledging it. A plain WRITE produces a completion on the requester
   side if signaled. BURST includes software congestion control and uses
   Go-Back-N retry, with selective repeat for compatible peers.
   [BURST §4.3](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=7), [§§4.5–4.6](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=9)
4. **Userspace connection manager.** Calls to `librdmacm` reach the BURST process
   over a local Unix socket. BURST workers implement the standard RDMA CM
   exchange in-band through DPDK. Resource registration still uses the kernel
   driver described above. [BURST §4.7](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=10)

## How our implementation differs

**Application memory and remote access.** The benchmark and its DPDK workers
share one process, so workers can dereference the application buffer directly.
The DPDK endpoint advertises a synthetic base address, length, and software
`rkey`. Each receiver QP maps its advertised subrange to a slice of the
allocation. The responder checks the key and converts the advertised remote
address to an offset into that slice. This setup uses ordinary allocation
and software checks. The mlx5 Ethernet path separately relies on the platform
driver and DMA mappings for its packet buffers. The native verbs peer uses
`ibv_reg_mr` for its application buffer. [DPDK endpoint](src/roce_write.c), [RC responder](src/roce_rc.c), [DPDK mlx5 driver](https://doc.dpdk.org/guides-23.11/platform/mlx5.html), [native peer](src/roce_verbs_write.c)

**Application and wire interfaces.** `roce_write` is a standalone tool for
plain IPv4 RC WRITE. Its private TCP control connection exchanges QP numbers,
initial sequence numbers, MTU, and buffer attributes. The WRITE packets and
ACKs use RoCEv2 over UDP port 4791. This setup has verified both directions
between DPDK and native ConnectX-7. It exercises wire interoperability using
preconfigured resources, while BURST also provides a verbs provider and
standard RDMA connection management. [Lab exchange](src/roce_lab.c), [Spark interoperability](README.md#spark-wire-interoperability), [conformance scope](CONFORMANCE.md)

**Copy costs.** Cross-process mapping gives BURST's CPU workers access to
application pages. Device DMA mapping lets the Ethernet NIC read those pages.
With scatter/gather TX, the packet can reference those pages in place. Because
our workers already share the source buffer, a BURST-style TX path would
need DMA-accessible source storage and packet segments that reference it.
The encoder would still need to compute iCRC over the wire bytes, and the
source would need to remain valid through outstanding sends and possible
retries. RX copy offload and direct placement are distinct mechanisms. An
offload engine can copy out of the RX mbuf, while an RNIC can use the WRITE
address and key to place the payload at the destination during receive.

## Performance context

Both software stacks assign QPs to polling workers and batch packet I/O. In
BURST's 400 Gbit/s setup at Ethernet MTU 4200, the authors report about
390 Gbit/s with 16 QPs and a post-send batch of 16, and 121.9 Gbit/s for 1 MiB
messages on one QP. The Intel DSA tests used a separate 100 Gbit/s setup.
[BURST §5.1](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=10), [§5.3](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=12), [Appendix A.7](https://www.usenix.org/system/files/nsdi26-shen.pdf#page=17)

Our first-rail Spark sweep measured 90.506 Gbit/s median verified payload
rate at Ethernet MTU 1500 on a 100 Gbit/s link with 16 QPs and four polling
workers per endpoint. The sweep records worker CPU use and retries along
with throughput. [Spark physical single-rail sweep](README.md#physical-single-rail-sweep)
