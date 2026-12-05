#include "inc_fixture.h"
#include "worker_args.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    struct inc_client_options options = {0};
    enum inc_operation operation;
    uint32_t root, iterations;
    bool valid = argc == 16 && inc_parse_operation(argv[1], &operation) &&
                 *argv[2] && strlen(argv[2]) <= sizeof(options.group_id.bytes) &&
                 roce_parse_uint(argv[3], UINT32_MAX, &options.rank_count) && options.rank_count &&
                 roce_parse_uint(argv[4], options.rank_count - 1, &options.rank) &&
                 roce_parse_uint(argv[5], options.rank_count - 1, &root) &&
                 parse_worker_args(argc - 6, argv + 6, &options, &iterations);
    if (!valid) {
        fprintf(stderr, "Usage: %s {ld-reduce|broadcast} GROUP RANK_COUNT RANK ROOT "
                        "VERBS_DEVICE VERBS_PORT GID_INDEX DATA_IP INC_DATA_IP INC_CONTROL_IP TCP_PORT "
                        "PMTU COUNT ITERATIONS\n", argv[0]);
        return argc == 2 && !strcmp(argv[1], "--help") ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    memcpy(options.group_id.bytes, argv[2], strlen(argv[2]));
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
            input[i] = operation == INC_BROADCAST && options.rank == root ?
                       inc_fixture_broadcast(i) + bias : inc_fixture_input(options.rank, i) + bias;
            output[i] = -1;
        }
        if (!inc_client_run(client, operation, options.capacity, root)) {
            perror("INC operation");
            goto finish;
        }
        for (uint32_t i = 0; i < options.capacity; ++i) {
            float expected = -1;
            if (operation == INC_BROADCAST)
                expected = inc_fixture_broadcast(i) + bias;
            else if (options.rank == root)
                expected = inc_fixture_sum(options.rank_count, i, bias);
            if (output[i] != expected) {
                fprintf(stderr, "Rank %u mismatch at element %u, got %g, expected %g\n",
                        options.rank, i, output[i], expected);
                goto finish;
            }
        }
    }
    printf("%s passed on rank %u (%u operations of %u FP32 elements)\n",
           argv[1], options.rank, iterations, options.capacity);
    result = EXIT_SUCCESS;
finish:
    inc_client_close(client);
    return result;
}
