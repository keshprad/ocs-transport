#include "inc_core.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PMTU = 256, WINDOW = 3 * PMTU, COUNT = (2 * WINDOW + 12) / INC_WORD_BYTES, MAX_TEST_RANKS = 40 };

struct worker {
    struct roce_read_responder read;
    struct roce_responder write;
    struct roce_region output_region;
    struct roce_region status_region;
    float *input;
    float *output;
    struct inc_status status;
    struct roce_packet feedback;
    bool pending_feedback;
};

struct test {
    struct inc_collective inc;
    struct worker workers[MAX_TEST_RANKS];
    void *scratch;
    size_t scratch_size;
    uint32_t capacity;
    uint32_t ranks;
    bool drop_read;
    bool drop_ack;
    bool replay_read;
    bool rank_one_first;
    bool streamed;
    uint32_t read_requests[MAX_TEST_RANKS];
    uint32_t result_writes[MAX_TEST_RANKS];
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

static void setup(struct test *test, uint32_t ranks, uint32_t window, uint32_t capacity)
{
    assert(ranks && ranks <= MAX_TEST_RANKS);
    test->ranks = ranks;
    test->capacity = capacity;
    struct inc_peer peers[MAX_TEST_RANKS];
    for (unsigned int i = 0; i < test->ranks; ++i) {
        struct roce_qp read = { .local.ipv4 = 0xc0000201, .peer.ipv4 = 0xc0000202 + i,
                                .local_qpn = 1 + 2 * i, .peer_qpn = 10 + 2 * i, .pmtu = PMTU };
        struct roce_qp write = read;
        ++write.local_qpn;
        ++write.peer_qpn;
        struct worker *worker = &test->workers[i];
        worker->input = calloc(capacity + 1, sizeof(*worker->input));
        worker->output = calloc(capacity + 1, sizeof(*worker->output));
        assert(worker->input && worker->output);
        uint64_t base = ((uint64_t)i + 1) << 32;
        uint32_t key = 0x100 * (i + 1);
        struct roce_region input_region = {
            .address = base, .rkey = key + 1, .size = (capacity + (i > 0)) * INC_WORD_BYTES,
        };
        worker->output_region = (struct roce_region) {
            .address = base + 0x1000000, .rkey = key + 2, .size = (capacity + (i > 0)) * INC_WORD_BYTES,
        };
        worker->status_region = (struct roce_region) {
            .address = base + 0x2000000, .rkey = key + 3, .size = sizeof(worker->status),
        };
        peers[i] = (struct inc_peer) {
            .read_qp = read, .write_qp = write, .status = worker->status_region,
            .bindings = { [INC_MCR_INPUT] = input_region, [INC_MCR_OUTPUT] = worker->output_region },
            .read_psn = ROCE_PSN_MASK - i, .write_psn = ROCE_PSN_MASK - 1 - i,
        };
        worker->read = (struct roce_read_responder) {
            .qp = reverse_qp(read), .expected = peers[i].read_psn, .region = input_region,
            .buffer = (const uint8_t *)worker->input,
        };
        worker->write = (struct roce_responder) {
            .qp = reverse_qp(write), .expected = peers[i].write_psn,
            .resolve = resolve, .target_context = worker,
        };
        for (unsigned int j = 0; j < capacity; ++j)
            worker->input[j] = (i + 1) * (float)(j % 251) + 10 * (float)i;
    }
    assert(inc_init(&test->inc, peers, ranks, window));
    test->scratch_size = inc_scratch_bytes(&test->inc, INC_LD_REDUCE);
    test->scratch = malloc(test->scratch_size);
    assert(test->scratch);
}

static void destroy(struct test *test)
{
    for (uint32_t i = 0; i < test->ranks; ++i) {
        free(test->workers[i].input);
        free(test->workers[i].output);
    }
    free(test->scratch);
    inc_destroy(&test->inc);
}

static bool begin(struct test *test, enum inc_operation operation, uint32_t seq, uint32_t count, uint32_t root)
{
    const struct inc_command command = { .operation = operation, .sequence = seq, .count = count, .root = root };
    return inc_begin(&test->inc, &command, test->scratch, test->scratch_size);
}

static void check_mcr_bindings(struct test *test)
{
    struct inc_collective *inc = &test->inc;
    const struct inc_mcr *input = &inc->mcrs[INC_MCR_INPUT];
    const struct inc_mcr *output = &inc->mcrs[INC_MCR_OUTPUT];
    struct inc_remote remote;
    assert(input->id == INC_MCR_INPUT && inc->rank_count == test->ranks);
    assert(output->id == INC_MCR_OUTPUT);
    assert(input->size == COUNT * INC_WORD_BYTES && output->size == COUNT * INC_WORD_BYTES);
    assert(input->start_address + input->size < output->start_address);
    for (unsigned int i = 0; i < test->ranks; ++i) {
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
    assert(!inc_mcr_resolve(inc, output->start_address + output->size - 1, INC_WORD_BYTES, 0, &remote));
    assert(!inc_mcr_resolve(inc, output->start_address + output->size, INC_WORD_BYTES, 0, &remote));
    assert(!inc_mcr_resolve(inc, output->start_address, INC_WORD_BYTES, test->ranks, &remote));
    assert(!begin(test, INC_LD_REDUCE, 1, COUNT + 1, 0));
    assert(!begin(test, INC_BROADCAST, 1, COUNT, test->ranks));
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
        for (uint32_t rank = 0; rank < test->ranks; ++rank)
            if (test->workers[rank].read.pending)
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
    for (unsigned int i = 0; i < test->ranks; ++i)
        for (unsigned int j = 0; j <= test->capacity; ++j)
            test->workers[i].output[j] = -1;

    assert(begin(test, operation, seq, count, root));
    for (uint64_t tick = 1; tick <= 20000 && test->inc.phase != INC_COMPLETE; ++tick) {
        uint64_t now = tick * 1000000;
        inc_poll(&test->inc, now, send_packet, test);
        assert(test->inc.phase != INC_FAILED);
        for (unsigned int i = 0; i < test->ranks; ++i) {
            struct worker *worker = &test->workers[i];
            if (worker->pending_feedback) {
                deliver(test, i, &worker->feedback, now);
                worker->pending_feedback = false;
            }
            struct roce_packet reply;
            unsigned int first = test->rank_one_first ? 1 : 0;
            if ((i == first || tick % 2 == 0) &&
                roce_read_responder_packet(&worker->read, worker->read.cursor, &reply)) {
                if (test->drop_read && i == 1 && worker->read.cursor == PMTU)
                    test->drop_read = false;
                else {
                    deliver(test, i, &reply, now);
                    if (test->replay_read && i == first) {
                        deliver(test, i, &reply, now);
                        test->replay_read = false;
                    }
                }
                worker->read.cursor += (uint32_t)reply.payload_length;
                worker->read.pending = worker->read.cursor < worker->read.length;
            }
        }
    }
    assert(test->inc.phase == INC_COMPLETE);
    for (unsigned int rank = 0; rank < test->ranks; ++rank) {
        const struct worker *worker = &test->workers[rank];
        assert(ntohl(worker->status.done_seq) == seq);
        for (uint32_t i = 0; i < count; ++i) {
            float expected = -1;
            if (operation == INC_BROADCAST)
                expected = test->workers[root].input[i];
            else if (rank == root) {
                expected = test->workers[0].input[i];
                for (uint32_t j = 1; j < test->ranks; ++j)
                    expected += test->workers[j].input[i];
            }
            assert(worker->output[i] == expected);
        }
        assert(worker->output[count] == -1);
    }
}

static void check_ready(void)
{
    struct inc_round a = {0}, b = {0};
    uint32_t ready_a[2] = {0}, ready_b[2] = {0};
    struct inc_ready first = {
        .sequence = htonl(1), .operation = htonl(INC_LD_REDUCE), .count = htonl(COUNT), .root = htonl(1),
    };
    struct inc_ready second = { .sequence = htonl(1), .operation = htonl(INC_BROADCAST),
                                .count = htonl(COUNT - 1), .root = htonl(0) };
    assert(inc_record_ready(&a, &ready_a[0], &first, 2));
    assert(inc_record_ready(&b, &ready_b[1], &second, 2));
    assert(!inc_record_ready(&a, &ready_a[0], &first, 2));
    assert(!inc_record_ready(&a, &ready_a[1], &second, 2));
    struct inc_ready mismatch = first;
    mismatch.count = second.count;
    assert(!inc_record_ready(&a, &ready_a[1], &mismatch, 2));
    mismatch = first;
    mismatch.root = second.root;
    assert(!inc_record_ready(&a, &ready_a[1], &mismatch, 2));
    mismatch = first;
    mismatch.sequence = htonl(2);
    assert(!inc_record_ready(&a, &ready_a[1], &mismatch, 2));
    assert(inc_record_ready(&a, &ready_a[1], &first, 2));
    assert(inc_record_ready(&b, &ready_b[0], &second, 2));
    assert(a.ready_count == 2 && a.pending.operation == INC_LD_REDUCE && a.pending.root == 1);
    assert(b.ready_count == 2 && b.pending.operation == INC_BROADCAST && b.pending.count == COUNT - 1);
    puts("READY agreement, duplicate rejection, and independent group sequences passed");
}

int main(void)
{
    struct test test = {0};
    setup(&test, 2, WINDOW, COUNT);
    check_mcr_bindings(&test);
    puts("MCR lookup and range validation passed");

    test.drop_read = test.drop_ack = test.replay_read = true;
    run(&test, INC_LD_REDUCE, 1, COUNT, 1);
    assert(test.read_requests[0] == 3 && test.read_requests[1] == 4);
    assert(test.result_writes[0] == 0 && test.result_writes[1] > 7);
    assert(test.streamed && !test.drop_read && !test.drop_ack && !test.replay_read);
    test.rank_one_first = true;
    run(&test, INC_LD_REDUCE, 2, 1, 0);
    assert(test.read_requests[0] == 1 && test.read_requests[1] == 1);
    assert(test.result_writes[0] == 1 && test.result_writes[1] == 0);
    test.rank_one_first = false;
    puts("ld-reduce with either arrival order, a READ replay, streaming, and retries passed");

    run(&test, INC_BROADCAST, 3, COUNT - 1, 0);
    assert(test.read_requests[0] == 3 && test.read_requests[1] == 0);
    assert(test.result_writes[0] == 7 && test.result_writes[1] == 7);
    assert(test.streamed);
    run(&test, INC_BROADCAST, 4, 1, 1);
    assert(test.read_requests[0] == 0 && test.read_requests[1] == 1);
    assert(test.result_writes[0] == 1 && test.result_writes[1] == 1);
    test.drop_read = test.drop_ack = true;
    run(&test, INC_BROADCAST, 5, COUNT - 1, 1);
    assert(!test.drop_read && !test.drop_ack);
    puts("broadcast from either root and retries passed");
    destroy(&test);

    test = (struct test){0};
    setup(&test, MAX_TEST_RANKS, WINDOW, COUNT);
    test.workers[0].input[0] = 16777216.0f;
    test.workers[1].input[0] = 1.0f;
    test.workers[2].input[0] = -16777216.0f;
    run(&test, INC_LD_REDUCE, 1, COUNT, MAX_TEST_RANKS - 1);
    run(&test, INC_BROADCAST, 2, COUNT - 1, MAX_TEST_RANKS - 2);
    assert(test.read_requests[MAX_TEST_RANKS - 2] == 3 && test.result_writes[MAX_TEST_RANKS - 1] == 7);
    destroy(&test);
    puts("Forty ranks, rank-ordered sum, and changing roots and operations passed");

    test = (struct test){0};
    const uint32_t large = INC_WINDOW_BYTES / INC_WORD_BYTES + 3;
    setup(&test, 1, INC_WINDOW_BYTES, large);
    run(&test, INC_LD_REDUCE, 1, large, 0);
    assert(test.read_requests[0] == 2 && test.streamed);
    run(&test, INC_BROADCAST, 2, large - 1, 0);
    assert(test.read_requests[0] == 2 && test.streamed);
    destroy(&test);
    puts("Single rank and 1 MiB window boundary passed");

    check_ready();
}
