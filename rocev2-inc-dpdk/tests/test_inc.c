#include "inc_core.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { PMTU = 256, WINDOW = 3 * PMTU, COUNT = (2 * WINDOW + 12) / INC_WORD_BYTES };

struct worker {
    struct roce_read_responder read;
    struct roce_responder write;
    struct roce_region output_region;
    struct roce_region status_region;
    float input[COUNT + 1];
    float output[COUNT + 1];
    struct inc_status status;
    struct roce_packet feedback;
    bool pending_feedback;
};

struct test {
    struct inc_collective inc;
    struct worker workers[INC_WORKERS];
    bool drop_read;
    bool drop_ack;
    bool streamed;
    uint32_t read_requests[INC_WORKERS];
    uint32_t result_writes[INC_WORKERS];
};

static struct roce_qp reverse_qp(struct roce_qp qp)
{
    return (struct roce_qp) { .local = qp.peer, .peer = qp.local, .pmtu = qp.pmtu,
                              .local_qpn = qp.peer_qpn, .peer_qpn = qp.local_qpn };
}

static uint8_t *resolve(void *context, uint32_t rkey, uint64_t address, uint32_t size)
{
    struct worker *worker = context;
    uint64_t offset = address - worker->output_region.address;
    if (rkey == worker->output_region.rkey && offset <= worker->output_region.size &&
        size <= worker->output_region.size - offset)
        return (uint8_t *)worker->output + offset;
    offset = address - worker->status_region.address;
    if (rkey == worker->status_region.rkey && size == INC_WORD_BYTES && offset % INC_WORD_BYTES == 0 &&
        offset <= sizeof(worker->status) - size)
        return (uint8_t *)&worker->status + offset;
    return NULL;
}

static void setup(struct test *test)
{
    struct inc_peer peers[INC_WORKERS];
    struct roce_region bindings[INC_MCR_COUNT][INC_WORKERS];
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct roce_qp read = { .local.ipv4 = 0xc0000201, .peer.ipv4 = 0xc0000202 + i,
                                .local_qpn = 1 + 2 * i, .peer_qpn = 10 + 2 * i, .pmtu = PMTU };
        struct roce_qp write = read;
        ++write.local_qpn;
        ++write.peer_qpn;
        struct worker *worker = &test->workers[i];
        uint64_t base = 0x10000 * (i + 1);
        uint32_t key = 0x100 * (i + 1);
        bindings[INC_MCR_INPUT][i] = (struct roce_region) {
            .address = base, .rkey = key + 1, .size = (COUNT + (i == 0)) * INC_WORD_BYTES,
        };
        worker->output_region = bindings[INC_MCR_OUTPUT][i] = (struct roce_region) {
            .address = base + 0x1000, .rkey = key + 2, .size = (COUNT + (i == 1)) * INC_WORD_BYTES,
        };
        worker->status_region = (struct roce_region) {
            .address = base + 0x2000, .rkey = key + 3, .size = sizeof(worker->status),
        };
        peers[i] = (struct inc_peer) {
            .read_qp = read, .write_qp = write, .status = worker->status_region,
            .read_psn = ROCE_PSN_MASK - i, .write_psn = ROCE_PSN_MASK - 1 - i,
        };
        worker->read = (struct roce_read_responder) {
            .qp = reverse_qp(read), .expected = peers[i].read_psn, .region = bindings[INC_MCR_INPUT][i],
            .buffer = (const uint8_t *)worker->input,
        };
        worker->write = (struct roce_responder) {
            .qp = reverse_qp(write), .expected = peers[i].write_psn,
            .resolve = resolve, .target_context = worker,
        };
        for (unsigned int j = 0; j < COUNT; ++j)
            worker->input[j] = (i + 1) * (float)j + 10 * (float)i;
    }
    assert(inc_init(&test->inc, peers, bindings, WINDOW));
}

static void check_mcr_bindings(struct test *test)
{
    struct inc_collective *inc = &test->inc;
    const struct inc_mcr *input = &inc->mcrs[INC_MCR_INPUT];
    const struct inc_mcr *output = &inc->mcrs[INC_MCR_OUTPUT];
    struct inc_remote remote;
    assert(input->id == INC_MCR_INPUT && input->expected_responses == INC_WORKERS);
    assert(output->id == INC_MCR_OUTPUT && !output->expected_responses);
    assert(input->size == COUNT * INC_WORD_BYTES && output->size == COUNT * INC_WORD_BYTES);
    assert(input->start_address + input->size < output->start_address);
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        const struct worker *worker = &test->workers[i];
        assert(inc_mcr_resolve(inc, input->start_address + PMTU, INC_WORD_BYTES, i, &remote));
        assert(remote.region.address == worker->read.region.address + PMTU);
        assert(remote.region.rkey == worker->read.region.rkey && remote.region.size == INC_WORD_BYTES);
        assert(remote.qp->peer_qpn == worker->read.qp.local_qpn);
        assert(inc_mcr_resolve(inc, output->start_address + PMTU, INC_WORD_BYTES, i, &remote));
        assert(remote.region.address == worker->output_region.address + PMTU);
        assert(remote.region.rkey == worker->output_region.rkey && remote.region.size == INC_WORD_BYTES);
        assert(remote.qp->peer_qpn == worker->write.qp.local_qpn);
    }
    assert(!inc_mcr_resolve(inc, input->start_address - 1, INC_WORD_BYTES, 0, &remote));
    assert(!inc_mcr_resolve(inc, input->start_address + input->size - 1, INC_WORD_BYTES, 0, &remote));
    assert(!inc_mcr_resolve(inc, output->start_address + output->size - 1, INC_WORD_BYTES, 1, &remote));
    assert(!inc_mcr_resolve(inc, output->start_address + output->size, INC_WORD_BYTES, 0, &remote));
    assert(!inc_mcr_resolve(inc, output->start_address, INC_WORD_BYTES, INC_WORKERS, &remote));
    assert(!inc_begin(inc, INC_LD_REDUCE, 1, COUNT + 1, 0));
    assert(!inc_begin(inc, INC_BROADCAST, 1, COUNT, INC_WORKERS));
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
        assert(test->inc.operation != INC_BROADCAST || peer == test->inc.root);
        ++test->read_requests[peer];
        assert(!roce_read_responder_receive(&worker->read, &decoded, &feedback));
        return true;
    }

    if (test->inc.phase == INC_TRANSFER) {
        assert(test->inc.operation != INC_LD_REDUCE || peer == test->inc.root);
        ++test->result_writes[peer];
        if (test->workers[0].read.pending || test->workers[1].read.pending)
            test->streamed = true;
    }
    if (roce_responder_receive(&worker->write, &decoded, &feedback)) {
        assert(feedback.syndrome <= ROCE_ACK_NO_CREDIT);
        if (test->drop_ack && test->inc.phase == INC_TRANSFER) {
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

static void run(struct test *test, enum inc_operation operation, uint32_t seq,
                uint32_t count, unsigned int root)
{
    test->streamed = false;
    memset(test->read_requests, 0, sizeof(test->read_requests));
    memset(test->result_writes, 0, sizeof(test->result_writes));
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        for (unsigned int j = 0; j <= COUNT; ++j)
            test->workers[i].output[j] = -1;

    assert(inc_begin(&test->inc, operation, seq, count, root));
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
    for (unsigned int rank = 0; rank < INC_WORKERS; ++rank) {
        const struct worker *worker = &test->workers[rank];
        assert(ntohl(worker->status.done_seq) == seq);
        for (uint32_t i = 0; i < count; ++i) {
            float expected = -1;
            if (operation == INC_BROADCAST)
                expected = test->workers[root].input[i];
            else if (rank == root)
                expected = test->workers[0].input[i] + test->workers[1].input[i];
            assert(worker->output[i] == expected);
        }
        assert(worker->output[count] == -1);
    }
}

int main(void)
{
    struct test test = {0};
    setup(&test);
    check_mcr_bindings(&test);
    puts("MCR lookup and range validation passed");

    test.drop_read = test.drop_ack = true;
    run(&test, INC_LD_REDUCE, 1, COUNT, 1);
    assert(test.read_requests[0] == 3 && test.read_requests[1] == 4);
    assert(test.result_writes[0] == 0 && test.result_writes[1] > 7);
    assert(test.streamed && !test.drop_read && !test.drop_ack);
    run(&test, INC_LD_REDUCE, 2, 1, 0);
    assert(test.read_requests[0] == 1 && test.read_requests[1] == 1);
    assert(test.result_writes[0] == 1 && test.result_writes[1] == 0);
    puts("ld-reduce to either root, streaming and retries passed");

    run(&test, INC_BROADCAST, 3, COUNT - 1, 0);
    assert(test.read_requests[0] == 3 && test.read_requests[1] == 0);
    assert(test.result_writes[0] == 7 && test.result_writes[1] == 7);
    assert(test.streamed);
    run(&test, INC_BROADCAST, 4, 1, 1);
    assert(test.read_requests[0] == 0 && test.read_requests[1] == 1);
    assert(test.result_writes[0] == 1 && test.result_writes[1] == 1);
    puts("broadcast from either root passed");
    inc_destroy(&test.inc);
}
