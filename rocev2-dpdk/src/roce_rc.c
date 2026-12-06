#include "roce_rc.h"

#include <string.h>

enum { ACK_INTERVAL = 32 };

bool roce_valid_pmtu(uint16_t pmtu)
{
    return pmtu >= 256 && pmtu <= ROCE_MAX_PMTU && (pmtu & (pmtu - 1)) == 0;
}

static struct roce_packet outgoing(const struct roce_qp *qp, enum roce_opcode opcode,
                                   uint32_t psn)
{
    return (struct roce_packet) {
        .src = qp->local, .dst = qp->peer, .opcode = opcode,
        .qpn = qp->peer_qpn, .psn = psn & ROCE_PSN_MASK,
        .pkey = ROCE_PKEY,
        .udp_source = qp->udp_source ? qp->udp_source :
            (uint16_t)(0xc000 | ((qp->local_qpn ^ qp->peer_qpn) & 0x3fff)),
    };
}

static bool for_qp(const struct roce_packet *packet, const struct roce_qp *qp)
{
    /* The local partition is a full member of the default partition. */
    return packet->qpn == qp->local_qpn && (packet->pkey & 0x7fff) == 0x7fff &&
           packet->src.ipv4 == qp->peer.ipv4 && packet->dst.ipv4 == qp->local.ipv4;
}

bool roce_requester_init(struct roce_requester *r, const struct roce_qp *qp,
                         uint32_t psn, struct roce_region remote,
                         unsigned int retry_limit, uint32_t window)
{
    if (!roce_valid_pmtu(qp->pmtu) || psn > ROCE_PSN_MASK || !window || window > ROCE_SEND_WINDOW_MAX ||
        !remote.size || remote.size - 1 > UINT64_MAX - remote.address)
        return false;
    *r = (struct roce_requester) {
        .qp = *qp, .remote = remote, .initial_psn = psn, .window = window,
        .retry_limit = retry_limit, .retries_left = retry_limit,
    };
    return true;
}

void roce_requester_write_packet(const struct roce_requester *r, uint32_t index,
                                 uint32_t segment, const uint8_t *payload,
                                 uint64_t remote_address, uint32_t rkey, uint32_t length,
                                 struct roce_packet *packet)
{
    size_t segment_offset = (size_t)segment * r->qp.pmtu;
    size_t remaining = length - segment_offset;
    bool first = segment == 0;
    bool last = remaining <= r->qp.pmtu;
    enum roce_opcode opcode;
    if (first)
        opcode = last ? ROCE_WRITE_ONLY : ROCE_WRITE_FIRST;
    else
        opcode = last ? ROCE_WRITE_LAST : ROCE_WRITE_MIDDLE;
    *packet = outgoing(&r->qp, opcode, r->initial_psn + index);
    packet->payload = payload;
    packet->payload_length = last ? remaining : r->qp.pmtu;
    packet->ack_requested = last || (index + 1) % ACK_INTERVAL == 0 ||
                            index + 1 - r->acked == r->window;
    packet->remote_address = remote_address;
    packet->rkey = rkey;
    packet->reth_length = length;
}

void roce_requester_sent(struct roce_requester *r, uint32_t count, uint64_t now)
{
    if (!count)
        return;
    if (r->next == r->acked)
        r->last_progress = now;
    r->next += count;
    if (r->next > r->sent)
        r->sent = r->next;
}

static void advance(struct roce_requester *r, uint32_t next, uint64_t now)
{
    if (next > r->acked) {
        r->acked = next;
        if (r->next < next)
            r->next = next;
        r->retries_left = r->retry_limit;
        r->last_progress = now;
    }
}

static void retry(struct roce_requester *r, uint64_t now)
{
    if (!r->retries_left) {
        r->failure = ROCE_REQUESTER_RETRY_EXCEEDED;
        return;
    }
    --r->retries_left;
    ++r->retries;
    r->next = r->acked;
    r->last_progress = now;
}

void roce_requester_feedback(struct roce_requester *r,
                             const struct roce_packet *packet, uint64_t now)
{
    if (r->failure || packet->opcode != ROCE_ACK || !for_qp(packet, &r->qp))
        return;
    /* Only PSNs in the current outstanding window can acknowledge data. */
    uint32_t delta = (packet->psn - r->initial_psn - r->acked) & ROCE_PSN_MASK;
    if (delta >= r->sent - r->acked)
        return;
    uint32_t index = r->acked + delta;

    if (packet->syndrome <= ROCE_ACK_NO_CREDIT) {
        advance(r, index + 1, now);
    } else if (packet->syndrome == ROCE_NAK_SEQUENCE && index < r->next) {
        advance(r, index, now);
        retry(r, now);
    } else if (packet->syndrome >= ROCE_NAK_INVALID && packet->syndrome <= ROCE_NAK_OPERATION) {
        /* A fatal NAK stops at the affected WRITE's packet. Earlier WRITEs can complete. */
        advance(r, index, now);
        r->failure = (enum roce_requester_failure)packet->syndrome;
    }
}

void roce_requester_poll_timer(struct roce_requester *r, uint64_t now, uint64_t timeout)
{
    if (!r->failure && r->acked < r->sent && now - r->last_progress >= timeout)
        retry(r, now);
}

static bool respond(const struct roce_responder *r, struct roce_packet *packet,
                    uint8_t syndrome, uint32_t psn)
{
    *packet = outgoing(&r->qp, ROCE_ACK, psn);
    packet->syndrome = syndrome;
    packet->msn = r->msn;
    return true;
}

static bool starts_write(const struct roce_packet *packet)
{
    return packet->opcode == ROCE_WRITE_FIRST || packet->opcode == ROCE_WRITE_ONLY;
}

static bool is_write(const struct roce_packet *packet)
{
    return starts_write(packet) || packet->opcode == ROCE_WRITE_MIDDLE || packet->opcode == ROCE_WRITE_LAST;
}

static bool valid_segment(const struct roce_responder *r, const struct roce_packet *packet,
                          bool first, uint32_t remaining)
{
    bool last = packet->opcode == ROCE_WRITE_LAST || packet->opcode == ROCE_WRITE_ONLY;
    return first == (r->remaining == 0) && remaining && last == (remaining <= r->qp.pmtu) &&
           packet->payload_length == (last ? remaining : r->qp.pmtu);
}

static bool valid_region(const struct roce_region *region, const struct roce_packet *packet)
{
    uint64_t offset = packet->remote_address - region->address;
    return packet->rkey == region->rkey && packet->remote_address >= region->address &&
           offset <= region->size && packet->reth_length <= region->size - offset;
}

static uint8_t *resolve_write(struct roce_responder *r, const struct roce_packet *packet)
{
    if (r->resolve)
        return r->resolve(r->target_context, packet->rkey, packet->remote_address, packet->reth_length);
    return valid_region(&r->region, packet) ? r->buffer + (packet->remote_address - r->region.address) : NULL;
}

void roce_responder_release_target(struct roce_responder *r)
{
    if (r->target && r->release)
        r->release(r->target_context);
    r->target = NULL;
}

bool roce_responder_can_establish(struct roce_responder *r, const struct roce_packet *packet)
{
    if (r->failed || r->accepted || packet->psn != r->expected || !for_qp(packet, &r->qp) ||
        !starts_write(packet) || !valid_segment(r, packet, true, packet->reth_length))
        return false;
    if (!r->resolve)
        return valid_region(&r->region, packet);
    uint8_t *target = resolve_write(r, packet);
    if (target && r->release)
        r->release(r->target_context);
    return target != NULL;
}

bool roce_responder_receive(struct roce_responder *r, const struct roce_packet *packet,
                            struct roce_packet *feedback)
{
    if (r->failed || !is_write(packet) || !for_qp(packet, &r->qp))
        return false;

    uint32_t distance = (packet->psn - r->expected) & ROCE_PSN_MASK;
    if (distance > ROCE_PSN_HALF_RANGE) {
        uint32_t behind = (r->expected - packet->psn) & ROCE_PSN_MASK;
        if (behind <= r->accepted)
            return respond(r, feedback, ROCE_ACK_NO_CREDIT, r->expected - 1);
        return false;
    }
    if (distance) {
        if (distance == ROCE_PSN_HALF_RANGE || r->reported_gap)
            return false;
        r->reported_gap = true;
        return respond(r, feedback, ROCE_NAK_SEQUENCE, r->expected);
    }

    bool first = starts_write(packet);
    bool last = packet->opcode == ROCE_WRITE_LAST || packet->opcode == ROCE_WRITE_ONLY;
    uint32_t remaining = first ? packet->reth_length : r->remaining;
    if (!valid_segment(r, packet, first, remaining)) {
        roce_responder_release_target(r);
        r->failed = true;
        return respond(r, feedback, ROCE_NAK_INVALID, r->expected);
    }

    if (first) {
        r->target = resolve_write(r, packet);
        if (!r->target) {
            r->failed = true;
            return respond(r, feedback, ROCE_NAK_ACCESS, r->expected);
        }
    }

    size_t expected_length = packet->payload_length;
    memcpy(r->target, packet->payload, expected_length);
    r->target += expected_length;
    r->remaining = remaining - (uint32_t)expected_length;
    r->expected = (r->expected + 1) & ROCE_PSN_MASK;
    ++r->accepted;
    r->bytes_received += expected_length;
    r->reported_gap = false;
    if (last) {
        roce_responder_release_target(r);
        r->msn = (r->msn + 1) & ROCE_PSN_MASK;
    }

    if (packet->ack_requested)
        return respond(r, feedback, ROCE_ACK_NO_CREDIT, r->expected - 1);
    return false;
}

void roce_requester_read_packet(const struct roce_requester *r, uint32_t first, uint64_t address,
                                uint32_t rkey, uint32_t length, struct roce_packet *packet)
{
    uint32_t offset = (r->acked - first) * r->qp.pmtu;
    *packet = outgoing(&r->qp, ROCE_READ_REQUEST, r->initial_psn + r->acked);
    packet->remote_address = address + offset;
    packet->rkey = rkey;
    packet->reth_length = length - offset;
    packet->ack_requested = true;
}

void roce_requester_read_sent(struct roce_requester *r, uint32_t end, uint64_t now)
{
    r->read_start = r->acked;
    roce_requester_sent(r, end - r->next, now);
}

bool roce_requester_read_accept(struct roce_requester *r, uint32_t first, uint32_t length,
                                const struct roce_packet *packet, uint64_t now, uint32_t *offset)
{
    if (r->failure || r->acked == r->sent || !for_qp(packet, &r->qp))
        return false;
    uint32_t expected = (r->initial_psn + r->acked) & ROCE_PSN_MASK;
    if (packet->opcode == ROCE_ACK) {
        if (packet->psn != expected)
            return false;
        if (packet->syndrome == ROCE_NAK_SEQUENCE && r->next != r->acked)
            retry(r, now);
        else if (packet->syndrome >= ROCE_NAK_INVALID && packet->syndrome <= ROCE_NAK_OPERATION)
            r->failure = (enum roce_requester_failure)packet->syndrome;
        return false;
    }
    if (packet->psn != expected)
        return false;

    uint32_t position = (r->acked - first) * r->qp.pmtu;
    uint32_t bytes = length - position;
    bool last = bytes <= r->qp.pmtu;
    enum roce_opcode opcode = !position ? (last ? ROCE_READ_ONLY : ROCE_READ_FIRST) :
                                         (last ? ROCE_READ_LAST : ROCE_READ_MIDDLE);
    enum roce_opcode replay = last ? ROCE_READ_ONLY : ROCE_READ_FIRST;
    /* An original response can still arrive while a suffix retry is in flight. */
    if ((packet->opcode != opcode && !(r->acked == r->read_start && packet->opcode == replay)) ||
        (packet->opcode != ROCE_READ_MIDDLE && packet->syndrome > ROCE_ACK_NO_CREDIT) ||
        packet->payload_length != (last ? bytes : r->qp.pmtu))
        return false;
    *offset = position;
    advance(r, r->acked + 1, now);
    return true;
}

void roce_requester_read_response(struct roce_requester *r, uint32_t first, uint32_t length,
                                  uint8_t *destination, const struct roce_packet *packet,
                                  uint64_t now)
{
    uint32_t offset;
    if (roce_requester_read_accept(r, first, length, packet, now, &offset) && packet->payload_length)
        memcpy(destination + offset, packet->payload, packet->payload_length);
}

bool roce_read_responder_receive(struct roce_read_responder *r, const struct roce_packet *request,
                                 struct roce_packet *nak)
{
    if (request->opcode != ROCE_READ_REQUEST || !for_qp(request, &r->qp))
        return false;

    uint32_t distance = (request->psn - r->expected) & ROCE_PSN_MASK;
    uint8_t syndrome;
    if (!distance) {
        if (r->pending)
            return false;
        uint32_t count = request->reth_length ? (request->reth_length - 1) / r->qp.pmtu + 1 : 1;
        if (count >= ROCE_PSN_HALF_RANGE) {
            syndrome = ROCE_NAK_INVALID;
        } else if (!valid_region(&r->region, request)) {
            syndrome = ROCE_NAK_ACCESS;
        } else {
            r->address = request->remote_address;
            r->length = request->reth_length;
            r->first_psn = request->psn;
            r->start = r->cursor = 0;
            r->pending = true;
            r->expected = (r->expected + count) & ROCE_PSN_MASK;
            r->msn = (r->msn + 1) & ROCE_PSN_MASK;
            ++r->reads;
            r->bytes += r->length;
            return false;
        }
    } else if (distance > ROCE_PSN_HALF_RANGE) {
        uint64_t offset = (uint64_t)((request->psn - r->first_psn) & ROCE_PSN_MASK) * r->qp.pmtu;
        if (r->reads && offset <= r->length && (offset == 0 || offset < r->length) &&
            request->rkey == r->region.rkey && request->remote_address == r->address + offset &&
            request->reth_length == r->length - offset &&
            (offset < r->cursor || !r->pending)) {
            r->start = r->cursor = (uint32_t)offset;
            r->pending = true;
        }
        return false;
    } else {
        if (distance == ROCE_PSN_HALF_RANGE)
            return false;
        syndrome = ROCE_NAK_SEQUENCE;
    }

    *nak = outgoing(&r->qp, ROCE_ACK, r->expected);
    nak->syndrome = syndrome;
    nak->msn = r->msn;
    return true;
}

bool roce_read_responder_packet(const struct roce_read_responder *r, uint32_t cursor,
                                struct roce_packet *packet)
{
    if (!r->pending || (r->length && cursor >= r->length))
        return false;
    uint32_t remaining = r->length - cursor;
    bool first = cursor == r->start;
    bool last = remaining <= r->qp.pmtu;
    enum roce_opcode opcode = first ? (last ? ROCE_READ_ONLY : ROCE_READ_FIRST) :
                                      (last ? ROCE_READ_LAST : ROCE_READ_MIDDLE);
    *packet = outgoing(&r->qp, opcode, r->first_psn + cursor / r->qp.pmtu);
    packet->syndrome = ROCE_ACK_NO_CREDIT;
    packet->msn = r->msn;
    packet->payload = remaining ? r->buffer + ((r->address - r->region.address) + cursor) : NULL;
    packet->payload_length = last ? remaining : r->qp.pmtu;
    return true;
}
