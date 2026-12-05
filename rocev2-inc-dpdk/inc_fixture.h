#ifndef INC_FIXTURE_H
#define INC_FIXTURE_H

#include <stdint.h>

static inline float inc_fixture_input(unsigned int rank, uint32_t index)
{
    return (rank + 1) * (float)(index % 251);
}

static inline float inc_fixture_broadcast(uint32_t index)
{
    return 5 * (float)(index % 193);
}

static inline float inc_fixture_sum(uint32_t ranks, uint32_t index, float bias)
{
    float sum = inc_fixture_input(0, index) + bias;
    for (uint32_t rank = 1; rank < ranks; ++rank)
        sum += inc_fixture_input(rank, index) + bias;
    return sum;
}

#endif
