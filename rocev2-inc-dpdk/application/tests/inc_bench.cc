#include "inc_fixture.h"
#include "worker_args.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cuda_runtime_api.h>
#include <cstring>
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#include <nccl.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>

static void require(bool success, const char* message)
{
    if (success)
        return;
    int rank;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    std::fprintf(stderr, "Rank %d: %s\n", rank, message);
    MPI_Abort(MPI_COMM_WORLD, EXIT_FAILURE);
    std::abort();
}

static uint32_t number(std::string_view argument, uint32_t limit, const char* message)
{
    uint32_t value;
    const auto [end, error] = std::from_chars(argument.data(), argument.data() + argument.size(), value);
    require(error == std::errc{} && end == argument.data() + argument.size() && value <= limit, message);
    return value;
}

static void cuda_check(cudaError_t result)
{
    require(result == cudaSuccess, cudaGetErrorString(result));
}

static void nccl_check(ncclResult_t result)
{
    require(result == ncclSuccess, ncclGetErrorString(result));
}

class Nccl {
public:
    Nccl(int rank, int ranks, uint32_t capacity)
    {
        const auto size = std::to_string(capacity);
        require(setenv("MSCCLPP_INC_CAPACITY", size.c_str(), 1) == 0, "Cannot set NCCL INC capacity");
        cuda_check(cudaSetDevice(0));
        ncclUniqueId id;
        if (rank == 0)
            nccl_check(ncclGetUniqueId(&id));
        require(MPI_Bcast(&id, sizeof(id), MPI_BYTE, 0, MPI_COMM_WORLD) == MPI_SUCCESS, "NCCL ID exchange");
        nccl_check(ncclCommInitRank(&comm_, ranks, id, rank));
        cuda_check(cudaStreamCreate(&stream_));
        cuda_check(cudaMalloc(&input_, capacity * sizeof(float)));
        cuda_check(cudaMalloc(&output_, capacity * sizeof(float)));
    }

    ~Nccl()
    {
        nccl_check(ncclCommDestroy(comm_));
        cuda_check(cudaFree(input_));
        cuda_check(cudaFree(output_));
        cuda_check(cudaStreamDestroy(stream_));
    }

    void prepare(std::span<const float> input, std::span<const float> output)
    {
        cuda_check(cudaMemcpyAsync(input_, input.data(), input.size_bytes(), cudaMemcpyHostToDevice, stream_));
        cuda_check(cudaMemcpyAsync(output_, output.data(), output.size_bytes(), cudaMemcpyHostToDevice, stream_));
        cuda_check(cudaStreamSynchronize(stream_));
    }

    void call(inc_operation operation, uint32_t count, int root)
    {
        if (operation == INC_LD_REDUCE)
            nccl_check(ncclReduce(input_, output_, count, ncclFloat32, ncclSum, root, comm_, stream_));
        else
            nccl_check(ncclBroadcast(input_, output_, count, ncclFloat32, root, comm_, stream_));
        cuda_check(cudaStreamSynchronize(stream_));
    }

    void read(std::span<float> output)
    {
        cuda_check(cudaMemcpy(output.data(), output_, output.size_bytes(), cudaMemcpyDeviceToHost));
    }

private:
    ncclComm_t comm_;
    cudaStream_t stream_;
    void *input_, *output_;
};

class Verbs {
public:
    Verbs(int rank, int ranks, uint32_t capacity)
    {
        auto size = std::to_string(capacity);
        char default_port[] = "1", one[] = "1";
        const char* port = std::getenv("MSCCLPP_INC_VERBS_PORT");
        char* arguments[] = {
            std::getenv("MSCCLPP_INC_DEVICE"), port ? std::getenv("MSCCLPP_INC_VERBS_PORT") : default_port,
            std::getenv("MSCCLPP_INC_GID_INDEX"), std::getenv("MSCCLPP_INC_DATA_IP"),
            std::getenv("MSCCLPP_INC_SERVICE_IP"), std::getenv("MSCCLPP_INC_CONTROL_IP"),
            std::getenv("MSCCLPP_INC_CONTROL_PORT"), std::getenv("MSCCLPP_INC_PMTU"), size.data(), one,
        };
        require(std::ranges::none_of(arguments, [](const char* arg) { return !arg || !*arg; }),
                "Missing MSCCLPP_INC_* settings for the native verbs client");
        inc_client_options options{};
        uint32_t unused;
        require(parse_worker_args(10, arguments, &options, &unused), "Invalid native verbs settings");
        options.rank = rank;
        options.rank_count = ranks;
        if (rank == 0) {
            for (size_t i = 0; i < 16; i += sizeof(uint32_t)) {
                uint32_t word;
                require(roce_lab_random(&word), "Cannot generate native verbs group ID");
                std::memcpy(options.group_id.bytes + i, &word, sizeof(word));
            }
        }
        require(MPI_Bcast(&options.group_id, sizeof(options.group_id), MPI_BYTE, 0, MPI_COMM_WORLD) == MPI_SUCCESS,
                "Native verbs ID exchange");
        client_ = inc_client_open(&options);
        require(client_ != nullptr, "Native verbs connection failed");
    }

    ~Verbs() { inc_client_close(client_); }

    void prepare(std::span<const float> input, std::span<const float> output)
    {
        std::ranges::copy(input, inc_client_input(client_));
        std::ranges::copy(output, inc_client_output(client_));
    }

    void call(inc_operation operation, uint32_t count, int root)
    {
        require(inc_client_run(client_, operation, count, root), "Native verbs collective failed");
    }

    void read(std::span<float> output)
    {
        std::copy_n(inc_client_output(client_), output.size(), output.begin());
    }

private:
    inc_client* client_;
};

struct Run {
    int rank, ranks, root;
    inc_operation operation;
    uint32_t warmups, samples, batch;
    std::vector<uint32_t> sizes;
};

static void record(const Run& run, const char* phase, uint32_t bytes, uint32_t calls,
                   const std::vector<uint64_t>& times)
{
    std::vector<uint64_t> ranks(run.rank == 0 ? times.size() * run.ranks : 0);
    require(MPI_Gather(times.data(), times.size(), MPI_UINT64_T, ranks.data(), times.size(),
                       MPI_UINT64_T, 0, MPI_COMM_WORLD) == MPI_SUCCESS, "Gather timing samples");
    if (run.rank == 0) {
        for (int rank = 0; rank < run.ranks; ++rank)
            for (size_t sample = 0; sample < times.size(); ++sample)
                std::printf("sample,%s,%u,%d,%zu,%u,%llu\n", phase, bytes, rank, sample, calls,
                            static_cast<unsigned long long>(ranks[rank * times.size() + sample]));
    }
}

template <class Backend>
static void sweep(const Run& run)
{
    using Clock = std::chrono::steady_clock;
    const uint32_t capacity = run.sizes.back() / sizeof(float);
    Backend backend(run.rank, run.ranks, capacity);
    std::vector<float> input(capacity), output(capacity);
    const bool broadcast = run.operation == INC_BROADCAST;
    for (auto bytes : run.sizes) {
        const uint32_t count = bytes / sizeof(float);
        const std::span<float> src(input.data(), count), dst(output.data(), count);
        auto measure = [&](const char* phase, uint32_t samples, uint32_t calls, float bias) {
            for (uint32_t i = 0; i < count; ++i)
                src[i] = (broadcast ? inc_fixture_broadcast(i) : inc_fixture_input(run.rank, i)) + bias;
            std::ranges::fill(dst, -1.0f);
            backend.prepare(src, dst);
            std::vector<uint64_t> times(samples);
            for (auto& time : times) {
                require(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS, "Synchronize benchmark ranks");
                const auto start = Clock::now();
                for (uint32_t call = 0; call < calls; ++call)
                    backend.call(run.operation, count, run.root);
                const auto end = Clock::now();
                time = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
            }
            backend.read(dst);
            for (uint32_t i = 0; i < count; ++i) {
                const float expected = broadcast ? inc_fixture_broadcast(i) + bias :
                    (run.rank == run.root ? inc_fixture_sum(run.ranks, i, bias) : -1.0f);
                if (dst[i] != expected) {
                    std::fprintf(stderr, "%s, %u bytes, index %u: expected %g, got %g\n",
                                 phase, bytes, i, expected, dst[i]);
                    require(false, "Incorrect collective result");
                }
            }
            record(run, phase, bytes, calls, times);
        };
        measure("warmup", run.warmups, 1, 3);
        measure("latency", run.samples, 1, 7);
        measure("bandwidth", 1, run.batch, 11);
        if (run.rank == 0) {
            std::printf("verified,%u\n", bytes);
            std::fflush(stdout);
        }
    }
}

int main(int argc, char** argv)
{
    MPI_Init(&argc, &argv);
    Run run{};
    MPI_Comm_rank(MPI_COMM_WORLD, &run.rank);
    MPI_Comm_size(MPI_COMM_WORLD, &run.ranks);
    require(argc >= 8 && run.ranks == 2,
            "Usage: inc_bench {nccl|verbs} {ld-reduce|broadcast} ROOT WARMUPS SAMPLES BATCH BYTES [BYTES ...] (two ranks)");
    require(inc_parse_operation(argv[2], &run.operation), "Invalid operation");
    run.root = number(argv[3], run.ranks - 1, "Invalid root");
    run.warmups = number(argv[4], INT32_MAX, "Invalid warmup count");
    run.samples = number(argv[5], INT32_MAX, "Invalid sample count");
    run.batch = number(argv[6], INT32_MAX, "Invalid bandwidth batch size");
    require(run.warmups && run.samples && run.batch, "Warmups, samples, and batch size must be positive");
    uint64_t total_calls = 0;
    for (int arg = 7; arg < argc; ++arg) {
        const auto bytes = number(argv[arg], UINT32_MAX, "Invalid tensor size");
        require(bytes && bytes % sizeof(float) == 0, "Tensor sizes must be positive multiples of four bytes");
        require(run.sizes.empty() || bytes > run.sizes.back(), "Tensor sizes must be strictly increasing");
        run.sizes.push_back(bytes);
        total_calls += uint64_t(run.warmups) + run.samples + run.batch;
    }
    require(total_calls <= UINT32_MAX, "Sweep exceeds the INC sequence number range");

    const std::string_view backend(argv[1]);
    if (backend == "nccl")
        sweep<Nccl>(run);
    else if (backend == "verbs")
        sweep<Verbs>(run);
    else
        require(false, "Invalid benchmark backend");
    MPI_Finalize();
}
