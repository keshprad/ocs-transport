#define _GNU_SOURCE
#include "roce_app_native.h"
#include "roce_native_connection.h"
#include "roce_native_queue.h"

#include <errno.h>
#include <fcntl.h>
#include <infiniband/verbs.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

enum { NATIVE_COMPLETION_BATCH = 32 };

struct native_run {
    struct roce_native_queue_config config;
    struct roce_native_work *memfd_work;
    const struct ibv_mr *second_mr;
    struct roce_region auxiliary;
    uint64_t deadline;
    uint64_t *latency_ns;
    uint32_t post_batch;
    uint32_t capacity;
    int socket;
    bool pipelined;
    _Atomic bool stopped;
};

struct native_qp {
    struct native_run *run;
    const struct roce_native_sq *shared;
    struct roce_app_native_qp resources;
    uint32_t index;
    uint32_t completed;
    int error;
};

int roce_app_destroy_native_qp(struct roce_app_native_qp *resources)
{
    if (!resources)
        return EINVAL;
    if (resources->qp) {
        int error = ibv_destroy_qp(resources->qp);
        if (error)
            return error;
        resources->qp = NULL;
    }
    if (resources->cq) {
        int error = ibv_destroy_cq(resources->cq);
        if (error)
            return error;
        resources->cq = NULL;
    }
    return 0;
}

int roce_app_create_native_qp(struct ibv_pd *pd, uint32_t depth, uint32_t send_sges, bool receiver,
                              struct roce_app_native_qp *resources)
{
    if (!pd || !pd->context || !resources || !depth || depth > ROCE_NATIVE_QUEUE_DEPTH)
        return EINVAL;
    if (resources->qp || resources->cq)
        return EBUSY;
    resources->cq = ibv_create_cq(pd->context, (int)depth, NULL, NULL, 0);
    if (!resources->cq)
        return errno ? errno : EIO;
    struct ibv_qp_init_attr init = {
        .send_cq = resources->cq, .recv_cq = resources->cq, .qp_type = IBV_QPT_RC,
        .cap = { .max_send_wr = depth, .max_send_sge = send_sges },
    };
    resources->qp = ibv_create_qp(pd, &init);
    int error = resources->qp ? roce_native_init_qp(resources->qp, receiver) : (errno ? errno : EIO);
    if (error)
        roce_app_destroy_native_qp(resources);
    return error;
}

static bool valid_native_qp(const struct roce_app_native_qp *resources)
{
    return resources && resources->qp && resources->cq &&
           resources->qp->send_cq == resources->cq && resources->qp->recv_cq == resources->cq;
}

static uint64_t write_id(const struct native_qp *state, uint32_t ordinal)
{
    return (uint64_t)state->resources.qp->qp_num << 32 | (ordinal + 1);
}

static bool post_memfd_batch(struct roce_native_work *work, uint32_t qp, uint32_t first,
                             uint32_t end, uint64_t *start_ns)
{
    const struct roce_native_queue_config *config = &work->config;
    uint64_t offset = ((uint64_t)qp * config->writes + first) * config->write_size;
    for (uint32_t i = first; i < end; ++i, offset += config->write_size) {
        work->qps[qp].entries[i % ROCE_NATIVE_QUEUE_DEPTH] = (struct roce_native_write) {
            .wr_id = i, .local_address = config->local_address + offset,
            .remote_address = config->remote_address + offset, .length = config->write_size,
            .lkey = config->local_lkey, .rkey = config->remote_rkey,
        };
    }
    if (start_ns)
        *start_ns = roce_now_ns();
    return roce_native_publish(work, config, qp, first, end);
}

bool roce_app_refill_batch(struct roce_native_work *work, bool *finished)
{
    *finished = true;
    for (uint32_t qp = 0; qp < work->config.qps; ++qp) {
        struct roce_native_sq *sq = &work->qps[qp];
        uint32_t posted = atomic_load_explicit(&sq->posted, memory_order_relaxed);
        if (posted == work->config.writes)
            continue;
        uint32_t retired = atomic_load_explicit(&sq->retired, memory_order_acquire);
        if (posted > work->config.writes || retired > posted || posted - retired > ROCE_NATIVE_QUEUE_DEPTH)
            return false;
        uint32_t end = retired + ROCE_NATIVE_QUEUE_DEPTH;
        if (end > work->config.writes)
            end = work->config.writes;
        if (posted < end && !post_memfd_batch(work, qp, posted, end, NULL))
            return false;
        if (end < work->config.writes)
            *finished = false;
    }
    return true;
}

static int post_batch(struct native_qp *state, uint32_t first, uint32_t count, uint64_t *start_ns)
{
    if (state->run->memfd_work)
        return post_memfd_batch(state->run->memfd_work, state->index, first, first + count,
                                state->run->latency_ns ? start_ns : NULL) ? 0 : ESHUTDOWN;
    const struct roce_native_queue_config *config = &state->run->config;
    struct ibv_send_wr writes[ROCE_NATIVE_QUEUE_DEPTH];
    struct ibv_sge segments[ROCE_NATIVE_QUEUE_DEPTH][ROCE_NATIVE_MAX_SEND_SGES];
    const bool two_sges = config->version == ROCE_NATIVE_SGE_QUEUE_VERSION;
    uint64_t offset = ((uint64_t)state->index * config->writes + first) * config->write_size;
    for (uint32_t i = 0; i < count; ++i, offset += config->write_size) {
        segments[i][0] = (struct ibv_sge) {
            .addr = config->local_address + offset, .length = config->write_size,
            .lkey = config->local_lkey,
        };
        if (two_sges) {
            uint32_t first_length = roce_app_first_sge_length(config->write_size);
            uint32_t second_length = config->write_size - first_length;
            segments[i][1] = segments[i][0];
            segments[i][1].length = second_length;
            if (state->run->second_mr) {
                const struct ibv_mr *mr = state->run->second_mr;
                segments[i][1].addr = (uintptr_t)mr->addr + offset / config->write_size * second_length;
                segments[i][1].lkey = mr->lkey;
            }
            segments[i][0].addr += second_length;
            segments[i][0].length = first_length;
        }
        bool alternate = state->run->auxiliary.rkey && ((first + i) & 1);
        uint64_t target = alternate ? state->run->auxiliary.address +
            roce_lab_aux_offset(state->index, first + i, config->writes, config->write_size) :
            config->remote_address + offset;
        writes[i] = (struct ibv_send_wr) {
            .wr_id = write_id(state, first + i),
            .next = i + 1 < count ? &writes[i + 1] : NULL,
            .sg_list = segments[i], .num_sge = two_sges ? 2 : 1,
            .opcode = config->flags & ROCE_NATIVE_QUEUE_READ ? IBV_WR_RDMA_READ : IBV_WR_RDMA_WRITE,
            .send_flags = IBV_SEND_SIGNALED,
            .wr.rdma = { .remote_addr = target,
                         .rkey = alternate ? state->run->auxiliary.rkey : config->remote_rkey },
        };
    }
    struct ibv_send_wr *bad = NULL;
    if (state->run->latency_ns)
        *start_ns = roce_now_ns();
    return ibv_post_send(state->resources.qp, writes, &bad);
}

static int wait_for_worker(const struct native_run *run, int timeout_ms)
{
    if (atomic_load_explicit(&run->stopped, memory_order_acquire))
        return ECANCELED;
    if (roce_now_ns() >= run->deadline)
        return ETIMEDOUT;
    struct pollfd peer = { .fd = run->socket, .events = POLLRDHUP };
    int ready = poll(&peer, 1, timeout_ms);
    if (ready > 0)
        return ECONNRESET;
    return ready < 0 && errno != EINTR ? errno : 0;
}

static int reap_completions(const struct native_qp *state, uint32_t posted, uint64_t *completion_ns)
{
    if (state->run->memfd_work) {
        uint32_t retired = atomic_load_explicit(&state->shared->retired, memory_order_acquire);
        if (completion_ns && retired > state->completed)
            *completion_ns = roce_now_ns();
        if (retired > posted || retired < state->completed)
            return -EPROTO;
        for (uint32_t i = state->completed; i < retired; ++i)
            if (state->shared->status[i % ROCE_NATIVE_QUEUE_DEPTH] != ROCE_NATIVE_WC_SUCCESS)
                return -EIO;
        return (int)(retired - state->completed);
    }
    struct ibv_wc completions[NATIVE_COMPLETION_BATCH];
    int count = ibv_poll_cq(state->resources.cq, NATIVE_COMPLETION_BATCH, completions);
    if (completion_ns && count > 0)
        *completion_ns = roce_now_ns();
    if (count < 0)
        return -EIO;
    if ((uint32_t)count > posted - state->completed || count > NATIVE_COMPLETION_BATCH)
        return -EPROTO;
    for (int i = 0; i < count; ++i) {
        const struct ibv_wc *wc = &completions[i];
        if (wc->status != IBV_WC_SUCCESS)
            return -EIO;
        enum ibv_wc_opcode opcode = state->run->config.flags & ROCE_NATIVE_QUEUE_READ ?
            IBV_WC_RDMA_READ : IBV_WC_RDMA_WRITE;
        if (wc->opcode != opcode || wc->qp_num != state->resources.qp->qp_num ||
            wc->wr_id != write_id(state, state->completed + (uint32_t)i))
            return -EPROTO;
    }
    return count;
}

static int poll_completions(struct native_qp *state, uint32_t posted, bool drain, uint64_t start_ns)
{
    uint32_t target = drain ? posted : state->completed + 1;
    int wait_error = 0;
    uint32_t empty_polls = 0;
    while (state->completed < target) {
        uint64_t completion_ns = 0;
        int count = reap_completions(state, posted, start_ns ? &completion_ns : NULL);
        if (count < 0)
            return -count;
        if (!count) {
            if (wait_error)
                return wait_error;
            /* In latency mode the CQ has a dedicated polling CPU. */
            if (!start_ns || ++empty_polls % 256 == 0)
                wait_error = wait_for_worker(state->run, start_ns ? 0 : 1);
            /* The peer may have published completions before closing its socket. */
            continue;
        }
        if (completion_ns)
            for (int i = 0; i < count; ++i)
                state->run->latency_ns[state->completed + (uint32_t)i] = completion_ns - start_ns;
        state->completed += (uint32_t)count;
    }
    return 0;
}

static int produce_batches(struct native_qp *state)
{
    struct native_run *run = state->run;
    uint32_t writes = run->config.writes;
    for (uint32_t posted = 0; posted < writes;) {
        if (atomic_load_explicit(&run->stopped, memory_order_acquire))
            return ECANCELED;
        uint32_t count = writes - posted;
        if (count > run->post_batch)
            count = run->post_batch;
        int error;
        if (run->pipelined) {
            if (posted - state->completed == run->capacity) {
                error = poll_completions(state, posted, false, 0);
                if (error)
                    return error;
            }
            /* Refill as credits arrive so the PMD can keep processing TX. */
            uint32_t available = run->capacity - (posted - state->completed);
            if (count > available)
                count = available;
        }
        uint64_t start_ns = 0;
        error = post_batch(state, posted, count, &start_ns);
        if (error)
            return error;
        posted += count;
        if (!run->pipelined) {
            error = poll_completions(state, posted, true, start_ns);
            if (error)
                return error;
        }
    }
    return 0;
}

static void *produce_native(void *opaque)
{
    struct native_qp *state = opaque;
    state->error = produce_batches(state);
    if (state->error)
        atomic_store_explicit(&state->run->stopped, true, memory_order_release);
    return NULL;
}

static int submit_writes(struct native_run *run, struct native_qp *queues)
{
    pthread_t threads[ROCE_LAB_MAX_QPS];
    uint32_t created = 0;
    int error = 0;
    for (; created < run->config.qps; ++created) {
        error = pthread_create(&threads[created], NULL, produce_native, &queues[created]);
        if (error) {
            atomic_store_explicit(&run->stopped, true, memory_order_release);
            break;
        }
    }
    for (uint32_t i = 0; i < created; ++i) {
        pthread_join(threads[i], NULL);
        if (!error && queues[i].error != ECANCELED)
            error = queues[i].error;
    }
    if (!error && atomic_load_explicit(&run->stopped, memory_order_acquire))
        error = ECANCELED;
    return error;
}

static int finish_writes(struct native_run *run, struct native_qp *queues)
{
    if (roce_lab_receive(run->socket, 'C', false) != 1)
        return EPROTO;
    for (uint32_t i = 0; i < run->config.qps; ++i) {
        int error = poll_completions(&queues[i], run->config.writes, true, 0);
        if (error)
            return error;
        int count = reap_completions(&queues[i], run->config.writes, NULL);
        if (count)
            return count < 0 ? -count : EPROTO;
    }
    return 0;
}

static void abort_native_qp(struct native_qp *state, uint64_t deadline)
{
    if (!state->resources.qp)
        return;
    struct ibv_qp_attr attr = { .qp_state = IBV_QPS_ERR };
    ibv_modify_qp(state->resources.qp, &attr, IBV_QP_STATE);
    uint32_t posted = roce_native_posted_count(atomic_load_explicit(&state->shared->posted, memory_order_acquire));
    uint32_t admitted = atomic_load_explicit(&state->shared->admitted, memory_order_acquire);
    uint32_t owned = admitted & ROCE_NATIVE_ADMISSION_STOPPED ? admitted & ~ROCE_NATIVE_ADMISSION_STOPPED : posted;
    while (posted && roce_now_ns() < deadline) {
        uint32_t retired = atomic_load_explicit(&state->shared->retired, memory_order_acquire);
        struct ibv_wc discarded[NATIVE_COMPLETION_BATCH];
        int completed = ibv_poll_cq(state->resources.cq, NATIVE_COMPLETION_BATCH, discarded);
        if (completed < 0 || (!completed && retired >= owned))
            break;
        if (!completed)
            usleep(1000);
    }
}

static int release_queues(struct native_qp *queues, uint32_t count, bool aborting)
{
    uint64_t deadline = roce_now_ns() + UINT64_C(1000000000);
    int first_error = 0;
    while (count) {
        struct native_qp *state = &queues[--count];
        if (aborting)
            abort_native_qp(state, deadline);
        int error = roce_app_destroy_native_qp(&state->resources);
        if (!first_error && error)
            first_error = error;
    }
    return first_error;
}

bool roce_app_run_native(struct ibv_pd *pd, const struct ibv_mr *second_mr, const uint8_t *target_record,
                         int queue_fd, int app_socket, uint32_t post_batch, bool scatter_gather,
                         bool session_bulk, int (*submitted)(void *), void *context,
                         struct roce_app_native_qp *early_qp)
{
    bool memfd = pd == NULL;
    if ((memfd && (early_qp || target_record || second_mr)) || (!memfd && !pd->context)) {
        shutdown(app_socket, SHUT_RDWR);
        errno = EINVAL;
        return false;
    }
    struct native_run run = { .socket = app_socket, .post_batch = post_batch, .second_mr = second_mr,
                              .pipelined = scatter_gather && (post_batch > 1 || (memfd && !session_bulk)) };
    atomic_init(&run.stopped, false);
    const struct roce_native_work *work = roce_native_map_work(queue_fd, false, memfd, &run.config);
    if (work == MAP_FAILED) {
        int error = errno;
        shutdown(app_socket, SHUT_RDWR);
        errno = error;
        return false;
    }

    struct native_qp queues[ROCE_LAB_MAX_QPS] = {0};
    if (memfd)
        run.memfd_work = (struct roce_native_work *)work;
    run.capacity = roce_native_queue_capacity(run.config.writes);
    int error = 0;
    if (target_record) {
        struct roce_lab_offer offer = { .region.rkey = run.config.remote_rkey };
        const struct roce_lab_options options = {
            .size = run.config.write_size, .writes = run.config.writes, .qps = run.config.qps,
        };
        if (roce_lab_decode_auxiliary(target_record, &offer, &options))
            run.auxiliary = offer.auxiliary;
        else
            error = EPROTO;
    }
    if (error || !post_batch || post_batch > run.capacity ||
        session_bulk != !!(run.config.flags & ROCE_NATIVE_QUEUE_SESSION) ||
        !!second_mr != !!(run.config.flags & ROCE_NATIVE_QUEUE_MULTI_MR) ||
        !!target_record != !!(run.config.flags & ROCE_NATIVE_QUEUE_REMOTE_MRS) ||
        (second_mr && second_mr->pd != pd)) {
        error = EPROTO;
    } else if (memfd) {
        for (uint32_t i = 0; i < run.config.qps; ++i)
            queues[i] = (struct native_qp){.run = &run, .shared = &work->qps[i], .index = i};
    } else if (early_qp) {
        uint32_t need = run.pipelined ? run.capacity : post_batch;
        if (run.config.qps != 1 || !valid_native_qp(early_qp) || early_qp->qp->pd != pd ||
            early_qp->qp->state != IBV_QPS_RTS || early_qp->qp->qp_num != run.config.local_qpn ||
            early_qp->cq->cqe < (int)need) {
            error = EPROTO;
        } else {
            queues[0] = (struct native_qp) { .run = &run, .shared = &work->qps[0], .resources = *early_qp };
            struct ibv_qp_attr attr;
            struct ibv_qp_init_attr init;
            error = ibv_query_qp(early_qp->qp, &attr, IBV_QP_CAP, &init);
            if (!error && (init.cap.max_send_wr < need ||
                init.cap.max_send_sge < roce_native_send_sges(run.config.version)))
                error = EINVAL;
        }
    } else {
        error = roce_native_bind_work(pd->context, queue_fd);
        for (uint32_t i = 0; !error && i < run.config.qps; ++i) {
            queues[i] = (struct native_qp) { .run = &run, .shared = &work->qps[i], .index = i };
            error = roce_app_create_native_qp(pd, run.capacity, roce_native_send_sges(run.config.version),
                                              false, &queues[i].resources);
            if (!error)
                error = roce_native_connect_qp(queues[i].resources.qp, &run.config, i);
        }
    }
    bool read = run.config.flags & ROCE_NATIVE_QUEUE_READ;
    const char *latency = secure_getenv(read ?
        (memfd ? "ROCE_DPDK_MEMFD_READ_LATENCY" : "ROCE_DPDK_APP_READ_LATENCY") :
        (memfd ? "ROCE_DPDK_MEMFD_WRITE_LATENCY" : "ROCE_DPDK_APP_WRITE_LATENCY"));
    if (!error && latency && !strcmp(latency, "1")) {
        if (post_batch != 1 || run.config.qps != 1 || (memfd && run.config.local_lkey)) {
            error = EINVAL;
        } else {
            run.pipelined = false;
            run.latency_ns = calloc(run.config.writes, sizeof(*run.latency_ns));
            if (!run.latency_ns)
                error = ENOMEM;
        }
    }
    run.deadline = roce_now_ns() + ROCE_LAB_TIMEOUT * UINT64_C(1000000000);
    if (!error)
        error = submit_writes(&run, queues);
    if (!error && session_bulk && !roce_lab_send(app_socket, 'D'))
        error = errno ? errno : EIO;
    if (!error && submitted) {
        /* rdma_disconnect moves a CM-owned QP to ERR. Drain every WRITE first. */
        for (uint32_t i = 0; !error && i < run.config.qps; ++i)
            error = poll_completions(&queues[i], run.config.writes, true, 0);
        if (!error)
            error = submitted(context);
    }
    if (!error)
        error = finish_writes(&run, queues);
    if (error)
        shutdown(app_socket, SHUT_RDWR);

    int cleanup = 0;
    if (!early_qp)
        cleanup = release_queues(queues, run.config.qps, error != 0);
    else if (error)
        abort_native_qp(&queues[0], roce_now_ns() + UINT64_C(1000000000));
    if (munmap((void *)work, roce_native_work_size(run.config.version)) && !cleanup)
        cleanup = errno;
    if (error || cleanup) {
        free(run.latency_ns);
        if (!error)
            shutdown(app_socket, SHUT_RDWR);
        errno = error ? error : cleanup;
        return false;
    }
    if (run.latency_ns)
        for (uint32_t i = 0; i < run.config.writes; ++i)
            printf("%s_LATENCY sequence=%u bytes=%u elapsed_ns=%" PRIu64 "\n",
                   read ? "READ" : "WRITE", i + 1, run.config.write_size, run.latency_ns[i]);
    free(run.latency_ns);
    printf("Application observed %u %s completions per QP%s\n", run.config.writes, read ? "READ" : "WRITE",
           memfd ? "" : " via libibverbs");
    if (scatter_gather && post_batch == 1 && (!memfd || session_bulk))
        printf("APP_SERIAL_COMPLETIONS writes_per_qp=%u\n", run.config.writes);
    return true;
}
