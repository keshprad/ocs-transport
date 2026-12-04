#include "inc_core.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { PMTU = 256, WINDOW = 3 * PMTU, COUNT = (2 * WINDOW + 12) / INC_WORD_BYTES };

struct worker {
    struct roce_read_responder read;
    struct roce_responder write;
    float input[COUNT];
    float output[COUNT];
    uint32_t done;
    struct roce_packet feedback;
    bool pending_feedback;
};

struct test {
    struct inc_collective inc;
    struct worker workers[INC_WORKERS];
    bool drop_read;
    bool drop_ack;
    bool streamed;
    uint32_t read_requests;
    uint32_t result_writes;
};

static struct roce_qp reverse_qp(struct roce_qp qp)
{
    return (struct roce_qp) { .local = qp.peer, .peer = qp.local, .pmtu = qp.pmtu,
                              .local_qpn = qp.peer_qpn, .peer_qpn = qp.local_qpn };
}

static uint8_t *resolve(void *context, uint32_t rkey, uint64_t address, uint32_t size)
{
    struct worker *worker = context;
    if (rkey == 2 && address <= sizeof(worker->output) && size <= sizeof(worker->output) - address)
        return (uint8_t *)worker->output + address;
    if (rkey == 3 && address == 0 && size == sizeof(worker->done))
        return (uint8_t *)&worker->done;
    return NULL;
}

static void setup(struct test *test)
{
    struct inc_peer peers[INC_WORKERS];
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct roce_qp read = { .local.ipv4 = 0xc0000201, .peer.ipv4 = 0xc0000202 + i,
                                .local_qpn = 1 + 2 * i, .peer_qpn = 10 + 2 * i, .pmtu = PMTU };
        struct roce_qp write = read;
        ++write.local_qpn;
        ++write.peer_qpn;
        struct worker *worker = &test->workers[i];
        peers[i] = (struct inc_peer) {
            .read_qp = read, .write_qp = write,
            .input = { .rkey = 1, .size = sizeof(worker->input) },
            .output = { .rkey = 2, .size = sizeof(worker->output) },
            .done = { .rkey = 3, .size = sizeof(worker->done) },
            .read_psn = ROCE_PSN_MASK - i, .write_psn = ROCE_PSN_MASK - 1 - i,
        };
        worker->read = (struct roce_read_responder) {
            .qp = reverse_qp(read), .expected = peers[i].read_psn, .region = peers[i].input,
            .buffer = (const uint8_t *)worker->input,
        };
        worker->write = (struct roce_responder) {
            .qp = reverse_qp(write), .expected = peers[i].write_psn,
            .resolve = resolve, .target_context = worker,
        };
        for (unsigned int j = 0; j < COUNT; ++j)
            worker->input[j] = (i + 1) * (float)j;
    }
    assert(inc_init(&test->inc, peers, WINDOW));
}

static void wire_packet(const struct roce_packet *packet, uint8_t frame[ROCE_MAX_FRAME],
                        struct roce_packet *decoded)
{
    size_t length = roce_encode(frame, ROCE_MAX_FRAME, packet);
    assert(length && roce_decode(decoded, frame, length));
}

static bool send_packet(void *context, unsigned int peer, const struct roce_packet *packet)
{
    struct test *test = context;
    struct worker *worker = &test->workers[peer];
    struct roce_packet decoded, feedback;
    uint8_t frame[ROCE_MAX_FRAME];
    wire_packet(packet, frame, &decoded);
    if (decoded.opcode == ROCE_READ_REQUEST) {
        ++test->read_requests;
        assert(!roce_read_responder_receive(&worker->read, &decoded, &feedback));
        return true;
    }

    if (test->inc.phase == INC_TRANSFER) {
        ++test->result_writes;
        if (test->workers[0].read.pending || test->workers[1].read.pending)
            test->streamed = true;
    }
    if (roce_responder_receive(&worker->write, &decoded, &feedback)) {
        assert(feedback.syndrome <= ROCE_ACK_NO_CREDIT);
        if (test->drop_ack && peer == 1 && test->inc.phase == INC_TRANSFER) {
            test->drop_ack = false;
        } else {
            worker->feedback = feedback;
            worker->pending_feedback = true;
        }
    }
    return true;
}

static void deliver(struct test *test, unsigned int peer, const struct roce_packet *packet, uint64_t now)
{
    struct roce_packet decoded;
    uint8_t frame[ROCE_MAX_FRAME];
    wire_packet(packet, frame, &decoded);
    inc_receive(&test->inc, peer, &decoded, now);
}

static void run(struct test *test, enum inc_operation op, uint32_t seq, uint32_t count, float *component)
{
    assert(inc_begin(&test->inc, op, seq, count, (uint8_t *)component, count * INC_WORD_BYTES));
    for (uint64_t tick = 1; tick <= 500 && test->inc.phase != INC_COMPLETE; ++tick) {
        uint64_t now = tick * 1000000;
        inc_poll(&test->inc, now, send_packet, test);
        assert(test->inc.phase != INC_FAILED);
        for (unsigned int i = 0; i < INC_WORKERS; ++i) {
            struct worker *worker = &test->workers[i];
            if (worker->pending_feedback) {
                deliver(test, i, &worker->feedback, now);
                worker->pending_feedback = false;
            }
            struct roce_packet reply;
            if ((i == 0 || tick % 2 == 0) &&
                roce_read_responder_packet(&worker->read, worker->read.cursor, &reply)) {
                if (test->drop_read && i == 1 && worker->read.cursor == PMTU)
                    test->drop_read = false;
                else
                    deliver(test, i, &reply, now);
                worker->read.cursor += (uint32_t)reply.payload_length;
                worker->read.pending = worker->read.cursor < worker->read.length;
            }
        }
    }
    assert(test->inc.phase == INC_COMPLETE);
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        assert(ntohl(test->workers[i].done) == seq);
}

int main(void)
{
    struct test test = {0};
    float component[COUNT];
    setup(&test);
    run(&test, INC_LD_REDUCE, 1, COUNT, component);
    assert(test.read_requests == 6 && test.result_writes == 0);
    for (unsigned int i = 0; i < COUNT; ++i) {
        assert(component[i] == 3 * (float)i);
        assert(test.workers[0].output[i] == 0 && test.workers[1].output[i] == 0);
        component[i] = 7 * (float)i;
    }
    puts("ld-reduce passed");

    run(&test, INC_BROADCAST, 2, COUNT, component);
    assert(test.read_requests == 6 && test.result_writes == 14);
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        assert(memcmp(test.workers[i].output, component, sizeof(component)) == 0);
    puts("broadcast passed");

    test.drop_read = test.drop_ack = true;
    test.streamed = false;
    run(&test, INC_ALLREDUCE, 3, COUNT - 1, NULL);
    assert(test.streamed && !test.drop_read && !test.drop_ack);
    assert(test.read_requests == 13 && test.result_writes > 28);
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        for (unsigned int j = 0; j < COUNT - 1; ++j)
            assert(test.workers[i].output[j] == 3 * (float)j);
        assert(test.workers[i].output[COUNT - 1] == component[COUNT - 1]);
    }
    puts("streamed allreduce with loss and retries passed");
    inc_destroy(&test.inc);
}
