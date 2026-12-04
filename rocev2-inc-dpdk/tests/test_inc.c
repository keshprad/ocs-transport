#include "inc_core.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { PMTU = 256, WINDOW = 3 * PMTU, COUNT = (2 * WINDOW + 12) / INC_WORD_BYTES };

struct worker {
    struct roce_read_responder read;
    struct roce_responder write;
    struct roce_responder gather;
    struct roce_region output_region;
    struct roce_region status_region;
    float input[COUNT + 1];
    float output[COUNT + 1];
    struct inc_status status;
    uint32_t load_seq;
    uint32_t uploaded_bytes;
    struct roce_packet feedback;
    bool pending_feedback;
};

struct test {
    struct inc_collective inc;
    struct worker workers[INC_WORKERS];
    bool drop_read;
    bool drop_ack;
    bool drop_grant_ack;
    bool drop_gather_ack;
    bool streamed;
    bool gather_started;
    bool independent_load;
    uint32_t read_requests;
    uint32_t result_writes;
    uint32_t uploads;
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
        worker->gather = (struct roce_responder) {
            .qp = write, .expected = ROCE_PSN_MASK - i,
            .region = { .address = 0x1000, .rkey = 4, .size = WINDOW },
        };
        for (unsigned int j = 0; j < COUNT; ++j)
            worker->input[j] = (i + 1) * (float)j;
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
    assert(!inc_begin(inc, INC_ALLREDUCE, 1, COUNT + 1, NULL, 0));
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
        if (test->inc.operation == INC_ALLREDUCE) {
            assert(test->workers[test->inc.owner].load_seq == test->inc.sequence);
            test->independent_load |= test->workers[test->inc.owner ^ 1U].load_seq != test->inc.sequence;
        }
        ++test->read_requests;
        assert(!roce_read_responder_receive(&worker->read, &decoded, &feedback));
        return true;
    }

    if (test->inc.phase == INC_TRANSFER) {
        if (test->inc.operation == INC_ALLREDUCE)
            assert(peer == test->inc.owner);
        ++test->result_writes;
        if (test->workers[0].read.pending || test->workers[1].read.pending)
            test->streamed = true;
    }
    if (test->inc.phase == INC_GATHER_FORWARD)
        assert(peer != test->inc.owner && test->gather_started);
    if (roce_responder_receive(&worker->write, &decoded, &feedback)) {
        assert(feedback.syndrome <= ROCE_ACK_NO_CREDIT);
        if (test->drop_ack && peer == 1 && test->inc.phase == INC_TRANSFER) {
            test->drop_ack = false;
        } else if (test->drop_grant_ack && test->inc.phase == INC_GATHER_GRANT) {
            test->drop_grant_ack = false;
        } else if (test->drop_gather_ack && test->inc.phase == INC_GATHER_FORWARD) {
            test->drop_gather_ack = false;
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

static void check_owner_outputs(const struct test *test)
{
    for (unsigned int rank = 0; rank < INC_WORKERS; ++rank) {
        const struct worker *worker = &test->workers[rank];
        struct inc_shard shard = inc_get_shard(rank, test->inc.size);
        uint32_t first = shard.offset / INC_WORD_BYTES;
        uint32_t end = first + shard.length / INC_WORD_BYTES;
        for (uint32_t i = 0; i < test->inc.size / INC_WORD_BYTES; ++i) {
            float expected = i >= first && i < end ? 3 * (float)i : -1;
            assert(worker->output[i] == expected);
        }
    }
}

static void upload_window(struct test *test, unsigned int rank, uint64_t now)
{
    struct worker *worker = &test->workers[rank];
    uint32_t end = ntohl(worker->status.gather_end);
    if (end == worker->uploaded_bytes)
        return;
    struct inc_shard shard = inc_get_shard(rank, test->inc.size);
    uint32_t length = end - worker->uploaded_bytes;
    assert(end > worker->uploaded_bytes && end <= shard.length && length <= WINDOW);
    assert(!inc_gather_target(&test->inc, rank ^ 1U, length));
    uint8_t *target = inc_gather_target(&test->inc, rank, length);
    assert(target);
    if (!test->gather_started) {
        check_owner_outputs(test);
        test->gather_started = true;
    }
    memset(target, 0xff, length);
    worker->gather.buffer = target;
    struct roce_requester upload;
    struct roce_qp qp = reverse_qp(worker->gather.qp);
    struct roce_region inbox = worker->gather.region;
    assert(roce_requester_init(&upload, &qp, worker->gather.expected, inbox, 7, ROCE_SEND_WINDOW_DEFAULT));
    upload.total = (length + PMTU - 1) / PMTU;
    const uint8_t *payload = (const uint8_t *)worker->output + shard.offset + worker->uploaded_bytes;
    for (uint32_t i = 0; i < upload.total; ++i) {
        struct roce_packet packet, decoded, feedback;
        uint8_t frame[ROCE_MAX_FRAME];
        roce_requester_write_packet(&upload, i, i, payload + i * PMTU,
                                    inbox.address, inbox.rkey, length, &packet);
        wire_packet(&packet, frame, &decoded);
        bool ack = roce_responder_receive(&worker->gather, &decoded, &feedback);
        roce_requester_sent(&upload, 1, now);
        if (ack)
            roce_requester_feedback(&upload, &feedback, now);
    }
    assert(upload.acked == upload.total);
    inc_gather_uploaded(&test->inc);
    worker->uploaded_bytes = end;
    ++test->uploads;
}

static void worker_collective_step(struct test *test, unsigned int rank, uint64_t tick)
{
    struct worker *worker = &test->workers[rank];
    uint32_t seq = test->inc.sequence;
    if (ntohl(worker->status.ready_seq) == seq && worker->load_seq != seq && (rank || tick > 7)) {
        struct inc_shard shard = inc_get_shard(rank, test->inc.size);
        assert(!inc_request_shard(&test->inc, rank, seq, shard.offset, shard.length + INC_WORD_BYTES));
        assert(inc_request_shard(&test->inc, rank, seq, shard.offset, shard.length));
        assert(!inc_request_shard(&test->inc, rank, seq, shard.offset, shard.length));
        worker->load_seq = seq;
    }
    upload_window(test, rank, tick * UINT64_C(1000000));
}

static void run(struct test *test, enum inc_operation op, uint32_t seq, uint32_t count, float *component)
{
    if (op == INC_ALLREDUCE) {
        test->gather_started = false;
        for (unsigned int rank = 0; rank < INC_WORKERS; ++rank) {
            struct worker *worker = &test->workers[rank];
            worker->uploaded_bytes = 0;
            worker->status.gather_end = 0;
            for (uint32_t i = 0; i < count; ++i)
                worker->output[i] = -1;
        }
    }
    assert(inc_begin(&test->inc, op, seq, count, (uint8_t *)component, count * INC_WORD_BYTES));
    assert(!inc_gather_target(&test->inc, 0, PMTU));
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
            if (op == INC_ALLREDUCE)
                worker_collective_step(test, i, tick);
        }
    }
    assert(test->inc.phase == INC_COMPLETE);
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        assert(ntohl(test->workers[i].status.done_seq) == seq);
}

int main(void)
{
    struct test test = {0};
    float component[COUNT];
    setup(&test);
    check_mcr_bindings(&test);
    puts("MCR lookup and range validation passed");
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

    test.drop_read = test.drop_ack = test.drop_grant_ack = test.drop_gather_ack = true;
    test.streamed = false;
    run(&test, INC_ALLREDUCE, 3, COUNT, NULL);
    assert(test.streamed && test.independent_load &&
           !test.drop_read && !test.drop_ack && !test.drop_grant_ack && !test.drop_gather_ack);
    assert(test.read_requests == 15 && test.uploads == 4);
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        for (unsigned int j = 0; j < COUNT; ++j)
            assert(test.workers[i].output[j] == 3 * (float)j);
    puts("worker-owned reduction loads and separate allgather with retries passed");

    run(&test, INC_ALLREDUCE, 4, 1, NULL);
    assert(test.read_requests == 17 && test.uploads == 5);
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        assert(test.workers[i].output[0] == 0);
        assert(test.workers[i].output[1] == 3);
    }
    puts("repeated allreduce with an empty shard passed");
    inc_destroy(&test.inc);
}
