#include "inc_fixture.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cuda_runtime_api.h>
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#include <nccl.h>
#include <string>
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

static void check(int rank, const char* operation, ncclResult_t status, ncclResult_t expected = ncclSuccess)
{
    if (status != expected) {
        std::fprintf(stderr, "Expected %d (%s), got %d\n", expected, ncclGetErrorString(expected), status);
        abort_run(rank, operation, ncclGetErrorString(status));
    }
}

static void check_mpi(int rank, const char* operation, int status)
{
    if (status != MPI_SUCCESS)
        abort_run(rank, operation, "MPI call failed");
}

static bool parse_uint(std::string_view text, uint32_t limit, uint32_t& value)
{
    auto [ptr, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && ptr == text.data() + text.size() && value <= limit;
}

struct Group {
    ncclComm_t comm = nullptr;
    int rank, size;
};

static Group init_group(int rank, MPI_Comm ranks, ncclResult_t expected = ncclSuccess)
{
    Group group{};
    check_mpi(rank, "MPI_Comm_rank", MPI_Comm_rank(ranks, &group.rank));
    check_mpi(rank, "MPI_Comm_size", MPI_Comm_size(ranks, &group.size));
    ncclUniqueId id;
    if (group.rank == 0)
        check(rank, "ncclGetUniqueId", ncclGetUniqueId(&id));
    check_mpi(rank, "MPI_Bcast bootstrap ID", MPI_Bcast(&id, sizeof(id), MPI_BYTE, 0, ranks));
    check(rank, "ncclCommInitRank", ncclCommInitRank(&group.comm, group.size, id, group.rank), expected);
    if (expected != ncclSuccess) {
        if (group.comm)
            abort_run(rank, "ncclCommInitRank", "Failed initialization returned a communicator");
        return group;
    }
    int actual_rank, actual_size;
    check(rank, "ncclCommUserRank", ncclCommUserRank(group.comm, &actual_rank));
    check(rank, "ncclCommCount", ncclCommCount(group.comm, &actual_size));
    if (actual_rank != group.rank || actual_size != group.size)
        abort_run(rank, "Communicator membership", "NCCL rank or size differs from the bootstrap group");
    return group;
}

enum class Operation { reduce, broadcast };
constexpr uint32_t window_elements = 1024 * 1024 / sizeof(float);

class Buffers {
public:
    Buffers(int rank, uint32_t capacity)
        : rank_(rank), elements_(static_cast<size_t>(capacity) + 2), input_(elements_),
          output_(elements_), untouched_(elements_, sentinel)
    {
        check(rank_, "cudaStreamCreate", cudaStreamCreate(&stream_));
        check(rank_, "cudaMalloc input", cudaMalloc(&device_input_, bytes()));
        check(rank_, "cudaMalloc output", cudaMalloc(&device_output_, bytes()));
    }

    ~Buffers()
    {
        check(rank_, "cudaFree input", cudaFree(device_input_));
        check(rank_, "cudaFree output", cudaFree(device_output_));
        check(rank_, "cudaStreamDestroy", cudaStreamDestroy(stream_));
    }

    void exercise(const Group& group, Operation operation, int root, uint32_t count, float bias,
                  bool in_place = false)
    {
        const bool broadcast = operation == Operation::broadcast;
        const bool is_root = group.rank == root;
        const bool has_input = !broadcast || is_root;
        std::fill(input_.begin(), input_.end(), sentinel);
        if (has_input) {
            for (uint32_t i = 0; i < count; ++i)
                input_[i] = (broadcast ? inc_fixture_broadcast(i) : inc_fixture_input(group.rank, i)) + bias;
        }
        void* result = in_place ? device_input_ : device_output_;
        check(rank_, "Initialize input",
              cudaMemcpyAsync(device_input_, input_.data(), bytes(), cudaMemcpyHostToDevice, stream_));
        if (!in_place)
            check(rank_, "Initialize output",
                  cudaMemcpyAsync(result, untouched_.data(), bytes(), cudaMemcpyHostToDevice, stream_));

        const char* call = broadcast ? "ncclBroadcast" : "ncclReduce";
        if (broadcast) {
            const void* send = has_input || in_place ? device_input_ : nullptr;
            check(rank_, call, ncclBroadcast(send, result, count, ncclFloat32, root, group.comm, stream_));
        } else {
            check(rank_, call, ncclReduce(device_input_, result, count, ncclFloat32, ncclSum, root, group.comm, stream_));
        }

        read_result(result);
        for (size_t i = 0; i < elements_; ++i) {
            float expected = in_place ? input_[i] : sentinel;
            if (i < count && broadcast)
                expected = inc_fixture_broadcast(i) + bias;
            else if (i < count && is_root)
                expected = inc_fixture_sum(group.size, i, bias);
            if (output_[i] != expected) {
                std::fprintf(stderr, "Group rank %d, root %d, count %u, in-place %d, index %zu, got %g, expected %g\n",
                             group.rank, root, count, in_place, i, output_[i], expected);
                abort_run(rank_, call, "Incorrect FP32 output");
            }
        }
        if (!in_place) {
            read_result(device_input_);
            if (output_ != input_)
                abort_run(rank_, call, "Out-of-place operation changed its input");
        }
    }

    void check_rejected_calls(const Group& group, uint32_t over_capacity)
    {
        check(rank_, "Initialize output before rejected calls",
              cudaMemcpyAsync(device_output_, untouched_.data(), bytes(), cudaMemcpyHostToDevice, stream_));
        check(rank_, "ncclReduce above group capacity",
              ncclReduce(device_input_, device_output_, over_capacity, ncclFloat32, ncclSum, 0, group.comm, stream_),
              ncclInternalError);
        check(rank_, "ncclBroadcast above group capacity",
              ncclBroadcast(device_input_, device_output_, over_capacity, ncclFloat32, 0, group.comm, stream_),
              ncclInvalidUsage);
        check(rank_, "ncclReduce invalid root",
              ncclReduce(device_input_, device_output_, 1, ncclFloat32, ncclSum, group.size, group.comm, stream_),
              ncclInvalidArgument);
        check(rank_, "ncclBroadcast invalid root",
              ncclBroadcast(device_input_, device_output_, 1, ncclFloat32, group.size, group.comm, stream_),
              ncclInvalidArgument);
        check(rank_, "ncclReduce unsupported operator",
              ncclReduce(device_input_, device_output_, 1, ncclFloat32, ncclMax, 0, group.comm, stream_),
              ncclInternalError);
        check(rank_, "ncclBroadcast unsupported datatype",
              ncclBroadcast(device_input_, device_output_, 1, ncclInt32, 0, group.comm, stream_),
              ncclInvalidUsage);
        read_result(device_output_);
        if (output_ != untouched_)
            abort_run(rank_, "Rejected collectives", "Failed calls changed the output");
    }

private:
    size_t bytes() const { return elements_ * sizeof(float); }

    void read_result(const void* device)
    {
        check(rank_, "Copy result", cudaMemcpyAsync(output_.data(), device, bytes(), cudaMemcpyDeviceToHost, stream_));
        check(rank_, "cudaStreamSynchronize", cudaStreamSynchronize(stream_));
    }

    static constexpr float sentinel = -1;
    int rank_;
    size_t elements_;
    std::vector<float> input_, output_;
    const std::vector<float> untouched_;
    void *device_input_, *device_output_;
    cudaStream_t stream_;
};

static void check_rejected_config(int rank, const char* setting, const char* wrong_value)
{
    const char* value = std::getenv(setting);
    const bool was_set = value != nullptr;
    const std::string original = was_set ? value : "";
    if (rank == 0) {
        if (wrong_value)
            setenv(setting, wrong_value, 1);
        else
            unsetenv(setting);
    }
    init_group(rank, MPI_COMM_WORLD, ncclInvalidUsage);
    if (rank == 0) {
        if (was_set)
            setenv(setting, original.c_str(), 1);
        else
            unsetenv(setting);
    }
}

static void run_suite(int rank, int world, uint32_t capacity)
{
    const char* fallback = std::getenv("MSCCLPP_NCCL_LIB_PATH");
    if (world < 2 || !std::getenv("MSCCLPP_INC_CONTROL_IP") || (fallback && *fallback))
        abort_run(rank, "suite", "Use two or more ranks with INC enabled and MSCCLPP_NCCL_LIB_PATH empty");

    ncclComm_t invalid = nullptr;
    check(rank, "ncclCommInitRank invalid rank", ncclCommInitRank(&invalid, world, {}, -1), ncclInvalidArgument);
    if (invalid)
        abort_run(rank, "ncclCommInitRank", "Invalid rank returned a communicator");

    const auto local_capacity = std::to_string(capacity + (rank != 0));
    setenv("MSCCLPP_INC_CAPACITY", local_capacity.c_str(), 1);
    check_rejected_config(rank, "MSCCLPP_INC_CONTROL_IP", nullptr);
    const char* port = std::getenv("MSCCLPP_INC_CONTROL_PORT");
    uint32_t port_number;
    if (!port || !parse_uint(port, UINT16_MAX, port_number) || port_number == 0)
        abort_run(rank, "suite", "Set a valid MSCCLPP_INC_CONTROL_PORT");
    check_rejected_config(rank, "MSCCLPP_INC_CONTROL_PORT", port_number == 1 ? "2" : "1");
    const char* pmtu = std::getenv("MSCCLPP_INC_PMTU");
    uint32_t mtu = 1024;
    if (pmtu && *pmtu && (!parse_uint(pmtu, 4096, mtu) || mtu < 256))
        abort_run(rank, "suite", "Set a valid MSCCLPP_INC_PMTU");
    check_rejected_config(rank, "MSCCLPP_INC_PMTU", mtu == 512 ? "1024" : "512");
    check_rejected_config(rank, "MSCCLPP_INC_GID_INDEX", "-1");

    const Group forward = init_group(rank, MPI_COMM_WORLD);
    MPI_Comm reversed;
    check_mpi(rank, "MPI_Comm_split reverse order", MPI_Comm_split(MPI_COMM_WORLD, 0, world - 1 - rank, &reversed));
    const Group reverse = init_group(rank, reversed);

    Buffers buffers(rank, capacity);
    buffers.check_rejected_calls(forward, capacity + 1);
    buffers.exercise(reverse, Operation::broadcast, 0, 257, 7);
    buffers.exercise(forward, Operation::reduce, 0, 1, 9);
    buffers.exercise(reverse, Operation::reduce, reverse.size - 1, 257, 11, true);

    const uint32_t packet_elements = mtu / sizeof(float);
    const std::array counts{1u, packet_elements - 1, packet_elements, packet_elements + 1,
                            window_elements - 1, window_elements, window_elements + 1};
    for (const int root : {0, forward.size - 1}) {
        for (const bool in_place : {false, true}) {
            for (size_t i = 0; i < counts.size(); ++i) {
                const float bias = static_cast<float>(i + root + (in_place ? counts.size() : 0));
                buffers.exercise(forward, Operation::reduce, root, counts[i], bias, in_place);
                buffers.exercise(forward, Operation::broadcast, root, counts[i], bias, in_place);
            }
        }
    }
    buffers.exercise(forward, Operation::reduce, 0, capacity, 21);
    buffers.exercise(forward, Operation::broadcast, forward.size - 1, capacity, 23, true);
    check(rank, "Destroy forward communicator", ncclCommDestroy(forward.comm));

    buffers.exercise(reverse, Operation::broadcast, reverse.size - 1, 1, 25, true);
    check(rank, "Destroy reversed communicator", ncclCommDestroy(reverse.comm));
    check_mpi(rank, "Free reversed MPI group", MPI_Comm_free(&reversed));

    if (world >= 4) {
        MPI_Comm subgroup;
        const int color = rank % 2;
        check_mpi(rank, "MPI_Comm_split disjoint groups", MPI_Comm_split(MPI_COMM_WORLD, color, rank, &subgroup));
        const Group subset = init_group(rank, subgroup);
        buffers.exercise(subset, Operation::reduce, subset.size - 1, 257, 29 + color);
        buffers.exercise(subset, Operation::broadcast, 0, 257, 31 + color, true);
        check(rank, "Destroy subgroup communicator", ncclCommDestroy(subset.comm));
        check_mpi(rank, "Free MPI subgroup", MPI_Comm_free(&subgroup));
    }

    const Group fresh = init_group(rank, MPI_COMM_WORLD);
    buffers.exercise(fresh, Operation::broadcast, 0, 1, 33);
    buffers.exercise(fresh, Operation::reduce, fresh.size - 1, 1, 35);
    check(rank, "Destroy fresh communicator", ncclCommDestroy(fresh.comm));
    std::printf("NCCL suite passed on rank %d/%d\n", rank, world);
}

static void run_smoke(int rank, int world, int argc, char** argv)
{
    const std::string_view mode = argc > 1 ? argv[1] : "";
    const bool broadcast_first = mode == "both-broadcast-first";
    const bool both = mode == "both" || broadcast_first;
    const bool broadcast = mode == "broadcast";
    uint32_t root, capacity, iterations;
    if (argc != 5 || (!both && !broadcast && mode != "ld-reduce") ||
        !parse_uint(argv[2], world - 1, root) ||
        !parse_uint(argv[3], UINT32_MAX / sizeof(float), capacity) || !capacity ||
        !parse_uint(argv[4], UINT32_MAX, iterations) || !iterations)
        abort_run(rank, argv[0], "Usage: {ld-reduce|broadcast|both|both-broadcast-first} ROOT COUNT ITERATIONS");

    const Group group = init_group(rank, MPI_COMM_WORLD);
    Buffers buffers(rank, capacity);
    const Operation first = broadcast || broadcast_first ? Operation::broadcast : Operation::reduce;
    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        const uint32_t count = iteration % 2 && capacity > 1 ? capacity - 1 : capacity;
        const float bias = static_cast<float>(iteration % 97);
        buffers.exercise(group, first, root, count, bias);
        if (both)
            buffers.exercise(group, broadcast_first ? Operation::reduce : Operation::broadcast, root, count, bias);
    }
    check(rank, "ncclCommDestroy", ncclCommDestroy(group.comm));
    std::printf("NCCL %s passed on rank %d (%u iterations, root %u)\n", argv[1], rank, iterations, root);
}

int main(int argc, char** argv)
{
    MPI_Init(&argc, &argv);
    int rank, world;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &world);
    check(rank, "cudaSetDevice", cudaSetDevice(0));

    if (argc > 1 && std::string_view(argv[1]) == "suite") {
        uint32_t capacity;
        if (argc != 3 || !parse_uint(argv[2], UINT32_MAX / sizeof(float) - 1, capacity) || capacity <= window_elements)
            abort_run(rank, argv[0], "Usage: suite CAPACITY, with at least 262145 FP32 elements");
        run_suite(rank, world, capacity);
    } else {
        run_smoke(rank, world, argc, argv);
    }

    MPI_Finalize();
}
