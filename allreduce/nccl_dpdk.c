#define _GNU_SOURCE
#include "nccl/net.h"
#include "roce_app.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

#ifndef OCS_NCCL_VERBS
#define OCS_NCCL_VERBS 0
#endif

#if OCS_NCCL_VERBS
#define TRANSPORT "OCSRoceDpdk"
#else
#define TRANSPORT "OCSMemfd"
#endif

enum { SLOTS = 8, MAX_PAYLOAD = 4 * 1024 * 1024, HANDLE_VERSION = 0x4f435302 };

struct metadata {
    uint32_t sequence, tag, size;
};

struct receive_credit {
    struct metadata message;
    uint32_t address_high, address_low, rkey;
};

enum { SLOT_SIZE = MAX_PAYLOAD + sizeof(struct metadata) };

struct handle {
    uint32_t version, address;
    uint16_t port;
};

_Static_assert(sizeof(struct handle) <= NCCL_NET_HANDLE_MAXSIZE, "NCCL handle size");

struct connection;
struct request {
    struct connection *connection;
    struct roce_region target;
    uint32_t sequence, tag, size;
    bool active;
};

enum { PEER_PREVIOUS, PEER_NEXT, PEER_COUNT };

struct worker_endpoint {
    const char *app, *mr;
};

struct peer {
    struct in_addr address;
    struct worker_endpoint tx_worker, rx_worker;
    struct connection *tx;
    bool receiving;
};

struct context {
    ncclDebugLogger_t log;
    struct in_addr local;
    struct peer peers[PEER_COUNT];
    struct connection *receivers[PEER_COUNT];
    size_t receiver_count, max_receivers;
};

struct connection {
    struct context *context;
    struct peer *peer;
    struct roce_app_session *session;
    int listener, control;
    uint16_t peer_port;
    pthread_t setup;
    bool sender, setup_started, established, closed;
    atomic_bool setup_done;
    int setup_error;
    uint32_t posted, credits_sent;
    uint64_t direct_bytes;
    struct receive_credit credit;
    size_t credit_offset;
    struct request requests[SLOTS];
};

static ncclResult_t system_error(struct context *context, const char *operation, int error)
{
    if (context->log)
        context->log(NCCL_LOG_WARN, NCCL_NET, __FILE__, __LINE__, "%s %s: %s",
                     TRANSPORT, operation, strerror(error));
    return ncclSystemError;
}

static bool endpoint_ready(const struct worker_endpoint *endpoint)
{
    return endpoint->app && *endpoint->app && endpoint->mr && *endpoint->mr;
}

static ncclResult_t init(void **result, uint64_t comm_id, ncclNetCommConfig_v11_t *config,
                         ncclDebugLogger_t log, ncclProfilerCallback_t profiler)
{
    (void)comm_id;
    (void)config;
    (void)profiler;
    struct context *context = calloc(1, sizeof(*context));
    if (!context)
        return ncclSystemError;
    const char *local = getenv("OCS_NCCL_LOCAL_IP");
    const char *next = getenv("OCS_NCCL_NEXT_IP");
    const char *previous = getenv("OCS_NCCL_PREVIOUS_IP");
    struct peer *next_peer = &context->peers[PEER_NEXT];
    struct peer *previous_peer = &context->peers[PEER_PREVIOUS];
    next_peer->tx_worker = (struct worker_endpoint){getenv("OCS_NCCL_TX_APP"), getenv("OCS_NCCL_TX_MR")};
    next_peer->rx_worker = (struct worker_endpoint){getenv("OCS_NCCL_NEXT_RX_APP"), getenv("OCS_NCCL_NEXT_RX_MR")};
    previous_peer->tx_worker = (struct worker_endpoint){getenv("OCS_NCCL_PREVIOUS_TX_APP"), getenv("OCS_NCCL_PREVIOUS_TX_MR")};
    previous_peer->rx_worker = (struct worker_endpoint){getenv("OCS_NCCL_RX_APP"), getenv("OCS_NCCL_RX_MR")};
    bool two_way = next_peer->rx_worker.app || next_peer->rx_worker.mr ||
                   previous_peer->tx_worker.app || previous_peer->tx_worker.mr;
    if (!local || !next || !previous || inet_pton(AF_INET, local, &context->local) != 1 ||
        inet_pton(AF_INET, next, &next_peer->address) != 1 ||
        inet_pton(AF_INET, previous, &previous_peer->address) != 1 ||
        !endpoint_ready(&next_peer->tx_worker) || !endpoint_ready(&previous_peer->rx_worker) ||
        (two_way && (!endpoint_ready(&next_peer->rx_worker) || !endpoint_ready(&previous_peer->tx_worker) ||
                     next_peer->address.s_addr == previous_peer->address.s_addr))) {
        free(context);
        return ncclInvalidUsage;
    }
    context->log = log;
    context->max_receivers = two_way ? PEER_COUNT : 1;
    *result = context;
    return ncclSuccess;
}

static ncclResult_t devices(int *count)
{
    *count = 1;
    return ncclSuccess;
}

static ncclResult_t properties(int dev, ncclNetProperties_v11_t *props)
{
    if (dev != 0)
        return ncclInvalidArgument;
    *props = (ncclNetProperties_v11_t) {
        .name = TRANSPORT, .ptrSupport = NCCL_PTR_HOST, .speed = 100000, .port = 1,
        .maxComms = getenv("OCS_NCCL_NEXT_RX_APP") ? PEER_COUNT : 1,
        .maxRecvs = 1, .maxP2pBytes = MAX_PAYLOAD,
        .maxCollBytes = NCCL_MAX_NET_SIZE_BYTES, .maxMultiRequestSize = 1,
        .netDeviceType = NCCL_NET_DEVICE_HOST, .netDeviceVersion = NCCL_NET_DEVICE_INVALID_VERSION,
        .vProps = {.ndevs = 1, .devs = {0}},
    };
    return ncclSuccess;
}

static struct connection *new_connection(struct context *context, bool sender)
{
    struct connection *connection = calloc(1, sizeof(*connection));
    if (connection) {
        connection->context = context;
        connection->sender = sender;
        connection->listener = -1;
        connection->control = -1;
        atomic_init(&connection->setup_done, false);
    }
    return connection;
}

static void *attach_worker(void *argument)
{
    struct connection *connection = argument;
    const struct worker_endpoint *endpoint = connection->sender ? &connection->peer->tx_worker :
                                                                  &connection->peer->rx_worker;
    connection->session = roce_app_session_open(endpoint->app, endpoint->mr, connection->sender,
                                                 OCS_NCCL_VERBS, SLOTS, SLOT_SIZE);
    connection->setup_error = connection->session ? 0 : errno;
    atomic_store_explicit(&connection->setup_done, true, memory_order_release);
    return NULL;
}

static int start_attach(struct connection *connection)
{
    int error = pthread_create(&connection->setup, NULL, attach_worker, connection);
    connection->setup_started = !error;
    return error;
}

static int control_socket(void)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    const int yes = 1;
    if (fd >= 0 && setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes))) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static struct peer *find_peer(struct context *context, in_addr_t address, bool sender)
{
    for (size_t i = 0; i < PEER_COUNT; ++i) {
        struct peer *peer = &context->peers[i];
        const struct worker_endpoint *endpoint = sender ? &peer->tx_worker : &peer->rx_worker;
        if (peer->address.s_addr == address && endpoint_ready(endpoint))
            return peer;
    }
    return NULL;
}

static ncclResult_t net_listen(void *opaque, int dev, void *storage, void **listener)
{
    struct context *context = opaque;
    if (dev || context->receiver_count == context->max_receivers)
        return ncclInvalidUsage;
    struct connection *connection = new_connection(context, false);
    if (!connection)
        return ncclSystemError;
    connection->listener = control_socket();
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr = context->local };
    socklen_t length = sizeof(address);
    int fd = connection->listener;
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 1) ||
        getsockname(fd, (struct sockaddr *)&address, &length)) {
        int error = errno;
        if (fd >= 0)
            close(fd);
        free(connection);
        return system_error(context, "listen for credits", error);
    }
    context->receivers[context->receiver_count++] = connection;
    const struct handle handle = {
        .version = htonl(HANDLE_VERSION), .address = address.sin_addr.s_addr, .port = address.sin_port,
    };
    memset(storage, 0, NCCL_NET_HANDLE_MAXSIZE);
    memcpy(storage, &handle, sizeof(handle));
    *listener = connection;
    return ncclSuccess;
}

static ncclResult_t connection_ready(struct connection *connection, void **result)
{
    if (!atomic_load_explicit(&connection->setup_done, memory_order_acquire))
        return ncclSuccess;
    if (connection->setup_error)
        return system_error(connection->context, "attach to WRITE worker", connection->setup_error);
    *result = connection;
    return ncclSuccess;
}

static ncclResult_t net_connect(void *opaque, int dev, void *storage, void **result,
                                ncclNetDeviceHandle_v11_t **device)
{
    struct context *context = opaque;
    struct handle handle;
    memcpy(&handle, storage, sizeof(handle));
    *result = NULL;
    if (device)
        *device = NULL;
    if (dev || ntohl(handle.version) != HANDLE_VERSION || !handle.port)
        return ncclInvalidUsage;

    struct peer *remote = find_peer(context, handle.address, true);
    if (!remote)
        return ncclInvalidUsage;
    struct connection *connection = remote->tx;
    if (!connection) {
        connection = new_connection(context, true);
        if (!connection)
            return ncclSystemError;
        connection->peer = remote;
        connection->peer_port = handle.port;
        remote->tx = connection;
        connection->control = control_socket();
        int fd = connection->control;
        struct sockaddr_in source = {.sin_family = AF_INET, .sin_addr = context->local};
        struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = handle.port,
                                  .sin_addr.s_addr = handle.address};
        if (fd < 0 || bind(fd, (struct sockaddr *)&source, sizeof(source)))
            return system_error(context, "bind credit connection", errno);
        if (connect(fd, (struct sockaddr *)&peer, sizeof(peer)) && errno != EINPROGRESS)
            return system_error(context, "connect credit socket", errno);
    } else if (connection->peer_port != handle.port) {
        return ncclInvalidUsage;
    }
    if (!connection->established) {
        struct pollfd poll_fd = {.fd = connection->control, .events = POLLOUT};
        int ready = poll(&poll_fd, 1, 0);
        if (ready < 0 && errno != EINTR)
            return system_error(context, "poll credit connection", errno);
        if (ready <= 0)
            return ncclSuccess;
        int error;
        socklen_t length = sizeof(error);
        if (getsockopt(connection->control, SOL_SOCKET, SO_ERROR, &error, &length))
            return system_error(context, "check credit connection", errno);
        if (error)
            return system_error(context, "connect credit socket", error);
        error = start_attach(connection);
        if (error)
            return system_error(context, "start send worker attachment", error);
        connection->established = true;
    }
    return connection_ready(connection, result);
}

static ncclResult_t net_accept(void *listener, void **result, ncclNetDeviceHandle_v11_t **device)
{
    struct connection *connection = listener;
    *result = NULL;
    if (device)
        *device = NULL;
    if (connection->control < 0) {
        struct sockaddr_in address;
        socklen_t length = sizeof(address);
        int fd = accept4(connection->listener, (struct sockaddr *)&address, &length,
                         SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0)
            return errno == EAGAIN || errno == EINTR ? ncclSuccess :
                   system_error(connection->context, "accept credit connection", errno);
        struct peer *remote = find_peer(connection->context, address.sin_addr.s_addr, false);
        if (!remote || remote->receiving) {
            close(fd);
            return ncclInvalidUsage;
        }
        const int yes = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes))) {
            int error = errno;
            close(fd);
            return system_error(connection->context, "set credit socket options", error);
        }
        connection->peer = remote;
        int error = start_attach(connection);
        if (error) {
            close(fd);
            return system_error(connection->context, "start receive worker attachment", error);
        }
        connection->control = fd;
        remote->receiving = true;
    }
    return connection_ready(connection, result);
}

static ncclResult_t reg_mr(void *comm, void *data, size_t size, int type, void **mhandle)
{
    struct connection *connection = comm;
    if (type != NCCL_PTR_HOST)
        return ncclInvalidUsage;
    *mhandle = connection->sender ? roce_app_session_register_send(connection->session, data, size) :
                                    roce_app_session_register_receive(connection->session, data, size);
    return *mhandle ? ncclSuccess :
        system_error(connection->context, "register NCCL host buffer", errno);
}

static ncclResult_t dereg_mr(void *comm, void *mhandle)
{
    struct connection *connection = comm;
    if (mhandle) {
        int error = connection->sender ? roce_app_session_deregister_send(connection->session, mhandle) :
                                         roce_app_session_deregister_receive(connection->session, mhandle);
        if (error)
            return system_error(connection->context, "deregister NCCL host buffer", error);
    }
    return ncclSuccess;
}

static int write_credits(struct connection *connection)
{
    const size_t length = sizeof(connection->credit);
    while (connection->credits_sent < connection->posted) {
        if (!connection->credit_offset) {
            const struct request *req = &connection->requests[connection->credits_sent % SLOTS];
            connection->credit = (struct receive_credit) {
                .message = { .sequence = htonl(req->sequence), .tag = htonl(req->tag), .size = htonl(req->size) },
                .address_high = htonl((uint32_t)(req->target.address >> 32)),
                .address_low = htonl((uint32_t)req->target.address), .rkey = htonl(req->target.rkey),
            };
        }
        const uint8_t *bytes = (const uint8_t *)&connection->credit;
        ssize_t written = send(connection->control, bytes + connection->credit_offset,
                               length - connection->credit_offset, MSG_NOSIGNAL);
        if (written < 0)
            return errno == EAGAIN || errno == EINTR ? 0 : errno;
        if (!written)
            return EPIPE;
        connection->credit_offset += (size_t)written;
        if (connection->credit_offset == length) {
            connection->credits_sent++;
            connection->credit_offset = 0;
        }
    }
    return 0;
}

static ncclResult_t irecv(void *comm, int count, void **data, size_t *sizes, int *tags,
                          void **mhandles, void **phandles, void **result)
{
    (void)phandles;
    struct connection *connection = comm;
    *result = NULL;
    if (count != 1 || sizes[0] > MAX_PAYLOAD)
        return ncclInvalidUsage;
    uint32_t sequence = connection->posted;
    struct request *req = &connection->requests[sequence % SLOTS];
    if (!req->active) {
        struct roce_region target;
        int error = roce_app_session_receive_target(connection->session, mhandles[0], data[0],
                                                    (uint32_t)sizes[0], &target);
        if (error)
            return system_error(connection->context, "advertise NCCL receive destination", error);
        *req = (struct request) {.connection = connection, .sequence = sequence,
                                 .target = target, .tag = (uint32_t)tags[0], .size = (uint32_t)sizes[0], .active = true};
        connection->posted++;
        *result = req;
    }
    int error = write_credits(connection);
    return error ? system_error(connection->context, "send receive credit", error) : ncclSuccess;
}

static int read_credit(struct connection *connection)
{
    uint8_t *bytes = (uint8_t *)&connection->credit;
    const size_t length = sizeof(connection->credit);
    while (connection->credit_offset < length) {
        ssize_t count = recv(connection->control, bytes + connection->credit_offset,
                             length - connection->credit_offset, 0);
        if (count < 0)
            return errno == EAGAIN || errno == EINTR ? 0 : errno;
        if (!count)
            return EPIPE;
        connection->credit_offset += (size_t)count;
    }
    return 0;
}

static ncclResult_t isend(void *comm, void *data, size_t size, int tag, void *mhandle,
                          void *phandle, void **result)
{
    (void)phandle;
    struct connection *connection = comm;
    *result = NULL;
    if (size > MAX_PAYLOAD)
        return ncclInvalidUsage;
    uint32_t sequence = connection->posted;
    uint32_t slot = sequence % SLOTS;
    struct request *req = &connection->requests[slot];
    if (req->active)
        return ncclSuccess;
    int error = read_credit(connection);
    if (error)
        return system_error(connection->context, "receive credit", error);
    if (connection->credit_offset < sizeof(connection->credit))
        return ncclSuccess;
    uint32_t capacity = ntohl(connection->credit.message.size);
    if (ntohl(connection->credit.message.sequence) != sequence ||
        ntohl(connection->credit.message.tag) != (uint32_t)tag || size > capacity || capacity > MAX_PAYLOAD)
        return system_error(connection->context, "match receive credit", EPROTO);

    uint8_t *buffer = roce_app_session_slot(connection->session, slot, 0);
    const struct metadata frame = {
        .sequence = htonl(sequence), .tag = htonl((uint32_t)tag), .size = htonl((uint32_t)size),
    };
    memcpy(buffer, &frame, sizeof(frame));
    const struct roce_region target = {
        .address = (uint64_t)ntohl(connection->credit.address_high) << 32 | ntohl(connection->credit.address_low),
        .rkey = ntohl(connection->credit.rkey), .size = capacity,
    };
    error = roce_app_session_post_to(connection->session, slot, sizeof(frame), mhandle, data, size, target);
    if (error)
        return system_error(connection->context, "post WRITE", error);
    connection->posted++;
    connection->credit_offset = 0;
    *req = (struct request) {.connection = connection, .sequence = sequence, .size = (uint32_t)size,
                             .active = true};
    *result = req;
    return ncclSuccess;
}

static ncclResult_t test(void *opaque, int *done, int *sizes)
{
    struct request *req = opaque;
    struct connection *connection = req->connection;
    uint32_t ready;
    *done = 0;
    int error = connection->sender ? 0 : write_credits(connection);
    if (!error)
        error = roce_app_session_progress(connection->session, req->sequence, &ready);
    if (error)
        return system_error(connection->context, "poll WRITE completion", error);
    if (!ready)
        return ncclSuccess;
    uint32_t size = req->size;
    uint32_t slot = req->sequence % SLOTS;
    if (!connection->sender) {
        const uint8_t *buffer = roce_app_session_slot(connection->session, slot, 0);
        struct metadata frame;
        memcpy(&frame, buffer, sizeof(frame));
        size = ntohl(frame.size);
        if (ntohl(frame.sequence) != req->sequence || ntohl(frame.tag) != req->tag || size > req->size)
            return system_error(connection->context, "validate received WRITE", EPROTO);
    }
    uint32_t total = size + sizeof(struct metadata);
    uint32_t stripe = roce_app_session_stripe_size(connection->session, total);
    if (ready < 1 + (total - 1) / stripe)
        return ncclSuccess;
    bool complete;
    error = roce_app_session_target_ready(connection->session, total, sizeof(struct metadata), &complete);
    if (error)
        return system_error(connection->context, "poll payload WRITE completion", error);
    if (!complete)
        return ncclSuccess;
    connection->direct_bytes += size;
    roce_app_session_consume(connection->session, total, sizeof(struct metadata));
    if (sizes)
        sizes[0] = (int)size;
    req->active = false;
    *done = 1;
    return ncclSuccess;
}

static ncclResult_t close_listen(void *listener)
{
    struct connection *connection = listener;
    if (connection->listener >= 0) {
        close(connection->listener);
        connection->listener = -1;
    }
    return ncclSuccess;
}

static ncclResult_t close_connection(void *opaque)
{
    struct connection *connection = opaque;
    int error = roce_app_session_drain(connection->session);
    connection->closed = !error;
    if (!error && connection->context->log)
        connection->context->log(NCCL_LOG_INFO, NCCL_NET, __FILE__, __LINE__,
                                 "OCS_DIRECT_%s payload_bytes=%" PRIu64 " peer=%s",
                                 connection->sender ? "SEND" : "RECV", connection->direct_bytes,
                                 connection->peer == &connection->context->peers[PEER_NEXT] ? "next" : "previous");
    return error ? system_error(connection->context, "drain WRITE worker", error) : ncclSuccess;
}

static ncclResult_t finalize(void *opaque)
{
    struct context *context = opaque;
    struct connection *connections[] = {context->receivers[0], context->receivers[1],
                                        context->peers[PEER_PREVIOUS].tx, context->peers[PEER_NEXT].tx};
    ncclResult_t status = ncclSuccess;
    for (size_t i = 0; i < sizeof(connections) / sizeof(connections[0]); ++i) {
        struct connection *connection = connections[i];
        if (!connection)
            continue;
        if (connection->setup_started)
            pthread_join(connection->setup, NULL);
        if (connection->closed) {
            int error = roce_app_session_finish(connection->session);
            if (error)
                status = system_error(context, "finish WRITE worker", error);
        }
        if (connection->listener >= 0)
            close(connection->listener);
        if (connection->control >= 0)
            close(connection->control);
        roce_app_session_free(connection->session);
        free(connection);
    }
    free(context);
    return status;
}

__attribute__((visibility("default"))) ncclNet_v11_t ncclNetPlugin_v11 = {
    .name = TRANSPORT,
    .init = init,
    .devices = devices,
    .getProperties = properties,
    .listen = net_listen,
    .connect = net_connect,
    .accept = net_accept,
    .regMr = reg_mr,
    .deregMr = dereg_mr,
    .isend = isend,
    .irecv = irecv,
    .test = test,
    .closeListen = close_listen,
    .closeSend = close_connection,
    .closeRecv = close_connection,
    .finalize = finalize,
};
