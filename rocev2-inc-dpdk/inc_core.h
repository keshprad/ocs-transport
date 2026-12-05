#ifndef INC_CORE_H
#define INC_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "roce_rc.h"

enum { INC_WORD_BYTES = 4, INC_WINDOW_BYTES = 1024 * 1024, INC_GROUP_ID_BYTES = 128 };

struct inc_group_id {
    uint8_t bytes[INC_GROUP_ID_BYTES];
};

enum inc_operation { INC_LD_REDUCE, INC_BROADCAST };
enum inc_phase { INC_IDLE, INC_TRANSFER, INC_NOTIFY, INC_COMPLETE, INC_FAILED };

struct inc_ready {
    uint32_t sequence;
    uint32_t operation;
    uint32_t count;
    uint32_t root;
};

struct inc_command {
    uint32_t sequence;
    enum inc_operation operation;
    uint32_t count;
    uint32_t root;
};

struct inc_round {
    struct inc_command pending;
    uint32_t sequence;
    uint32_t ready_count;
};

struct inc_status {
    uint32_t done_seq;
};

enum inc_mcr_id { INC_MCR_INPUT, INC_MCR_OUTPUT, INC_MCR_COUNT };

struct inc_peer {
    struct roce_qp read_qp;
    struct roce_qp write_qp;
    struct roce_region status;
    struct roce_region bindings[INC_MCR_COUNT];
    uint32_t read_psn;
    uint32_t write_psn;
};

struct inc_mcr {
    enum inc_mcr_id id;
    uint64_t start_address;
    uint32_t size;
};

struct inc_remote {
    struct roce_region region;
    const struct roce_qp *qp;
};

struct inc_member {
    struct inc_peer peer;
    struct roce_requester read;
    struct roce_requester write;
};

struct inc_collective {
    struct inc_member *members;
    struct inc_mcr mcrs[INC_MCR_COUNT];
    uint8_t *storage;
    uint8_t *result;
    uint32_t rank_count;
    uint32_t window_bytes;
    uint32_t size;
    uint32_t offset;
    uint32_t length;
    uint32_t ready_packets;
    uint32_t notification;
    unsigned int root;
    enum inc_operation operation;
    enum inc_phase phase;
};

/* A successful send takes ownership of the packet bytes before returning. */
typedef bool (*inc_send_fn)(void *context, unsigned int peer, const struct roce_packet *packet);

bool inc_record_ready(struct inc_round *round, uint32_t *last_ready, const struct inc_ready *wire,
                      uint32_t rank_count);
bool inc_init(struct inc_collective *inc, const struct inc_peer *peers, uint32_t rank_count,
              uint32_t window_bytes);
bool inc_mcr_resolve(const struct inc_collective *inc, uint64_t address, uint32_t length,
                     unsigned int target, struct inc_remote *remote);
void inc_destroy(struct inc_collective *inc);
size_t inc_scratch_bytes(const struct inc_collective *inc, enum inc_operation operation);
bool inc_begin(struct inc_collective *inc, const struct inc_command *command,
               void *storage, size_t storage_size);
void inc_receive(struct inc_collective *inc, unsigned int peer, const struct roce_packet *packet,
                 uint64_t now);
void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context);

#ifdef __cplusplus
}
#endif

#endif
