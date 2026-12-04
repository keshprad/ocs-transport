#ifndef INC_CORE_H
#define INC_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "roce_rc.h"

enum { INC_WORKERS = 2, INC_WORD_BYTES = 4 };

enum inc_operation { INC_ALLREDUCE, INC_LD_REDUCE, INC_BROADCAST };
enum inc_phase {
    INC_IDLE, INC_BARRIER, INC_WAIT_LOADS, INC_TRANSFER, INC_GATHER_GRANT,
    INC_GATHER_UPLOAD, INC_GATHER_FORWARD, INC_NOTIFY, INC_COMPLETE, INC_FAILED,
};
enum inc_command_kind { INC_COMMAND_READY = 1, INC_COMMAND_REDUCE_LOAD };

struct inc_command {
    uint32_t kind;
    uint32_t sequence;
    uint32_t arg0;
    uint32_t arg1;
};

struct inc_status {
    uint32_t ready_seq;
    uint32_t gather_end;
    uint32_t done_seq;
};

struct inc_shard {
    uint32_t offset;
    uint32_t length;
};

static inline struct inc_shard inc_get_shard(unsigned int rank, uint32_t size)
{
    uint32_t split = ((size / INC_WORD_BYTES + 1) / INC_WORKERS) * INC_WORD_BYTES;
    struct inc_shard shard = {0, split};
    if (rank) {
        shard.offset = split;
        shard.length = size - split;
    }
    return shard;
}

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
    uint8_t *component;
    uint32_t window_bytes;
    uint32_t size;
    uint32_t offset;
    uint32_t length;
    uint32_t end;
    uint32_t reduced_packets;
    uint32_t sequence;
    uint32_t signal_value;
    uint32_t signal_offset;
    unsigned int owner;
    unsigned int write_mask;
    unsigned int load_mask;
    unsigned int served_mask;
    bool uploaded;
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
               uint32_t count, uint8_t *component, size_t component_capacity);
bool inc_request_shard(struct inc_collective *inc, unsigned int rank, uint32_t sequence,
                       uint32_t offset, uint32_t length);
uint8_t *inc_gather_target(struct inc_collective *inc, unsigned int rank, uint32_t length);
void inc_gather_uploaded(struct inc_collective *inc);
void inc_receive(struct inc_collective *inc, unsigned int peer, const struct roce_packet *packet,
                 uint64_t now);
void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context);

#ifdef __cplusplus
}
#endif

#endif
