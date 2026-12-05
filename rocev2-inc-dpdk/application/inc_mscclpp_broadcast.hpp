#ifndef INC_MSCCLPP_BROADCAST_HPP
#define INC_MSCCLPP_BROADCAST_HPP

#include "inc_mscclpp.hpp"

#include <mscclpp/algorithm.hpp>

namespace mscclpp::inc {

std::shared_ptr<Algorithm> make_broadcast_algorithm(std::shared_ptr<Session> session);
std::shared_ptr<Algorithm> select_broadcast(
    const std::unordered_map<std::string, std::unordered_map<std::string, std::shared_ptr<Algorithm>>>& algorithms,
    const CollectiveRequest& request);

} // namespace mscclpp::inc

#endif
