#ifndef INC_CLIENT_H
#define INC_CLIENT_H

#include "inc_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

struct inc_client;

struct inc_client_options {
    const char *device;
    struct inc_group_id group_id;
    uint32_t data_ip;
    uint32_t service_ip;
    uint32_t control_ip;
    uint32_t capacity;
    uint32_t rank;
    uint32_t rank_count;
    uint16_t control_port;
    uint16_t pmtu;
    uint8_t port;
    uint8_t gid_index;
};

struct inc_client *inc_client_open(const struct inc_client_options *options);
void inc_client_close(struct inc_client *client);
float *inc_client_input(struct inc_client *client);
float *inc_client_output(struct inc_client *client);
bool inc_client_run(struct inc_client *client, enum inc_operation operation, uint32_t count,
                    uint32_t root);

#ifdef __cplusplus
}
#endif

#endif
