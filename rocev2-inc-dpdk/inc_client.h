#ifndef INC_CLIENT_H
#define INC_CLIENT_H

#include "inc_core.h"

#ifdef __cplusplus
extern "C" {
#endif

struct inc_client;

struct inc_client_options {
    const char *device;
    uint32_t data_ip;
    uint32_t control_ip;
    uint32_t capacity;
    uint16_t control_port;
    uint16_t pmtu;
    uint8_t port;
    uint8_t gid_index;
    uint8_t rank;
    enum inc_operation operation;
};

struct inc_client *inc_client_open(const struct inc_client_options *options);
void inc_client_close(struct inc_client *client);
float *inc_client_input(struct inc_client *client);
float *inc_client_output(struct inc_client *client);
bool inc_client_run(struct inc_client *client, uint32_t count, unsigned int root);

#ifdef __cplusplus
}
#endif

#endif
