#ifndef INC_MSCCLPP_HPP
#define INC_MSCCLPP_HPP

#include "inc_client.h"

// Register before ncclCommInitRank in a process running one rank of the INC communicator.
void inc_register_mscclpp(const inc_client_options& options);

#endif
