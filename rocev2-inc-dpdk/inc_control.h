#ifndef INC_CONTROL_H
#define INC_CONTROL_H

#include "inc_core.h"

enum inc_lane { INC_READ_LANE, INC_WRITE_LANE, INC_LANES };
enum inc_binding { INC_INPUT, INC_OUTPUT, INC_STATUS, INC_GATHER_INBOX, INC_REGIONS };

struct inc_endpoint {
    struct roce_address address;
    uint32_t rank;
    uint16_t pmtu;
    enum inc_operation operation;
    uint32_t qpn[INC_LANES];
    uint32_t psn[INC_LANES];
    struct roce_region regions[INC_REGIONS]; /* The service uses INC_INPUT for commands. */
};

bool inc_parse_ip(const char *arg, uint32_t *ip);
bool inc_parse_operation(const char *arg, enum inc_operation *op);
bool inc_send_endpoint(int fd, const struct inc_endpoint *endpoint);
bool inc_recv_endpoint(int fd, struct inc_endpoint *endpoint);
int inc_listen(uint32_t ip, uint16_t port);
int inc_accept(int listener);
int inc_connect(uint32_t ip, uint16_t port);

#endif
