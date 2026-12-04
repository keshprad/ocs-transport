#include "inc_fixture.h"
#include "worker_args.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    struct inc_client_options options = {0};
    uint32_t rank, iterations;
    bool valid = argc == 12 && inc_parse_operation(argv[1], &options.operation) &&
                 options.operation != INC_ALLREDUCE &&
                 roce_parse_uint(argv[2], INC_WORKERS - 1, &rank) &&
                 parse_worker_args(argc - 3, argv + 3, &options, &iterations);
    if (!valid) {
        fprintf(stderr, "Usage: %s {ld-reduce|broadcast} RANK VERBS_DEVICE VERBS_PORT GID_INDEX DATA_IP "
                        "INC_CONTROL_IP TCP_PORT PMTU COUNT ITERATIONS\n", argv[0]);
        return argc == 2 && !strcmp(argv[1], "--help") ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    options.rank = (uint8_t)rank;
    struct inc_client *client = inc_client_open(&options);
    if (!client) {
        perror("INC worker setup");
        return EXIT_FAILURE;
    }
    int result = EXIT_FAILURE;
    float *input = inc_client_input(client), *output = inc_client_output(client);
    for (uint32_t i = 0; i < options.capacity; ++i)
        input[i] = inc_fixture_input(rank, i);
    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        for (uint32_t i = 0; i < options.capacity; ++i)
            output[i] = -1;
        if (!inc_client_run(client, options.capacity)) {
            perror("INC operation");
            goto finish;
        }
        for (uint32_t i = 0; i < options.capacity; ++i) {
            float expected = options.operation == INC_BROADCAST ? inc_fixture_broadcast(i) : -1;
            if (output[i] != expected) {
                fprintf(stderr, "Rank %u mismatch at element %u, got %g, expected %g\n",
                        rank, i, output[i], expected);
                goto finish;
            }
        }
    }
    printf("%s passed on rank %u (%u operations of %u FP32 elements)\n",
           argv[1], rank, iterations, options.capacity);
    result = EXIT_SUCCESS;
finish:
    inc_client_close(client);
    return result;
}
