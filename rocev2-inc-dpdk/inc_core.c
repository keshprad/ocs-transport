#include "inc_core.h"

#include <arpa/inet.h>
#include <float.h>
#include <stdlib.h>
#include <string.h>

enum { INC_RETRIES = 7, INC_TX_BURST = 32, ALL_RANKS = (1U << INC_WORKERS) - 1 };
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
    if (!mcr)
        return false;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        if (mcr->target_ids[i] != target)
            continue;
        const struct inc_peer *peer = &inc->peers[target];
        struct roce_region region = inc->bindings[mcr->id][target];
        region.address += address - mcr->start_address;
        region.size = length;
        *remote = (struct inc_remote) {
            .region = region,
            .qp = mcr->id == INC_MCR_INPUT ? &peer->read_qp : &peer->write_qp,
        };
        return true;
    }
    return false;
}

bool inc_init(struct inc_collective *inc, const struct inc_peer peers[INC_WORKERS],
              const struct roce_region bindings[INC_MCR_COUNT][INC_WORKERS], uint32_t window_bytes)
{
    uint16_t pmtu = peers[0].read_qp.pmtu;
    size_t storage_bytes = (size_t)window_bytes * 3;
    if (!roce_valid_pmtu(pmtu) || !window_bytes || window_bytes % pmtu ||
        window_bytes / pmtu >= ROCE_PSN_HALF_RANGE || storage_bytes / 3 != window_bytes)
        return false;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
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
            .expected_responses = i == INC_MCR_INPUT ? INC_WORKERS : 0,
        };
        for (unsigned int rank = 0; rank < INC_WORKERS; ++rank) {
            struct roce_region region = bindings[i][rank];
            if (!region_covers(region, 1))
                return false;
            mcr->target_ids[rank] = rank;
            if (region.size < mcr->size)
                mcr->size = (uint32_t)region.size;
        }
    }
    uint8_t *storage = malloc(storage_bytes);
    if (!storage)
        return false;
    *inc = (struct inc_collective){ .window_bytes = window_bytes, .storage = storage };
    memcpy(inc->peers, peers, sizeof(inc->peers));
    memcpy(inc->mcrs, mcrs, sizeof(inc->mcrs));
    memcpy(inc->bindings, bindings, sizeof(inc->bindings));
    inc->inputs[0] = inc->storage;
    inc->inputs[1] = inc->storage + window_bytes;
    inc->result = inc->storage + 2 * (size_t)window_bytes;
    return true;
}

void inc_destroy(struct inc_collective *inc)
{
    free(inc->storage);
}

static void reset_requester(struct roce_requester *requester, const struct roce_qp *qp,
                            uint32_t psn, struct roce_region region, uint32_t packets)
{
    if (!roce_requester_init(requester, qp, psn, region, INC_RETRIES, ROCE_SEND_WINDOW_DEFAULT))
        abort();
    requester->total = packets;
}

static void set_window_length(struct inc_collective *inc)
{
    uint32_t remaining = inc->end - inc->offset;
    inc->length = remaining < inc->window_bytes ? remaining : inc->window_bytes;
}

static void start_writes(struct inc_collective *inc, unsigned int mask, bool data, uint32_t packets)
{
    const struct inc_mcr *output = &inc->mcrs[INC_MCR_OUTPUT];
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        if (!(mask & (1U << i)))
            continue;
        const struct inc_peer *peer = &inc->peers[i];
        struct inc_remote remote = { .region = peer->status, .qp = &peer->write_qp };
        if (data && !inc_mcr_resolve(inc, output->start_address + inc->offset, inc->length, i, &remote)) {
            inc->phase = INC_FAILED;
            return;
        }
        reset_requester(&inc->writes[i], remote.qp, peer->write_psn, remote.region, packets);
    }
    inc->write_mask = mask;
}

static void start_signal(struct inc_collective *inc, enum inc_phase phase, unsigned int mask,
                         uint32_t field, uint32_t value)
{
    inc->signal_offset = field;
    inc->signal_value = htonl(value);
    inc->phase = phase;
    start_writes(inc, mask, false, 1);
}

static void start_reduction_window(struct inc_collective *inc)
{
    set_window_length(inc);
    inc->reduced_packets = 0;
    uint32_t packets = packet_count(inc->length, inc->peers[0].read_qp.pmtu);
    const struct inc_mcr *input = &inc->mcrs[INC_MCR_INPUT];
    if (inc->operation != INC_BROADCAST) {
        for (unsigned int i = 0; i < input->expected_responses; ++i) {
            unsigned int target = input->target_ids[i];
            struct inc_remote remote;
            if (!inc_mcr_resolve(inc, input->start_address + inc->offset, inc->length, target, &remote)) {
                inc->phase = INC_FAILED;
                return;
            }
            reset_requester(&inc->reads[target], remote.qp, inc->peers[target].read_psn, remote.region, packets);
        }
    }
    unsigned int mask = 0;
    if (inc->operation == INC_BROADCAST) {
        memcpy(inc->result, inc->component + inc->offset, inc->length);
        inc->reduced_packets = packets;
        mask = ALL_RANKS;
    } else if (inc->operation == INC_ALLREDUCE) {
        mask = 1U << inc->owner;
    }
    inc->phase = INC_TRANSFER;
    start_writes(inc, mask, true, packets);
}

bool inc_begin(struct inc_collective *inc, enum inc_operation operation, uint32_t sequence,
               uint32_t count, uint8_t *component, size_t component_capacity)
{
    if ((inc->phase != INC_IDLE && inc->phase != INC_COMPLETE) || !sequence ||
        !count || count > UINT32_MAX / INC_WORD_BYTES ||
        (operation != INC_ALLREDUCE && operation != INC_LD_REDUCE && operation != INC_BROADCAST))
        return false;
    uint32_t size = count * INC_WORD_BYTES;
    if (operation != INC_ALLREDUCE && (!component || component_capacity < size))
        return false;
    if ((operation != INC_BROADCAST && size > inc->mcrs[INC_MCR_INPUT].size) ||
        (operation != INC_LD_REDUCE && size > inc->mcrs[INC_MCR_OUTPUT].size))
        return false;
    inc->operation = operation;
    inc->component = component;
    inc->sequence = sequence;
    inc->size = size;
    inc->offset = 0;
    inc->end = size;
    inc->load_mask = 0;
    inc->served_mask = 0;
    if (operation == INC_ALLREDUCE)
        start_signal(inc, INC_BARRIER, ALL_RANKS, offsetof(struct inc_status, ready_seq), sequence);
    else
        start_reduction_window(inc);
    return inc->phase != INC_FAILED;
}

bool inc_request_shard(struct inc_collective *inc, unsigned int rank, uint32_t sequence,
                       uint32_t offset, uint32_t length)
{
    if (inc->operation != INC_ALLREDUCE ||
        (inc->phase != INC_BARRIER && inc->phase != INC_WAIT_LOADS && inc->phase != INC_TRANSFER) ||
        rank >= INC_WORKERS || sequence != inc->sequence || (inc->load_mask & (1U << rank)))
        return false;
    struct inc_shard shard = inc_get_shard(rank, inc->size);
    if (offset != shard.offset || length != shard.length)
        return false;
    inc->load_mask |= 1U << rank;
    return true;
}

uint8_t *inc_gather_target(struct inc_collective *inc, unsigned int rank, uint32_t length)
{
    bool granted = inc->phase == INC_GATHER_UPLOAD ||
                   (inc->phase == INC_GATHER_GRANT && inc->writes[inc->owner].sent == 1);
    return granted && rank == inc->owner && !inc->uploaded && length == inc->length ?
           inc->result : NULL;
}

void inc_gather_uploaded(struct inc_collective *inc)
{
    inc->uploaded = true;
}

static void reduce_ready_packets(struct inc_collective *inc)
{
    const struct inc_mcr *input = &inc->mcrs[INC_MCR_INPUT];
    uint32_t ready = inc->reads[input->target_ids[0]].acked;
    for (unsigned int i = 1; i < input->expected_responses; ++i) {
        uint32_t accepted = inc->reads[input->target_ids[i]].acked;
        if (accepted < ready)
            ready = accepted;
    }
    uint32_t pmtu = inc->peers[0].read_qp.pmtu;
    uint32_t end = ready > inc->length / pmtu ? inc->length : ready * pmtu;
    for (uint32_t offset = inc->reduced_packets * pmtu; offset < end; offset += INC_WORD_BYTES) {
        float left, right;
        memcpy(&left, inc->inputs[0] + offset, sizeof(left));
        memcpy(&right, inc->inputs[1] + offset, sizeof(right));
        float sum = left + right;
        memcpy(inc->result + offset, &sum, sizeof(sum));
    }
    inc->reduced_packets = ready;
}

void inc_receive(struct inc_collective *inc, unsigned int peer, const struct roce_packet *packet,
                 uint64_t now)
{
    if (inc->phase == INC_TRANSFER && inc->operation != INC_BROADCAST &&
        packet->qpn == inc->peers[peer].read_qp.local_qpn) {
        struct roce_requester *read = &inc->reads[peer];
        uint32_t previous = read->acked;
        roce_requester_read_response(read, 0, inc->length, inc->inputs[peer], packet, now);
        if (read->acked != previous)
            reduce_ready_packets(inc);
    } else if (inc->write_mask & (1U << peer)) {
        roce_requester_feedback(&inc->writes[peer], packet, now);
    }
}

static bool poll_read(struct inc_collective *inc, unsigned int peer, uint64_t now,
                      inc_send_fn send, void *context)
{
    struct roce_requester *read = &inc->reads[peer];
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
    struct roce_requester *write = &inc->writes[peer];
    bool data = inc->phase == INC_TRANSFER || inc->phase == INC_GATHER_FORWARD;
    uint32_t ready = data ? inc->reduced_packets : 1;
    uint32_t length = data ? inc->length : INC_WORD_BYTES;
    uint64_t address = write->remote.address + (data ? 0 : inc->signal_offset);
    const uint8_t *payload = data ? inc->result : (const uint8_t *)&inc->signal_value;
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
    for (unsigned int i = 0; i < INC_WORKERS; ++i)
        if ((inc->write_mask & (1U << i)) && inc->writes[i].acked != inc->writes[i].total)
            return false;
    return true;
}

static void retire_writes(struct inc_collective *inc)
{
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct inc_peer *peer = &inc->peers[i];
        if (inc->write_mask & (1U << i))
            peer->write_psn = (peer->write_psn + inc->writes[i].total) & ROCE_PSN_MASK;
    }
    inc->write_mask = 0;
}

static void start_done(struct inc_collective *inc)
{
    start_signal(inc, INC_NOTIFY, ALL_RANKS, offsetof(struct inc_status, done_seq), inc->sequence);
}

static void select_shard(struct inc_collective *inc, unsigned int owner)
{
    struct inc_shard shard = inc_get_shard(owner, inc->size);
    inc->owner = owner;
    inc->offset = shard.offset;
    inc->end = shard.offset + shard.length;
}

static void grant_gather_window(struct inc_collective *inc)
{
    set_window_length(inc);
    inc->uploaded = false;
    uint32_t shard_base = inc_get_shard(inc->owner, inc->size).offset;
    start_signal(inc, INC_GATHER_GRANT, 1U << inc->owner, offsetof(struct inc_status, gather_end),
                 inc->offset + inc->length - shard_base);
}

static void finish_reduction_window(struct inc_collective *inc)
{
    if (inc->operation != INC_BROADCAST)
        for (unsigned int i = 0; i < INC_WORKERS; ++i)
            inc->peers[i].read_psn = (inc->peers[i].read_psn + inc->reads[i].total) & ROCE_PSN_MASK;
    if (inc->operation == INC_LD_REDUCE)
        memcpy(inc->component + inc->offset, inc->result, inc->length);
    inc->offset += inc->length;
    if (inc->offset < inc->end) {
        start_reduction_window(inc);
        return;
    }
    if (inc->operation != INC_ALLREDUCE) {
        start_done(inc);
    } else {
        inc->served_mask |= 1U << inc->owner;
        inc->phase = INC_WAIT_LOADS;
    }
}

static void finish_gather_window(struct inc_collective *inc)
{
    inc->offset += inc->length;
    if (inc->offset == inc->end) {
        if (inc->owner == 1 || inc->end == inc->size) {
            start_done(inc);
            return;
        }
        select_shard(inc, 1);
    }
    grant_gather_window(inc);
}

static void schedule_load(struct inc_collective *inc)
{
    unsigned int pending = inc->load_mask & ~inc->served_mask;
    if (pending) {
        select_shard(inc, pending & 1U ? 0 : 1);
        if (inc->offset < inc->end)
            start_reduction_window(inc);
        else
            inc->served_mask |= 1U << inc->owner;
    } else if (inc->served_mask == ALL_RANKS) {
        select_shard(inc, 0);
        grant_gather_window(inc);
    }
}

static void progress(struct inc_collective *inc)
{
    if (!writes_finished(inc))
        return;
    switch (inc->phase) {
    case INC_BARRIER:
        retire_writes(inc);
        inc->phase = INC_WAIT_LOADS;
        break;
    case INC_WAIT_LOADS:
        schedule_load(inc);
        break;
    case INC_TRANSFER:
        if (inc->reduced_packets == packet_count(inc->length, inc->peers[0].read_qp.pmtu)) {
            retire_writes(inc);
            finish_reduction_window(inc);
        }
        break;
    case INC_GATHER_GRANT:
        retire_writes(inc);
        inc->phase = INC_GATHER_UPLOAD;
        break;
    case INC_GATHER_UPLOAD:
        if (inc->uploaded) {
            inc->reduced_packets = packet_count(inc->length, inc->peers[0].read_qp.pmtu);
            inc->phase = INC_GATHER_FORWARD;
            start_writes(inc, ALL_RANKS ^ (1U << inc->owner), true, inc->reduced_packets);
        }
        break;
    case INC_GATHER_FORWARD:
        retire_writes(inc);
        finish_gather_window(inc);
        break;
    case INC_NOTIFY:
        retire_writes(inc);
        inc->phase = INC_COMPLETE;
        break;
    default:
        break;
    }
}

void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context)
{
    if (inc->phase == INC_FAILED)
        return;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        if ((inc->phase == INC_TRANSFER && inc->operation != INC_BROADCAST && !poll_read(inc, i, now, send, context)) ||
            ((inc->write_mask & (1U << i)) && !poll_write(inc, i, now, send, context))) {
            inc->phase = INC_FAILED;
            return;
        }
    }
    progress(inc);
}
