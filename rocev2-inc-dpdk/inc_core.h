#ifndef INC_CORE_H
#define INC_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "roce_rc.h"

enum { INC_WORKERS = 2, INC_WORD_BYTES = 4, INC_READY_BYTES = 8 };

enum inc_operation { INC_ALLREDUCE, INC_LD_REDUCE, INC_BROADCAST };
enum inc_phase { INC_IDLE, INC_TRANSFER, INC_NOTIFY, INC_COMPLETE, INC_FAILED };

struct inc_peer {
    struct roce_qp read_qp;
    struct roce_qp write_qp;
    struct roce_region input;
    struct roce_region output;
    struct roce_region done;
    uint32_t read_psn;
    uint32_t write_psn;
};

struct inc_collective {
    struct inc_peer peers[INC_WORKERS];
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
    uint32_t reduced_packets;
    uint32_t notification;
    enum inc_operation operation;
    enum inc_phase phase;
};

/* A successful send takes ownership of the packet bytes before returning. */
typedef bool (*inc_send_fn)(void *context, unsigned int peer, const struct roce_packet *packet);

bool inc_init(struct inc_collective *inc, const struct inc_peer peers[INC_WORKERS], uint32_t window_bytes);
void inc_destroy(struct inc_collective *inc);
bool inc_begin(struct inc_collective *inc, enum inc_operation operation, uint32_t sequence,
               uint32_t count, uint8_t *component, size_t component_capacity);
void inc_receive(struct inc_collective *inc, unsigned int peer, const struct roce_packet *packet,
                 uint64_t now);
void inc_poll(struct inc_collective *inc, uint64_t now, inc_send_fn send, void *context);

#ifdef __cplusplus
}
#endif

#endif
