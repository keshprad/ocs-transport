#include "inc_mscclpp.hpp"

#include <cuda_runtime_api.h>
#include <mscclpp/ext/collectives/algorithm_collection_builder.hpp>

#include <cstdio>
#include <stdexcept>

namespace {

constexpr char broadcast_name[] = "spark_inc_broadcast";

struct Rank {
    explicit Rank(const inc_client_options& configured) : device(configured.device), options(configured) {
        options.device = device.c_str();
    }

    mscclpp::CommResult run(const void* input, void* output, size_t input_bytes, size_t output_bytes,
                           mscclpp::DataType dtype, mscclpp::ReduceOp op,
                           mscclpp::DataType accumulation, cudaStream_t stream,
                           const std::unordered_map<std::string, uintptr_t>& extras)
    {
        using mscclpp::CommResult;
        const auto root_arg = extras.find("root");
        if (root_arg == extras.end() || !root_arg->second)
            return CommResult::CommInvalidArgument;
        int root = *reinterpret_cast<const int*>(root_arg->second);
        bool reduce = options.operation == INC_LD_REDUCE;
        bool send_input = reduce || options.rank == root;
        bool receive_output = !reduce || options.rank == root;
        size_t count = input_bytes / sizeof(float);
        if (root < 0 || root >= INC_WORKERS || (send_input && !input) ||
            (receive_output && !output) || input_bytes != output_bytes ||
            input_bytes % sizeof(float) || !count || count > options.capacity ||
            dtype != mscclpp::DataType::FLOAT32 ||
            op != (reduce ? mscclpp::ReduceOp::SUM : mscclpp::ReduceOp::NOP) ||
            accumulation != mscclpp::DataType::FLOAT32)
            return CommResult::CommInvalidArgument;

        cudaStreamCaptureStatus capture;
        if (cudaStreamIsCapturing(stream, &capture) != cudaSuccess)
            return CommResult::CommUnhandledCudaError;
        if (capture != cudaStreamCaptureStatusNone)
            return CommResult::CommInvalidUsage;
        if (!client) {
            client.reset(inc_client_open(&options));
            if (!client) {
                std::perror("INC client setup");
                return CommResult::CommSystemError;
            }
        }
        if (send_input &&
            (cudaMemcpyAsync(inc_client_input(client.get()), input, input_bytes,
                             cudaMemcpyDeviceToHost, stream) != cudaSuccess ||
             cudaStreamSynchronize(stream) != cudaSuccess))
            return CommResult::CommUnhandledCudaError;
        if (!inc_client_run(client.get(), static_cast<uint32_t>(count), root)) {
            std::perror("INC collective");
            return CommResult::CommRemoteError;
        }
        if (receive_output &&
            (cudaMemcpyAsync(output, inc_client_output(client.get()), output_bytes,
                             cudaMemcpyHostToDevice, stream) != cudaSuccess ||
             cudaStreamSynchronize(stream) != cudaSuccess))
            return CommResult::CommUnhandledCudaError;
        return CommResult::CommSuccess;
    }

    std::string device;
    inc_client_options options;
    std::unique_ptr<inc_client, decltype(&inc_client_close)> client{nullptr, inc_client_close};
};

class Builder : public mscclpp::AlgorithmBuilder {
public:
    explicit Builder(const inc_client_options& options) : device_(options.device), options_(options) {
        options_.device = device_.c_str();
    }

    std::shared_ptr<mscclpp::Algorithm> build() override
    {
        auto rank = std::make_shared<Rank>(options_);
        bool reduce = options_.operation == INC_LD_REDUCE;
        return std::make_shared<mscclpp::NativeAlgorithm>(
            reduce ? "spark_inc_ld_reduce" : broadcast_name, reduce ? "reduce" : "broadcast",
            [](std::shared_ptr<mscclpp::Communicator>) {},
            [rank](std::shared_ptr<void>, const void* input, void* output, size_t input_bytes,
                   size_t output_bytes, mscclpp::DataType dtype, mscclpp::ReduceOp op,
                   cudaStream_t stream, int, int, const std::unordered_map<std::string, uintptr_t>& extras,
                   mscclpp::DataType accumulation) {
                return rank->run(input, output, input_bytes, output_bytes, dtype, op, accumulation, stream, extras);
            },
            [](std::shared_ptr<mscclpp::Communicator>, const void*, void*, size_t, size_t, mscclpp::DataType) {
                return std::shared_ptr<void>{};
            },
            [](const void*, void*, size_t, size_t, mscclpp::DataType, bool) {
                return mscclpp::AlgorithmCtxKey{};
            },
            sizeof(float), options_.capacity * sizeof(float));
    }

private:
    std::string device_;
    inc_client_options options_;
};

void validate_options(const inc_client_options& options)
{
    if (!options.device || options.rank >= INC_WORKERS || !options.capacity ||
        options.capacity > UINT32_MAX / sizeof(float) ||
        (options.operation != INC_LD_REDUCE && options.operation != INC_BROADCAST))
        throw std::invalid_argument("Invalid INC options");
}

} // namespace

std::shared_ptr<mscclpp::Algorithm> inc_make_mscclpp_algorithm(const inc_client_options& options)
{
    validate_options(options);
    return Builder(options).build();
}

void inc_register_mscclpp_broadcast(const inc_client_options& options)
{
    validate_options(options);
    if (options.operation != INC_BROADCAST)
        throw std::invalid_argument("The NCCL hook requires INC broadcast");
    auto collection = mscclpp::collective::AlgorithmCollectionBuilder::getInstance();
    collection->addAlgorithmBuilder(std::make_shared<Builder>(options));
    collection->setAlgorithmSelector(
        [rank = options.rank](const auto& algorithms, const mscclpp::CollectiveRequest& request)
            -> std::shared_ptr<mscclpp::Algorithm> {
            if (request.collective != "broadcast" || request.dtype != mscclpp::DataType::FLOAT32 ||
                request.worldSize != INC_WORKERS || request.rank != rank)
                return nullptr;
            const auto group = algorithms.find(request.collective);
            if (group == algorithms.end())
                return nullptr;
            const auto algorithm = group->second.find(broadcast_name);
            return algorithm == group->second.end() ? nullptr : algorithm->second;
        });
}
