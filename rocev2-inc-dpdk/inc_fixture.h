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

#endif
