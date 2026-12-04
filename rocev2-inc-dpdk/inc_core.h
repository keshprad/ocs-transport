#ifndef INC_CORE_H
#define INC_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "roce_rc.h"

enum { INC_WORKERS = 2, INC_WORD_BYTES = 4 };

enum inc_operation { INC_LD_REDUCE, INC_BROADCAST };
enum inc_phase { INC_IDLE, INC_TRANSFER, INC_NOTIFY, INC_COMPLETE, INC_FAILED };

struct inc_ready {
    uint32_t sequence;
    uint32_t count;
    uint32_t root;
};

struct inc_status {
    uint32_t done_seq;
};

struct inc_peer {
    struct roce_qp read_qp;
    struct roce_qp write_qp;
    struct roce_region status;
    uint32_t read_psn;
    uint32_t write_psn;
};

enum inc_mcr_id { INC_MCR_INPUT, INC_MCR_OUTPUT, INC_MCR_COUNT };

struct inc_mcr {
    enum inc_mcr_id id;
    uint64_t start_address;
    uint32_t size;
    unsigned int target_ids[INC_WORKERS];
    unsigned int expected_responses;
};

struct inc_remote {
    struct roce_region region;
    const struct roce_qp *qp;
};

struct inc_collective {
    struct inc_peer peers[INC_WORKERS];
    struct inc_mcr mcrs[INC_MCR_COUNT];
    struct roce_region bindings[INC_MCR_COUNT][INC_WORKERS];
    struct roce_requester reads[INC_WORKERS];
    struct roce_requester writes[INC_WORKERS];
    uint8_t *storage;
    uint8_t *inputs[INC_WORKERS];
    uint8_t *result;
    uint32_t window_bytes;
    uint32_t size;
    uint32_t offset;
    uint32_t length;
    uint32_t ready_packets;
    uint32_t notification;
    unsigned int root;
    unsigned int read_mask;
    unsigned int write_mask;
    enum inc_operation operation;
    enum inc_phase phase;
};

/* A successful send takes ownership of the packet bytes before returning. */
typedef bool (*inc_send_fn)(void *context, unsigned int peer, const struct roce_packet *packet);

bool inc_init(struct inc_collective *inc, const struct inc_peer peers[INC_WORKERS],
              const struct roce_region bindings[INC_MCR_COUNT][INC_WORKERS], uint32_t window_bytes);
bool inc_mcr_resolve(const struct inc_collective *inc, uint64_t address, uint32_t length,
                     unsigned int target, struct inc_remote *remote);
void inc_destroy(struct inc_collective *inc);
bool inc_begin(struct inc_collective *inc, enum inc_operation operation, uint32_t sequence,
               uint32_t count, unsigned int root);
void inc_receive(struct inc_collective *inc, unsigned int peer, const struct roce_packet *packet,
                 uint64_t now);
void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context);

#ifdef __cplusplus
}
#endif

#endif
