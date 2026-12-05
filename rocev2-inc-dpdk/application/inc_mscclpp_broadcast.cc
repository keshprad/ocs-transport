#include "inc_mscclpp_broadcast.hpp"

namespace mscclpp::inc {
namespace {

constexpr char broadcast_name[] = "spark_inc_broadcast";
constexpr char capacity_tag[] = "spark_inc_capacity_bytes";

} // namespace

std::shared_ptr<Algorithm> make_broadcast_algorithm(std::shared_ptr<Session> session)
{
    const size_t capacity = session ? session->capacity_bytes() : 0;
    return std::make_shared<NativeAlgorithm>(
        broadcast_name, "broadcast",
        [](const std::shared_ptr<Communicator>&) {},
        [session = std::move(session)](std::shared_ptr<void>, const void* input, void* output,
                                      size_t input_bytes, size_t, DataType, ReduceOp, cudaStream_t stream,
                                      int, int, const std::unordered_map<std::string, uintptr_t>& extras, DataType) {
            if (!session)
                return CommResult::CommInvalidUsage;
            const auto root_arg = extras.find("root");
            if (root_arg == extras.end() || !root_arg->second)
                return CommResult::CommInvalidArgument;
            const int root = *reinterpret_cast<const int*>(root_arg->second);
            const size_t count = input_bytes / sizeof(float);
            const auto result = session->run(INC_BROADCAST, input, output, count, ncclFloat32, ncclSum, root, stream);
            return result ? static_cast<CommResult>(*result) : CommResult::CommInvalidUsage;
        },
        [](std::shared_ptr<Communicator>, const void*, void*, size_t, size_t, DataType) {
            return std::shared_ptr<void>{};
        },
        [](const void*, void*, size_t, size_t, DataType, bool) { return AlgorithmCtxKey{}; },
        sizeof(float), capacity, CollectiveBufferMode::Any,
        std::unordered_map<std::string, uint64_t>{{capacity_tag, capacity}});
}

std::shared_ptr<Algorithm> select_broadcast(
    const std::unordered_map<std::string, std::unordered_map<std::string, std::shared_ptr<Algorithm>>>& algorithms,
    const CollectiveRequest& request)
{
    if (request.collective != "broadcast" || request.dtype != DataType::FLOAT32 || request.worldSize < 2 ||
        !request.messageSize || request.messageSize % sizeof(float))
        return nullptr;
    const auto group = algorithms.find(request.collective);
    if (group == algorithms.end())
        return nullptr;
    const auto algorithm = group->second.find(broadcast_name);
    if (algorithm == group->second.end())
        return nullptr;
    const auto& tags = algorithm->second->tags();
    const auto capacity = tags.find(capacity_tag);
    return capacity != tags.end() && request.messageSize <= capacity->second ? algorithm->second : nullptr;
}

} // namespace mscclpp::inc
