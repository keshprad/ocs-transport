#ifndef INC_PROTOCOL_H
#define INC_PROTOCOL_H

#include <stdbool.h>
#include <stdint.h>

enum { INC_WORD_BYTES = 4, INC_GROUP_ID_BYTES = 128 };

struct inc_group_id {
    uint8_t bytes[INC_GROUP_ID_BYTES];
};

enum inc_operation { INC_LD_REDUCE, INC_BROADCAST };

struct inc_ready {
    uint32_t sequence;
    uint32_t operation;
    uint32_t count;
    uint32_t root;
};

struct inc_status {
    uint32_t done_seq;
};

#endif
