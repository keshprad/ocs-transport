#include "inc_control.h"
#include "inc_fixture.h"
#include "roce_dpdk_io.h"
#include "roce_lab.h"

#include <arpa/inet.h>
#include <errno.h>
#include <rte_eal.h>
#include <rte_ethdev.h>
#include <rte_flow.h>
#include <rte_mbuf.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { RX_BURST = 32, TX_BURST = 32 };
enum { GATHER_INBOX_ADDRESS = 0x1000 };
enum write_target { WRITE_COMMAND, WRITE_GATHER };

struct service_peer {
    struct inc_endpoint local;
    struct roce_responder write_rx;
    struct inc_collective *collective;
    struct rte_flow *flow;
    struct inc_command command;
    uint32_t ready_seq;
    uint32_t ready_count;
    enum write_target write_target;
    uint16_t port;
    int control;
    bool finished;
};

struct service_port {
    uint16_t id;
    uint16_t queued;
    bool open;
    struct rte_mbuf *tx[TX_BURST];
    bool result_packet[TX_BURST];
};

struct service {
    struct service_peer peers[INC_WORKERS];
    struct service_port ports[INC_WORKERS];
    struct rte_mempool *pool;
    struct inc_collective inc;
    float *component;
    size_t component_capacity;
    uint32_t sequence;
    uint32_t active_count;
    bool streamed;
};

static volatile sig_atomic_t stopping;

static void stop_service(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

static bool serve_ports(struct service *service, uint16_t mtu)
{
    uint16_t port_mtus[INC_WORKERS];
    uint16_t max_mtu = mtu;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        uint16_t port = service->peers[i].port;
        if (rte_eth_dev_get_mtu(port, &port_mtus[i]) || port_mtus[i] < mtu) {
            fprintf(stderr, "DPDK port %u needs an existing Ethernet MTU of at least %u\n", port, mtu);
            return false;
        }
        if (port_mtus[i] > max_mtu)
            max_mtu = port_mtus[i];
    }
    if (max_mtu > UINT16_MAX - RTE_ETHER_HDR_LEN)
        return false;
    service->pool = roce_dpdk_packet_pool(max_mtu + RTE_ETHER_HDR_LEN, INC_WORKERS, 0);
    if (!service->pool)
        return false;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct service_peer *peer = &service->peers[i];
        struct rte_ether_addr mac;
        if (i && peer->port == service->peers[0].port) {
            memcpy(&mac, service->peers[0].local.address.mac, sizeof(mac));
        } else {
            service->ports[i].id = peer->port;
            int result = roce_dpdk_open_port(peer->port, service->pool, &mac, port_mtus[i], 1, 0);
            if (result) {
                fprintf(stderr, "DPDK port %u: %s\n", peer->port, strerror(-result));
                return false;
            }
            service->ports[i].open = true;
        }
        memcpy(peer->local.address.mac, mac.addr_bytes, ROCE_MAC_LEN);
    }
    return true;
}

static struct rte_flow *steer(const struct service_peer *peer, const struct inc_endpoint *worker)
{
    const struct rte_flow_attr attr = { .ingress = 1 };
    const struct rte_flow_item_ipv4 ip = { .hdr = {
        .src_addr = htonl(worker->address.ipv4), .dst_addr = htonl(peer->local.address.ipv4),
    } };
    const struct rte_flow_item_udp udp = { .hdr = { .dst_port = htons(ROCE_UDP_PORT) } };
    const struct rte_flow_item_udp udp_mask = { .hdr = { .dst_port = UINT16_MAX } };
    const struct rte_flow_item pattern[] = {
        { .type = RTE_FLOW_ITEM_TYPE_ETH },
        { .type = RTE_FLOW_ITEM_TYPE_IPV4, .spec = &ip, .mask = &rte_flow_item_ipv4_mask },
        { .type = RTE_FLOW_ITEM_TYPE_UDP, .spec = &udp, .mask = &udp_mask },
        { .type = RTE_FLOW_ITEM_TYPE_END },
    };
    const struct rte_flow_action_queue queue = { .index = 0 };
    const struct rte_flow_action actions[] = {
        { .type = RTE_FLOW_ACTION_TYPE_QUEUE, .conf = &queue },
        { .type = RTE_FLOW_ACTION_TYPE_END },
    };
    struct rte_flow_error error = {0};
    struct rte_flow *flow = rte_flow_create(peer->port, &attr, pattern, actions, &error);
    if (!flow)
        fprintf(stderr, "rank %u RoCE steering: %s\n", worker->rank,
                error.message ? error.message : "flow creation failed");
    return flow;
}

static struct roce_qp make_qp(const struct inc_endpoint *local,
                              const struct inc_endpoint *worker, enum inc_lane lane)
{
    return (struct roce_qp) {
        .local = local->address, .peer = worker->address, .local_qpn = local->qpn[lane],
        .peer_qpn = worker->qpn[lane], .pmtu = local->pmtu,
    };
}

static uint8_t *resolve_worker_write(void *context, uint32_t rkey, uint64_t address, uint32_t length)
{
    struct service_peer *peer = context;
    struct roce_region mailbox = peer->local.regions[INC_INPUT];
    if (address == mailbox.address && rkey == mailbox.rkey && length == mailbox.size) {
        peer->write_target = WRITE_COMMAND;
        return (uint8_t *)&peer->command;
    }

    struct roce_region inbox = peer->local.regions[INC_GATHER_INBOX];
    if (address != inbox.address || rkey != inbox.rkey || length > inbox.size)
        return NULL;
    peer->write_target = WRITE_GATHER;
    return inc_gather_target(peer->collective, peer->local.rank, length);
}

static bool bootstrap(struct service *service, int listener, uint32_t window_bytes)
{
    struct inc_endpoint workers[INC_WORKERS];
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        int fd = inc_accept(listener);
        if (fd < 0)
            return false;
        struct inc_endpoint worker;
        if (!inc_recv_endpoint(fd, &worker)) {
            close(fd);
            return false;
        }
        struct service_peer *peer = &service->peers[worker.rank];
        if (peer->control >= 0 || worker.pmtu != peer->local.pmtu ||
            worker.operation != peer->local.operation ||
            worker.regions[INC_STATUS].size != sizeof(struct inc_status) ||
            !worker.regions[INC_INPUT].size || !worker.regions[INC_OUTPUT].size) {
            close(fd);
            errno = EPROTO;
            return false;
        }
        peer->control = fd;
        workers[worker.rank] = worker;
    }

    struct inc_peer peers[INC_WORKERS];
    struct roce_region bindings[INC_MCR_COUNT][INC_WORKERS];
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct service_peer *peer = &service->peers[i];
        const struct inc_endpoint *worker = &workers[i];
        struct inc_endpoint *local = &peer->local;
        for (unsigned int lane = 0; lane < INC_LANES; ++lane) {
            if (!roce_lab_random(&local->psn[lane]))
                return false;
            local->psn[lane] &= ROCE_PSN_MASK;
            local->qpn[lane] = 0xa00000 + i * INC_LANES + lane;
        }
        struct roce_region mailbox = { .address = 0, .size = sizeof(peer->command) };
        struct roce_region inbox = { .address = GATHER_INBOX_ADDRESS, .size = window_bytes };
        if (!roce_lab_random(&mailbox.rkey) || !roce_lab_random(&inbox.rkey))
            return false;
        local->regions[INC_INPUT] = mailbox;
        local->regions[INC_GATHER_INBOX] = inbox;
        bindings[INC_MCR_INPUT][i] = worker->regions[INC_INPUT];
        bindings[INC_MCR_OUTPUT][i] = worker->regions[INC_OUTPUT];
        peers[i] = (struct inc_peer) {
            .read_qp = make_qp(local, worker, INC_READ_LANE), .write_qp = make_qp(local, worker, INC_WRITE_LANE),
            .read_psn = local->psn[INC_READ_LANE], .write_psn = local->psn[INC_WRITE_LANE],
            .status = worker->regions[INC_STATUS],
        };
        peer->collective = &service->inc;
        peer->write_rx = (struct roce_responder) {
            .qp = peers[i].write_qp, .resolve = resolve_worker_write, .target_context = peer,
            .expected = worker->psn[INC_WRITE_LANE],
        };
        if (i && peer->port == service->peers[0].port &&
            peers[i].read_qp.local.ipv4 == peers[0].read_qp.local.ipv4 &&
            worker->address.ipv4 == workers[0].address.ipv4) {
            errno = EADDRINUSE;
            return false;
        }
        peer->flow = steer(peer, worker);
        if (!peer->flow) {
            errno = EIO;
            return false;
        }
    }
    if (!inc_init(&service->inc, peers, bindings, window_bytes)) {
        errno = EINVAL;
        return false;
    }
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        if (!inc_send_endpoint(service->peers[i].control, &service->peers[i].local))
            return false;
    return true;
}

static void flush_tx(struct service *service, struct service_port *port)
{
    if (!port->queued)
        return;
    uint16_t sent = rte_eth_tx_burst(port->id, 0, port->tx, port->queued);
    if (service->inc.phase == INC_TRANSFER && service->inc.operation == INC_ALLREDUCE &&
        service->inc.reduced_packets < service->inc.reads[0].total) {
        for (uint16_t i = 0; i < sent; ++i)
            service->streamed |= port->result_packet[i];
    }
    port->queued -= sent;
    memmove(port->tx, port->tx + sent, port->queued * sizeof(*port->tx));
    memmove(port->result_packet, port->result_packet + sent, port->queued * sizeof(*port->result_packet));
}

static bool send_packet(void *context, unsigned int rank, const struct roce_packet *packet)
{
    struct service *service = context;
    unsigned int index = service->peers[rank].port == service->ports[0].id ? 0 : 1;
    struct service_port *port = &service->ports[index];
    if (port->queued == TX_BURST)
        flush_tx(service, port);
    if (port->queued == TX_BURST)
        return false;
    struct rte_mbuf *mbuf = rte_pktmbuf_alloc(service->pool);
    if (!mbuf)
        return false;
    size_t size = roce_encode(rte_pktmbuf_mtod(mbuf, uint8_t *), rte_pktmbuf_tailroom(mbuf), packet);
    if (!size || !rte_pktmbuf_append(mbuf, (uint16_t)size)) {
        rte_pktmbuf_free(mbuf);
        return false;
    }
    port->result_packet[port->queued] = service->inc.phase == INC_TRANSFER &&
                                      packet->opcode >= ROCE_WRITE_FIRST && packet->opcode <= ROCE_WRITE_ONLY;
    port->tx[port->queued++] = mbuf;
    return true;
}

static bool accept_command(struct service *service, struct service_peer *peer)
{
    uint32_t kind = ntohl(peer->command.kind);
    uint32_t seq = ntohl(peer->command.sequence);
    uint32_t arg0 = ntohl(peer->command.arg0);
    uint32_t arg1 = ntohl(peer->command.arg1);

    if (kind == INC_COMMAND_REDUCE_LOAD)
        return inc_request_shard(&service->inc, peer->local.rank, seq, arg0, arg1);
    if (kind != INC_COMMAND_READY || !seq || seq - 1 != service->sequence ||
        seq - 1 != peer->ready_seq || !arg0 || arg1)
        return false;
    enum inc_phase phase = service->inc.phase;
    if (phase != INC_IDLE && phase != INC_COMPLETE && phase != INC_NOTIFY)
        return false;
    peer->ready_seq = seq;
    peer->ready_count = arg0;
    return true;
}

static bool receive_write(struct service *service, struct service_peer *peer, const struct roce_packet *packet)
{
    struct roce_responder *responder = &peer->write_rx;
    uint32_t msn = responder->msn;
    struct roce_packet ack;
    if (roce_responder_receive(responder, packet, &ack))
        send_packet(service, peer->local.rank, &ack);
    if (responder->failed)
        return false;
    if (responder->msn != msn) {
        if (peer->write_target == WRITE_COMMAND)
            return accept_command(service, peer);
        inc_gather_uploaded(&service->inc);
    }
    return true;
}

static bool receive(struct service *service, uint16_t port, const struct roce_packet *packet, uint64_t now)
{
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct service_peer *peer = &service->peers[i];
        if (peer->port != port)
            continue;
        if (packet->qpn == peer->local.qpn[INC_WRITE_LANE] && packet->opcode != ROCE_ACK) {
            if (!receive_write(service, peer, packet)) {
                fprintf(stderr, "Invalid incoming WRITE from rank %u during collective %u\n", i, service->sequence);
                return false;
            }
        } else if (packet->qpn == peer->local.qpn[INC_READ_LANE] ||
                   packet->qpn == peer->local.qpn[INC_WRITE_LANE]) {
            inc_receive(&service->inc, i, packet, now);
        }
    }
    return true;
}

static bool drive_port(struct service *service, struct service_port *port, uint64_t now)
{
    struct rte_mbuf *frames[RX_BURST];
    uint16_t received = rte_eth_rx_burst(port->id, 0, frames, RX_BURST);
    bool valid = true;
    for (uint16_t i = 0; i < received; ++i) {
        struct rte_mbuf *mbuf = frames[i];
        struct roce_packet packet;
        if (valid && rte_pktmbuf_is_contiguous(mbuf) &&
            roce_decode(&packet, rte_pktmbuf_mtod(mbuf, const uint8_t *), rte_pktmbuf_pkt_len(mbuf)))
            valid = receive(service, port->id, &packet, now);
        rte_pktmbuf_free(mbuf);
    }
    return valid;
}

static bool prepare_component(struct service *service, enum inc_operation op, uint32_t count)
{
    if (op == INC_ALLREDUCE)
        return true;
    size_t bytes = count * (size_t)INC_WORD_BYTES;
    if (bytes > service->component_capacity) {
        float *buffer = realloc(service->component, bytes);
        if (!buffer)
            return false;
        service->component = buffer;
        service->component_capacity = bytes;
    }
    if (op == INC_BROADCAST)
        for (uint32_t i = 0; i < count; ++i)
            service->component[i] = inc_fixture_broadcast(i);
    return true;
}

static bool start_ready_collective(struct service *service)
{
    if (service->sequence == UINT32_MAX)
        return true;
    uint32_t seq = service->sequence + 1;
    const struct service_peer *first = &service->peers[0];
    const struct service_peer *second = &service->peers[1];
    if (first->ready_seq != seq || second->ready_seq != seq)
        return !(first->ready_seq == seq && second->finished) &&
               !(second->ready_seq == seq && first->finished);
    uint32_t count = first->ready_count;
    enum inc_operation op = first->local.operation;
    if (first->finished || second->finished || count > UINT32_MAX / INC_WORD_BYTES ||
        count != second->ready_count ||
        count * (uint64_t)INC_WORD_BYTES > service->inc.mcrs[INC_MCR_INPUT].size ||
        !prepare_component(service, op, count) ||
        !inc_begin(&service->inc, op, seq, count, (uint8_t *)service->component, service->component_capacity))
        return false;
    service->sequence = seq;
    service->active_count = count;
    service->streamed = false;
    return true;
}

static bool verify_reduction(const struct service *service)
{
    for (uint32_t i = 0; i < service->active_count; ++i) {
        if (service->component[i] != inc_fixture_input(0, i) + inc_fixture_input(1, i)) {
            fprintf(stderr, "ld-reduce mismatch at element %u\n", i);
            return false;
        }
    }
    return true;
}

static int read_session_status(struct service *service)
{
    unsigned int closed = 0;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct service_peer *peer = &service->peers[i];
        if (!peer->finished) {
            char extra;
            ssize_t n = recv(peer->control, &extra, sizeof(extra), MSG_DONTWAIT);
            if (n > 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                return -1;
            peer->finished = n == 0;
        }
        if (peer->finished) {
            ++closed;
            switch (service->inc.phase) {
            case INC_IDLE:
            case INC_COMPLETE:
                if (peer->control >= 0) {
                    close(peer->control);
                    peer->control = -1;
                }
                break;
            case INC_NOTIFY:
                break;
            default:
                fprintf(stderr, "Rank %u disconnected during collective %u\n", i, service->sequence);
                return -1;
            }
        }
    }
    return closed == INC_WORKERS;
}

static bool run(struct service *service)
{
    uint64_t check_control = 0;
    while (!stopping) {
        uint64_t now = roce_now_ns();
        for (unsigned int i = 0; i < INC_WORKERS; ++i) {
            struct service_port *port = &service->ports[i];
            if (port->open && !drive_port(service, port, now)) {
                flush_tx(service, port);
                return false;
            }
        }
        enum inc_phase previous = service->inc.phase;
        if ((previous == INC_IDLE || previous == INC_COMPLETE) && !start_ready_collective(service)) {
            fputs("Invalid or unmatched READY messages\n", stderr);
            return false;
        }
        inc_poll(&service->inc, now, send_packet, service);
        if (service->inc.phase == INC_FAILED) {
            fprintf(stderr, "Collective %u failed in RC transport\n", service->sequence);
            return false;
        }
        if (previous == INC_TRANSFER && service->inc.phase == INC_NOTIFY &&
            service->inc.operation == INC_LD_REDUCE && !verify_reduction(service))
            return false;
        if (previous == INC_NOTIFY && service->inc.phase == INC_COMPLETE) {
            printf("Collective %u completed (%u FP32 elements%s)\n", service->sequence,
                   service->active_count, service->streamed ? ", NIC accepted result while READ responses were pending" : "");
            fflush(stdout);
        }
        for (unsigned int i = 0; i < INC_WORKERS; ++i)
            if (service->ports[i].open)
                flush_tx(service, &service->ports[i]);
        if (now >= check_control) {
            int status = read_session_status(service);
            if (status < 0)
                return false;
            if (status > 0 && (service->inc.phase == INC_IDLE || service->inc.phase == INC_COMPLETE))
                return true;
            check_control = now + UINT64_C(1000000);
        }
    }
    return false;
}

static void cleanup(struct service *service)
{
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct service_peer *peer = &service->peers[i];
        if (peer->flow)
            rte_flow_destroy(peer->port, peer->flow, NULL);
        if (peer->control >= 0)
            close(peer->control);
    }
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct service_port *port = &service->ports[i];
        if (port->open) {
            rte_pktmbuf_free_bulk(port->tx, port->queued);
            roce_dpdk_close_port(port->id);
        }
    }
    if (service->pool)
        rte_mempool_free(service->pool);
    free(service->component);
    inc_destroy(&service->inc);
}

static void usage(const char *program)
{
    fprintf(stderr, "Usage: %s EAL_OPTIONS -- MODE CONTROL_IP TCP_PORT PMTU WINDOW_BYTES "
                    "RANK0_PORT RANK0_DATA_IP RANK1_PORT RANK1_DATA_IP\n"
                    "MODE is ld-reduce, broadcast, or allreduce. Ports are DPDK port IDs.\n", program);
}

int main(int argc, char **argv)
{
    const char *program = argv[0];
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage(program);
        return EXIT_SUCCESS;
    }
    int eal_args = rte_eal_init(argc, argv);
    if (eal_args < 0)
        return EXIT_FAILURE;
    argc -= eal_args;
    argv += eal_args;
    struct service service = {0};
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        service.peers[i].control = -1;
    uint32_t ip, port, pmtu, window;
    enum inc_operation operation;
    bool valid = argc == 10 && inc_parse_operation(argv[1], &operation) &&
                 inc_parse_ip(argv[2], &ip) &&
                 roce_parse_uint(argv[3], UINT16_MAX, &port) && port &&
                 roce_parse_uint(argv[4], ROCE_MAX_PMTU, &pmtu) && roce_valid_pmtu(pmtu) &&
                 roce_parse_uint(argv[5], UINT32_MAX, &window) && window &&
                 !(window % pmtu) && window / pmtu < ROCE_PSN_HALF_RANGE;
    for (unsigned int i = 0; valid && i < INC_WORKERS; ++i) {
        struct service_peer *peer = &service.peers[i];
        uint32_t dpdk_port, data_ip;
        valid = roce_parse_uint(argv[6 + 2 * i], UINT16_MAX, &dpdk_port) &&
                inc_parse_ip(argv[7 + 2 * i], &data_ip) && data_ip;
        if (valid) {
            peer->port = (uint16_t)dpdk_port;
            peer->local = (struct inc_endpoint) { .rank = i, .pmtu = pmtu,
                                                 .operation = operation, .address.ipv4 = data_ip };
        }
    }
    int result = EXIT_FAILURE, listener = -1;
    if (!valid) {
        usage(program);
        goto finish;
    }
    if (!serve_ports(&service, pmtu + ROCE_MAX_HEADER - RTE_ETHER_HDR_LEN + 4)) {
        fputs("Cannot initialize DPDK ports\n", stderr);
        goto finish;
    }
    listener = inc_listen(ip, (uint16_t)port);
    if (listener < 0) {
        perror("INC listen");
        goto finish;
    }
    signal(SIGINT, stop_service);
    signal(SIGTERM, stop_service);
    printf("INC listening on TCP port %u\n", port);
    fflush(stdout);
    if (!bootstrap(&service, listener, window)) {
        perror("INC bootstrap");
        goto finish;
    }
    close(listener);
    listener = -1;
    if (run(&service))
        result = EXIT_SUCCESS;
finish:
    if (listener >= 0)
        close(listener);
    cleanup(&service);
    rte_eal_cleanup();
    return result;
}
