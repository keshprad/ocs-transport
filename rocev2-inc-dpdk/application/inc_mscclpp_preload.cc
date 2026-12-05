#include "inc_mscclpp_broadcast.hpp"

#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mscclpp/core.hpp>
#include <mscclpp/env.hpp>
#include <mscclpp/ext/collectives/algorithm_collection_builder.hpp>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace {

using mscclpp::inc::Session;

struct PendingInit {
    const ncclUniqueId& id;
    std::shared_ptr<Session> session;
    std::optional<ncclResult_t> status;
};

// Stock MSCCL++ initializes the bootstrap and builds the algorithms on the calling thread.
thread_local PendingInit* pending_init;
thread_local unsigned int group_depth;

// The communicator's broadcast algorithm owns the session. Reduce looks it up by handle.
std::mutex sessions_mutex;
std::unordered_map<ncclComm_t, std::weak_ptr<Session>> sessions;

auto stock_bootstrap_initialize()
{
    // TcpBootstrap::initialize(UniqueId, int64_t) in the pinned Linux LP64 MSCCL++ build.
    static_assert(mscclpp::UniqueIdBytes == 128 && std::is_same_v<uint8_t, unsigned char> &&
                  std::is_same_v<int64_t, long>);
    using Initialize = void (*)(mscclpp::TcpBootstrap*, mscclpp::UniqueId, int64_t);
    static const auto initialize = reinterpret_cast<Initialize>(
        dlsym(RTLD_NEXT, "_ZN7mscclpp12TcpBootstrap10initializeESt5arrayIhLm128EEl"));
    return initialize;
}

class BroadcastBuilder : public mscclpp::AlgorithmBuilder {
public:
    std::shared_ptr<mscclpp::Algorithm> build() override
    {
        return mscclpp::inc::make_broadcast_algorithm(pending_init ? pending_init->session : nullptr);
    }
};

void register_broadcast()
{
    auto builder = mscclpp::collective::AlgorithmCollectionBuilder::getInstance();
    builder->addAlgorithmBuilder(std::make_shared<BroadcastBuilder>());
    builder->setAlgorithmSelector([](const auto& algorithms, const auto& request) {
        return group_depth ? nullptr : mscclpp::inc::select_broadcast(algorithms, request);
    });
}

std::shared_ptr<Session> find_session(ncclComm_t comm)
{
    const std::lock_guard lock(sessions_mutex);
    const auto entry = sessions.find(comm);
    return entry == sessions.end() ? nullptr : entry->second.lock();
}

bool force_reduce_fallback()
{
    const auto& env = *mscclpp::env();
    if (env.ncclSharedLibPath.empty())
        return false;

    std::string_view operations = env.forceNcclFallbackOperation;
    if (operations == "all")
        return true;
    while (!operations.empty()) {
        const auto comma = operations.find(',');
        if (operations.substr(0, comma) == "reduce")
            return true;
        if (comma == std::string_view::npos)
            break;
        operations.remove_prefix(comma + 1);
    }
    return false;
}

} // namespace

void mscclpp::TcpBootstrap::initialize(UniqueId id, int64_t timeout)
{
    const auto initialize = stock_bootstrap_initialize();
    if (!initialize)
        throw std::runtime_error("Cannot resolve the pinned MSCCL++ TcpBootstrap::initialize");
    initialize(this, id, timeout);

    static_assert(sizeof(ncclUniqueId::internal) == UniqueIdBytes);
    if (pending_init && !pending_init->status &&
        std::memcmp(id.data(), pending_init->id.internal, UniqueIdBytes) == 0) {
        pending_init->status = Session::create(*this, pending_init->id, pending_init->session);
    }
}

extern "C" ncclResult_t ncclCommInitRank(ncclComm_t* comm, int ranks, ncclUniqueId id, int rank)
{
    using InitRank = decltype(&ncclCommInitRank);
    static const auto init_rank = reinterpret_cast<InitRank>(dlsym(RTLD_NEXT, "ncclCommInitRank"));
    if (!init_rank)
        return ncclInternalError;
    if (!comm || ranks <= 1 || rank < 0 || rank >= ranks)
        return init_rank(comm, ranks, id, rank);
    if (!stock_bootstrap_initialize()) {
        std::fputs("INC requires the pinned stock MSCCL++ runtime\n", stderr);
        return ncclInternalError;
    }

    static std::once_flag registration;
    std::call_once(registration, register_broadcast);
    PendingInit state{id, nullptr, std::nullopt};
    struct RestorePendingInit {
        PendingInit* previous;
        ~RestorePendingInit() { pending_init = previous; }
    } restore{std::exchange(pending_init, &state)};

    const auto result = init_rank(comm, ranks, id, rank);
    if (result != ncclSuccess)
        return result;
    if (state.status != ncclSuccess) {
        if (!state.status)
            std::fputs("INC did not observe MSCCL++ communicator bootstrap\n", stderr);
        ncclCommDestroy(*comm);
        *comm = nullptr;
        return state.status.value_or(ncclInternalError);
    }
    if (state.session) {
        const std::lock_guard lock(sessions_mutex);
        sessions.insert_or_assign(*comm, state.session);
    }
    return result;
}

extern "C" ncclResult_t ncclCommDestroy(ncclComm_t comm)
{
    static const auto destroy = reinterpret_cast<decltype(&ncclCommDestroy)>(dlsym(RTLD_NEXT, "ncclCommDestroy"));
    if (!destroy)
        return ncclInternalError;
    {
        const std::lock_guard lock(sessions_mutex);
        sessions.erase(comm);
    }
    return destroy(comm);
}

extern "C" ncclResult_t ncclReduce(const void* input, void* output, size_t count, ncclDataType_t datatype,
                                   ncclRedOp_t op, int root, ncclComm_t comm, cudaStream_t stream)
{
    if (!comm)
        return ncclInvalidArgument;
    const auto session = group_depth ? nullptr : find_session(comm);
    if (session && !force_reduce_fallback()) {
        if (auto result = session->run(INC_LD_REDUCE, input, output, count, datatype, op, root, stream))
            return *result;
    }
    static const auto reduce = reinterpret_cast<decltype(&ncclReduce)>(dlsym(RTLD_NEXT, "ncclReduce"));
    return reduce ? reduce(input, output, count, datatype, op, root, comm, stream) : ncclInternalError;
}

extern "C" ncclResult_t ncclGroupStart()
{
    static const auto start = reinterpret_cast<decltype(&ncclGroupStart)>(dlsym(RTLD_NEXT, "ncclGroupStart"));
    if (!start)
        return ncclInternalError;
    const auto result = start();
    if (result == ncclSuccess)
        ++group_depth;
    return result;
}

extern "C" ncclResult_t ncclGroupEnd()
{
    static const auto end = reinterpret_cast<decltype(&ncclGroupEnd)>(dlsym(RTLD_NEXT, "ncclGroupEnd"));
    if (group_depth)
        --group_depth;
    return end ? end() : ncclInternalError;
}
