#define _GNU_SOURCE
#include "inc_control.h"
#include "roce_lab.h"

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    INC_PROTOCOL = 0x494e4304,
    ENDPOINT_REGIONS = 12,
    ENDPOINT_GROUP = ENDPOINT_REGIONS + 5 * INC_REGIONS,
    ENDPOINT_WORDS = ENDPOINT_GROUP + INC_GROUP_ID_BYTES / sizeof(uint32_t),
};

bool inc_parse_ip(const char *arg, uint32_t *ip)
{
    struct in_addr address;
    if (inet_pton(AF_INET, arg, &address) != 1)
        return false;
    *ip = ntohl(address.s_addr);
    return true;
}

bool inc_parse_operation(const char *arg, enum inc_operation *op)
{
    if (!strcmp(arg, "ld-reduce") || !strcmp(arg, "ld_reduce"))
        *op = INC_LD_REDUCE;
    else if (!strcmp(arg, "broadcast"))
        *op = INC_BROADCAST;
    else
        return false;
    return true;
}

static bool transfer(int fd, void *data, size_t remaining, bool sending)
{
    uint8_t *pos = data;
    while (remaining) {
        ssize_t n = sending ? send(fd, pos, remaining, MSG_NOSIGNAL) : recv(fd, pos, remaining, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (!n)
                errno = ECONNRESET;
            return false;
        }
        pos += n;
        remaining -= (size_t)n;
    }
    return true;
}

bool inc_send_endpoint(int fd, const struct inc_endpoint *endpoint)
{
    uint32_t data[ENDPOINT_WORDS] = {
        htonl(INC_PROTOCOL), htonl(endpoint->rank), htonl(endpoint->pmtu),
        htonl(endpoint->rank_count), htonl(endpoint->address.ipv4),
    };
    memcpy(&data[5], endpoint->address.mac, ROCE_MAC_LEN);
    for (unsigned int lane = 0; lane < INC_LANES; ++lane) {
        data[7 + 2 * lane] = htonl(endpoint->qpn[lane]);
        data[8 + 2 * lane] = htonl(endpoint->psn[lane]);
    }
    for (unsigned int i = 0; i < INC_REGIONS; ++i) {
        struct roce_region region = endpoint->regions[i];
        uint32_t *words = &data[ENDPOINT_REGIONS + 5 * i];
        words[0] = htonl((uint32_t)(region.address >> 32));
        words[1] = htonl((uint32_t)region.address);
        words[2] = htonl(region.rkey);
        words[3] = htonl((uint32_t)(region.size >> 32));
        words[4] = htonl((uint32_t)region.size);
    }
    data[11] = htonl(endpoint->service_ip);
    memcpy(&data[ENDPOINT_GROUP], endpoint->group_id.bytes, INC_GROUP_ID_BYTES);
    return transfer(fd, data, sizeof(data), true);
}

static bool decode_endpoint(const uint32_t data[ENDPOINT_WORDS], struct inc_endpoint *endpoint)
{
    uint32_t pmtu = ntohl(data[2]);
    *endpoint = (struct inc_endpoint) { .rank = ntohl(data[1]), .pmtu = pmtu,
                                        .rank_count = ntohl(data[3]), .address.ipv4 = ntohl(data[4]),
                                        .service_ip = ntohl(data[11]) };
    memcpy(endpoint->address.mac, &data[5], ROCE_MAC_LEN);
    memcpy(endpoint->group_id.bytes, &data[ENDPOINT_GROUP], INC_GROUP_ID_BYTES);
    if (endpoint->rank >= endpoint->rank_count || pmtu > UINT16_MAX ||
        !roce_valid_pmtu(endpoint->pmtu) || !endpoint->address.ipv4 || !endpoint->service_ip)
        goto invalid;
    for (unsigned int lane = 0; lane < INC_LANES; ++lane) {
        endpoint->qpn[lane] = ntohl(data[7 + 2 * lane]);
        endpoint->psn[lane] = ntohl(data[8 + 2 * lane]);
        if (endpoint->qpn[lane] < 2 || endpoint->qpn[lane] > ROCE_PSN_MASK ||
            endpoint->psn[lane] > ROCE_PSN_MASK)
            goto invalid;
    }
    if (endpoint->qpn[0] == endpoint->qpn[1])
        goto invalid;
    for (unsigned int i = 0; i < INC_REGIONS; ++i) {
        const uint32_t *words = &data[ENDPOINT_REGIONS + 5 * i];
        struct roce_region region = {
            .address = ((uint64_t)ntohl(words[0]) << 32) | ntohl(words[1]), .rkey = ntohl(words[2]),
            .size = ((uint64_t)ntohl(words[3]) << 32) | ntohl(words[4]),
        };
        if (region.size && region.size - 1 > UINT64_MAX - region.address)
            goto invalid;
        endpoint->regions[i] = region;
    }
    return true;
invalid:
    errno = EPROTO;
    return false;
}

bool inc_recv_endpoint(int fd, struct inc_endpoint *endpoint)
{
    uint32_t data[ENDPOINT_WORDS];
    if (!transfer(fd, data, sizeof(data[0]), false))
        return false;
    if (ntohl(data[0]) != INC_PROTOCOL) {
        errno = EPROTO;
        return false;
    }
    return transfer(fd, data + 1, sizeof(data) - sizeof(data[0]), false) &&
           decode_endpoint(data, endpoint);
}

int inc_poll_endpoint(int fd, struct inc_endpoint *endpoint)
{
    uint32_t data[ENDPOINT_WORDS];
    ssize_t received = recv(fd, data, sizeof(data), MSG_DONTWAIT | MSG_PEEK);
    if (received < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
    if (!received || (received >= (ssize_t)sizeof(data[0]) && ntohl(data[0]) != INC_PROTOCOL)) {
        errno = received ? EPROTO : ECONNRESET;
        return -1;
    }
    if (received < (ssize_t)sizeof(data))
        return 0;
    return inc_recv_endpoint(fd, endpoint) ? 1 : -1;
}

int inc_listen(uint32_t ip, uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(port),
                                   .sin_addr.s_addr = htonl(ip) };
    int enable = 1;
    if (!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) &&
        !bind(fd, (struct sockaddr *)&address, sizeof(address)) && !listen(fd, SOMAXCONN))
        return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int inc_accept(int listener)
{
    return accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
}

int inc_connect(uint32_t ip, uint16_t port)
{
    return roce_lab_open(&(struct roce_lab_options) { .sender = true, .app_session = true,
                                                     .control_ip = htonl(ip), .control_port = port });
}
