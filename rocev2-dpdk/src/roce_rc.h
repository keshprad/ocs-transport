#ifndef ROCE_RC_H
#define ROCE_RC_H

#include "roce_wire.h"

enum {
    ROCE_SEND_WINDOW_DEFAULT = 32,
    ROCE_SEND_WINDOW_MAX = 512,
};

struct roce_qp {
    struct roce_address local;
    struct roce_address peer;
    uint32_t local_qpn;
    uint32_t peer_qpn;
    uint16_t pmtu;
    uint16_t udp_source;
};

struct roce_region {
    uint64_t address;
    uint32_t rkey;
    uint64_t size;
};

enum roce_requester_failure {
    ROCE_REQUESTER_OK,
    ROCE_REQUESTER_RETRY_EXCEEDED,
    ROCE_REQUESTER_REMOTE_INVALID = ROCE_NAK_INVALID,
    ROCE_REQUESTER_REMOTE_ACCESS = ROCE_NAK_ACCESS,
    ROCE_REQUESTER_REMOTE_OPERATION = ROCE_NAK_OPERATION,
};

struct roce_requester {
    struct roce_qp qp;
    struct roce_region remote;
    uint32_t initial_psn;
    uint32_t total;
    uint32_t window;
    uint32_t acked;
    uint32_t next;
    uint32_t sent;
    uint32_t read_start; /* Index of the last READ request, including a suffix retry. */
    uint64_t last_progress;
    unsigned int retries;
    unsigned int retries_left;
    unsigned int retry_limit;
    enum roce_requester_failure failure;
};

/* Resolve the complete range at WRITE First or Only and retain it until release. */
typedef uint8_t *(*roce_resolve_write_fn)(void *, uint32_t, uint64_t, uint32_t);
typedef void (*roce_release_write_fn)(void *);

struct roce_responder {
    struct roce_qp qp;
    struct roce_region region;
    uint8_t *buffer;
    uint8_t *target;
    roce_resolve_write_fn resolve;
    roce_release_write_fn release;
    void *target_context;
    uint32_t expected;
    uint32_t msn;
    uint32_t remaining;
    uint64_t accepted;
    uint64_t bytes_received;
    bool reported_gap;
    bool failed;
};

struct roce_read_responder {
    struct roce_qp qp;
    struct roce_region region;
    const uint8_t *buffer;
    uint32_t expected;
    uint32_t msn;
    uint32_t first_psn;
    uint32_t length;
    uint32_t start;
    uint32_t cursor;
    uint64_t address;
    uint64_t bytes;
    uint32_t reads;
    bool pending;
};

bool roce_valid_pmtu(uint16_t pmtu);
bool roce_requester_init(struct roce_requester *r, const struct roce_qp *qp,
                         uint32_t psn, struct roce_region remote,
                         unsigned int retry_limit, uint32_t window);
static inline bool roce_requester_can_stage(const struct roce_requester *r, uint32_t staged)
{
    return !r->failure && staged < r->total - r->next &&
           r->next + staged - r->acked < r->window;
}
/* Payload points to the first byte of a validated segment within an admitted WRITE. */
void roce_requester_write_packet(const struct roce_requester *r, uint32_t index,
                                 uint32_t segment, const uint8_t *payload,
                                 uint64_t remote_address, uint32_t rkey, uint32_t length,
                                 struct roce_packet *packet);
void roce_requester_sent(struct roce_requester *r, uint32_t count, uint64_t now);
void roce_requester_feedback(struct roce_requester *r,
                             const struct roce_packet *packet, uint64_t now);
void roce_requester_poll_timer(struct roce_requester *r, uint64_t now, uint64_t timeout);
void roce_requester_read_packet(const struct roce_requester *r, uint32_t first, uint64_t address,
                                uint32_t rkey, uint32_t length, struct roce_packet *packet);
void roce_requester_read_sent(struct roce_requester *r, uint32_t end, uint64_t now);
/* On an accepted data response, advance the requester and return the byte offset in this READ. */
bool roce_requester_read_accept(struct roce_requester *r, uint32_t first, uint32_t length,
                                const struct roce_packet *packet, uint64_t now, uint32_t *offset);
void roce_requester_read_response(struct roce_requester *r, uint32_t first, uint32_t length,
                                  uint8_t *destination, const struct roce_packet *packet,
                                  uint64_t now);
/* Returns true when a NAK must be sent. Valid requests queue a response burst. */
bool roce_read_responder_receive(struct roce_read_responder *r, const struct roce_packet *request,
                                 struct roce_packet *nak);
bool roce_read_responder_packet(const struct roce_read_responder *r, uint32_t cursor,
                                struct roce_packet *packet);
bool roce_responder_can_establish(struct roce_responder *r, const struct roce_packet *packet);
/* Release a partially placed WRITE when stopping the QP. */
void roce_responder_release_target(struct roce_responder *r);
bool roce_responder_receive(struct roce_responder *r, const struct roce_packet *packet,
                            struct roce_packet *feedback);

#endif
