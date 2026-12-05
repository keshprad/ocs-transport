#include "inc_client.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#define OMPI_SKIP_MPICXX
#include <mpi.h>
#include <vector>

struct inc_client {
    MPI_Comm comm;
    std::vector<float> input, output;
    uint32_t rank_count;
};

extern "C" inc_client* inc_client_open(const inc_client_options* options)
{
    // Each rank in the suite opens a session in the same round. Its bootstrap ID selects its MPI group.
    int world_size;
    if (MPI_Comm_size(MPI_COMM_WORLD, &world_size) != MPI_SUCCESS)
        return nullptr;
    std::vector<inc_group_id> ids(world_size);
    if (MPI_Allgather(options->group_id.bytes, INC_GROUP_ID_BYTES, MPI_BYTE,
                      ids.data(), INC_GROUP_ID_BYTES, MPI_BYTE, MPI_COMM_WORLD) != MPI_SUCCESS)
        return nullptr;
    const auto first = std::find_if(ids.begin(), ids.end(), [&](const inc_group_id& id) {
        return std::memcmp(id.bytes, options->group_id.bytes, INC_GROUP_ID_BYTES) == 0;
    });
    MPI_Comm comm;
    if (MPI_Comm_split(MPI_COMM_WORLD, first - ids.begin(), options->rank, &comm) != MPI_SUCCESS)
        return nullptr;

    int rank, size;
    if (MPI_Comm_rank(comm, &rank) != MPI_SUCCESS || MPI_Comm_size(comm, &size) != MPI_SUCCESS ||
        static_cast<uint32_t>(rank) != options->rank || static_cast<uint32_t>(size) != options->rank_count) {
        MPI_Comm_free(&comm);
        errno = EPROTO;
        return nullptr;
    }
    return new inc_client{comm, std::vector<float>(options->capacity), std::vector<float>(options->capacity),
                          options->rank_count};
}

extern "C" void inc_client_close(inc_client* client)
{
    MPI_Comm_free(&client->comm);
    delete client;
}

extern "C" float* inc_client_input(inc_client* client) { return client->input.data(); }
extern "C" float* inc_client_output(inc_client* client) { return client->output.data(); }

extern "C" bool inc_client_run(inc_client* client, inc_operation operation, uint32_t count, uint32_t root)
{
    const std::array<uint32_t, 3> ready{operation, count, root};
    std::vector<uint32_t> requests(client->rank_count * ready.size());
    if (MPI_Allgather(ready.data(), ready.size(), MPI_UINT32_T, requests.data(), ready.size(),
                      MPI_UINT32_T, client->comm) != MPI_SUCCESS)
        return false;
    for (uint32_t rank = 0; rank < client->rank_count; ++rank) {
        if (!std::equal(ready.begin(), ready.end(), requests.begin() + rank * ready.size())) {
            errno = EPROTO;
            return false;
        }
    }
    if (count > client->input.size() || root >= client->rank_count) {
        errno = EINVAL;
        return false;
    }

    if (operation == INC_LD_REDUCE) {
        return MPI_Reduce(client->input.data(), client->output.data(), count, MPI_FLOAT, MPI_SUM, root,
                          client->comm) == MPI_SUCCESS;
    }
    if (operation == INC_BROADCAST) {
        int rank;
        if (MPI_Comm_rank(client->comm, &rank) != MPI_SUCCESS)
            return false;
        if (static_cast<uint32_t>(rank) == root)
            std::copy_n(client->input.begin(), count, client->output.begin());
        return MPI_Bcast(client->output.data(), count, MPI_FLOAT, root, client->comm) == MPI_SUCCESS;
    }
    errno = EINVAL;
    return false;
}
