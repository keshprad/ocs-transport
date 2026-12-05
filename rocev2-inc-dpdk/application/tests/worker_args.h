#ifndef INC_WORKER_ARGS_H
#define INC_WORKER_ARGS_H

#include "inc_client.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "inc_control.h"
#include "roce_lab.h"
#ifdef __cplusplus
}
#endif

/* VERBS_DEVICE VERBS_PORT GID_INDEX DATA_IP INC_DATA_IP INC_CONTROL_IP TCP_PORT PMTU COUNT ITERATIONS */
static inline bool parse_worker_args(int count, char **args, struct inc_client_options *options,
                                     uint32_t *iterations)
{
    uint32_t port, gid, control_port, pmtu;
    if (count != 10 || !roce_parse_uint(args[1], UINT8_MAX, &port) || !port ||
        !roce_parse_uint(args[2], UINT8_MAX, &gid) || !inc_parse_ip(args[3], &options->data_ip) ||
        !inc_parse_ip(args[4], &options->service_ip) || !inc_parse_ip(args[5], &options->control_ip) ||
        !roce_parse_uint(args[6], UINT16_MAX, &control_port) || !control_port ||
        !roce_parse_uint(args[7], ROCE_MAX_PMTU, &pmtu) || !roce_valid_pmtu((uint16_t)pmtu) ||
        !roce_parse_uint(args[8], UINT32_MAX / INC_WORD_BYTES, &options->capacity) ||
        !options->capacity || !roce_parse_uint(args[9], UINT32_MAX, iterations) || !*iterations)
        return false;
    options->device = args[0];
    options->port = (uint8_t)port;
    options->gid_index = (uint8_t)gid;
    options->control_port = (uint16_t)control_port;
    options->pmtu = (uint16_t)pmtu;
    return true;
}

#endif
