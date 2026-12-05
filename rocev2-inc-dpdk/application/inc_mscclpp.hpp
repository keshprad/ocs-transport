#ifndef INC_MSCCLPP_HPP
#define INC_MSCCLPP_HPP

#include "inc_client.h"

#include <memory>
#include <mscclpp/ext/nccl/nccl.h>
#include <mutex>
#include <optional>
#include <string>

namespace mscclpp {
class Bootstrap;

namespace inc {

class Session {
public:
    static ncclResult_t create(Bootstrap& bootstrap, const ncclUniqueId& id, std::shared_ptr<Session>& session);

    size_t capacity_bytes() const { return options_.capacity * sizeof(float); }

    std::optional<ncclResult_t> run(inc_operation operation, const void* input, void* output,
                                    size_t count, ncclDataType_t datatype, ncclRedOp_t redop,
                                    int root, cudaStream_t stream);

private:
    explicit Session(const inc_client_options& configured);

    std::string device_;
    inc_client_options options_;
    std::mutex mutex_;
    std::unique_ptr<inc_client, decltype(&inc_client_close)> client_{nullptr, inc_client_close};
};

} // namespace inc
} // namespace mscclpp

#endif
