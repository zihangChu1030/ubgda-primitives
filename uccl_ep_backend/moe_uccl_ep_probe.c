/* SPDX-License-Identifier: MIT
 * Two-node MoE dispatch/combine smoke probe for the UCCL-EP UBGDA backend.
 * Target validation is required; this program does not claim hardware pass by
 * itself. It reuses the verified bound-simplex perftest/UDMA host bring-up and
 * executes the backend adapter operations inside a GPU kernel:
 *   phase=dispatch: tokens -> remote expert slots, then per-expert FAA count;
 *   phase=combine : expert outputs -> remote token slots, then one FAA count.
 * Receiver host polls the remote counters before comparing the full window.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "urma_api.h"
#include "urma_opcode.h"
#include "perftest_parameters.h"
#include "perftest_resources.h"
#include "gpu_queue_api.h"
#include "ubgda_uccl_ep_device.h"
#include "ubgda_moe_backend_api.h"

#define GUARD UBGDA_MOE_GUARD
#define TIMEOUT_MS 5000u

static const struct ubgda_moe_backend_api *backend;
static void *backend_lib;
static void *backend_handle;
static struct gpuq_response objects[UBGDA_MOE_QUEUES];
static urma_token_id_t *payload_token;
static urma_target_seg_t *payload_seg;
static uint64_t payload_va;
static unsigned depth = 1024u;
static uint32_t window_bytes = 4096u;
static uint32_t poll_limit = UBGDA_EP_DEFAULT_POLL_LIMIT;
static struct ubgda_moe_layout layout;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int send_all(int fd, const void *v, size_t size)
{
    const unsigned char *p = v;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *v, size_t size)
{
    unsigned char *p = v;
    while (size) {
        ssize_t n = recv(fd, p, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int agree(int fd, unsigned phase, unsigned mode, int status)
{
    uint32_t a[4] = {htonl(GPUQ_ABI), htonl(phase), htonl(mode),
                     htonl((unsigned)status)};
    uint32_t b[4];
    if (send_all(fd, a, sizeof(a)) || recv_all(fd, b, sizeof(b))) {
        fprintf(stderr, "UBGDA_MOE_CONTROL_ERROR phase=%u errno=%d\n", phase,
                errno);
        return 2;
    }
    if (ntohl(b[0]) != GPUQ_ABI || ntohl(b[1]) != phase ||
        ntohl(b[2]) != mode) {
        fprintf(stderr, "UBGDA_MOE_PEER_MISMATCH phase=%u\n", phase);
        return 2;
    }
    unsigned other = ntohl(b[3]);
    if (status || other) {
        fprintf(stderr, "UBGDA_MOE_PHASE_STOP phase=%u local=%d peer=%u\n",
                phase, status, other);
        return status ? status : (int)other;
    }
    return 0;
}

static unsigned get_env(const char *name, unsigned fallback, unsigned lo,
                        unsigned hi)
{
    const char *s = getenv(name);
    char *end = NULL;
    if (!s || !*s) return fallback;
    errno = 0;
    unsigned long n = strtoul(s, &end, 0);
    if (errno || !*s || *end || n < lo || n > hi) {
        fprintf(stderr, "Invalid %s: range %u..%u\n", name, lo, hi);
        exit(2);
    }
    return (unsigned)n;
}

static int ctl(urma_context_t *ctx, struct gpuq_request *r,
               struct gpuq_response *o)
{
    r->abi = GPUQ_ABI;
    urma_user_ctl_in_t in = {.addr = (uintptr_t)r, .len = sizeof(*r),
                             .opcode = GPUQ_CTL};
    urma_user_ctl_out_t out = {.addr = (uintptr_t)o, .len = sizeof(*o)};
    memset(o, 0, sizeof(*o));
    int rc = urma_user_ctl(ctx, &in, &out);
    fprintf(stderr, "UBGDA_MOE_CTL action=%u rc=%d abi=%08x\n", r->action, rc,
            o->abi);
    return rc || o->abi != GPUQ_ABI;
}

static struct gpuq_request request_q(unsigned q, unsigned action)
{
    struct gpuq_request r = {.abi = GPUQ_ABI,
                             .action = action,
                             .jfs = objects[q].jfs,
                             .jfc = objects[q].jfc};
    return r;
}

static void make_wr(perftest_context_t *ctx, unsigned size,
                    urma_jfs_wr_t *wr, urma_sge_t *src, urma_sge_t *dst)
{
    memset(wr, 0, sizeof(*wr));
    memset(src, 0, sizeof(*src));
    memset(dst, 0, sizeof(*dst));
    src->addr = payload_va + GUARD;
    src->len = size;
    src->tseg = payload_seg;
    dst->addr = ctx->remote_seg[0].ubva.va + GUARD;
    dst->len = size;
    dst->tseg = ctx->import_tseg[0];
    wr->opcode = URMA_OPC_WRITE;
    wr->flag.bs.complete_enable = 1;
    wr->rw.src.sge = src;
    wr->rw.src.num_sge = 1;
    wr->rw.dst.sge = dst;
    wr->rw.dst.num_sge = 1;
    wr->tjetty = ctx->import_tjfr[0];
}

static int golden(perftest_context_t *ctx, unsigned size,
                  uint32_t words[16])
{
    urma_jfs_wr_t wr;
    urma_sge_t src, dst;
    make_wr(ctx, size, &wr, &src, &dst);
    struct gpuq_request r = request_q(0, GPUQ_GOLDEN);
    struct gpuq_response o;
    r.wr = (uintptr_t)&wr;
    r.pi = 0;
    if (ctl(ctx->urma_ctx, &r, &o)) return 1;
    memcpy(words, o.golden, 64);
    return 0;
}

static void make_faa_wr(perftest_context_t *ctx, unsigned size,
                        uint64_t operand, urma_jfs_wr_t *wr,
                        urma_sge_t *local, urma_sge_t *remote)
{
    memset(wr, 0, sizeof(*wr));
    memset(local, 0, sizeof(*local));
    memset(remote, 0, sizeof(*remote));
    local->addr = payload_va + GUARD;
    local->len = size;
    local->tseg = payload_seg;
    remote->addr = ctx->remote_seg[0].ubva.va + GUARD;
    remote->len = size;
    remote->tseg = ctx->import_tseg[0];
    wr->opcode = URMA_OPC_FADD;
    wr->flag.bs.complete_enable = 1;
    wr->faa.src = local;
    wr->faa.dst = remote;
    wr->faa.operand = operand;
    wr->tjetty = ctx->import_tjfr[0];
}

static int golden_faa(perftest_context_t *ctx, unsigned size,
                      uint32_t words[32])
{
    urma_jfs_wr_t wr;
    urma_sge_t local, remote;
    make_faa_wr(ctx, size, 0, &wr, &local, &remote);
    struct gpuq_request r = request_q(1, GPUQ_GOLDEN);
    struct gpuq_response o;
    r.wr = (uintptr_t)&wr;
    r.pi = 0;
    if (ctl(ctx->urma_ctx, &r, &o)) return 1;
    if (o.golden_wqe_bb != 2u) {
        fprintf(stderr, "UBGDA_MOE_FAA_WQEBB got=%u want=2\n",
                o.golden_wqe_bb);
        return 1;
    }
    memcpy(words, o.golden, 128);
    return 0;
}

static void params_from_golden(struct gpuq_wire_params *p,
                               const uint32_t w[16], unsigned size)
{
    memset(p, 0, sizeof(*p));
    p->flags = (w[0] >> 16) & 127u;
    p->token_en = (w[0] >> 28) & 1u;
    p->remote_type = (w[0] >> 29) & 3u;
    p->target_hint = w[1] & 255u;
    p->tp_id = w[2] & 0xffffffu;
    p->segment_id = w[3] & 0xfffffu;
    memcpy(p->eid, w + 4, 16);
    p->token = w[8];
    p->src = (uint64_t)w[14] | ((uint64_t)w[15] << 32);
    p->dst = (uint64_t)w[10] | ((uint64_t)w[11] << 32);
    p->length = size;
    p->stride = 0;
}

static int create_gpu_queues(perftest_context_t *ctx,
                             const perftest_config_t *cfg)
{
    struct gpuq_request q = request_q(0, GPUQ_QUERY);
    struct gpuq_response response;
    if (ctl(ctx->urma_ctx, &q, &response)) {
        fprintf(stderr, "UBGDA_MOE_BLOCKED_ABI: patched provider + driver needed\n");
        return 2;
    }
    const char *path = getenv("GPUP_BACKEND");
    if (!path || !*path) path = "./libubgda_moe_backend.so";
    backend_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!backend_lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 2;
    }
    ubgda_moe_get_api_fn get =
        (ubgda_moe_get_api_fn)dlsym(backend_lib, "ubgda_moe_get_backend");
    if (!get || !(backend = get()) || backend->abi != UBGDA_MOE_BACKEND_ABI) {
        fprintf(stderr, "UBGDA_MOE_BAD_BACKEND\n");
        return 2;
    }
    uint64_t sq[UBGDA_MOE_QUEUES] = {0}, cq[UBGDA_MOE_QUEUES] = {0};
    backend_handle = NULL;
    if (backend->open(cfg->gpu_dev_id, depth, &backend_handle, sq, cq,
                      &payload_va)) {
        fprintf(stderr, "UBGDA_MOE_BACKEND_OPEN_FAILED\n");
        return 2;
    }
    for (unsigned i = 0; i < UBGDA_MOE_QUEUES; ++i) {
        q = request_q(i, GPUQ_CREATE);
        q.sq_va = sq[i];
        q.cq_va = cq[i];
        q.depth = depth;
        if (ctl(ctx->urma_ctx, &q, &objects[i])) {
            fprintf(stderr, "UBGDA_MOE_QUEUE_CREATE_FAILED q=%u\n", i);
            return 2;
        }
        if (!objects[i].jfs || !objects[i].jfc ||
            objects[i].depth != depth || !objects[i].cpu_db ||
            !objects[i].db_map_base || objects[i].db_map_bytes < 4u ||
            objects[i].cpu_db < objects[i].db_map_base ||
            objects[i].cpu_db - objects[i].db_map_base >
                objects[i].db_map_bytes - 4u) {
            fprintf(stderr, "UBGDA_MOE_BAD_QUEUE_RESULT q=%u\n", i);
            return 2;
        }
        q = request_q(i, GPUQ_RECONCILE);
        q.pi = 0;
        if (ctl(ctx->urma_ctx, &q, &response)) {
            fprintf(stderr, "UBGDA_MOE_RECONCILE_FAILED q=%u\n", i);
            return 2;
        }
    }
    payload_token = urma_alloc_token_id(ctx->urma_ctx);
    if (!payload_token) return 2;
    urma_seg_cfg_t seg_cfg = {0};
    seg_cfg.va = payload_va;
    seg_cfg.len = 65536u;
    seg_cfg.token_id = payload_token;
    seg_cfg.token_value.token = 0xABCDEF;
    seg_cfg.flag.bs.access =
        URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;
    seg_cfg.flag.bs.token_policy = cfg->token_policy;
    seg_cfg.flag.bs.cacheable = URMA_NON_CACHEABLE;
    seg_cfg.flag.bs.token_id_valid = URMA_TOKEN_ID_VALID;
    seg_cfg.is_gpu_seg = 1;
    payload_seg = urma_register_seg(ctx->urma_ctx, &seg_cfg);
    if (!payload_seg) {
        fprintf(stderr, "UBGDA_MOE_BLOCKED_GDR\n");
        return 2;
    }
    for (unsigned i = 0; i < UBGDA_MOE_QUEUES; ++i) {
        uint64_t gpu_db = 0;
        uint32_t db_offset =
            (uint32_t)(objects[i].cpu_db - objects[i].db_map_base);
        if (backend->attach_db_q(backend_handle, i,
                                 (void *)(uintptr_t)objects[i].db_map_base,
                                 objects[i].db_map_bytes, db_offset, &gpu_db)) {
            fprintf(stderr, "UBGDA_MOE_BLOCKED_DB_IMPORT q=%u\n", i);
            return 2;
        }
        fprintf(stderr, "UBGDA_MOE_DB_READY q=%u gpu_db=0x%" PRIx64 "\n", i,
                gpu_db);
    }
    uint32_t put_words[16] = {0}, faa_words[32] = {0};
    if (golden(ctx, 64, put_words) || golden_faa(ctx, 8, faa_words)) return 2;
    struct gpuq_wire_params base_put, base_faa;
    params_from_golden(&base_put, put_words, 64);
    params_from_golden(&base_faa, faa_words, 8);
    uint32_t jfs_ids[UBGDA_MOE_QUEUES] = {objects[0].jfs_id,
                                          objects[1].jfs_id};
    if (backend->configure(backend_handle, &base_put, &base_faa, window_bytes,
                           layout.scratch_offset, jfs_ids)) {
        fprintf(stderr, "UBGDA_MOE_BACKEND_CONFIGURE_FAILED\n");
        return 2;
    }
    fprintf(stderr,
            "UBGDA_MOE_READY depth=%u window=%u jfs0=%u jfs1=%u phase=%u "
            "tokens=%u topk=%u experts=%u hidden=%u msg=%u\n",
            depth, window_bytes, jfs_ids[0], jfs_ids[1], layout.phase,
            layout.num_tokens, layout.topk, layout.num_experts,
            layout.hidden_bytes, layout.msg_bytes);
    return 0;
}

static int destroy_gpu_queues(urma_context_t *ctx)
{
    int rc = 0;
    for (unsigned i = 0; i < UBGDA_MOE_QUEUES; ++i) {
        if (!objects[i].jfs && !objects[i].jfc) continue;
        struct gpuq_request r = request_q(i, GPUQ_DESTROY);
        struct gpuq_response o;
        if (ctl(ctx, &r, &o)) rc = 1;
        memset(&objects[i], 0, sizeof(objects[i]));
    }
    return rc;
}

static void receiver_init(perftest_context_t *ctx)
{
    uint8_t *p = (uint8_t *)ctx->local_buf[0];
    memset(p, 0xcc, GUARD + window_bytes + GUARD);
    memset(p + GUARD, 0xa5, window_bytes);
    memset(p + GUARD + layout.counters_offset, 0, layout.counters_bytes);
    __sync_synchronize();
}

static void expected_counts(uint64_t *counts)
{
    memset(counts, 0, sizeof(uint64_t) * layout.counters_count);
    if (layout.phase == UBGDA_MOE_DISPATCH) {
        for (uint32_t t = 0; t < layout.num_tokens; ++t)
            for (uint32_t k = 0; k < layout.topk; ++k)
                counts[ubgda_moe_expert_for_token(
                    t, k, layout.topk, layout.num_experts)]++;
    } else {
        counts[0] = layout.num_tokens;
    }
}

static int wait_expected_counts(perftest_context_t *ctx)
{
    uint64_t want[UBGDA_MOE_MAX_EXPERTS];
    expected_counts(want);
    volatile uint64_t *ptr =
        (volatile uint64_t *)((uint8_t *)ctx->local_buf[0] + GUARD +
                              layout.counters_offset);
    uint64_t end = now_ms() + TIMEOUT_MS;
    while (true) {
        int done = 1;
        for (uint32_t e = 0; e < layout.counters_count; ++e) {
            if (ptr[e] != want[e]) {
                done = 0;
                break;
            }
        }
        if (done) {
            __sync_synchronize();
            return 0;
        }
        if (now_ms() >= end) {
            fprintf(stderr, "UBGDA_MOE_SIGNAL_TIMEOUT counts:");
            for (uint32_t e = 0; e < layout.counters_count; ++e)
                fprintf(stderr, " e%u got=%" PRIu64 " want=%" PRIu64, e,
                        (uint64_t)ptr[e], want[e]);
            fprintf(stderr, "\n");
            return 1;
        }
        usleep(1000);
    }
}

static int verify_window(perftest_context_t *ctx)
{
    size_t total = GUARD + window_bytes + GUARD;
    uint8_t *expected = (uint8_t *)malloc(total);
    if (!expected) return 1;
    memset(expected, 0xcc, total);
    uint8_t *win = expected + GUARD;
    memset(win, 0xa5, window_bytes);
    memset(win + layout.counters_offset, 0, layout.counters_bytes);
    uint64_t want_counts[UBGDA_MOE_MAX_EXPERTS];
    expected_counts(want_counts);
    for (uint32_t e = 0; e < layout.counters_count; ++e)
        memcpy(win + layout.counters_offset + e * 8u, &want_counts[e], 8u);
    if (layout.phase == UBGDA_MOE_DISPATCH) {
        uint32_t next_slot[UBGDA_MOE_MAX_EXPERTS];
        memset(next_slot, 0, sizeof(next_slot));
        for (uint32_t t = 0; t < layout.num_tokens; ++t) {
            for (uint32_t k = 0; k < layout.topk; ++k) {
                uint32_t e = ubgda_moe_expert_for_token(
                    t, k, layout.topk, layout.num_experts);
                uint32_t slot = next_slot[e]++;
                uint8_t *dst =
                    win + layout.slots_offset +
                    ((size_t)e * layout.max_tokens_per_expert + slot) *
                        layout.msg_bytes;
                ubgda_moe_fill_message(dst, layout.phase, t, e, k,
                                       layout.hidden_bytes, layout.msg_bytes);
            }
        }
    } else {
        for (uint32_t t = 0; t < layout.num_tokens; ++t) {
            uint8_t *dst = win + layout.slots_offset +
                           (size_t)t * layout.msg_bytes;
            ubgda_moe_fill_message(dst, layout.phase, t, 0u, 0u,
                                   layout.hidden_bytes, layout.msg_bytes);
        }
    }
    int rc = 0;
    const uint8_t *actual = (const uint8_t *)ctx->local_buf[0];
    if (memcmp(actual, expected, total)) {
        for (size_t i = 0; i < total; ++i) {
            if (actual[i] != expected[i]) {
                fprintf(stderr,
                        "UBGDA_MOE_DATA_MISMATCH offset=%zu (%s+%zu) "
                        "got=%02x want=%02x\n",
                        i,
                        i < GUARD ? "guard"
                                  : (i < GUARD + window_bytes ? "window"
                                                              : "tailguard"),
                        i >= GUARD ? (i - GUARD) : i, actual[i],
                        expected[i]);
                break;
            }
        }
        rc = 1;
    }
    free(expected);
    __sync_synchronize();
    return rc;
}

static int verify_sender_states(perftest_context_t *ctx,
                                struct gpuq_state states[UBGDA_MOE_QUEUES])
{
    int rc = 0;
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        fprintf(stderr,
                "UBGDA_MOE_STATE q=%u pi=%u sq_ci=%u cq_ci=%u wqe_bb=%u "
                "error=%u op_status=%u\n",
                q, states[q].pi, states[q].sq_ci, states[q].cq_ci,
                states[q].wqe_bb, states[q].error, states[q].op_status);
        if (states[q].error || states[q].sq_ci != states[q].pi ||
            states[q].op_status != UBGDA_EP_STATUS_DONE) {
            rc = 1;
        }
        if (states[q].last_cqe[0] || states[q].last_cqe[1] ||
            states[q].last_cqe[2]) {
            /* only diagnostic; status check above is authoritative */
        }
    }
    if (rc) return 1;
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        struct gpuq_request r = request_q(q, GPUQ_RECONCILE);
        struct gpuq_response o;
        r.pi = states[q].pi;
        if (ctl(ctx->urma_ctx, &r, &o)) return 1;
        r = request_q(q, GPUQ_ACK);
        r.pi = states[q].pi;
        r.ci = states[q].cq_ci;
        if (ctl(ctx->urma_ctx, &r, &o)) return 1;
    }
    return 0;
}

static int experiment(perftest_context_t *ctx, perftest_config_t *cfg,
                      bool create_only)
{
    bool sender = cfg->comm.server_ip != NULL;
    int fd = cfg->comm.sock_fd[0];
    int rc = 0;
    uint32_t local[7] = {htonl(layout.phase), htonl(layout.num_tokens),
                         htonl(layout.topk), htonl(layout.num_experts),
                         htonl(layout.hidden_bytes),
                         htonl(layout.max_tokens_per_expert),
                         htonl(window_bytes)};
    uint32_t remote[7] = {0};
    if (send_all(fd, local, sizeof(local)) || recv_all(fd, remote, sizeof(remote)) ||
        memcmp(local, remote, sizeof(local))) {
        fprintf(stderr, "UBGDA_MOE_CONFIG_MISMATCH\n");
        return 2;
    }
    if (agree(fd, 1, layout.phase, rc)) return 2;
    if (sender) rc = create_gpu_queues(ctx, cfg);
    if (agree(fd, 2, layout.phase, rc)) return 2;
    if (create_only) {
        if (sender)
            puts("PASS_UBGDA_MOE_CREATE: queues, payload segment and GPU DB ready");
        else
            puts("PASS_UBGDA_MOE_CREATE_PEER");
        return 0;
    }
    if (!sender) receiver_init(ctx);
    if (agree(fd, 10, layout.phase, rc)) return 2;
    if (sender) {
        struct gpuq_state states[UBGDA_MOE_QUEUES] = {{0}};
        rc = backend->run_phase(backend_handle, &layout, poll_limit, states);
        if (!rc) rc = verify_sender_states(ctx, states);
    } else {
        rc = wait_expected_counts(ctx);
        if (!rc) rc = verify_window(ctx);
    }
    if (agree(fd, 11, layout.phase, rc)) return 2;
    if (layout.phase == UBGDA_MOE_DISPATCH)
        puts("PASS_UBGDA_MOE_DISPATCH: payload slots, guards and expert counts verified");
    else
        puts("PASS_UBGDA_MOE_COMBINE: payload slots, guards and token count verified");
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc < 3 ||
        (strcmp(argv[1], "create") && strcmp(argv[1], "run"))) {
        fprintf(stderr,
                "Usage: %s create|run write_bw -b -d DEV --eid_idx N -p 0 "
                "-s 1024 [--server IP]\n",
                argv[0]);
        return 2;
    }
    const char *opt = getenv("GPUQ_EXPERIMENTAL");
    if (!opt || strcmp(opt, "1")) {
        fprintf(stderr, "Set GPUQ_EXPERIMENTAL=1 after reading README\n");
        return 2;
    }
    if (!strcmp(argv[1], "run")) {
        opt = getenv("GPUP_ENABLE_MMIO");
        if (!opt || strcmp(opt, "1")) {
            fprintf(stderr, "Set GPUP_ENABLE_MMIO=1 to run MoE GPU phase\n");
            return 2;
        }
    }
#if !defined(__aarch64__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    fprintf(stderr, "Requires little-endian AArch64 target\n");
    return 2;
#endif
    const char *phase_s = getenv("GPUP_MOE_PHASE");
    uint32_t phase = UBGDA_MOE_DISPATCH;
    if (phase_s && *phase_s) {
        if (!strcmp(phase_s, "dispatch")) phase = UBGDA_MOE_DISPATCH;
        else if (!strcmp(phase_s, "combine")) phase = UBGDA_MOE_COMBINE;
        else {
            fprintf(stderr, "GPUP_MOE_PHASE must be dispatch or combine\n");
            return 2;
        }
    }
    depth = get_env("GPUQ_DEPTH", 1024u, 1024u, UBGDA_EP_MAX_DEPTH);
    if (depth & (depth - 1u)) return 2;
    window_bytes = get_env("GPUP_MOE_WINDOW", 4096u, 256u, 65536u - 32u);
    uint32_t num_tokens = get_env("GPUP_MOE_TOKENS", 8u, 1u, 256u);
    uint32_t topk = get_env("GPUP_MOE_TOPK", 2u, 1u, 16u);
    uint32_t num_experts = get_env("GPUP_MOE_EXPERTS", 4u, 1u,
                                   UBGDA_MOE_MAX_EXPERTS);
    uint32_t hidden_bytes =
        get_env("GPUP_MOE_HIDDEN_BYTES", 64u, 1u, 4096u);
    uint32_t max_tokens_per_expert =
        get_env("GPUP_MOE_MAX_TOKENS_PER_EXPERT", 4u, 1u, 256u);
    poll_limit =
        get_env("GPUP_MOE_POLLS", UBGDA_EP_DEFAULT_POLL_LIMIT, 1u, 1000000000u);
    if (phase == UBGDA_MOE_COMBINE) {
        topk = 0u;
        num_experts = 1u;
        max_tokens_per_expert = num_tokens;
    }
    int lrc = ubgda_moe_layout_compute(phase, num_tokens, topk, num_experts,
                                       hidden_bytes, max_tokens_per_expert,
                                       window_bytes, &layout);
    if (lrc) {
        fprintf(stderr,
                "UBGDA_MOE_INVALID_LAYOUT rc=%d phase=%u tokens=%u topk=%u "
                "experts=%u hidden=%u max_expert=%u window=%u\n",
                lrc, phase, num_tokens, topk, num_experts, hidden_bytes,
                max_tokens_per_expert, window_bytes);
        return 2;
    }

    perftest_context_t ctx = {0};
    perftest_config_t cfg = {0};
    bool connected = false, created = false;
    int rc = 0;
    rc = perftest_parse_args(argc - 1, argv + 1, &cfg);
    if (rc) goto out;
    /* The MoE window may be larger than the probe's legacy 1024B limit; both
     * peers derive the same size from GPUP_MOE_WINDOW before exchanging it.
     * Reserve 64B beyond the window so GUARD region is inside the segment. */
    cfg.size = window_bytes + 64u;
    if (check_local_cfg(&cfg)) {
        rc = 2;
        goto out;
    }
    if (cfg.cmd != PERFTEST_WRITE_BW ||
        cfg.jetty_mode != PERFTEST_JETTY_SIMPLEX ||
        cfg.trans_mode != URMA_TM_RM || cfg.jettys != 1 ||
        cfg.pair_num != 1 || cfg.jfs_post_list != 1 || cfg.sge_num != 1 ||
        cfg.wr_split || cfg.warm_up || cfg.bidirection || cfg.use_jfce ||
        cfg.enable_credit || cfg.enable_notify || cfg.enable_imm ||
        cfg.use_flat_api || cfg.use_bonding || cfg.enable_aggr_mode ||
        cfg.enable_async_import || cfg.enable_write_dirty ||
        cfg.enable_user_tp || cfg.all || cfg.gpu_mode != PERFTEST_GPU_MODE_NONE) {
        fprintf(stderr,
                "Use simplex (-b), RM, one queue, no extra perftest modes\n");
        rc = 2;
        goto out;
    }
    if (establish_connection(&cfg)) {
        rc = 2;
        goto out;
    }
    connected = true;
    struct timeval tv = {.tv_sec = 30};
    if (setsockopt(cfg.comm.sock_fd[0], SOL_SOCKET, SO_RCVTIMEO, &tv,
                   sizeof(tv)) ||
        setsockopt(cfg.comm.sock_fd[0], SOL_SOCKET, SO_SNDTIMEO, &tv,
                   sizeof(tv))) {
        rc = 2;
        goto out;
    }
    if (check_remote_cfg(&cfg)) {
        rc = 2;
        goto out;
    }
    rc = create_ctx(&ctx, &cfg);
    if (rc) goto out;
    created = true;
    if ((uint64_t)window_bytes + 2u * GUARD > ctx.buf_size) {
        fprintf(stderr,
                "UBGDA_MOE_BUFFER_TOO_SMALL window=%u guards=%u buf_size=%llu\n",
                window_bytes, 2u * GUARD, (unsigned long long)ctx.buf_size);
        rc = 2;
        goto out;
    }
    fprintf(stderr,
            "UBGDA_MOE role=%s mode=%s phase=%u tokens=%u topk=%u "
            "experts=%u hidden=%u window=%u\n",
            cfg.comm.server_ip ? "sender" : "receiver", argv[1], layout.phase,
            layout.num_tokens, layout.topk, layout.num_experts,
            layout.hidden_bytes, window_bytes);
    rc = experiment(&ctx, &cfg, !strcmp(argv[1], "create"));
out:
    if (created && destroy_gpu_queues(ctx.urma_ctx)) rc = rc ? rc : 1;
    if (payload_seg && urma_unregister_seg(payload_seg)) rc = rc ? rc : 1;
    if (payload_token && urma_free_token_id(payload_token)) rc = rc ? rc : 1;
    if (backend_handle && backend && backend->close(backend_handle))
        rc = rc ? rc : 1;
    if (backend_lib) dlclose(backend_lib);
    if (created) destroy_ctx(&ctx, &cfg);
    if (connected) close_connection(&cfg);
    destroy_cfg(&cfg);
    return rc;
}
