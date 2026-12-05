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
    struct ibv_mr *ready_mr;
    struct ibv_qp *qps[INC_LANES];
    float *input;
    float *output;
    struct inc_ready ready;
    struct inc_status status;
    uint32_t sequence;
    uint32_t capacity;
    uint32_t rank_count;
    struct roce_region ready_remote;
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
    client->ready_mr = ibv_reg_mr(client->pd, &client->ready, sizeof(client->ready), 0);
    if (!client->ready_mr)
        return false;
    for (unsigned int i = 0; i < INC_REGIONS; ++i) {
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
    if (!options->device || !options->data_ip || !options->service_ip ||
        !options->control_ip || !options->control_port || !options->port ||
        !roce_valid_pmtu(options->pmtu) || options->rank >= options->rank_count ||
        !options->capacity || options->capacity > UINT32_MAX / INC_WORD_BYTES) {
        errno = EINVAL;
        return NULL;
    }
    struct inc_client *client = calloc(1, sizeof(*client));
    if (!client)
        return NULL;
    client->control = -1;
    client->capacity = options->capacity;
    client->rank_count = options->rank_count;
    struct inc_endpoint local = {
        .group_id = options->group_id, .service_ip = options->service_ip,
        .rank = options->rank, .rank_count = options->rank_count, .pmtu = options->pmtu,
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
    if (peer.rank != local.rank || peer.rank_count != local.rank_count ||
        peer.pmtu != local.pmtu || peer.service_ip != local.service_ip ||
        peer.address.ipv4 != local.service_ip ||
        memcmp(peer.group_id.bytes, local.group_id.bytes, INC_GROUP_ID_BYTES) ||
        peer.regions[INC_INPUT].size != sizeof(client->ready)) {
        errno = EPROTO;
        goto fail;
    }
    for (unsigned int lane = 0; lane < INC_LANES; ++lane)
        if (!connect_qp(client->qps[lane], options, &local, &peer, lane))
            goto fail;
    client->ready_remote = peer.regions[INC_INPUT];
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
    if (client->ready_mr)
        ibv_dereg_mr(client->ready_mr);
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

static bool send_ready(struct inc_client *client, enum inc_operation operation, uint32_t count,
                       uint32_t root)
{
    client->ready = (struct inc_ready) {
        .sequence = htonl(client->sequence), .operation = htonl(operation),
        .count = htonl(count), .root = htonl(root),
    };
    struct ibv_sge sge = {
        .addr = (uintptr_t)&client->ready, .length = sizeof(client->ready), .lkey = client->ready_mr->lkey,
    };
    struct ibv_send_wr wr = {
        .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_RDMA_WRITE,
        .send_flags = IBV_SEND_SIGNALED,
        .wr.rdma = { .remote_addr = client->ready_remote.address, .rkey = client->ready_remote.rkey },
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

static bool wait_done(struct inc_client *client)
{
    uint64_t deadline = progress_deadline();
    uint32_t wire = htonl(client->sequence);
    do {
        if (__atomic_load_n(&client->status.done_seq, __ATOMIC_ACQUIRE) == wire)
            return true;
    } while (wait_progress(client, deadline));
    return false;
}

bool inc_client_run(struct inc_client *client, enum inc_operation operation, uint32_t count,
                    uint32_t root)
{
    if (client->failed || !count || count > client->capacity ||
        root >= client->rank_count || client->sequence == UINT32_MAX ||
        (unsigned int)operation > INC_BROADCAST) {
        errno = client->failed ? EIO : EINVAL;
        return false;
    }
    ++client->sequence;
    if (send_ready(client, operation, count, root) && wait_done(client))
        return true;

    client->failed = true;
    return false;
}
