#include "inc_control.h"
#include "inc_core.h"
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

enum { RX_BURST = 32, TX_BURST = 32, FIRST_QPN = 0xa00000 };
enum { MAX_ROUTES = (ROCE_PSN_MASK - FIRST_QPN + 1) / INC_LANES };
static const uint64_t control_timeout = ROCE_LAB_TIMEOUT * UINT64_C(1000000000);

struct service_group;

struct service_port {
    struct roce_address address;
    struct rte_flow *flow;
    struct rte_mbuf *tx[TX_BURST];
    uint16_t id;
    uint16_t queued;
    bool open;
};

struct service_peer {
    struct service_group *group;
    struct service_port *port;
    struct roce_responder write_rx;
    struct roce_region mailbox;
    struct inc_ready ready;
    uint32_t rank;
    uint32_t ready_seq;
    int control;
    bool eof;
};

struct service_group {
    struct service_group *next;
    struct service_group *active_next;
    struct service *owner;
    struct inc_group_id id;
    struct inc_peer *bindings;
    struct inc_collective inc;
    struct inc_round round;
    void *scratch;
    size_t scratch_size;
    uint64_t ordinal;
    uint64_t join_deadline;
    uint64_t completed_bytes;
    uint32_t completed[INC_BROADCAST + 1];
    uint32_t rank_count;
    uint32_t joined;
    bool failed;
    struct service_peer peers[];
};

struct pending_join {
    struct pending_join *next;
    uint64_t deadline;
    int fd;
};

struct service {
    struct service_port *ports;
    struct rte_mempool *pool;
    struct service_group *groups;
    struct service_group *active;
    struct pending_join *joins;
    struct service_peer **routes;
    uint64_t groups_created;
    uint32_t routes_used;
    uint32_t routes_capacity;
    unsigned int port_count;
    uint16_t pmtu;
    bool benchmark;
};

static volatile sig_atomic_t stopping;

static void stop_service(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

static struct rte_flow *steer(const struct service_port *port)
{
    const struct rte_flow_attr attr = { .ingress = 1 };
    const struct rte_flow_item_ipv4 ip = { .hdr.dst_addr = htonl(port->address.ipv4) };
    const struct rte_flow_item_ipv4 ip_mask = { .hdr.dst_addr = UINT32_MAX };
    const struct rte_flow_item_udp udp = { .hdr.dst_port = htons(ROCE_UDP_PORT) };
    const struct rte_flow_item_udp udp_mask = { .hdr.dst_port = UINT16_MAX };
    const struct rte_flow_item pattern[] = {
        { .type = RTE_FLOW_ITEM_TYPE_ETH },
        { .type = RTE_FLOW_ITEM_TYPE_IPV4, .spec = &ip, .mask = &ip_mask },
        { .type = RTE_FLOW_ITEM_TYPE_UDP, .spec = &udp, .mask = &udp_mask },
        { .type = RTE_FLOW_ITEM_TYPE_END },
    };
    const struct rte_flow_action_queue queue = { .index = 0 };
    const struct rte_flow_action actions[] = {
        { .type = RTE_FLOW_ACTION_TYPE_QUEUE, .conf = &queue },
        { .type = RTE_FLOW_ACTION_TYPE_END },
    };
    struct rte_flow_error error = {0};
    struct rte_flow *flow = rte_flow_create(port->id, &attr, pattern, actions, &error);
    if (!flow)
        fprintf(stderr, "DPDK port %u RoCE steering: %s\n", port->id,
                error.message ? error.message : "flow creation failed");
    return flow;
}

static bool serve_ports(struct service *service, uint16_t minimum_mtu)
{
    uint16_t max_mtu = minimum_mtu;
    uint16_t port_mtus[RTE_MAX_ETHPORTS];
    for (unsigned int i = 0; i < service->port_count; ++i) {
        uint16_t port = service->ports[i].id;
        if (rte_eth_dev_get_mtu(port, &port_mtus[i]) || port_mtus[i] < minimum_mtu) {
            fprintf(stderr, "DPDK port %u needs an existing Ethernet MTU of at least %u\n", port, minimum_mtu);
            return false;
        }
        if (port_mtus[i] > max_mtu)
            max_mtu = port_mtus[i];
    }
    if (max_mtu > UINT16_MAX - RTE_ETHER_HDR_LEN)
        return false;
    service->pool = roce_dpdk_packet_pool(max_mtu + RTE_ETHER_HDR_LEN, service->port_count, 0);
    if (!service->pool)
        return false;
    for (unsigned int i = 0; i < service->port_count; ++i) {
        struct service_port *port = &service->ports[i];
        struct rte_ether_addr mac;
        int result = roce_dpdk_open_port(port->id, service->pool, &mac, port_mtus[i], 1, 0);
        if (result) {
            fprintf(stderr, "DPDK port %u: %s\n", port->id, strerror(-result));
            return false;
        }
        port->open = true;
        memcpy(port->address.mac, mac.addr_bytes, ROCE_MAC_LEN);
        port->flow = steer(port);
        if (!port->flow)
            return false;
    }
    return true;
}

static struct service_port *find_port(struct service *service, uint32_t service_ip)
{
    for (unsigned int i = 0; i < service->port_count; ++i)
        if (service->ports[i].address.ipv4 == service_ip)
            return &service->ports[i];
    return NULL;
}

static struct service_group *find_group(struct service *service, const struct inc_endpoint *worker,
                                        uint64_t now)
{
    for (struct service_group *g = service->groups; g; g = g->next)
        if (!memcmp(g->id.bytes, worker->group_id.bytes, INC_GROUP_ID_BYTES))
            return g;

    uint32_t ranks = worker->rank_count;
    if (ranks > MAX_ROUTES - service->routes_used)
        return NULL;
    struct service_group *group = calloc(1, sizeof(*group) + ranks * sizeof(*group->peers));
    if (!group)
        return NULL;
    group->bindings = calloc(ranks, sizeof(*group->bindings));
    if (!group->bindings) {
        free(group);
        return NULL;
    }
    group->id = worker->group_id;
    group->owner = service;
    group->ordinal = ++service->groups_created;
    group->rank_count = ranks;
    group->join_deadline = now + control_timeout;
    for (uint32_t i = 0; i < ranks; ++i)
        group->peers[i].control = -1;
    group->next = service->groups;
    service->groups = group;
    return group;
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
    return address == peer->mailbox.address && rkey == peer->mailbox.rkey &&
           length == peer->mailbox.size ? (uint8_t *)&peer->ready : NULL;
}

static bool add_route(struct service *service, struct service_peer *peer, struct inc_endpoint *local)
{
    if (service->routes_used == MAX_ROUTES)
        return false;
    if (service->routes_used == service->routes_capacity) {
        uint32_t capacity = service->routes_capacity ? service->routes_capacity * 2 : 16;
        if (capacity > MAX_ROUTES)
            capacity = MAX_ROUTES;
        struct service_peer **routes = realloc(service->routes, capacity * sizeof(*routes));
        if (!routes)
            return false;
        service->routes = routes;
        service->routes_capacity = capacity;
    }
    uint32_t index = service->routes_used++;
    service->routes[index] = peer;
    for (unsigned int lane = 0; lane < INC_LANES; ++lane)
        local->qpn[lane] = FIRST_QPN + index * INC_LANES + lane;
    return true;
}

/* The group owns the socket once the rank is installed, even if setup subsequently fails. */
static bool register_worker(struct service *service, int fd, const struct inc_endpoint *worker,
                            uint64_t now)
{
    struct service_port *port = find_port(service, worker->service_ip);
    if (!port || worker->pmtu != service->pmtu ||
        worker->regions[INC_STATUS].size != sizeof(struct inc_status) ||
        !worker->regions[INC_INPUT].size || !worker->regions[INC_OUTPUT].size)
        return false;
    struct service_group *group = find_group(service, worker, now);
    if (!group || group->failed || group->rank_count != worker->rank_count)
        return false;
    struct service_peer *peer = &group->peers[worker->rank];
    if (peer->group)
        return false;

    struct inc_endpoint local = {
        .address = port->address, .group_id = worker->group_id, .service_ip = worker->service_ip,
        .rank = worker->rank, .rank_count = worker->rank_count, .pmtu = service->pmtu,
    };
    struct roce_region mailbox = { .size = sizeof(peer->ready) };
    for (unsigned int lane = 0; lane < INC_LANES; ++lane) {
        if (!roce_lab_random(&local.psn[lane]))
            return false;
        local.psn[lane] &= ROCE_PSN_MASK;
    }
    if (!roce_lab_random(&mailbox.rkey) || !add_route(service, peer, &local))
        return false;

    local.regions[INC_INPUT] = mailbox;
    struct inc_peer *binding = &group->bindings[worker->rank];
    *binding = (struct inc_peer) {
        .read_qp = make_qp(&local, worker, INC_READ_LANE),
        .write_qp = make_qp(&local, worker, INC_WRITE_LANE),
        .read_psn = local.psn[INC_READ_LANE], .write_psn = local.psn[INC_WRITE_LANE],
        .status = worker->regions[INC_STATUS],
        .bindings = {
            [INC_MCR_INPUT] = worker->regions[INC_INPUT],
            [INC_MCR_OUTPUT] = worker->regions[INC_OUTPUT],
        },
    };
    *peer = (struct service_peer) {
        .group = group, .port = port, .rank = worker->rank, .control = fd, .mailbox = mailbox,
        .write_rx = {
            .qp = binding->write_qp, .resolve = resolve_worker_write, .target_context = peer,
            .expected = worker->psn[INC_WRITE_LANE],
        },
    };
    if (++group->joined == group->rank_count) {
        group->failed = !inc_init(&group->inc, group->bindings, group->rank_count, INC_WINDOW_BYTES);
        free(group->bindings);
        group->bindings = NULL;
    }
    if (!group->failed && !inc_send_endpoint(fd, &local))
        group->failed = true;
    return true;
}

static void flush_tx(struct service_port *port)
{
    if (!port->queued)
        return;
    uint16_t sent = rte_eth_tx_burst(port->id, 0, port->tx, port->queued);
    port->queued -= sent;
    memmove(port->tx, port->tx + sent, port->queued * sizeof(*port->tx));
}

static bool send_packet(struct service *service, struct service_port *port, const struct roce_packet *packet)
{
    if (port->queued == TX_BURST)
        flush_tx(port);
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
    port->tx[port->queued++] = mbuf;
    return true;
}

static bool send_collective(void *context, unsigned int rank, const struct roce_packet *packet)
{
    struct service_group *group = context;
    return send_packet(group->owner, group->peers[rank].port, packet);
}

static bool collective_active(const struct service_group *group)
{
    return group->inc.phase == INC_TRANSFER || group->inc.phase == INC_NOTIFY;
}

static bool start_collective(struct service_group *group)
{
    const struct inc_command *cmd = &group->round.pending;
    size_t size = inc_scratch_bytes(&group->inc, cmd->operation);
    if (size > group->scratch_size) {
        void *scratch = realloc(group->scratch, size);
        if (!scratch)
            return false;
        group->scratch = scratch;
        group->scratch_size = size;
    }
    if (!inc_begin(&group->inc, cmd, group->scratch, group->scratch_size))
        return false;
    group->round.sequence = cmd->sequence;
    group->round.ready_count = 0;
    return true;
}

static void receive_ready(struct service *service, struct service_peer *peer, const struct roce_packet *packet)
{
    struct service_group *group = peer->group;
    struct roce_responder *responder = &peer->write_rx;
    uint32_t msn = responder->msn;
    struct roce_packet ack;
    if (roce_responder_receive(responder, packet, &ack))
        send_packet(service, peer->port, &ack);
    if (responder->failed || (responder->msn != msn &&
        (group->inc.phase == INC_TRANSFER ||
         !inc_record_ready(&group->round, &peer->ready_seq, &peer->ready, group->rank_count)))) {
        fprintf(stderr, "INC group %lu: invalid or unmatched READY from rank %u\n",
                (unsigned long)group->ordinal, peer->rank);
        group->failed = true;
        return;
    }
    if (responder->msn != msn && group->round.ready_count == group->rank_count && !collective_active(group)) {
        if (start_collective(group)) {
            group->active_next = service->active;
            service->active = group;
        } else {
            group->failed = true;
        }
    }
}

static void receive(struct service *service, struct service_port *port, const struct roce_packet *packet,
                    uint64_t now)
{
    if (packet->qpn < FIRST_QPN)
        return;
    uint32_t qpn = packet->qpn - FIRST_QPN, index = qpn / INC_LANES;
    if (index >= service->routes_used)
        return;
    struct service_peer *peer = service->routes[index];
    if (!peer || peer->port != port || peer->group->failed)
        return;
    if (qpn % INC_LANES == INC_WRITE_LANE && packet->opcode != ROCE_ACK) {
        if (!peer->eof)
            receive_ready(service, peer, packet);
    } else {
        inc_receive(&peer->group->inc, peer->rank, packet, now);
    }
}

static void drive_port(struct service *service, struct service_port *port, uint64_t now)
{
    struct rte_mbuf *frames[RX_BURST];
    uint16_t received = rte_eth_rx_burst(port->id, 0, frames, RX_BURST);
    for (unsigned int i = 0; i < received; ++i) {
        struct rte_mbuf *mbuf = frames[i];
        struct roce_packet packet;
        if (rte_pktmbuf_is_contiguous(mbuf) &&
            roce_decode(&packet, rte_pktmbuf_mtod(mbuf, const uint8_t *), rte_pktmbuf_pkt_len(mbuf)))
            receive(service, port, &packet, now);
        rte_pktmbuf_free(mbuf);
    }
}

static void destroy_group(struct service *service, struct service_group *group)
{
    struct service_group **active = &service->active;
    while (*active && *active != group)
        active = &(*active)->active_next;
    if (*active)
        *active = group->active_next;

    if (service->benchmark) {
        printf("INC benchmark group %lu: ranks=%u ld-reduce=%u broadcast=%u bytes=%lu failed=%u\n",
               (unsigned long)group->ordinal, group->rank_count,
               group->completed[INC_LD_REDUCE], group->completed[INC_BROADCAST],
               (unsigned long)group->completed_bytes, group->failed);
        fflush(stdout);
    }
    for (uint32_t i = 0; i < group->rank_count; ++i) {
        struct service_peer *peer = &group->peers[i];
        if (peer->group)
            service->routes[(peer->write_rx.qp.local_qpn - FIRST_QPN) / INC_LANES] = NULL;
        if (peer->control >= 0)
            close(peer->control);
    }
    inc_destroy(&group->inc);
    free(group->scratch);
    free(group->bindings);
    free(group);
}

static void check_groups(struct service *service, uint64_t now)
{
    struct service_group **next = &service->groups;
    while (*next) {
        struct service_group *group = *next;
        if (group->joined < group->rank_count && now >= group->join_deadline)
            group->failed = true;
        uint32_t closed = 0;
        for (uint32_t i = 0; i < group->rank_count && !group->failed; ++i) {
            struct service_peer *peer = &group->peers[i];
            if (peer->control >= 0 && !peer->eof) {
                char extra;
                ssize_t n = recv(peer->control, &extra, sizeof(extra), MSG_DONTWAIT);
                if (n > 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                    group->failed = true;
                peer->eof = n == 0;
            }
            if (!peer->eof)
                continue;
            ++closed;
            if (group->joined < group->rank_count || group->round.ready_count ||
                group->inc.phase == INC_TRANSFER)
                group->failed = true;
            else if (!collective_active(group) && peer->control >= 0) {
                close(peer->control);
                peer->control = -1;
            }
        }
        if (group->failed || (!collective_active(group) && closed == group->rank_count)) {
            if (group->failed)
                fprintf(stderr, "INC group %lu closed after setup or collective failure\n",
                        (unsigned long)group->ordinal);
            *next = group->next;
            destroy_group(service, group);
        } else
            next = &group->next;
    }
}

static bool check_joins(struct service *service, int listener, uint64_t now)
{
    int fd = inc_accept(listener);
    if (fd >= 0) {
        struct pending_join *join = malloc(sizeof(*join));
        if (!join) {
            close(fd);
            return false;
        }
        *join = (struct pending_join) {
            .fd = fd, .deadline = now + control_timeout, .next = service->joins,
        };
        service->joins = join;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return false;

    struct pending_join **next = &service->joins;
    while (*next) {
        struct pending_join *join = *next;
        struct inc_endpoint worker;
        int status = inc_poll_endpoint(join->fd, &worker);
        if (!status && now < join->deadline) {
            next = &join->next;
            continue;
        }
        if (status != 1 || !register_worker(service, join->fd, &worker, now))
            close(join->fd);
        *next = join->next;
        free(join);
    }
    return true;
}

static void record_completion(struct service *service, struct service_group *group)
{
    if (service->benchmark) {
        ++group->completed[group->inc.operation];
        group->completed_bytes += group->inc.size;
    } else {
        printf("INC group %lu: %s %u completed (%u FP32 elements, root %u, %u ranks)\n",
               (unsigned long)group->ordinal,
               group->inc.operation == INC_LD_REDUCE ? "ld-reduce" : "broadcast",
               group->round.sequence, group->inc.size / INC_WORD_BYTES, group->inc.root, group->rank_count);
        fflush(stdout);
    }
}

static void drive_collectives(struct service *service, uint64_t now)
{
    struct service_group **active = &service->active;
    while (*active) {
        struct service_group *group = *active;
        if (!group->failed) {
            inc_poll(&group->inc, now, send_collective, group);
            if (group->inc.phase == INC_COMPLETE) {
                record_completion(service, group);
                if (group->round.ready_count == group->rank_count)
                    group->failed = !start_collective(group);
            } else if (group->inc.phase == INC_FAILED) {
                group->failed = true;
            }
        }
        if (!group->failed && collective_active(group)) {
            active = &group->active_next;
        } else {
            *active = group->active_next;
            group->active_next = NULL;
        }
    }
}

static bool run(struct service *service, int listener)
{
    uint64_t check_control = 0;
    while (!stopping) {
        uint64_t now = roce_now_ns();
        for (unsigned int i = 0; i < service->port_count; ++i)
            drive_port(service, &service->ports[i], now);
        if (now >= check_control) {
            check_groups(service, now);
            if (!check_joins(service, listener, now))
                return false;
            check_control = now + UINT64_C(1000000);
        }
        drive_collectives(service, now);
        for (unsigned int i = 0; i < service->port_count; ++i)
            flush_tx(&service->ports[i]);
    }
    return true;
}

static void cleanup(struct service *service)
{
    while (service->joins) {
        struct pending_join *join = service->joins;
        service->joins = join->next;
        close(join->fd);
        free(join);
    }
    while (service->groups) {
        struct service_group *group = service->groups;
        service->groups = group->next;
        destroy_group(service, group);
    }
    for (unsigned int i = 0; i < service->port_count; ++i) {
        struct service_port *port = &service->ports[i];
        if (port->flow)
            rte_flow_destroy(port->id, port->flow, NULL);
        if (port->open) {
            rte_pktmbuf_free_bulk(port->tx, port->queued);
            roce_dpdk_close_port(port->id);
        }
    }
    if (service->pool)
        rte_mempool_free(service->pool);
    free(service->routes);
    free(service->ports);
}

static bool parse_ports(struct service *service, int count, char **args)
{
    if (count < 2 || count % 2 || count / 2 > RTE_MAX_ETHPORTS)
        return false;
    service->ports = calloc(count / 2, sizeof(*service->ports));
    if (!service->ports)
        return false;
    for (int i = 0; i < count; i += 2) {
        uint32_t port, ip;
        if (!roce_parse_uint(args[i], UINT16_MAX, &port) || !inc_parse_ip(args[i + 1], &ip) || !ip)
            return false;
        for (unsigned int j = 0; j < service->port_count; ++j)
            if (service->ports[j].id == port || service->ports[j].address.ipv4 == ip)
                return false;
        service->ports[service->port_count++] = (struct service_port) { .id = port, .address.ipv4 = ip };
    }
    return true;
}

static void usage(const char *program)
{
    fprintf(stderr, "Usage: %s EAL_OPTIONS -- [--benchmark] CONTROL_IP TCP_PORT PMTU PORT INC_DATA_IP [PORT INC_DATA_IP ...]\n"
                    "Configure each DPDK port once. The service uses 1 MiB windows.\n", program);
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
    if (argc > 1 && !strcmp(argv[1], "--benchmark")) {
        service.benchmark = true;
        --argc;
        ++argv;
    }
    uint32_t ip, port, pmtu;
    bool valid = argc >= 6 && inc_parse_ip(argv[1], &ip) &&
                 roce_parse_uint(argv[2], UINT16_MAX, &port) && port &&
                 roce_parse_uint(argv[3], ROCE_MAX_PMTU, &pmtu) && roce_valid_pmtu(pmtu) &&
                 parse_ports(&service, argc - 4, argv + 4);
    int result = EXIT_FAILURE, listener = -1;
    if (!valid) {
        usage(program);
        goto finish;
    }
    service.pmtu = pmtu;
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
    if (run(&service, listener))
        result = EXIT_SUCCESS;
    else
        perror("INC control");
finish:
    if (listener >= 0)
        close(listener);
    cleanup(&service);
    rte_eal_cleanup();
    return result;
}
