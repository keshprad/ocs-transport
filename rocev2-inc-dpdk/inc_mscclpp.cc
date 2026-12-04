#include "inc_mscclpp.hpp"

#include <cuda_runtime_api.h>
#include <mscclpp/ext/collectives/algorithm_collection_builder.hpp>

#include <cstdio>
#include <stdexcept>
#include <utility>

namespace {

constexpr char algorithm_name[] = "spark_inc_fp32_sum";

struct Rank {
    explicit Rank(const inc_client_options& configured) : device(configured.device), options(configured) {
        options.device = device.c_str();
        options.operation = INC_ALLREDUCE;
    }

    mscclpp::CommResult allreduce(const void* input, void* output, size_t input_bytes, size_t output_bytes,
                                 mscclpp::DataType dtype, mscclpp::ReduceOp op,
                                 mscclpp::DataType accumulation, cudaStream_t stream)
    {
        using mscclpp::CommResult;
        size_t count = input_bytes / sizeof(float);
        if (!input || !output || input == output || input_bytes != output_bytes ||
            input_bytes % sizeof(float) || !count || count > options.capacity ||
            dtype != mscclpp::DataType::FLOAT32 || op != mscclpp::ReduceOp::SUM ||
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
        if (cudaMemcpyAsync(inc_client_input(client.get()), input, input_bytes,
                            cudaMemcpyDeviceToHost, stream) != cudaSuccess ||
            cudaStreamSynchronize(stream) != cudaSuccess)
            return CommResult::CommUnhandledCudaError;
        if (!inc_client_run(client.get(), static_cast<uint32_t>(count))) {
            std::perror("INC allreduce");
            return CommResult::CommRemoteError;
        }
        if (cudaMemcpyAsync(output, inc_client_output(client.get()), output_bytes,
                            cudaMemcpyHostToDevice, stream) != cudaSuccess ||
            cudaStreamSynchronize(stream) != cudaSuccess)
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
        return std::make_shared<mscclpp::NativeAlgorithm>(
            algorithm_name, "allreduce", [](std::shared_ptr<mscclpp::Communicator>) {},
            [rank](std::shared_ptr<void>, const void* input, void* output, size_t input_bytes,
                   size_t output_bytes, mscclpp::DataType dtype, mscclpp::ReduceOp op,
                   cudaStream_t stream, int, int, const std::unordered_map<std::string, uintptr_t>&,
                   mscclpp::DataType accumulation) {
                return rank->allreduce(input, output, input_bytes, output_bytes, dtype, op, accumulation, stream);
            },
            [](std::shared_ptr<mscclpp::Communicator>, const void*, void*, size_t, size_t, mscclpp::DataType) {
                return std::shared_ptr<void>{};
            },
            [](const void*, void*, size_t, size_t, mscclpp::DataType, bool) {
                return mscclpp::AlgorithmCtxKey{};
            },
            sizeof(float), options_.capacity * sizeof(float), mscclpp::CollectiveBufferMode::OutOfPlace,
            std::unordered_map<std::string, uint64_t>{}, mscclpp::Algorithm::Constraint{INC_WORKERS, 1});
    }

private:
    std::string device_;
    inc_client_options options_;
};

} // namespace

void inc_register_mscclpp(const inc_client_options& options)
{
    if (!options.device || options.rank >= INC_WORKERS || !options.capacity ||
        options.capacity > UINT32_MAX / sizeof(float))
        throw std::invalid_argument("Invalid INC rank or staging capacity");
    auto collection = mscclpp::collective::AlgorithmCollectionBuilder::getInstance();
    collection->addAlgorithmBuilder(std::make_shared<Builder>(options));
    collection->setAlgorithmSelector(
        [rank = options.rank](const auto& algorithms, const mscclpp::CollectiveRequest& request)
            -> std::shared_ptr<mscclpp::Algorithm> {
            if (request.collective != "allreduce" || request.dtype != mscclpp::DataType::FLOAT32 ||
                request.worldSize != INC_WORKERS || request.nRanksPerNode != 1 || request.rank != rank ||
                request.bufferMode() != mscclpp::CollectiveBufferMode::OutOfPlace)
                return nullptr;
            const auto group = algorithms.find(request.collective);
            if (group == algorithms.end())
                return nullptr;
            const auto algorithm = group->second.find(algorithm_name);
            return algorithm == group->second.end() ? nullptr : algorithm->second;
        });
}
