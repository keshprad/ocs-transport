#ifndef INC_MSCCLPP_HPP
#define INC_MSCCLPP_HPP

#include "inc_client.h"

#include <memory>

namespace mscclpp {
class Algorithm;
}

std::shared_ptr<mscclpp::Algorithm> inc_make_mscclpp_algorithm(const inc_client_options& options);

// Register before ncclCommInitRank.
void inc_register_mscclpp_broadcast(const inc_client_options& options);

#endif
