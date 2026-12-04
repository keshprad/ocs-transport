#include "inc_mscclpp.hpp"
#include "inc_fixture.h"
#include "worker_args.h"

#include <cuda_runtime_api.h>
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#include <mscclpp/ext/nccl/nccl.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

static void abort_run(int rank, const char* operation, const char* reason)
{
    std::fprintf(stderr, "Rank %d: %s: %s\n", rank, operation, reason);
    MPI_Abort(MPI_COMM_WORLD, EXIT_FAILURE);
    std::abort();
}

static void check(int rank, const char* operation, cudaError_t status)
{
    if (status != cudaSuccess)
        abort_run(rank, operation, cudaGetErrorString(status));
}

static void check(int rank, const char* operation, ncclResult_t status)
{
    if (status != ncclSuccess)
        abort_run(rank, operation, ncclGetErrorString(status));
}

int main(int argc, char** argv)
{
    MPI_Init(&argc, &argv);
    int rank, world;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &world);
    inc_client_options options{};
    uint32_t iterations;
    if (world != INC_WORKERS || !parse_worker_args(argc - 1, argv + 1, &options, &iterations))
        abort_run(rank, argv[0], "Launch one rank per host with VERBS_DEVICE VERBS_PORT GID_INDEX "
                  "DATA_IP INC_CONTROL_IP TCP_PORT PMTU COUNT ITERATIONS");
    options.rank = static_cast<uint8_t>(rank);
    inc_register_mscclpp(options);
    check(rank, "cudaSetDevice", cudaSetDevice(0));

    ncclUniqueId id;
    if (rank == 0)
        check(rank, "ncclGetUniqueId", ncclGetUniqueId(&id));
    if (MPI_Bcast(&id, sizeof(id), MPI_BYTE, 0, MPI_COMM_WORLD) != MPI_SUCCESS)
        abort_run(rank, "MPI_Bcast", "Unable to exchange NCCL bootstrap ID");
    ncclComm_t comm;
    check(rank, "ncclCommInitRank", ncclCommInitRank(&comm, world, id, rank));

    cudaStream_t stream;
    check(rank, "cudaStreamCreate", cudaStreamCreate(&stream));
    void *input, *output;
    size_t bytes = options.capacity * sizeof(float);
    check(rank, "cudaMalloc input", cudaMalloc(&input, bytes));
    check(rank, "cudaMalloc output", cudaMalloc(&output, bytes));
    std::vector<float> send(options.capacity), result(options.capacity);
    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        uint32_t count = iteration % 2 && options.capacity > 1 ? options.capacity - 1 : options.capacity;
        float bias = (float)(iteration % 97);
        bytes = count * sizeof(float);
        for (uint32_t i = 0; i < count; ++i)
            send[i] = inc_fixture_input(rank, i) + bias;
        check(rank, "input copy", cudaMemcpyAsync(input, send.data(), bytes, cudaMemcpyHostToDevice, stream));
        check(rank, "ncclAllReduce", ncclAllReduce(input, output, count, ncclFloat32, ncclSum, comm, stream));
        check(rank, "result copy", cudaMemcpyAsync(result.data(), output, bytes, cudaMemcpyDeviceToHost, stream));
        check(rank, "cudaStreamSynchronize", cudaStreamSynchronize(stream));
        for (uint32_t i = 0; i < count; ++i)
            if (result[i] != (inc_fixture_input(0, i) + bias) + (inc_fixture_input(1, i) + bias))
                abort_run(rank, "ncclAllReduce", "Incorrect FP32 sum");
    }
    check(rank, "ncclCommDestroy", ncclCommDestroy(comm));
    check(rank, "cudaFree input", cudaFree(input));
    check(rank, "cudaFree output", cudaFree(output));
    check(rank, "cudaStreamDestroy", cudaStreamDestroy(stream));
    MPI_Finalize();
    std::printf("ncclAllReduce passed on rank %d (%u operations)\n", rank, iterations);
}
