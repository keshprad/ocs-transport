// Drive the production scheduler with encoded RC traffic in memory.
#define main inc_service_main
#include "../inc_service.c"
#undef main

#include <assert.h>

struct test_rank {
    struct inc_endpoint worker;
    struct inc_endpoint local;
    struct roce_read_responder read;
    struct roce_responder write;
    float input;
    float output;
    struct inc_status status;
    int control;
};

static struct roce_qp worker_qp(const struct test_rank *rank, enum inc_lane lane)
{
    return make_qp(&rank->worker, &rank->local, lane);
}

static uint8_t *resolve_result(void *context, uint32_t rkey, uint64_t address, uint32_t length)
{
    struct test_rank *rank = context;
    if (length == sizeof(rank->output) && rkey == rank->worker.regions[INC_OUTPUT].rkey &&
        address == rank->worker.regions[INC_OUTPUT].address)
        return (uint8_t *)&rank->output;
    if (length == sizeof(rank->status) && rkey == rank->worker.regions[INC_STATUS].rkey &&
        address == rank->worker.regions[INC_STATUS].address)
        return (uint8_t *)&rank->status;
    return NULL;
}

static void join_group(struct service *service, struct test_rank ranks[2], uint8_t group, uint64_t now)
{
    for (unsigned int i = 0; i < 2; ++i) {
        int sockets[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
        struct test_rank *rank = &ranks[i];
        *rank = (struct test_rank) {
            .control = sockets[1], .input = 10 * group + i, .output = -1,
            .worker = {
                .group_id.bytes = { group }, .rank = i, .rank_count = 2, .pmtu = service->pmtu,
                .address.ipv4 = 0xc0000202 + i, .service_ip = service->ports[0].address.ipv4,
                .qpn = { 10 + 4 * group + i * 2, 11 + 4 * group + i * 2 }, .psn = { 31, 41 },
                .regions = {
                    [INC_INPUT] = { .address = 0x100, .rkey = 1, .size = sizeof(rank->input) },
                    [INC_OUTPUT] = { .address = 0x200, .rkey = 2, .size = sizeof(rank->output) },
                    [INC_STATUS] = { .address = 0x300, .rkey = 3, .size = sizeof(rank->status) },
                },
            },
        };
        struct inc_endpoint decoded;
        assert(!inc_poll_endpoint(sockets[0], &decoded));
        assert(inc_send_endpoint(rank->control, &rank->worker));
        assert(inc_poll_endpoint(sockets[0], &decoded) == 1);
        assert(register_worker(service, sockets[0], &decoded, now));
        assert(inc_recv_endpoint(rank->control, &rank->local));
        assert(rank->local.rank == i && rank->local.group_id.bytes[0] == group);
        rank->read = (struct roce_read_responder) {
            .qp = worker_qp(rank, INC_READ_LANE), .expected = rank->local.psn[INC_READ_LANE],
            .region = rank->worker.regions[INC_INPUT], .buffer = (const uint8_t *)&rank->input,
        };
        rank->write = (struct roce_responder) {
            .qp = worker_qp(rank, INC_WRITE_LANE), .expected = rank->local.psn[INC_WRITE_LANE],
            .resolve = resolve_result, .target_context = rank,
        };
    }
}

static void deliver(struct service *service, const struct roce_packet *packet, uint64_t now)
{
    uint8_t frame[ROCE_MAX_FRAME];
    struct roce_packet decoded;
    size_t length = roce_encode(frame, sizeof(frame), packet);
    assert(length && roce_decode(&decoded, frame, length));
    receive(service, service->ports, &decoded, now);
}

static void ready(struct service *service, const struct test_rank *rank, uint32_t seq,
                  enum inc_operation op, uint32_t root, uint64_t now)
{
    const struct inc_ready message = { htonl(seq), htonl(op), htonl(1), htonl(root) };
    struct roce_qp qp = worker_qp(rank, INC_WRITE_LANE);
    struct roce_region mailbox = rank->local.regions[INC_INPUT];
    struct roce_requester requester;
    assert(roce_requester_init(&requester, &qp, rank->worker.psn[INC_WRITE_LANE] + seq - 1,
                               mailbox, 1, ROCE_SEND_WINDOW_DEFAULT));
    struct roce_packet packet;
    roce_requester_write_packet(&requester, 0, 0, (const uint8_t *)&message, mailbox.address,
                                 mailbox.rkey, sizeof(message), &packet);
    deliver(service, &packet, now);
}

static void worker_packets(struct service *service, struct test_rank ranks[4], uint64_t now,
                           struct test_rank *half_close)
{
    struct service_port *port = service->ports;
    for (uint16_t i = 0; i < port->queued; ++i) {
        struct rte_mbuf *frame = port->tx[i];
        struct roce_packet packet, feedback;
        assert(roce_decode(&packet, rte_pktmbuf_mtod(frame, const uint8_t *), rte_pktmbuf_pkt_len(frame)));
        if (packet.opcode != ROCE_ACK) {
            struct test_rank *rank = ranks;
            while (rank < ranks + 4 && packet.qpn != rank->worker.qpn[INC_READ_LANE] &&
                   packet.qpn != rank->worker.qpn[INC_WRITE_LANE])
                ++rank;
            assert(rank < ranks + 4);
            if (packet.opcode == ROCE_READ_REQUEST) {
                assert(!roce_read_responder_receive(&rank->read, &packet, &feedback));
                assert(roce_read_responder_packet(&rank->read, 0, &feedback));
                deliver(service, &feedback, now);
                rank->read.pending = false;
            } else if (roce_responder_receive(&rank->write, &packet, &feedback)) {
                if (rank == half_close && packet.rkey == rank->worker.regions[INC_STATUS].rkey) {
                    assert(!shutdown(rank->control, SHUT_WR));
                    check_groups(service, now);
                    const uint32_t qpn = rank->local.qpn[INC_WRITE_LANE];
                    struct service_peer *peer = service->routes[(qpn - FIRST_QPN) / INC_LANES];
                    assert(peer && collective_active(peer->group));
                }
                deliver(service, &feedback, now);
            }
        }
        rte_pktmbuf_free(frame);
    }
    port->queued = 0;
}

static void finish(struct service *service, struct test_rank ranks[4], uint64_t *now,
                   struct test_rank *half_close)
{
    assert(service->active);
    for (unsigned int i = 0; i < 8 && service->active; ++i) {
        drive_collectives(service, ++*now);
        worker_packets(service, ranks, *now, half_close);
    }
    assert(!service->active);
}

int main(int argc, char **argv)
{
    assert(rte_eal_init(argc, argv) >= 0);
    struct service service = { .port_count = 1, .pmtu = 256 };
    service.ports = calloc(1, sizeof(*service.ports));
    service.pool = roce_dpdk_packet_pool(ROCE_MAX_FRAME, 1, 0);
    assert(service.ports && service.pool);
    service.ports->address.ipv4 = 0xc0000201;

    uint64_t now = 1;
    struct test_rank ranks[4];
    struct test_rank *a = ranks, *b = ranks + 2;
    join_group(&service, a, 1, now);
    join_group(&service, b, 2, now);
    assert(service.groups && service.groups->next && !service.groups->next->next);
    assert(a[0].local.qpn[INC_WRITE_LANE] != b[0].local.qpn[INC_WRITE_LANE]);

    ready(&service, &a[0], 1, INC_LD_REDUCE, 1, now);
    drive_collectives(&service, now);
    assert(!service.active);
    ready(&service, &b[0], 1, INC_LD_REDUCE, 0, now);
    ready(&service, &b[1], 1, INC_LD_REDUCE, 0, now);
    drive_collectives(&service, now);
    assert(service.active && service.active->id.bytes[0] == 2);
    ready(&service, &a[1], 1, INC_LD_REDUCE, 1, now);
    assert(service.active->id.bytes[0] == 1 && service.active->active_next->id.bytes[0] == 2);
    drive_collectives(&service, ++now);
    worker_packets(&service, ranks, now, NULL);
    assert(a[0].output == -1 && a[1].output == -1 && b[0].output == -1 && b[1].output == -1);
    finish(&service, ranks, &now, NULL);
    assert(b[0].output == b[0].input + b[1].input && b[1].output == -1);
    assert(a[0].output == -1 && a[1].output == a[0].input + a[1].input);
    for (unsigned int i = 0; i < 4; ++i)
        assert(ntohl(ranks[i].status.done_seq) == 1);

    ready(&service, &a[0], 2, INC_LD_REDUCE, 0, now);
    ready(&service, &a[1], 2, INC_BROADCAST, 0, now);
    check_groups(&service, now);
    assert(service.groups && service.groups->id.bytes[0] == 2 && !service.groups->next);
    ready(&service, &b[0], 2, INC_BROADCAST, 1, now);
    ready(&service, &b[1], 2, INC_BROADCAST, 1, now);
    drive_collectives(&service, ++now);
    finish(&service, ranks, &now, b);
    assert(b[0].output == b[1].input && b[1].output == b[1].input);
    assert(ntohl(b[0].status.done_seq) == 2 && ntohl(b[1].status.done_seq) == 2);
    assert(!shutdown(b[1].control, SHUT_WR));
    check_groups(&service, now);
    assert(!service.groups);

    for (unsigned int i = 0; i < 4; ++i)
        close(ranks[i].control);
    cleanup(&service);
    assert(!rte_eal_cleanup());
    puts("Concurrent reduction groups, isolated QP routing, and DONE draining passed");
}
