#define _GNU_SOURCE
#include "roce_lab.h"

#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

bool roce_parse_uint(const char *arg, uint32_t max, uint32_t *value)
{
    if (*arg < '0' || *arg > '9')
        return false;
    errno = 0;
    char *end;
    unsigned long result = strtoul(arg, &end, 10);
    if (errno || *end || result > max)
        return false;
    *value = (uint32_t)result;
    return true;
}

bool roce_lab_parse(char **argv, struct roce_lab_options *options)
{
    bool sender = strcmp(argv[1], "tx") == 0;
    if (!sender && strcmp(argv[1], "rx") != 0)
        return false;
    struct in_addr control, data;
    uint32_t size, port, pmtu;
    if (!roce_parse_uint(argv[2], INT32_MAX, &size) || !size ||
        inet_pton(AF_INET, argv[3], &control) != 1 ||
        !roce_parse_uint(argv[4], UINT16_MAX, &port) || !port ||
        inet_pton(AF_INET, argv[5], &data) != 1 || !data.s_addr ||
        !roce_parse_uint(argv[6], UINT16_MAX, &pmtu) || !roce_valid_pmtu((uint16_t)pmtu))
        return false;
    *options = (struct roce_lab_options) {
        .sender = sender, .size = size, .writes = 1, .qps = 1, .workers = 1,
        .control_ip = control.s_addr,
        .control_port = (uint16_t)port, .data_ip = ntohl(data.s_addr), .pmtu = (uint16_t)pmtu,
    };
    return true;
}

bool roce_lab_random(uint32_t *value)
{
    return getentropy(value, sizeof(*value)) == 0;
}

bool roce_lab_wait(int fd, short events)
{
    struct pollfd wait = { .fd = fd, .events = events };
    const uint64_t second = UINT64_C(1000000000);
    uint64_t now = roce_now_ns();
    uint64_t deadline = now + ROCE_LAB_TIMEOUT * second;
    int result = 0;
    while (now < deadline) {
        uint64_t remaining = deadline - now;
        const struct timespec timeout = { .tv_sec = remaining / second, .tv_nsec = remaining % second };
        result = ppoll(&wait, 1, &timeout, NULL);
        if (result >= 0 || errno != EINTR)
            break;
        now = roce_now_ns();
    }
    if (!result || (result < 0 && errno == EINTR))
        errno = ETIMEDOUT;
    return result == 1;
}

static int open_control(const struct roce_lab_options *options)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(options->control_port),
        .sin_addr.s_addr = options->control_ip,
    };
    if (options->sender) {
        if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
            goto fail;
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
            if (errno != EINPROGRESS || !roce_lab_wait(fd, POLLOUT))
                goto fail;
            int error;
            socklen_t length = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0)
                goto fail;
            if (error) {
                errno = error;
                goto fail;
            }
        }
        if (fcntl(fd, F_SETFL, 0) < 0)
            goto fail;
    } else {
        int yes = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0 ||
            bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
            listen(fd, 1) < 0)
            goto fail;
        puts("control listener ready");
        fflush(stdout);
        if (!roce_lab_wait(fd, POLLIN))
            goto fail;
        int connected = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (connected < 0)
            goto fail;
        close(fd);
        fd = connected;
    }
    struct timeval timeout = { .tv_sec = ROCE_LAB_TIMEOUT };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0)
        return fd;
fail:
    {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
    }
    return -1;
}

int roce_lab_open(const struct roce_lab_options *options)
{
    if (!options->app_session || !options->sender)
        return open_control(options);

    /* The remote NCCL rank can attach its receiving worker after this rank starts connecting. */
    uint64_t deadline = roce_now_ns() + ROCE_LAB_TIMEOUT * UINT64_C(1000000000);
    for (;;) {
        int fd = open_control(options);
        if (fd >= 0 || errno != ECONNREFUSED || roce_now_ns() >= deadline)
            return fd;
        nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
    }
}

static bool transfer(int fd, void *value, size_t length, bool send_value)
{
    uint8_t *bytes = value;
    while (length) {
        ssize_t count = send_value ? send(fd, bytes, length, MSG_NOSIGNAL) :
                                    recv(fd, bytes, length, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        bytes += count;
        length -= (size_t)count;
    }
    return true;
}

static bool exchange_count(int fd, uint32_t count)
{
    uint32_t value = htonl(count);
    return transfer(fd, &value, sizeof(value), true) &&
           transfer(fd, &value, sizeof(value), false) && ntohl(value) == count;
}

enum { AUXILIARY_MAGIC = 0x524d5232 };

static bool valid_auxiliary(const struct roce_region *auxiliary, uint32_t primary_key,
                            const struct roce_lab_options *options)
{
    uint64_t bytes = roce_lab_auxiliary_bytes(options->qps, options->writes, options->size);
    return auxiliary->rkey && auxiliary->rkey != primary_key && bytes && auxiliary->size == bytes &&
           bytes - 1 <= UINT64_MAX - auxiliary->address;
}

bool roce_lab_encode_auxiliary(uint8_t data[ROCE_LAB_AUXILIARY_SIZE], const struct roce_lab_offer *offer,
                               const struct roce_lab_options *options)
{
    const struct roce_region *auxiliary = &offer->auxiliary;
    if (!valid_auxiliary(auxiliary, offer->region.rkey, options))
        return false;
    const uint32_t words[] = {htonl(AUXILIARY_MAGIC), htonl(auxiliary->rkey),
                              htonl((uint32_t)(auxiliary->address >> 32)), htonl((uint32_t)auxiliary->address)};
    memcpy(data, words, sizeof(words));
    return true;
}

bool roce_lab_decode_auxiliary(const uint8_t data[ROCE_LAB_AUXILIARY_SIZE], struct roce_lab_offer *offer,
                               const struct roce_lab_options *options)
{
    uint32_t words[ROCE_LAB_AUXILIARY_SIZE / sizeof(uint32_t)];
    memcpy(words, data, sizeof(words));
    struct roce_region auxiliary = {
        .rkey = ntohl(words[1]), .address = (uint64_t)ntohl(words[2]) << 32 | ntohl(words[3]),
        .size = roce_lab_auxiliary_bytes(options->qps, options->writes, options->size),
    };
    if (ntohl(words[0]) != AUXILIARY_MAGIC || !valid_auxiliary(&auxiliary, offer->region.rkey, options))
        return false;
    offer->auxiliary = auxiliary;
    return true;
}

bool roce_lab_exchange(int fd, const struct roce_lab_options *options,
                       const struct roce_lab_offer *local, struct roce_lab_offer *peer)
{
    enum { MAGIC = 0x52435731, WORDS = 10 };
    /* Keep the original record unchanged for the single-QP, single-WR peer. */
    const uint32_t more_writes = UINT32_C(0x80000000);
    const uint32_t more_qps = UINT32_C(0x40000000);
    const uint32_t more_workers = UINT32_C(0x20000000);
    const uint32_t multiple_targets = UINT32_C(0x10000000);
    const uint32_t app_session = UINT32_C(0x08000000);
    const uint32_t session_bulk = UINT32_C(0x04000000);
    const uint32_t read = UINT32_C(0x02000000);
    const uint32_t hardware_peer = UINT32_C(0x01000000);
    uint32_t extension = (options->writes > 1 ? more_writes : 0) |
                         (options->qps > 1 ? more_qps : 0) |
                         (options->workers > 1 ? more_workers : 0) |
                         (options->multi_mr_targets ? multiple_targets : 0) |
                         (options->app_session ? app_session : 0) |
                         (options->session_bulk ? session_bulk : 0) |
                         (options->read ? read : 0) |
                         (options->hardware_peer ? hardware_peer : 0);
    uint32_t values[WORDS] = {
        htonl(MAGIC), htonl(options->size), htonl(local->data.ipv4),
        htonl(local->qpn), htonl(local->psn), htonl(local->pmtu),
        htonl(local->region.rkey), htonl((uint32_t)(local->region.address >> 32)),
        htonl((uint32_t)local->region.address), htonl(extension | options->sender),
    };
    uint8_t record[sizeof(values) + ROCE_MAC_LEN];
    memcpy(record, values, sizeof(values));
    memcpy(record + sizeof(values), local->data.mac, ROCE_MAC_LEN);
    if (!transfer(fd, record, sizeof(record), true) ||
        !transfer(fd, record, sizeof(record), false))
        return false;
    memcpy(values, record, sizeof(values));
    for (size_t i = 0; i < WORDS; ++i)
        values[i] = ntohl(values[i]);
    uint64_t address = (uint64_t)values[7] << 32 | values[8];
    uint64_t bytes = (uint64_t)options->size * options->writes * options->qps;
    if (values[0] != MAGIC || values[1] != options->size || !values[2] ||
        values[2] == local->data.ipv4 || values[3] < 2 || values[3] > ROCE_PSN_MASK - options->qps ||
        values[4] > ROCE_PSN_MASK || values[5] > ROCE_MAX_PMTU ||
        !roce_valid_pmtu((uint16_t)values[5]) || bytes - 1 > UINT64_MAX - address ||
        values[9] != (extension | (uint32_t)!options->sender) || (record[sizeof(values)] & 1))
        return false;
    if (((extension & more_writes) && !exchange_count(fd, options->writes)) ||
        ((extension & more_qps) && !exchange_count(fd, options->qps)) ||
        ((extension & more_workers) && !exchange_count(fd, options->workers)))
        return false;
    *peer = (struct roce_lab_offer) {
        .data.ipv4 = values[2], .qpn = values[3], .psn = values[4], .pmtu = (uint16_t)values[5],
        .region = { .address = address, .rkey = values[6], .size = values[1] },
    };
    memcpy(peer->data.mac, record + sizeof(values), ROCE_MAC_LEN);
    if (options->hardware_peer) {
        uint32_t qpns[ROCE_LAB_MAX_QPS];
        for (uint32_t i = 0; i < options->qps; ++i)
            qpns[i] = htonl(roce_lab_qpn(local, i));
        size_t length = options->qps * sizeof(qpns[0]);
        if (!transfer(fd, qpns, length, true) || !transfer(fd, qpns, length, false))
            return false;
        for (uint32_t i = 0; i < options->qps; ++i) {
            uint32_t qpn = ntohl(qpns[i]);
            if (qpn < 2 || qpn > ROCE_PSN_MASK || (!i && qpn != peer->qpn))
                return false;
            for (uint32_t j = 0; j < i; ++j)
                if (peer->qpns[j] == qpn)
                    return false;
            peer->qpns[i] = qpn;
        }
    }
    if (options->multi_mr_targets && !options->app_session) {
        uint8_t target[ROCE_LAB_AUXILIARY_SIZE];
        if (options->sender)
            return transfer(fd, target, sizeof(target), false) && roce_lab_decode_auxiliary(target, peer, options);
        return roce_lab_encode_auxiliary(target, local, options) && transfer(fd, target, sizeof(target), true);
    }
    return true;
}

bool roce_lab_ready(int fd)
{
    return roce_lab_send(fd, 'R') && roce_lab_receive(fd, 'R', false) == 1;
}

bool roce_lab_wait_start_gate(uint16_t gate_port, uint16_t control_port)
{
    const struct roce_lab_options options = {
        .sender = true, .control_ip = htonl(INADDR_LOOPBACK), .control_port = gate_port,
    };
    int gate = roce_lab_open(&options);
    if (gate < 0)
        return false;
    uint16_t identity = htons(control_port);
    uint64_t release;
    bool received = transfer(gate, &identity, sizeof(identity), true) &&
                    transfer(gate, &release, sizeof(release), false);
    close(gate);
    if (!received)
        return false;

    /* The gate shares the sender's CLOCK_MONOTONIC time domain. */
    release = be64toh(release);
    const uint64_t ns_per_sec = UINT64_C(1000000000);
    uint64_t now = roce_now_ns();
    if (release < now || release - now > ROCE_LAB_TIMEOUT * ns_per_sec)
        return false;
    struct timespec target = { .tv_sec = release / ns_per_sec, .tv_nsec = release % ns_per_sec };
    int error;
    do {
        error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, NULL);
    } while (error == EINTR);
    return !error;
}

bool roce_lab_ready_after_gate(int fd, uint16_t gate_port, uint16_t control_port)
{
    return roce_lab_receive(fd, 'R', false) == 1 && roce_lab_wait_start_gate(gate_port, control_port) &&
           roce_lab_send(fd, 'R');
}

int roce_lab_receive(int fd, char expected, bool nonblocking)
{
    char message;
    ssize_t bytes;
    do {
        bytes = recv(fd, &message, 1, nonblocking ? MSG_DONTWAIT : 0);
    } while (bytes < 0 && errno == EINTR);
    if (bytes < 0 && nonblocking && errno == EAGAIN)
        return 0;
    return bytes == 1 && message == expected ? 1 : -1;
}

bool roce_lab_send(int fd, char message)
{
    return transfer(fd, &message, 1, true);
}

static uint8_t pattern(uint64_t offset)
{
    uint32_t low = (uint32_t)offset * UINT32_C(2654435761);
    uint32_t high = (uint32_t)(offset >> 32);
    return (uint8_t)((low >> 24) ^ (high * 157));
}

void roce_lab_fill_range(uint8_t *buffer, size_t size, size_t offset, bool sender)
{
    for (size_t i = 0; i < size; ++i)
        buffer[i] = sender ? pattern(offset + i) : (uint8_t)~pattern(offset + i);
}

void roce_lab_fill(uint8_t *buffer, size_t size, bool sender)
{
    roce_lab_fill_range(buffer, size, 0, sender);
}

bool roce_lab_verify_range(const uint8_t *buffer, size_t size, size_t logical_offset, bool written)
{
    enum { VERIFY_BLOCK_BYTES = 4096 };
    uint8_t mask = written ? 0 : UINT8_MAX;
    for (size_t offset = 0; offset < size;) {
        size_t length = size - offset;
        if (length > VERIFY_BLOCK_BYTES)
            length = VERIFY_BLOCK_BYTES;

        /* Reduce every byte so the compiler can vectorize the successful path. */
        uint8_t difference = 0;
        for (size_t i = 0; i < length; ++i)
            difference |= buffer[offset + i] ^ pattern(logical_offset + offset + i) ^ mask;
        if (difference) {
            for (size_t i = 0; i < length; ++i) {
                if (buffer[offset + i] != (pattern(logical_offset + offset + i) ^ mask)) {
                    fprintf(stderr, "payload mismatch at byte %zu\n", logical_offset + offset + i);
                    break;
                }
            }
            return false;
        }
        offset += length;
    }
    return true;
}

bool roce_lab_verify(const uint8_t *buffer, size_t size)
{
    return roce_lab_verify_range(buffer, size, 0, true);
}

uint64_t roce_now_ns(void)
{
    struct timespec timestamp;
    clock_gettime(CLOCK_MONOTONIC, &timestamp);
    return (uint64_t)timestamp.tv_sec * UINT64_C(1000000000) + (uint64_t)timestamp.tv_nsec;
}
