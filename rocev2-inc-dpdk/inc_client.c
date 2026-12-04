#include "inc_client.h"
#include "inc_control.h"
#include "roce_lab.h"

#include <arpa/inet.h>
#include <errno.h>
#include <infiniband/verbs.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct inc_client {
    struct ibv_context *context;
    struct ibv_pd *pd;
    struct ibv_cq *cq;
    struct ibv_mr *regions[INC_REGIONS];
    struct ibv_mr *command_mr;
    struct ibv_qp *qps[INC_LANES];
    float *input;
    float *output;
    struct inc_command command;
    struct inc_status status;
    uint32_t sequence;
    uint32_t capacity;
    uint8_t rank;
    enum inc_operation operation;
    struct roce_region command_remote;
    struct roce_region gather_remote;
    int control;
    bool failed;
};

static enum ibv_mtu verbs_mtu(uint16_t pmtu)
{
    switch (pmtu) {
    case 256: return IBV_MTU_256;
    case 512: return IBV_MTU_512;
    case 1024: return IBV_MTU_1024;
    case 2048: return IBV_MTU_2048;
    case 4096: return IBV_MTU_4096;
    default: return 0;
    }
}

static union ibv_gid ipv4_gid(uint32_t ip)
{
    union ibv_gid gid = { .raw = { [10] = 0xff, [11] = 0xff } };
    uint32_t network = htonl(ip);
    memcpy(gid.raw + 12, &network, sizeof(network));
    return gid;
}

static struct ibv_context *open_device(const char *name)
{
    struct ibv_device **devices = ibv_get_device_list(NULL);
    if (!devices)
        return NULL;
    struct ibv_context *context = NULL;
    errno = ENODEV;
    for (size_t i = 0; devices[i]; ++i) {
        if (!strcmp(ibv_get_device_name(devices[i]), name)) {
            context = ibv_open_device(devices[i]);
            break;
        }
    }
    ibv_free_device_list(devices);
    return context;
}

static bool find_address(struct ibv_context *context, const struct inc_client_options *options,
                         struct roce_address *address)
{
    struct ibv_port_attr port;
    struct ibv_gid_entry entry;
    union ibv_gid expected = ipv4_gid(options->data_ip);
    uint16_t pkey;
    if (ibv_query_port(context, options->port, &port) || port.state != IBV_PORT_ACTIVE ||
        port.link_layer != IBV_LINK_LAYER_ETHERNET || port.active_mtu < verbs_mtu(options->pmtu) ||
        ibv_query_pkey(context, options->port, 0, &pkey) || ntohs(pkey) != ROCE_PKEY ||
        ibv_query_gid_ex(context, options->port, options->gid_index, &entry, 0) ||
        entry.gid_type != IBV_GID_TYPE_ROCE_V2 || memcmp(&entry.gid, &expected, sizeof(expected))) {
        errno = EADDRNOTAVAIL;
        return false;
    }
    struct ifreq request = {0};
    if (!if_indextoname(entry.ndev_ifindex, request.ifr_name))
        return false;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    int error = ioctl(fd, SIOCGIFHWADDR, &request);
    close(fd);
    if (error)
        return false;
    if (request.ifr_hwaddr.sa_family != ARPHRD_ETHER) {
        errno = EAFNOSUPPORT;
        return false;
    }
    address->ipv4 = options->data_ip;
    memcpy(address->mac, request.ifr_hwaddr.sa_data, ROCE_MAC_LEN);
    return true;
}

static bool modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
    int result = ibv_modify_qp(qp, attr, mask);
    if (result)
        errno = result;
    return result == 0;
}

static bool connect_qp(struct ibv_qp *qp, const struct inc_client_options *options,
                       const struct inc_endpoint *local, const struct inc_endpoint *peer,
                       enum inc_lane lane)
{
    bool read = lane == INC_READ_LANE;
    struct ibv_qp_attr attr = {
        .qp_state = IBV_QPS_INIT, .port_num = options->port, .pkey_index = 0,
        .qp_access_flags = read ? IBV_ACCESS_REMOTE_READ : IBV_ACCESS_REMOTE_WRITE,
    };
    if (!modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
        return false;

    attr = (struct ibv_qp_attr) {
        .qp_state = IBV_QPS_RTR, .path_mtu = verbs_mtu(options->pmtu),
        .dest_qp_num = peer->qpn[lane], .rq_psn = peer->psn[lane],
        .min_rnr_timer = 12, .max_dest_rd_atomic = read,
        .ah_attr = {
            .port_num = options->port, .is_global = 1,
            .grh = { .dgid = ipv4_gid(peer->address.ipv4), .sgid_index = options->gid_index, .hop_limit = 64 },
        },
    };
    if (!modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                             IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
        return false;

    attr = (struct ibv_qp_attr) {
        .qp_state = IBV_QPS_RTS, .sq_psn = local->psn[lane],
        .timeout = 14, .retry_cnt = ROCE_LAB_RETRIES, .max_rd_atomic = 0,
    };
    return modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT |
                               IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC);
}

static bool allocate(struct inc_client *client, struct inc_endpoint *local)
{
    size_t bytes = client->capacity * (size_t)INC_WORD_BYTES;
    client->pd = ibv_alloc_pd(client->context);
    client->cq = ibv_create_cq(client->context, 4, NULL, NULL, 0);
    client->input = malloc(bytes);
    client->output = malloc(bytes);
    if (!client->pd || !client->cq || !client->input || !client->output)
        return false;
    client->regions[INC_INPUT] = ibv_reg_mr(client->pd, client->input, bytes, IBV_ACCESS_REMOTE_READ);
    client->regions[INC_OUTPUT] = ibv_reg_mr(client->pd, client->output, bytes,
                                            IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_LOCAL_WRITE);
    client->regions[INC_STATUS] = ibv_reg_mr(client->pd, &client->status, sizeof(client->status),
                                            IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_LOCAL_WRITE);
    client->command_mr = ibv_reg_mr(client->pd, &client->command, sizeof(client->command), 0);
    if (!client->command_mr)
        return false;
    for (unsigned int i = INC_INPUT; i <= INC_STATUS; ++i) {
        const struct ibv_mr *mr = client->regions[i];
        if (!mr)
            return false;
        local->regions[i] = (struct roce_region) {
            .address = (uintptr_t)mr->addr, .rkey = mr->rkey, .size = mr->length,
        };
    }
    for (unsigned int lane = 0; lane < INC_LANES; ++lane) {
        struct ibv_qp_init_attr init = {
            .send_cq = client->cq, .recv_cq = client->cq, .qp_type = IBV_QPT_RC,
            .cap = { .max_send_wr = 1, .max_recv_wr = 1, .max_send_sge = 1, .max_recv_sge = 1 },
        };
        client->qps[lane] = ibv_create_qp(client->pd, &init);
        if (!client->qps[lane] || !roce_lab_random(&local->psn[lane]))
            return false;
        local->qpn[lane] = client->qps[lane]->qp_num;
        local->psn[lane] &= ROCE_PSN_MASK;
    }
    return true;
}

struct inc_client *inc_client_open(const struct inc_client_options *options)
{
    if (!options->device || !options->data_ip || !options->control_ip || !options->control_port ||
        !options->port || !roce_valid_pmtu(options->pmtu) || options->rank >= INC_WORKERS ||
        !options->capacity || options->capacity > UINT32_MAX / INC_WORD_BYTES ||
        (unsigned int)options->operation > INC_BROADCAST) {
        errno = EINVAL;
        return NULL;
    }
    struct inc_client *client = calloc(1, sizeof(*client));
    if (!client)
        return NULL;
    client->control = -1;
    client->capacity = options->capacity;
    client->rank = options->rank;
    client->operation = options->operation;
    struct inc_endpoint local = {
        .rank = options->rank, .pmtu = options->pmtu, .operation = options->operation,
    };
    client->context = open_device(options->device);
    if (!client->context || !find_address(client->context, options, &local.address) ||
        !allocate(client, &local))
        goto fail;
    client->control = inc_connect(options->control_ip, options->control_port);
    struct inc_endpoint peer;
    if (client->control < 0 || !inc_send_endpoint(client->control, &local) ||
        !inc_recv_endpoint(client->control, &peer))
        goto fail;
    uint64_t window = peer.regions[INC_GATHER_INBOX].size;
    if (peer.rank != local.rank || peer.pmtu != local.pmtu || peer.operation != local.operation ||
        peer.regions[INC_INPUT].size != sizeof(client->command) ||
        (client->operation == INC_ALLREDUCE &&
         (!window || window > UINT32_MAX || window % local.pmtu || window / local.pmtu >= ROCE_PSN_HALF_RANGE))) {
        errno = EPROTO;
        goto fail;
    }
    for (unsigned int lane = 0; lane < INC_LANES; ++lane)
        if (!connect_qp(client->qps[lane], options, &local, &peer, lane))
            goto fail;
    client->command_remote = peer.regions[INC_INPUT];
    client->gather_remote = peer.regions[INC_GATHER_INBOX];
    return client;
fail:
    {
        int saved = errno;
        inc_client_close(client);
        errno = saved;
        return NULL;
    }
}

void inc_client_close(struct inc_client *client)
{
    if (!client)
        return;
    /* Keep the QPs alive until the service has received the final DONE ACK. */
    if (client->sequence && !client->failed && shutdown(client->control, SHUT_WR) == 0)
        roce_lab_wait(client->control, POLLIN);
    for (unsigned int lane = 0; lane < INC_LANES; ++lane)
        if (client->qps[lane])
            ibv_destroy_qp(client->qps[lane]);
    for (unsigned int i = 0; i < INC_REGIONS; ++i)
        if (client->regions[i])
            ibv_dereg_mr(client->regions[i]);
    if (client->command_mr)
        ibv_dereg_mr(client->command_mr);
    if (client->cq)
        ibv_destroy_cq(client->cq);
    if (client->pd)
        ibv_dealloc_pd(client->pd);
    if (client->context)
        ibv_close_device(client->context);
    if (client->control >= 0)
        close(client->control);
    free(client->output);
    free(client->input);
    free(client);
}

float *inc_client_input(struct inc_client *client)
{
    return client->input;
}

float *inc_client_output(struct inc_client *client)
{
    return client->output;
}

static uint64_t progress_deadline(void)
{
    return roce_now_ns() + ROCE_LAB_TIMEOUT * UINT64_C(1000000000);
}

static bool wait_progress(struct inc_client *client, uint64_t deadline)
{
    if (roce_now_ns() >= deadline) {
        errno = ETIMEDOUT;
        return false;
    }
    char control;
    ssize_t count = recv(client->control, &control, 1, MSG_DONTWAIT | MSG_PEEK);
    if (count >= 0) {
        errno = count == 0 ? ECONNRESET : EPROTO;
        return false;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return false;
    nanosleep(&(struct timespec) { .tv_nsec = 50000 }, NULL);
    return true;
}

static bool write_and_wait(struct inc_client *client, const struct ibv_mr *mr,
                           uint32_t offset, uint32_t length, struct roce_region remote)
{
    struct ibv_sge sge = {
        .addr = (uintptr_t)mr->addr + offset, .length = length, .lkey = mr->lkey,
    };
    struct ibv_send_wr wr = {
        .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_RDMA_WRITE,
        .send_flags = IBV_SEND_SIGNALED,
        .wr.rdma = { .remote_addr = remote.address, .rkey = remote.rkey },
    };
    struct ibv_send_wr *bad;
    int error = ibv_post_send(client->qps[INC_WRITE_LANE], &wr, &bad);
    if (error) {
        errno = error;
        return false;
    }
    uint64_t deadline = progress_deadline();
    do {
        struct ibv_wc wc;
        int count = ibv_poll_cq(client->cq, 1, &wc);
        if (count) {
            if (count == 1 && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RDMA_WRITE)
                return true;
            errno = EIO;
            return false;
        }
    } while (wait_progress(client, deadline));
    return false;
}

static bool send_command(struct inc_client *client, enum inc_command_kind kind, uint32_t arg0, uint32_t arg1)
{
    client->command = (struct inc_command) {
        .kind = htonl(kind), .sequence = htonl(client->sequence), .arg0 = htonl(arg0), .arg1 = htonl(arg1),
    };
    return write_and_wait(client, client->command_mr, 0, sizeof(client->command), client->command_remote);
}

static bool wait_status(struct inc_client *client, const uint32_t *word, uint32_t expected)
{
    uint64_t deadline = progress_deadline();
    uint32_t wire = htonl(expected);
    do {
        if (__atomic_load_n(word, __ATOMIC_ACQUIRE) == wire)
            return true;
    } while (wait_progress(client, deadline));
    return false;
}

static bool exchange_shard(struct inc_client *client, struct inc_shard shard)
{
    if (!wait_status(client, &client->status.ready_seq, client->sequence) ||
        !send_command(client, INC_COMMAND_REDUCE_LOAD, shard.offset, shard.length))
        return false;

    uint32_t window = (uint32_t)client->gather_remote.size;
    for (uint32_t sent = 0; sent < shard.length;) {
        uint32_t remaining = shard.length - sent;
        uint32_t length = remaining < window ? remaining : window;
        if (!wait_status(client, &client->status.gather_end, sent + length) ||
            !write_and_wait(client, client->regions[INC_OUTPUT], shard.offset + sent, length, client->gather_remote))
            return false;
        sent += length;
    }
    return true;
}

bool inc_client_run(struct inc_client *client, uint32_t count)
{
    if (client->failed || !count || count > client->capacity || client->sequence == UINT32_MAX) {
        errno = client->failed ? EIO : EINVAL;
        return false;
    }
    uint32_t sequence = ++client->sequence;
    __atomic_store_n(&client->status.gather_end, 0, __ATOMIC_RELEASE);
    if (send_command(client, INC_COMMAND_READY, count, 0) &&
        (client->operation != INC_ALLREDUCE ||
         exchange_shard(client, inc_get_shard(client->rank, count * INC_WORD_BYTES))) &&
        wait_status(client, &client->status.done_seq, sequence))
        return true;

    client->failed = true;
    return false;
}
