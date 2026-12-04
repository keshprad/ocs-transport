#include "inc_fixture.h"
#include "worker_args.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    struct inc_client_options options = {0};
    uint32_t rank, root, iterations;
    bool valid = argc == 13 && inc_parse_operation(argv[1], &options.operation) &&
                 roce_parse_uint(argv[2], INC_WORKERS - 1, &rank) &&
                 roce_parse_uint(argv[3], INC_WORKERS - 1, &root) &&
                 parse_worker_args(argc - 4, argv + 4, &options, &iterations);
    if (!valid) {
        fprintf(stderr, "Usage: %s {ld-reduce|broadcast} RANK ROOT VERBS_DEVICE VERBS_PORT GID_INDEX DATA_IP "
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
    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        float bias = (float)(iteration % 97);
        for (uint32_t i = 0; i < options.capacity; ++i) {
            input[i] = options.operation == INC_BROADCAST && rank == root ?
                       inc_fixture_broadcast(i) + bias : inc_fixture_input(rank, i) + bias;
            output[i] = -1;
        }
        if (!inc_client_run(client, options.capacity, root)) {
            perror("INC operation");
            goto finish;
        }
        for (uint32_t i = 0; i < options.capacity; ++i) {
            float expected = -1;
            if (options.operation == INC_BROADCAST)
                expected = inc_fixture_broadcast(i) + bias;
            else if (rank == root)
                expected = (inc_fixture_input(0, i) + bias) + (inc_fixture_input(1, i) + bias);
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
