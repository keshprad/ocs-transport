#define _GNU_SOURCE
#include "inc_control.h"
#include "roce_lab.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { INC_PROTOCOL = 0x494e4302, ENDPOINT_WORDS = 11 + 5 * INC_REGIONS };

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
    if (!strcmp(arg, "allreduce"))
        *op = INC_ALLREDUCE;
    else if (!strcmp(arg, "ld-reduce"))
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
        htonl(endpoint->operation), htonl(endpoint->address.ipv4),
    };
    memcpy(&data[5], endpoint->address.mac, ROCE_MAC_LEN);
    for (unsigned int lane = 0; lane < INC_LANES; ++lane) {
        data[7 + 2 * lane] = htonl(endpoint->qpn[lane]);
        data[8 + 2 * lane] = htonl(endpoint->psn[lane]);
    }
    for (unsigned int i = 0; i < INC_REGIONS; ++i) {
        struct roce_region region = endpoint->regions[i];
        uint32_t *words = &data[11 + 5 * i];
        words[0] = htonl((uint32_t)(region.address >> 32));
        words[1] = htonl((uint32_t)region.address);
        words[2] = htonl(region.rkey);
        words[3] = htonl((uint32_t)(region.size >> 32));
        words[4] = htonl((uint32_t)region.size);
    }
    return transfer(fd, data, sizeof(data), true);
}

bool inc_recv_endpoint(int fd, struct inc_endpoint *endpoint)
{
    uint32_t data[ENDPOINT_WORDS];
    if (!transfer(fd, data, sizeof(data[0]), false))
        return false;
    if (ntohl(data[0]) != INC_PROTOCOL)
        goto invalid;
    if (!transfer(fd, data + 1, sizeof(data) - sizeof(data[0]), false))
        return false;
    uint32_t pmtu = ntohl(data[2]), operation = ntohl(data[3]);
    *endpoint = (struct inc_endpoint) { .rank = ntohl(data[1]), .pmtu = pmtu,
                                        .operation = operation, .address.ipv4 = ntohl(data[4]) };
    memcpy(endpoint->address.mac, &data[5], ROCE_MAC_LEN);
    if (endpoint->rank >= INC_WORKERS || pmtu > UINT16_MAX ||
        !roce_valid_pmtu(endpoint->pmtu) || operation > INC_BROADCAST || !endpoint->address.ipv4)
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
        const uint32_t *words = &data[11 + 5 * i];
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

int inc_listen(uint32_t ip, uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(port),
                                   .sin_addr.s_addr = htonl(ip) };
    int enable = 1;
    if (!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) &&
        !bind(fd, (struct sockaddr *)&address, sizeof(address)) && !listen(fd, INC_WORKERS))
        return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int inc_accept(int listener)
{
    if (!roce_lab_wait(listener, POLLIN))
        return -1;
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0)
        return -1;
    struct timeval timeout = { .tv_sec = ROCE_LAB_TIMEOUT };
    if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
        !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)))
        return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int inc_connect(uint32_t ip, uint16_t port)
{
    return roce_lab_open(&(struct roce_lab_options) { .sender = true, .app_session = true,
                                                     .control_ip = htonl(ip), .control_port = port });
}
