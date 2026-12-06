#include "inc_core.h"

#include <arpa/inet.h>
#include <float.h>
#include <stdlib.h>
#include <string.h>

enum { INC_RETRIES = 7, INC_TX_BURST = 32 };
static const uint64_t retry_timeout_ns = UINT64_C(10000000);

_Static_assert(sizeof(float) == INC_WORD_BYTES && FLT_RADIX == 2 && FLT_MANT_DIG == 24,
               "The INC PoC requires IEEE FP32");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "The INC PoC uses little-endian FP32");

static uint32_t packet_count(uint32_t size, uint32_t pmtu)
{
    return (size - 1) / pmtu + 1;
}

static bool region_covers(struct roce_region region, uint32_t size)
{
    return size <= region.size && region.size && region.size - 1 <= UINT64_MAX - region.address;
}

bool inc_record_ready(struct inc_round *round, uint32_t *last_ready, const struct inc_ready *wire,
                      uint32_t rank_count)
{
    uint32_t operation = ntohl(wire->operation);
    struct inc_command cmd = {
        .sequence = ntohl(wire->sequence), .operation = operation,
        .count = ntohl(wire->count), .root = ntohl(wire->root),
    };
    if (!cmd.sequence || cmd.sequence - 1 != round->sequence ||
        cmd.sequence - 1 != *last_ready || round->ready_count >= rank_count ||
        operation > INC_BROADCAST || !cmd.count || cmd.count > UINT32_MAX / INC_WORD_BYTES ||
        cmd.root >= rank_count)
        return false;
    if (round->ready_count && (round->pending.operation != cmd.operation ||
                              round->pending.count != cmd.count || round->pending.root != cmd.root))
        return false;
    round->pending = cmd;
    ++round->ready_count;
    *last_ready = cmd.sequence;
    return true;
}

static const struct inc_mcr *lookup_mcr(const struct inc_collective *inc, uint64_t address, uint32_t length)
{
    if (!length)
        return NULL;
    for (unsigned int i = 0; i < INC_MCR_COUNT; ++i) {
        const struct inc_mcr *mcr = &inc->mcrs[i];
        uint64_t offset = address - mcr->start_address;
        if (address >= mcr->start_address && offset < mcr->size && length <= mcr->size - offset)
            return mcr;
    }
    return NULL;
}

bool inc_mcr_resolve(const struct inc_collective *inc, uint64_t address, uint32_t length,
                     unsigned int target, struct inc_remote *remote)
{
    const struct inc_mcr *mcr = lookup_mcr(inc, address, length);
    if (!mcr || target >= inc->rank_count)
        return false;
    const struct inc_peer *peer = &inc->members[target].peer;
    struct roce_region region = peer->bindings[mcr->id];
    region.address += address - mcr->start_address;
    region.size = length;
    *remote = (struct inc_remote) {
        .region = region,
        .qp = mcr->id == INC_MCR_INPUT ? &peer->read_qp : &peer->write_qp,
    };
    return true;
}

bool inc_init(struct inc_collective *inc, const struct inc_peer *peers, uint32_t rank_count,
              uint32_t window_bytes)
{
    if (!rank_count)
        return false;
    uint16_t pmtu = peers[0].read_qp.pmtu;
    if (!roce_valid_pmtu(pmtu) || !window_bytes || window_bytes % pmtu ||
        window_bytes / pmtu >= ROCE_PSN_HALF_RANGE || rank_count > SIZE_MAX / window_bytes)
        return false;
    for (uint32_t i = 0; i < rank_count; ++i) {
        if (peers[i].read_qp.pmtu != pmtu || peers[i].write_qp.pmtu != pmtu ||
            peers[i].read_psn > ROCE_PSN_MASK || peers[i].write_psn > ROCE_PSN_MASK ||
            !region_covers(peers[i].status, sizeof(struct inc_status)))
            return false;
    }
    struct inc_mcr mcrs[INC_MCR_COUNT];
    for (unsigned int i = 0; i < INC_MCR_COUNT; ++i) {
        struct inc_mcr *mcr = &mcrs[i];
        /* Reserve a separate 32-bit offset space for each MCR. */
        *mcr = (struct inc_mcr) {
            .id = i,
            .start_address = ((uint64_t)i + 1) << 32,
            .size = UINT32_MAX,
        };
        for (uint32_t rank = 0; rank < rank_count; ++rank) {
            struct roce_region region = peers[rank].bindings[i];
            if (!region_covers(region, 1))
                return false;
            if (region.size < mcr->size)
                mcr->size = (uint32_t)region.size;
        }
    }
    struct inc_member *members = calloc(rank_count, sizeof(*members));
    if (!members)
        return false;
    for (uint32_t i = 0; i < rank_count; ++i)
        members[i].peer = peers[i];
    *inc = (struct inc_collective) {
        .members = members, .rank_count = rank_count, .window_bytes = window_bytes,
    };
    memcpy(inc->mcrs, mcrs, sizeof(inc->mcrs));
    return true;
}

void inc_destroy(struct inc_collective *inc)
{
    free(inc->reduction);
    free(inc->members);
}

size_t inc_scratch_bytes(const struct inc_collective *inc, enum inc_operation operation)
{
    return (size_t)(operation == INC_LD_REDUCE && inc->rank_count > 2 ? inc->rank_count : 1) *
        inc->window_bytes;
}

static bool reads_rank(const struct inc_collective *inc, uint32_t rank)
{
    return inc->operation == INC_LD_REDUCE || rank == inc->root;
}

static bool writes_rank(const struct inc_collective *inc, uint32_t rank)
{
    return inc->phase == INC_NOTIFY || inc->operation == INC_BROADCAST || rank == inc->root;
}

static uint8_t *input_window(const struct inc_collective *inc, uint32_t rank)
{
    return inc->storage + (size_t)rank * inc->window_bytes;
}

static void reset_requester(struct roce_requester *requester, const struct roce_qp *qp,
                            uint32_t psn, struct roce_region region, uint32_t packets)
{
    if (!roce_requester_init(requester, qp, psn, region, INC_RETRIES, ROCE_SEND_WINDOW_DEFAULT))
        abort();
    requester->total = packets;
}

static void start_writes(struct inc_collective *inc, bool data)
{
    const struct inc_mcr *output = &inc->mcrs[INC_MCR_OUTPUT];
    uint16_t pmtu = inc->members[0].peer.write_qp.pmtu;
    uint32_t packets = data ? packet_count(inc->length, pmtu) : 1;
    for (uint32_t i = 0; i < inc->rank_count; ++i) {
        if (!writes_rank(inc, i))
            continue;
        struct inc_member *member = &inc->members[i];
        const struct inc_peer *peer = &member->peer;
        struct inc_remote remote = { .region = peer->status, .qp = &peer->write_qp };
        if (data && !inc_mcr_resolve(inc, output->start_address + inc->offset, inc->length, i, &remote)) {
            inc->phase = INC_FAILED;
            return;
        }
        reset_requester(&member->write, remote.qp, peer->write_psn, remote.region, packets);
    }
}

static void start_window(struct inc_collective *inc)
{
    uint32_t remaining = inc->size - inc->offset;
    inc->length = remaining < inc->window_bytes ? remaining : inc->window_bytes;
    inc->ready_packets = 0;
    uint32_t packets = packet_count(inc->length, inc->members[0].peer.read_qp.pmtu);
    if (inc->operation == INC_LD_REDUCE)
        memset(inc->reduction, 0, (size_t)packets * sizeof(*inc->reduction));
    const struct inc_mcr *input = &inc->mcrs[INC_MCR_INPUT];
    for (uint32_t i = 0; i < inc->rank_count; ++i) {
        if (!reads_rank(inc, i))
            continue;
        struct inc_remote remote;
        if (!inc_mcr_resolve(inc, input->start_address + inc->offset, inc->length, i, &remote)) {
            inc->phase = INC_FAILED;
            return;
        }
        struct inc_member *member = &inc->members[i];
        reset_requester(&member->read, remote.qp, member->peer.read_psn, remote.region, packets);
    }
    inc->phase = INC_TRANSFER;
    start_writes(inc, true);
}

bool inc_begin(struct inc_collective *inc, const struct inc_command *command,
               void *storage, size_t storage_size)
{
    enum inc_operation operation = command->operation;
    if ((inc->phase != INC_IDLE && inc->phase != INC_COMPLETE) || !command->sequence ||
        !command->count || command->count > UINT32_MAX / INC_WORD_BYTES ||
        command->root >= inc->rank_count || (unsigned int)operation > INC_BROADCAST ||
        !storage || storage_size < inc_scratch_bytes(inc, operation))
        return false;
    uint32_t size = command->count * INC_WORD_BYTES;
    if (size > inc->mcrs[INC_MCR_INPUT].size || size > inc->mcrs[INC_MCR_OUTPUT].size)
        return false;
    if (operation == INC_LD_REDUCE && !inc->reduction) {
        inc->reduction = calloc(inc->window_bytes / inc->members[0].peer.read_qp.pmtu,
                                sizeof(*inc->reduction));
        if (!inc->reduction)
            return false;
    }
    inc->operation = operation;
    inc->root = command->root;
    inc->storage = storage;
    inc->notification = htonl(command->sequence);
    inc->size = size;
    inc->offset = 0;
    start_window(inc);
    return inc->phase != INC_FAILED;
}

static void add_span(uint8_t *result, const uint8_t *left, const uint8_t *right, uint32_t length)
{
    for (uint32_t offset = 0; offset < length; offset += INC_WORD_BYTES) {
        float sum, value;
        memcpy(&sum, left + offset, sizeof(sum));
        memcpy(&value, right + offset, sizeof(value));
        sum += value;
        memcpy(result + offset, &sum, sizeof(sum));
    }
}

static void reduce_span(struct inc_collective *inc, unsigned int peer, uint32_t offset,
                        const struct roce_packet *packet)
{
    const uint32_t index = inc->members[peer].read.acked - 1;
    struct inc_reduction_span *span = &inc->reduction[index];
    uint8_t *result = inc->storage + offset;
    const uint32_t bytes = packet->payload_length;
    if (inc->rank_count <= 2) {
        if (!span->contributions)
            memcpy(result, packet->payload, bytes);
        else if (peer == 0)
            add_span(result, packet->payload, result, bytes);
        else
            add_span(result, result, packet->payload, bytes);
    } else {
        memcpy(input_window(inc, peer) + offset, packet->payload, bytes);
        if (span->contributions + 1 == inc->rank_count)
            for (uint32_t rank = 1; rank < inc->rank_count; ++rank)
                add_span(result, result, input_window(inc, rank) + offset, bytes);
    }
    /* Each READ QP accepts a contiguous prefix once, so completed spans form a prefix too. */
    if (++span->contributions == inc->rank_count)
        inc->ready_packets = index + 1;
}

void inc_receive(struct inc_collective *inc, unsigned int peer, const struct roce_packet *packet,
                 uint64_t now)
{
    if (peer >= inc->rank_count || (inc->phase != INC_TRANSFER && inc->phase != INC_NOTIFY))
        return;
    struct inc_member *member = &inc->members[peer];
    if (inc->phase == INC_TRANSFER && reads_rank(inc, peer) &&
        packet->qpn == member->peer.read_qp.local_qpn) {
        struct roce_requester *read = &member->read;
        if (inc->operation == INC_BROADCAST) {
            roce_requester_read_response(read, 0, inc->length, inc->storage, packet, now);
            inc->ready_packets = read->acked;
        } else {
            uint32_t offset;
            if (roce_requester_read_accept(read, 0, inc->length, packet, now, &offset))
                reduce_span(inc, peer, offset, packet);
        }
    } else if (writes_rank(inc, peer) && packet->qpn == member->peer.write_qp.local_qpn) {
        roce_requester_feedback(&member->write, packet, now);
    }
}

static bool poll_read(struct inc_collective *inc, unsigned int peer, uint64_t now,
                      inc_send_fn send, void *context)
{
    struct roce_requester *read = &inc->members[peer].read;
    roce_requester_poll_timer(read, now, retry_timeout_ns);
    if (read->failure)
        return false;
    if (read->next < read->total) {
        struct roce_packet packet;
        roce_requester_read_packet(read, 0, read->remote.address,
                                   read->remote.rkey, inc->length, &packet);
        if (send(context, peer, &packet))
            roce_requester_read_sent(read, read->total, now);
    }
    return true;
}

static bool poll_write(struct inc_collective *inc, unsigned int peer, uint64_t now,
                       inc_send_fn send, void *context)
{
    struct roce_requester *write = &inc->members[peer].write;
    bool data = inc->phase == INC_TRANSFER;
    uint32_t ready = data ? inc->ready_packets : 1;
    uint32_t length = data ? inc->length : INC_WORD_BYTES;
    uint64_t address = write->remote.address;
    const uint8_t *payload = data ? inc->storage : (const uint8_t *)&inc->notification;
    roce_requester_poll_timer(write, now, retry_timeout_ns);
    if (write->failure)
        return false;
    for (unsigned int i = 0; i < INC_TX_BURST && write->next < ready &&
                             roce_requester_can_stage(write, 0); ++i) {
        struct roce_packet packet;
        uint32_t index = write->next;
        roce_requester_write_packet(write, index, index, payload + index * write->qp.pmtu,
                                    address, write->remote.rkey, length, &packet);
        if (!send(context, peer, &packet))
            break;
        roce_requester_sent(write, 1, now);
    }
    return true;
}

static bool writes_finished(const struct inc_collective *inc)
{
    for (uint32_t i = 0; i < inc->rank_count; ++i)
        if (writes_rank(inc, i) && inc->members[i].write.acked != inc->members[i].write.total)
            return false;
    return true;
}

static void retire_writes(struct inc_collective *inc)
{
    for (uint32_t i = 0; i < inc->rank_count; ++i) {
        struct inc_member *member = &inc->members[i];
        if (writes_rank(inc, i))
            member->peer.write_psn = (member->peer.write_psn + member->write.total) & ROCE_PSN_MASK;
    }
}

static void finish_window(struct inc_collective *inc)
{
    for (uint32_t i = 0; i < inc->rank_count; ++i) {
        struct inc_member *member = &inc->members[i];
        if (reads_rank(inc, i))
            member->peer.read_psn = (member->peer.read_psn + member->read.total) & ROCE_PSN_MASK;
    }
    inc->offset += inc->length;
    if (inc->offset < inc->size) {
        start_window(inc);
        return;
    }
    inc->phase = INC_NOTIFY;
    start_writes(inc, false);
}

void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context)
{
    if (inc->phase != INC_TRANSFER && inc->phase != INC_NOTIFY)
        return;
    for (uint32_t i = 0; i < inc->rank_count; ++i) {
        if ((inc->phase == INC_TRANSFER && reads_rank(inc, i) && !poll_read(inc, i, now, send, context)) ||
            (writes_rank(inc, i) && !poll_write(inc, i, now, send, context))) {
            inc->phase = INC_FAILED;
            return;
        }
    }
    if (!writes_finished(inc))
        return;
    retire_writes(inc);
    if (inc->phase == INC_TRANSFER)
        finish_window(inc);
    else
        inc->phase = INC_COMPLETE;
}
