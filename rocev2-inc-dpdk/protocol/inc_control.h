#ifndef INC_CONTROL_H
#define INC_CONTROL_H

#include "inc_protocol.h"
#include "roce_rc.h"

enum inc_lane { INC_READ_LANE, INC_WRITE_LANE, INC_LANES };
enum inc_binding { INC_INPUT, INC_OUTPUT, INC_STATUS, INC_REGIONS };

struct inc_endpoint {
    struct roce_address address;
    struct inc_group_id group_id;
    uint32_t service_ip;
    uint32_t rank;
    uint32_t rank_count;
    uint16_t pmtu;
    uint32_t qpn[INC_LANES];
    uint32_t psn[INC_LANES];
    struct roce_region regions[INC_REGIONS]; /* The service uses INC_INPUT for READY. */
};

bool inc_parse_ip(const char *arg, uint32_t *ip);
bool inc_parse_operation(const char *arg, enum inc_operation *op);
bool inc_send_endpoint(int fd, const struct inc_endpoint *endpoint);
bool inc_recv_endpoint(int fd, struct inc_endpoint *endpoint);
/* Return 1 for an endpoint, 0 while waiting for more bytes, or -1 on failure. */
int inc_poll_endpoint(int fd, struct inc_endpoint *endpoint);
int inc_listen(uint32_t ip, uint16_t port);
int inc_accept(int listener);
int inc_connect(uint32_t ip, uint16_t port);

#endif
