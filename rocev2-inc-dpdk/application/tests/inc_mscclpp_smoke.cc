#include "inc_fixture.h"

#include <cuda_runtime_api.h>
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#include <nccl.h>

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

[[noreturn]] static void abort_run(int rank, const char* operation, const char* reason)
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

static bool parse_uint(std::string_view text, uint32_t limit, uint32_t& value)
{
    auto [ptr, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && ptr == text.data() + text.size() && value <= limit;
}

int main(int argc, char** argv)
{
    MPI_Init(&argc, &argv);
    int rank, world;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &world);
    const std::string_view mode = argc > 1 ? argv[1] : "";
    const bool broadcast_first = mode == "both-broadcast-first";
    const bool both = mode == "both" || broadcast_first;
    const bool broadcast = mode == "broadcast";
    uint32_t configured_root, capacity, iterations;
    if (argc != 5 || (!both && !broadcast && mode != "ld-reduce") ||
        !parse_uint(argv[2], world - 1, configured_root) ||
        !parse_uint(argv[3], UINT32_MAX / sizeof(float), capacity) || !capacity ||
        !parse_uint(argv[4], UINT32_MAX, iterations) || !iterations)
        abort_run(rank, argv[0], "Usage: {ld-reduce|broadcast|both|both-broadcast-first} ROOT COUNT ITERATIONS");
    const int root = static_cast<int>(configured_root);
    check(rank, "cudaSetDevice", cudaSetDevice(0));

    ncclUniqueId id;
    if (rank == 0)
        check(rank, "ncclGetUniqueId", ncclGetUniqueId(&id));
    if (MPI_Bcast(&id, sizeof(id), MPI_BYTE, 0, MPI_COMM_WORLD) != MPI_SUCCESS)
        abort_run(rank, "MPI_Bcast", "Unable to exchange NCCL bootstrap ID");
    ncclComm_t comm = nullptr;
    check(rank, "ncclCommInitRank", ncclCommInitRank(&comm, world, id, rank));

    cudaStream_t stream;
    check(rank, "cudaStreamCreate", cudaStreamCreate(&stream));
    void *input, *output;
    const size_t capacity_bytes = capacity * sizeof(float);
    check(rank, "cudaMalloc input", cudaMalloc(&input, capacity_bytes));
    check(rank, "cudaMalloc output", cudaMalloc(&output, capacity_bytes));
    std::vector<float> send(capacity), result(capacity);
    const std::vector<float> sentinel(capacity, -1);

    const auto exercise = [&](bool is_broadcast, uint32_t count, float bias) {
        const bool is_root = rank == root;
        const size_t bytes = count * sizeof(float);
        if (!is_broadcast || is_root) {
            for (uint32_t i = 0; i < count; ++i)
                send[i] = (is_broadcast ? inc_fixture_broadcast(i) : inc_fixture_input(rank, i)) + bias;
            check(rank, "input copy", cudaMemcpyAsync(input, send.data(), bytes, cudaMemcpyHostToDevice, stream));
        }
        check(rank, "output initialization",
              cudaMemcpyAsync(output, sentinel.data(), capacity_bytes, cudaMemcpyHostToDevice, stream));
        if (is_broadcast)
            check(rank, "ncclBroadcast",
                  ncclBroadcast(is_root ? input : nullptr, output, count, ncclFloat32, root, comm, stream));
        else
            check(rank, "ncclReduce", ncclReduce(input, output, count, ncclFloat32, ncclSum, root, comm, stream));
        check(rank, "result copy",
              cudaMemcpyAsync(result.data(), output, capacity_bytes, cudaMemcpyDeviceToHost, stream));
        check(rank, "cudaStreamSynchronize", cudaStreamSynchronize(stream));
        for (uint32_t i = 0; i < capacity; ++i) {
            float expected = -1;
            if (i < count && is_broadcast)
                expected = inc_fixture_broadcast(i) + bias;
            else if (i < count && is_root)
                expected = inc_fixture_sum(world, i, bias);
            if (result[i] != expected)
                abort_run(rank, is_broadcast ? "ncclBroadcast" : "ncclReduce", "Incorrect FP32 output");
        }
    };
    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        const uint32_t count = iteration % 2 && capacity > 1 ? capacity - 1 : capacity;
        const float bias = static_cast<float>(iteration % 97);
        exercise(broadcast || broadcast_first, count, bias);
        if (both)
            exercise(!broadcast_first, count, bias);
    }

    check(rank, "ncclCommDestroy", ncclCommDestroy(comm));
    check(rank, "cudaFree input", cudaFree(input));
    check(rank, "cudaFree output", cudaFree(output));
    check(rank, "cudaStreamDestroy", cudaStreamDestroy(stream));
    MPI_Finalize();
    std::printf("NCCL %s passed on rank %d (%u iterations, root %d)\n", argv[1], rank, iterations, root);
}
