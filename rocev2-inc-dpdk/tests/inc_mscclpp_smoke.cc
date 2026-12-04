#include "inc_mscclpp.hpp"
#include "inc_fixture.h"
#include "worker_args.h"

#include <cuda_runtime_api.h>
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#include <mscclpp/algorithm.hpp>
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
    uint32_t configured_root, iterations;
    if (world != INC_WORKERS || argc != 12 || !inc_parse_operation(argv[1], &options.operation) ||
        !roce_parse_uint(argv[2], INC_WORKERS - 1, &configured_root) ||
        !parse_worker_args(argc - 3, argv + 3, &options, &iterations))
        abort_run(rank, argv[0], "Launch one rank per host with {ld-reduce|broadcast} ROOT VERBS_DEVICE "
                  "VERBS_PORT GID_INDEX DATA_IP INC_CONTROL_IP TCP_PORT PMTU COUNT ITERATIONS");
    options.rank = static_cast<uint8_t>(rank);
    int root = static_cast<int>(configured_root);
    bool broadcast = options.operation == INC_BROADCAST;
    check(rank, "cudaSetDevice", cudaSetDevice(0));

    ncclComm_t nccl_comm = nullptr;
    std::shared_ptr<mscclpp::Communicator> mscclpp_comm;
    std::shared_ptr<mscclpp::Algorithm> reduce_algorithm;
    if (broadcast) {
        inc_register_mscclpp_broadcast(options);
        ncclUniqueId id;
        if (rank == 0)
            check(rank, "ncclGetUniqueId", ncclGetUniqueId(&id));
        if (MPI_Bcast(&id, sizeof(id), MPI_BYTE, 0, MPI_COMM_WORLD) != MPI_SUCCESS)
            abort_run(rank, "MPI_Bcast", "Unable to exchange NCCL bootstrap ID");
        check(rank, "ncclCommInitRank", ncclCommInitRank(&nccl_comm, world, id, rank));
    } else {
        mscclpp::UniqueId id;
        if (rank == 0)
            id = mscclpp::TcpBootstrap::createUniqueId();
        if (MPI_Bcast(id.data(), id.size(), MPI_BYTE, 0, MPI_COMM_WORLD) != MPI_SUCCESS)
            abort_run(rank, "MPI_Bcast", "Unable to exchange MSCCL++ bootstrap ID");
        auto bootstrap = std::make_shared<mscclpp::TcpBootstrap>(rank, world);
        bootstrap->initialize(id);
        mscclpp_comm = std::make_shared<mscclpp::Communicator>(bootstrap);
        reduce_algorithm = inc_make_mscclpp_algorithm(options);
    }

    cudaStream_t stream;
    check(rank, "cudaStreamCreate", cudaStreamCreate(&stream));
    void *input, *output;
    size_t capacity_bytes = options.capacity * sizeof(float);
    check(rank, "cudaMalloc input", cudaMalloc(&input, capacity_bytes));
    check(rank, "cudaMalloc output", cudaMalloc(&output, capacity_bytes));
    std::vector<float> send(options.capacity), result(options.capacity);
    const std::vector<float> sentinel(options.capacity, -1);
    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        uint32_t count = iteration % 2 && options.capacity > 1 ? options.capacity - 1 : options.capacity;
        float bias = (float)(iteration % 97);
        size_t bytes = count * sizeof(float);
        if (!broadcast || rank == root) {
            for (uint32_t i = 0; i < count; ++i)
                send[i] = (broadcast ? inc_fixture_broadcast(i) : inc_fixture_input(rank, i)) + bias;
            check(rank, "input copy", cudaMemcpyAsync(input, send.data(), bytes, cudaMemcpyHostToDevice, stream));
        }
        check(rank, "output initialization",
              cudaMemcpyAsync(output, sentinel.data(), capacity_bytes, cudaMemcpyHostToDevice, stream));
        if (broadcast) {
            check(rank, "ncclBroadcast", ncclBroadcast(rank == root ? input : nullptr, output, count, ncclFloat32,
                                                        root, nccl_comm, stream));
        } else {
            const std::unordered_map<std::string, uintptr_t> extras{{"root", reinterpret_cast<uintptr_t>(&root)}};
            auto status = reduce_algorithm->execute(mscclpp_comm, input, output, bytes, bytes,
                                                    mscclpp::DataType::FLOAT32, mscclpp::ReduceOp::SUM,
                                                    stream, nullptr, 0, 0, false, extras);
            if (status != mscclpp::CommResult::CommSuccess)
                abort_run(rank, "ld-reduce", "MSCCL++ native algorithm failed");
        }
        check(rank, "result copy",
              cudaMemcpyAsync(result.data(), output, capacity_bytes, cudaMemcpyDeviceToHost, stream));
        check(rank, "cudaStreamSynchronize", cudaStreamSynchronize(stream));
        for (uint32_t i = 0; i < options.capacity; ++i) {
            float expected = -1;
            if (i < count && broadcast)
                expected = inc_fixture_broadcast(i) + bias;
            else if (i < count && rank == root)
                expected = (inc_fixture_input(0, i) + bias) + (inc_fixture_input(1, i) + bias);
            if (result[i] != expected)
                abort_run(rank, argv[1], "Incorrect FP32 output");
        }
    }
    if (nccl_comm)
        check(rank, "ncclCommDestroy", ncclCommDestroy(nccl_comm));
    reduce_algorithm.reset();
    mscclpp_comm.reset();
    check(rank, "cudaFree input", cudaFree(input));
    check(rank, "cudaFree output", cudaFree(output));
    check(rank, "cudaStreamDestroy", cudaStreamDestroy(stream));
    MPI_Finalize();
    std::printf("MSCCL++ %s passed on rank %d (%u operations, root %d)\n", argv[1], rank, iterations, root);
}
