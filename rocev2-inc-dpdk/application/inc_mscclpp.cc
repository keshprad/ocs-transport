#include "inc_mscclpp.hpp"

extern "C" {
#include "inc_control.h"
#include "roce_lab.h"
}

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mscclpp/core.hpp>
#include <vector>

namespace mscclpp::inc {
namespace {

const char* environment(const char* name)
{
    const char* value = std::getenv(name);
    return value && *value ? value : nullptr;
}

bool read_ip(const char* name, uint32_t& value)
{
    const char* text = environment(name);
    return text && inc_parse_ip(text, &value) && value;
}

bool read_uint(const char* name, uint32_t limit, uint32_t& value, const char* default_value = nullptr)
{
    const char* text = environment(name);
    if (!text)
        text = default_value;
    return text && roce_parse_uint(text, limit, &value);
}

bool read_options(inc_client_options& options)
{
    uint32_t control_port, verbs_port, gid, pmtu;
    options.device = environment("MSCCLPP_INC_DEVICE");
    if (!options.device || !read_ip("MSCCLPP_INC_CONTROL_IP", options.control_ip) ||
        !read_ip("MSCCLPP_INC_DATA_IP", options.data_ip) ||
        !read_ip("MSCCLPP_INC_SERVICE_IP", options.service_ip) ||
        !read_uint("MSCCLPP_INC_CONTROL_PORT", UINT16_MAX, control_port) || !control_port ||
        !read_uint("MSCCLPP_INC_VERBS_PORT", UINT8_MAX, verbs_port, "1") || !verbs_port ||
        !read_uint("MSCCLPP_INC_GID_INDEX", UINT8_MAX, gid) ||
        !read_uint("MSCCLPP_INC_PMTU", ROCE_MAX_PMTU, pmtu, "1024") || !roce_valid_pmtu(pmtu) ||
        !read_uint("MSCCLPP_INC_CAPACITY", UINT32_MAX / INC_WORD_BYTES, options.capacity) ||
        !options.capacity)
        return false;
    options.control_port = control_port;
    options.port = verbs_port;
    options.gid_index = gid;
    options.pmtu = pmtu;
    return true;
}

enum class Setting : uint32_t { disabled, enabled, invalid };

struct GroupOptions {
    Setting setting;
    uint32_t control_ip;
    uint32_t control_port;
    uint32_t pmtu;
    uint32_t capacity;
};

} // namespace

Session::Session(const inc_client_options& configured) : device_(configured.device), options_(configured)
{
    options_.device = device_.c_str();
}

ncclResult_t Session::create(Bootstrap& bootstrap, const ncclUniqueId& id, std::shared_ptr<Session>& session)
{
    inc_client_options options{};
    const bool enabled = environment("MSCCLPP_INC_CONTROL_IP") != nullptr;
    const auto setting = !enabled ? Setting::disabled :
                         read_options(options) ? Setting::enabled : Setting::invalid;
    const auto rank = bootstrap.getRank();
    const auto ranks = bootstrap.getNranks();
    std::vector<GroupOptions> settings(ranks);
    settings[rank] = {setting, options.control_ip, options.control_port, options.pmtu, options.capacity};
    bootstrap.allGather(settings.data(), sizeof(GroupOptions));
    if (std::all_of(settings.begin(), settings.end(), [](const GroupOptions& peer) {
            return peer.setting == Setting::disabled;
        }))
        return ncclSuccess;
    for (const auto& peer : settings) {
        if (peer.setting != Setting::enabled || peer.control_ip != options.control_ip ||
            peer.control_port != options.control_port || peer.pmtu != options.pmtu) {
            std::fprintf(stderr, "INC requires valid options for all ranks with the same control endpoint and PMTU\n");
            return ncclInvalidUsage;
        }
        options.capacity = std::min(options.capacity, peer.capacity);
    }

    static_assert(NCCL_UNIQUE_ID_BYTES == INC_GROUP_ID_BYTES);
    std::memcpy(options.group_id.bytes, id.internal, sizeof(id.internal));
    options.rank = rank;
    options.rank_count = ranks;
    session.reset(new Session(options));
    return ncclSuccess;
}

std::optional<ncclResult_t> Session::run(inc_operation operation, const void* input, void* output,
                                          size_t count, ncclDataType_t datatype, ncclRedOp_t redop,
                                          int root, cudaStream_t stream)
{
    const bool reduce = operation == INC_LD_REDUCE;
    if (datatype != ncclFloat32 || (reduce && redop != ncclSum) || count > options_.capacity)
        return std::nullopt;
    if (root < 0 || static_cast<uint32_t>(root) >= options_.rank_count)
        return ncclInvalidArgument;
    if (!count)
        return ncclSuccess;

    const bool is_root = options_.rank == static_cast<uint32_t>(root);
    const bool send_input = reduce || is_root;
    const bool receive_output = !reduce || is_root;
    if ((send_input && !input) || (receive_output && !output))
        return ncclInvalidArgument;

    cudaStreamCaptureStatus capture;
    if (cudaStreamIsCapturing(stream, &capture) != cudaSuccess)
        return ncclUnhandledCudaError;
    if (capture != cudaStreamCaptureStatusNone)
        return ncclInvalidUsage;

    const std::lock_guard lock(mutex_);
    if (!client_) {
        client_.reset(inc_client_open(&options_));
        if (!client_) {
            std::perror("INC client setup");
            return ncclSystemError;
        }
    }
    const size_t bytes = count * sizeof(float);
    if (send_input &&
        (cudaMemcpyAsync(inc_client_input(client_.get()), input, bytes, cudaMemcpyDeviceToHost, stream) != cudaSuccess ||
         cudaStreamSynchronize(stream) != cudaSuccess))
        return ncclUnhandledCudaError;
    if (!inc_client_run(client_.get(), operation, static_cast<uint32_t>(count), root)) {
        std::perror("INC collective");
        return ncclRemoteError;
    }
    if (receive_output &&
        (cudaMemcpyAsync(output, inc_client_output(client_.get()), bytes, cudaMemcpyHostToDevice, stream) != cudaSuccess ||
         cudaStreamSynchronize(stream) != cudaSuccess))
        return ncclUnhandledCudaError;
    return ncclSuccess;
}

} // namespace mscclpp::inc
