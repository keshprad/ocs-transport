#ifndef ROCE_APP_H
#define ROCE_APP_H

#include "roce_mr_server.h"
#include "roce_doorbell.h"
#include "roce_lab.h"
#include "roce_native_queue.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct roce_app_qp_progress {
    _Alignas(64) uint32_t reserved;
    _Atomic uint32_t completed;
};

/* Preserve the receive progress mapping layout used by existing NCCL plugins. */
struct roce_app_rx_progress {
    struct roce_doorbell reserved_doorbells[ROCE_LAB_MAX_QPS];
    struct roce_app_qp_progress qps[ROCE_LAB_MAX_QPS];
};

struct roce_app_memory {
    int socket;
    uint8_t *buffer;
    size_t length;
    uint32_t qpn;
    struct roce_app_rx_progress *rx_progress;
    struct roce_native_work *native;
    uint32_t native_version;
    bool multi_mr_writes;
    struct roce_mr_lease mr;
    struct roce_region auxiliary;
};

struct roce_app_config {
    struct roce_mr_server *registrations;
    uint32_t post_batch;
    bool dma_writable;
    bool in_band_cm;
    bool scatter_gather;
    bool verbs_queues;
    bool two_sge_writes;
    bool multi_mr_writes;
    bool rdmacm;
};

bool roce_app_attach(const char *path, const struct roce_lab_options *options,
                     const struct roce_app_config *config, struct roce_app_memory *memory);
bool roce_app_connected(const struct roce_app_memory *memory);
bool roce_app_send_auxiliary(const struct roce_app_memory *memory, const struct roce_lab_options *options,
                             const struct roce_lab_offer *peer);
bool roce_app_offer_native(struct roce_app_memory *memory, const struct roce_lab_options *options,
                           const struct roce_lab_offer *local, const struct roce_lab_offer *peer,
                           bool announce_established, int *queue_fd);
bool roce_app_complete(struct roce_app_memory *memory, const struct roce_lab_options *options);
void roce_app_abort(struct roce_app_memory *memory, const struct roce_lab_options *options);
void roce_app_detach(struct roce_app_memory *memory);
bool roce_app_write(const char *path, const char *registration_device);

struct roce_app_session;
struct ibv_mr;

enum { ROCE_APP_SESSION_MAP_TX = 1, ROCE_APP_SESSION_UNMAP_TX = 2 };

struct roce_app_session_mr_command {
    uint32_t operation;
    uint32_t lkey;
};

/* The consumer must finish using a slot before it grants the peer another WRITE to it. */
struct roce_app_session *roce_app_session_open(const char *path, const char *mr_socket,
                                               bool sender, bool verbs, uint32_t slots, uint32_t slot_size);
void *roce_app_session_slot(struct roce_app_session *session, uint32_t slot, uint32_t qp);
uint32_t roce_app_session_stripe_size(const struct roce_app_session *session, uint32_t length);
struct ibv_mr *roce_app_session_register_send(struct roce_app_session *session, void *buffer, size_t length);
int roce_app_session_deregister_send(struct roce_app_session *session, struct ibv_mr *mr);
struct ibv_mr *roce_app_session_register_receive(struct roce_app_session *session, void *buffer, size_t length);
int roce_app_session_receive_target(const struct roce_app_session *session, struct ibv_mr *mr,
                                    const void *buffer, uint32_t length, struct roce_region *target);
int roce_app_session_deregister_receive(struct roce_app_session *session, struct ibv_mr *mr);
int roce_app_session_post_to(struct roce_app_session *session, uint32_t slot, uint32_t header,
                             struct ibv_mr *mr, const void *payload, uint32_t length,
                             struct roce_region target);
/* Progress reports the ready prefix for sequence; the consumer commits only a complete WRITE. */
int roce_app_session_progress(struct roce_app_session *session, uint32_t sequence, uint32_t *ready);
int roce_app_session_target_ready(struct roce_app_session *session, uint32_t length,
                                  uint32_t header, bool *ready);
void roce_app_session_consume(struct roce_app_session *session, uint32_t length, uint32_t header);
int roce_app_session_drain(struct roce_app_session *session);
int roce_app_session_finish(struct roce_app_session *session);
void roce_app_session_free(struct roce_app_session *session);

#endif
