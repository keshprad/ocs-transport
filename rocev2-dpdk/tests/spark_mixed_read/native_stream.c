/* Lab-only mlx5 RC peer for the same verified workload as roce_write. */
#include "roce_lab.h"
#include "roce_native_queue.h"

#include <arpa/inet.h>
#include <errno.h>
#include <infiniband/verbs.h>
#include <inttypes.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { CQ_BURST = 32 };

struct stream {
    struct ibv_context *context;
    struct ibv_pd *pd;
    struct ibv_cq *cq;
    struct ibv_mr *mr;
    struct ibv_qp *qps[ROCE_LAB_MAX_QPS];
    uint8_t *buffer;
};

static struct ibv_context *open_device(const char *name)
{
    struct ibv_device **devices = ibv_get_device_list(NULL);
    if (!devices)
        return NULL;
    struct ibv_context *ctx = NULL;
    for (size_t i = 0; devices[i]; ++i) {
        if (strcmp(ibv_get_device_name(devices[i]), name) == 0) {
            ctx = ibv_open_device(devices[i]);
            break;
        }
    }
    ibv_free_device_list(devices);
    return ctx;
}

static union ibv_gid ipv4_gid(uint32_t address)
{
    union ibv_gid gid = { .raw = { [10] = 0xff, [11] = 0xff } };
    uint32_t wire = htonl(address);
    memcpy(gid.raw + 12, &wire, sizeof(wire));
    return gid;
}

static bool matching_gid(struct ibv_context *context, uint32_t index,
                         const union ibv_gid *expected, unsigned int ifindex)
{
    struct ibv_gid_entry entry;
    return ibv_query_gid_ex(context, 1, index, &entry, 0) == 0 &&
           entry.gid_type == IBV_GID_TYPE_ROCE_V2 && entry.ndev_ifindex == ifindex &&
           memcmp(entry.gid.raw, expected->raw, sizeof(expected->raw)) == 0;
}

static bool wait_gid(struct ibv_context *context, const char *interface, uint32_t address,
                     enum ibv_mtu expected_mtu, uint32_t *index)
{
    struct ibv_port_attr port = {0};
    union ibv_gid expected = ipv4_gid(address);
    unsigned int ifindex = if_nametoindex(interface);
    if (!ifindex) {
        fprintf(stderr, "%s: cannot identify the native source interface: %s\n", interface, strerror(errno));
        return false;
    }
    uint64_t deadline = roce_now_ns() + UINT64_C(8000000000);
    int query_error = 0;
    do {
        query_error = ibv_query_port(context, 1, &port);
        if (!query_error && port.state == IBV_PORT_ACTIVE &&
            port.link_layer == IBV_LINK_LAYER_ETHERNET && port.active_mtu == expected_mtu) {
            if (matching_gid(context, *index, &expected, ifindex))
                return true;
            for (int i = 0; i < port.gid_tbl_len && i <= UINT8_MAX; ++i) {
                if ((uint32_t)i != *index && matching_gid(context, (uint32_t)i, &expected, ifindex)) {
                    *index = (uint32_t)i;
                    return true;
                }
            }
        }
        usleep(100000);
    } while (roce_now_ns() < deadline);
    char ipv4[INET_ADDRSTRLEN] = {0};
    uint32_t wire = htonl(address);
    inet_ntop(AF_INET, &wire, ipv4, sizeof(ipv4));
    fprintf(stderr, "%s: no usable IPv4 RoCEv2 GID for %s on %s "
                    "(hint=%u, query=%d, port state=%u, active MTU code=%u, expected code=%u, GID slots=%d)\n",
            ibv_get_device_name(context->device), ipv4, interface, *index, query_error,
            port.state, port.active_mtu, expected_mtu, port.gid_tbl_len);
    return false;
}

static bool setup(struct stream *stream, struct roce_lab_offer *local,
                  const struct roce_lab_options *options, uint64_t bytes)
{
    stream->buffer = malloc(bytes);
    stream->pd = ibv_alloc_pd(stream->context);
    stream->cq = ibv_create_cq(stream->context, options->qps, NULL, NULL, 0);
    if (!stream->buffer || !stream->pd || !stream->cq)
        return false;
    roce_lab_fill(stream->buffer, bytes, !options->sender);
    stream->mr = ibv_reg_mr(stream->pd, stream->buffer, bytes,
                           IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ);
    if (!stream->mr)
        return false;
    struct ibv_qp_init_attr init = {
        .send_cq = stream->cq, .recv_cq = stream->cq, .qp_type = IBV_QPT_RC,
        .cap = { .max_send_wr = 1, .max_recv_wr = 1, .max_send_sge = 1, .max_recv_sge = 1 },
    };
    for (uint32_t i = 0; i < options->qps; ++i) {
        stream->qps[i] = ibv_create_qp(stream->pd, &init);
        if (!stream->qps[i])
            return false;
        local->qpns[i] = stream->qps[i]->qp_num;
    }
    local->qpn = local->qpns[0];
    local->region = (struct roce_region) {
        .address = (uintptr_t)stream->buffer, .rkey = stream->mr->rkey, .size = options->size,
    };
    return true;
}

static bool modify(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
    int error = ibv_modify_qp(qp, attr, mask);
    if (error)
        fprintf(stderr, "QP %06x transition to state %d: %s\n", qp->qp_num, attr->qp_state, strerror(error));
    return error == 0;
}

static bool connect_qp(struct ibv_qp *qp, uint8_t gid_index, uint32_t index, enum ibv_mtu pmtu,
                       const struct roce_lab_offer *local, const struct roce_lab_offer *peer)
{
    struct ibv_qp_attr attr = {
        .qp_state = IBV_QPS_INIT, .port_num = 1, .pkey_index = 0, .qp_access_flags = IBV_ACCESS_REMOTE_READ,
    };
    if (!modify(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
        return false;
    attr = (struct ibv_qp_attr) {
        .qp_state = IBV_QPS_RTR, .path_mtu = pmtu, .dest_qp_num = roce_lab_qpn(peer, index),
        .rq_psn = roce_native_psn(peer->psn, index), .min_rnr_timer = 12,
        .max_dest_rd_atomic = 1,
        .ah_attr = {
            .port_num = 1, .is_global = 1,
            .grh = { .dgid = ipv4_gid(peer->data.ipv4), .sgid_index = gid_index, .hop_limit = 64,
                     .flow_label = roce_lab_hardware_flow_label(index) },
        },
    };
    if (!modify(qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                           IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
        return false;
    attr = (struct ibv_qp_attr) {
        .qp_state = IBV_QPS_RTS, .sq_psn = roce_native_psn(local->psn, index),
        .timeout = 14, .retry_cnt = ROCE_LAB_RETRIES, .max_rd_atomic = 1,
    };
    return modify(qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                             IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC);
}

static bool post_read(const struct stream *stream, const struct roce_lab_options *options,
                      const struct roce_region *peer, uint32_t index, uint32_t ordinal)
{
    uint64_t offset = ((uint64_t)index * options->writes + ordinal) * options->size;
    struct ibv_sge sge = {
        .addr = (uintptr_t)stream->buffer + offset, .length = options->size, .lkey = stream->mr->lkey,
    };
    struct ibv_send_wr send = {
        .wr_id = (uint64_t)index << 32 | ordinal,
        .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_RDMA_READ, .send_flags = IBV_SEND_SIGNALED,
        .wr.rdma = { .remote_addr = peer->address + offset, .rkey = peer->rkey },
    }, *bad;
    int error = ibv_post_send(stream->qps[index], &send, &bad);
    if (error)
        fprintf(stderr, "ibv_post_send QP %u: %s\n", index, strerror(error));
    return error == 0;
}

static bool transfer_reads(const struct stream *stream, const struct roce_lab_options *options,
                            const struct roce_region *peer, uint64_t bytes)
{
    uint32_t posted[ROCE_LAB_MAX_QPS] = {0}, retired[ROCE_LAB_MAX_QPS] = {0};
    uint32_t total = options->qps * options->writes;
    uint32_t completed = 0;
    uint64_t start = roce_now_ns();
    uint64_t deadline = start + UINT64_C(1000000000) * ROCE_LAB_TIMEOUT;
    while (completed < total && roce_now_ns() < deadline) {
        for (uint32_t i = 0; i < options->qps; ++i) {
            if (posted[i] == options->writes || posted[i] != retired[i])
                continue;
            if (!post_read(stream, options, peer, i, posted[i]))
                return false;
            ++posted[i];
        }
        struct ibv_wc wcs[CQ_BURST];
        int count = ibv_poll_cq(stream->cq, CQ_BURST, wcs);
        if (count < 0)
            return false;
        for (int i = 0; i < count; ++i) {
            const struct ibv_wc *wc = &wcs[i];
            uint64_t qp = wc->wr_id >> 32;
            if (wc->status != IBV_WC_SUCCESS || wc->opcode != IBV_WC_RDMA_READ ||
                qp >= options->qps || (uint32_t)wc->wr_id != retired[qp]) {
                fprintf(stderr, "READ completion QP %" PRIu64 ": %s (vendor %#x)\n",
                        qp, ibv_wc_status_str(wc->status), wc->vendor_err);
                return false;
            }
            ++retired[qp];
            ++completed;
        }
    }
    if (completed != total) {
        fprintf(stderr, "timed out after %u of %u native READ completions\n", completed, total);
        return false;
    }
    uint64_t elapsed = roce_now_ns() - start;
    printf("NATIVE_BANDWIDTH payload_bytes=%" PRIu64 " start_ns=%" PRIu64 " elapsed_ns=%" PRIu64
           " payload_gbps=%.6f qps=%u writes=%u read_depth=1\n",
           bytes, start, elapsed, 8.0 * bytes / elapsed, options->qps, options->writes);
    return true;
}

int main(int argc, char **argv)
{
    struct roce_lab_options options;
    uint32_t gid, gate, qps, workers, writes;
    /* The device name follows the normal six lab positional fields. */
    if (argc != 13 || !roce_lab_parse(argv, &options) ||
        (options.pmtu != 1024 && options.pmtu != 4096) ||
        !roce_parse_uint(argv[8], UINT8_MAX, &gid) || !roce_parse_uint(argv[9], UINT16_MAX, &gate) ||
        (options.sender != (gate > 0)) || !roce_parse_uint(argv[10], ROCE_LAB_MAX_QPS, &qps) || !qps ||
        !roce_parse_uint(argv[11], qps, &workers) || !workers ||
        !roce_parse_uint(argv[12], 1024, &writes) || !writes) {
        fprintf(stderr, "usage: native_stream tx|rx BYTES CONTROL PORT DATA PMTU DEVICE GID GATE QPS WORKERS WRITES\n");
        return 2;
    }
    enum ibv_mtu expected_mtu = options.pmtu == 4096 ? IBV_MTU_4096 : IBV_MTU_1024;
    options.qps = qps;
    options.workers = workers;
    options.writes = writes;
    options.hardware_peer = true;
    options.read = true;
    uint64_t bytes = (uint64_t)options.size * options.writes * options.qps;
    struct stream stream = { .context = open_device(argv[7]) };
    int result = 1, fd = -1;
    struct roce_lab_offer local = { .data.ipv4 = options.data_ip, .pmtu = options.pmtu }, peer;
    /* The guard pins the actual netdev MAC for the matching GID. */
    const char *mac = getenv("INTEROP_SOURCE_MAC");
    const char *interface = getenv("INTEROP_INTERFACE");
    unsigned int octets[ROCE_MAC_LEN];
    if (!mac || sscanf(mac, "%2x:%2x:%2x:%2x:%2x:%2x",
                       &octets[0], &octets[1], &octets[2], &octets[3], &octets[4], &octets[5]) != ROCE_MAC_LEN)
        goto cleanup;
    for (size_t i = 0; i < ROCE_MAC_LEN; ++i)
        local.data.mac[i] = octets[i];
    if (!stream.context) {
        fprintf(stderr, "Cannot open native RoCE device %s\n", argv[7]);
        goto cleanup;
    }
    if (!interface || !wait_gid(stream.context, interface, local.data.ipv4, expected_mtu, &gid))
        goto cleanup;
    if (!setup(&stream, &local, &options, bytes) || !roce_lab_random(&local.psn)) {
        perror("native RC resources");
        goto cleanup;
    }
    local.psn &= ROCE_PSN_MASK;
    fd = roce_lab_open(&options);
    if (fd < 0 || !roce_lab_exchange(fd, &options, &local, &peer) || peer.pmtu != 4096) {
        fprintf(stderr, "native control setup failed or DPDK PMTU offer differs from 4096\n");
        goto cleanup;
    }
    if (!wait_gid(stream.context, interface, local.data.ipv4, expected_mtu, &gid))
        goto cleanup;
    printf("NATIVE_GID device=%s interface=%s index=%u\n", argv[7], interface, gid);
    for (uint32_t i = 0; i < options.qps; ++i)
        if (!connect_qp(stream.qps[i], gid, i, expected_mtu, &local, &peer))
            goto cleanup;
    if (!(options.sender ? roce_lab_ready_after_gate(fd, gate, options.control_port) : roce_lab_ready(fd))) {
        fprintf(stderr, "native RC readiness failed\n");
        goto cleanup;
    }
    printf("INTEROP_PATH local_pmtu=%u peer_pmtu=%u effective_pmtu=%u\n",
           local.pmtu, peer.pmtu, local.pmtu < peer.pmtu ? local.pmtu : peer.pmtu);
    if (options.sender) {
        if (!transfer_reads(&stream, &options, &peer.region, bytes) || !roce_lab_verify(stream.buffer, bytes) ||
            !roce_lab_send(fd, 'D') || roce_lab_receive(fd, 'V', false) != 1)
            goto cleanup;
        printf("READ complete: %" PRIu64 " bytes, native verbs completion, local verified\n", bytes);
    } else {
        if (roce_lab_receive(fd, 'D', false) != 1 || !roce_lab_verify(stream.buffer, bytes) ||
            !roce_lab_send(fd, 'V'))
            goto cleanup;
        printf("READ served: %" PRIu64 " bytes from native registered memory\n", bytes);
    }
    result = 0;
cleanup:
    if (fd >= 0)
        close(fd);
    for (uint32_t i = 0; i < options.qps; ++i)
        if (stream.qps[i])
            ibv_destroy_qp(stream.qps[i]);
    if (stream.mr)
        ibv_dereg_mr(stream.mr);
    if (stream.cq)
        ibv_destroy_cq(stream.cq);
    if (stream.pd)
        ibv_dealloc_pd(stream.pd);
    if (stream.context)
        ibv_close_device(stream.context);
    free(stream.buffer);
    return result;
}
