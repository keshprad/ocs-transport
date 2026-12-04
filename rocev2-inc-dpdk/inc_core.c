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

bool inc_init(struct inc_collective *inc, const struct inc_peer peers[INC_WORKERS], uint32_t window_bytes)
{
    uint16_t pmtu = peers[0].read_qp.pmtu;
    size_t storage_bytes = (size_t)window_bytes * 3;
    if (!roce_valid_pmtu(pmtu) || !window_bytes || window_bytes % pmtu ||
        window_bytes / pmtu >= ROCE_PSN_HALF_RANGE || storage_bytes / 3 != window_bytes)
        return false;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        if (peers[i].read_qp.pmtu != pmtu || peers[i].write_qp.pmtu != pmtu ||
            peers[i].read_psn > ROCE_PSN_MASK || peers[i].write_psn > ROCE_PSN_MASK ||
            !region_covers(peers[i].done, INC_WORD_BYTES))
            return false;
    }
    *inc = (struct inc_collective){ .window_bytes = window_bytes };
    inc->storage = malloc(storage_bytes);
    if (!inc->storage)
        return false;
    memcpy(inc->peers, peers, sizeof(inc->peers));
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

static void start_window(struct inc_collective *inc)
{
    uint32_t remaining = inc->size - inc->offset;
    inc->length = remaining < inc->window_bytes ? remaining : inc->window_bytes;
    inc->reduced_packets = 0;
    uint32_t packets = packet_count(inc->length, inc->peers[0].read_qp.pmtu);
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        const struct inc_peer *peer = &inc->peers[i];
        if (inc->operation != INC_BROADCAST)
            reset_requester(&inc->reads[i], &peer->read_qp, peer->read_psn, peer->input, packets);
        if (inc->operation != INC_LD_REDUCE)
            reset_requester(&inc->writes[i], &peer->write_qp, peer->write_psn, peer->output, packets);
    }
    if (inc->operation == INC_BROADCAST) {
        memcpy(inc->result, inc->component + inc->offset, inc->length);
        inc->reduced_packets = packets;
    }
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
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        const struct inc_peer *peer = &inc->peers[i];
        if ((operation != INC_BROADCAST && !region_covers(peer->input, size)) ||
            (operation != INC_LD_REDUCE && !region_covers(peer->output, size)))
            return false;
    }
    inc->operation = operation;
    inc->component = component;
    inc->notification = htonl(sequence);
    inc->size = size;
    inc->offset = 0;
    inc->phase = INC_TRANSFER;
    start_window(inc);
    return true;
}

static void reduce_ready_packets(struct inc_collective *inc)
{
    uint32_t ready = inc->reads[0].acked < inc->reads[1].acked ? inc->reads[0].acked : inc->reads[1].acked;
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
    } else if (inc->phase == INC_NOTIFY ||
               (inc->phase == INC_TRANSFER && inc->operation != INC_LD_REDUCE)) {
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
        roce_requester_read_packet(read, 0, read->remote.address + inc->offset,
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
    bool notify = inc->phase == INC_NOTIFY;
    uint32_t ready = notify ? 1 : inc->reduced_packets;
    uint32_t length = notify ? INC_WORD_BYTES : inc->length;
    uint64_t address = write->remote.address + (notify ? 0 : inc->offset);
    const uint8_t *payload = notify ? (const uint8_t *)&inc->notification : inc->result;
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

static bool window_finished(const struct inc_collective *inc)
{
    uint32_t packets = packet_count(inc->length, inc->peers[0].read_qp.pmtu);
    if (inc->reduced_packets != packets)
        return false;
    return inc->operation == INC_LD_REDUCE ||
           (inc->writes[0].acked == packets && inc->writes[1].acked == packets);
}

static void finish_window(struct inc_collective *inc)
{
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        struct inc_peer *peer = &inc->peers[i];
        if (inc->operation != INC_BROADCAST)
            peer->read_psn = (peer->read_psn + inc->reads[i].total) & ROCE_PSN_MASK;
        if (inc->operation != INC_LD_REDUCE)
            peer->write_psn = (peer->write_psn + inc->writes[i].total) & ROCE_PSN_MASK;
    }
    if (inc->operation == INC_LD_REDUCE)
        memcpy(inc->component + inc->offset, inc->result, inc->length);
    inc->offset += inc->length;
    if (inc->offset < inc->size) {
        start_window(inc);
        return;
    }
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        const struct inc_peer *peer = &inc->peers[i];
        reset_requester(&inc->writes[i], &peer->write_qp, peer->write_psn, peer->done, 1);
    }
    inc->phase = INC_NOTIFY;
}

void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context)
{
    if (inc->phase != INC_TRANSFER && inc->phase != INC_NOTIFY)
        return;
    for (unsigned int i = 0; i < INC_WORKERS; ++i) {
        if ((inc->phase == INC_TRANSFER && inc->operation != INC_BROADCAST && !poll_read(inc, i, now, send, context)) ||
            ((inc->phase == INC_NOTIFY || inc->operation != INC_LD_REDUCE) && !poll_write(inc, i, now, send, context))) {
            inc->phase = INC_FAILED;
            return;
        }
    }
    if (inc->phase == INC_TRANSFER && window_finished(inc))
        finish_window(inc);
    else if (inc->phase == INC_NOTIFY && inc->writes[0].acked == 1 && inc->writes[1].acked == 1) {
        for (unsigned int i = 0; i < INC_WORKERS; ++i)
            inc->peers[i].write_psn = (inc->peers[i].write_psn + 1) & ROCE_PSN_MASK;
        inc->phase = INC_COMPLETE;
    }
}
