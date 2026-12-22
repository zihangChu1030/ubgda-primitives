/* SPDX-License-Identifier: MIT
 * Single-producer GPU WRITE + GPU MMIO probe, including multi-queue flush.
 * Target hardware is unverified.
 */
#include <cuda_runtime.h>
#include <mcr/mc_runtime.h>
#include <mcr/mc_runtime_api.h>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <unistd.h>
#include "gpu_put_backend_api.h"
#include "gpu_put_device.cuh"

static constexpr uint32_t kPayloadBytes = 65536;
struct backend {
    void *sq_raw, *payload_raw;
    uint32_t *sq[GPUP_MAX_QUEUES];
    uint32_t *cq[GPUP_MAX_QUEUES];
    uint8_t *payload;
    gpuq_state *states;
    volatile uint32_t *gpu_db[GPUP_MAX_QUEUES];
    void *host_mapping[GPUP_MAX_QUEUES];
    void *host_device_base[GPUP_MAX_QUEUES];
    uint32_t host_mapping_bytes[GPUP_MAX_QUEUES];
    unsigned mapping_count;
    unsigned depth, queues;
    mcStream_t stream;
    bool stream_ready, inflight, failed;
};

struct gpup_multi_queues {
    uint32_t *sq[GPUP_MAX_QUEUES];
    const uint32_t *cq[GPUP_MAX_QUEUES];
    gpuq_state *states[GPUP_MAX_QUEUES];
    volatile uint32_t *db[GPUP_MAX_QUEUES];
    uint32_t jfs[GPUP_MAX_QUEUES];
    uint32_t count;
    uint32_t depth;
};

static uint64_t now_ms()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + t.tv_nsec / 1000000u;
}

static int check(mcError_t e, const char *name)
{
    if (e == mcSuccess) return 0;
    fprintf(stderr, "GPUP_API_ERROR api=%s code=%d text=%s\n",
            name, (int)e, mcGetErrorString(e));
    return 1;
}

static int wait_kernel(backend *b)
{
    b->inflight = true;
    uint64_t end = now_ms() + 5000u;
    do {
        mcError_t e = mcStreamQuery(b->stream);
        if (e == mcSuccess) { b->inflight = false; return 0; }
        if (e != mcErrorNotReady) {
            b->failed = true;
            return check(e, "mcStreamQuery");
        }
        usleep(1000);
    } while (now_ms() < end);
    b->failed = true;
    fprintf(stderr, "GPUP_KERNEL_TIMEOUT: MMIO outcome unknown; retain all mappings\n");
    return 1;
}

__global__ static void fill_kernel(uint8_t *payload, uint32_t bytes)
{
    uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < bytes) payload[i] = gpup_pattern(i);
    __threadfence_system();
}

__global__ static void put_kernel(uint32_t *sq, gpuq_state *s,
                                  volatile uint32_t *db, gpup_request request,
                                  uint32_t depth)
{
    if (blockIdx.x || threadIdx.x) return;
    gpup_device_ctx ctx = {sq, s, db, depth};
    gpup_put_one(&ctx, &request);
}

__global__ static void quiet_kernel(uint32_t *sq, gpuq_state *s,
                                    volatile uint32_t *db, const uint32_t *cq,
                                    uint32_t depth, uint32_t jfs,
                                    gpup_request request, uint32_t batch,
                                    uint32_t poll_limit, uint8_t *window)
{
    if (blockIdx.x || threadIdx.x) return;
    gpup_device_ctx ctx = {sq, s, db, depth};
    for (uint32_t i = 0; i < batch; i++) {
        gpup_request r = request;
        r.src_offset = request.src_offset + i * request.bytes;
        r.dst_offset = request.dst_offset + i * request.bytes;
        if (gpup_put_one(&ctx, &r)) return;
    }
    if (gpup_quiet_loop(cq, s, depth, jfs, poll_limit)) return;
    uint32_t off = request.src_offset;
    uint32_t total = batch * request.bytes;
    volatile uint8_t *src = window + off;
    for (uint32_t i = 0; i < total; i++) src[i] = 0xc3u;
    __threadfence_system();
}

__global__ static void flush_kernel(gpup_multi_queues mq, gpup_request request,
                                    uint32_t poll_limit, uint8_t *window)
{
    uint32_t q = threadIdx.x;
    if (q >= mq.count) return;
    gpuq_state *s = mq.states[q];
    gpup_device_ctx ctx = {mq.sq[q], s, mq.db[q], mq.depth};
    gpup_request r = request;
    r.src_offset = request.src_offset + q * request.bytes;
    r.dst_offset = request.dst_offset + q * request.bytes;
    int err = gpup_put_one(&ctx, &r);
    __syncthreads();
    if (!err && !s->error)
        err = gpup_quiet_loop(mq.cq[q], s, mq.depth, mq.jfs[q], poll_limit);
    __syncthreads();
    if (!err && !s->error && s->op_status == GPUP_QUIET_DONE) {
        volatile uint8_t *src = window + request.src_offset + q * request.bytes;
        for (uint32_t i = 0; i < request.bytes; i++) src[i] = 0xc3u;
        __threadfence_system();
    }
}

__global__ static void poll_kernel(const uint32_t *cq, gpuq_state *s,
                                   unsigned depth, unsigned jfs)
{
    if (blockIdx.x || threadIdx.x || s->error || s->sq_ci == s->pi) return;
    volatile const uint32_t *src = cq + (s->cq_ci & (depth - 1u)) * 16u;
    uint32_t c[16];
    c[0] = src[0];
    if (((c[0] >> 2) & 1u) == ((s->cq_ci / depth) & 1u)) return;
    __threadfence_system();
    for (unsigned j = 1; j < 16; j++) c[j] = src[j];
    gpuq_consume(s, c, depth, jfs);
}

static int close_backend(void *handle)
{
    backend *b = (backend *)handle;
    if (!b) return 0;
    if (b->inflight || b->failed) return 1;
    int rc = 0;
    if (b->stream_ready) rc |= check(mcStreamDestroy(b->stream), "mcStreamDestroy");
    if (rc) return 1;
    for (unsigned j = 0; j < b->mapping_count; j++) {
        rc |= check(mcHostUnregister(b->host_mapping[j]), "mcHostUnregister");
        if (rc) return 1;
    }
    b->mapping_count = 0;
    if (b->states) rc |= check(mcFree(b->states), "mcFree(states)");
    if (b->payload_raw) rc |= check(mcFree(b->payload_raw), "mcFree(payload)");
    if (b->sq_raw) rc |= check(mcFree(b->sq_raw), "mcFree(SQ/CQ)");
    if (!rc) delete b;
    return rc;
}

static int open_multi_backend(unsigned gpu, unsigned depth, unsigned queues,
                              void **handle, uint64_t sq[GPUP_MAX_QUEUES],
                              uint64_t cq[GPUP_MAX_QUEUES], uint64_t *payload)
{
    *handle = nullptr; *payload = 0;
    for (unsigned q = 0; q < GPUP_MAX_QUEUES; q++) { sq[q] = 0; cq[q] = 0; }
    if (!queues || queues > GPUP_MAX_QUEUES || depth < 1024 || depth > 4096 ||
        (depth & (depth - 1u))) return 1;
    backend *b = new backend{};
    uintptr_t base = 0;
    b->depth = depth;
    b->queues = queues;
    size_t queue_bytes = (size_t)depth * 64u;
    size_t region = 2u * (size_t)queues * queue_bytes + 65536u;
    if (check(mcSetDevice(gpu), "mcSetDevice") ||
        check(mcMalloc(&b->sq_raw, region), "mcMalloc(SQ/CQ)") ||
        check(mcMalloc(&b->payload_raw, kPayloadBytes + 65536u), "mcMalloc(payload)") ||
        check(mcMalloc((void **)&b->states, (size_t)queues * sizeof(*b->states)),
              "mcMalloc(states)") ||
        check(mcMemset(b->states, 0, (size_t)queues * sizeof(*b->states)),
              "zero states")) goto error;
    base = ((uintptr_t)b->sq_raw + 65535u) & ~(uintptr_t)65535u;
    for (unsigned q = 0; q < queues; q++) {
        b->sq[q] = (uint32_t *)(base + (uintptr_t)q * queue_bytes);
        b->cq[q] = (uint32_t *)(base + (uintptr_t)(queues + q) * queue_bytes);
    }
    b->payload = (uint8_t *)(((uintptr_t)b->payload_raw + 65535u) & ~(uintptr_t)65535u);
    if (check(mcMemset((void *)base, 0, 2u * (size_t)queues * queue_bytes), "zero SQ/CQ") ||
        check(mcMemset(b->payload, 0xcc, kPayloadBytes), "zero payload") ||
        check(mcDeviceSynchronize(), "initialization synchronize") ||
        check(mcStreamCreateWithFlags(&b->stream, mcStreamNonBlocking), "create stream")) goto error;
    b->stream_ready = true;
    *handle = b;
    for (unsigned q = 0; q < queues; q++) {
        sq[q] = (uintptr_t)b->sq[q];
        cq[q] = (uintptr_t)b->cq[q];
    }
    *payload = (uintptr_t)b->payload;
    fprintf(stderr, "GPUP_VRAM sq0=0x%llx cq0=0x%llx payload=0x%llx depth=%u queues=%u\n",
            (unsigned long long)sq[0], (unsigned long long)cq[0],
            (unsigned long long)*payload, depth, queues);
    return 0;
error:
    close_backend(b);
    return 1;
}

static int open_backend(unsigned gpu, unsigned depth, void **handle,
                        uint64_t *sq, uint64_t *cq, uint64_t *payload)
{
    uint64_t s[GPUP_MAX_QUEUES], c[GPUP_MAX_QUEUES];
    int rc = open_multi_backend(gpu, depth, 1, handle, s, c, payload);
    if (!rc) { *sq = s[0]; *cq = c[0]; }
    return rc;
}

static int open_multi(unsigned gpu, unsigned depth, unsigned queues, void **handle,
                      uint64_t sq[GPUP_MAX_QUEUES], uint64_t cq[GPUP_MAX_QUEUES],
                      uint64_t *payload)
{
    return open_multi_backend(gpu, depth, queues, handle, sq, cq, payload);
}

static int attach_db_q(void *handle, unsigned queue, void *mapping_base,
                       uint32_t mapping_bytes, uint32_t db_offset, uint64_t *gpu_db)
{
    backend *b = (backend *)handle;
    if (!b || !gpu_db || queue >= b->queues || b->failed || b->inflight ||
        !mapping_base || mapping_bytes < 4u || db_offset > mapping_bytes - 4u ||
        (uintptr_t)mapping_base > UINTPTR_MAX - db_offset ||
        (((uintptr_t)mapping_base + db_offset) & 3u)) return 1;
    *gpu_db = 0;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((uintptr_t)mapping_base % (uintptr_t)page) ||
        (mapping_bytes % (uint32_t)page)) return 1;
    unsigned slot = 0;
    for (; slot < b->mapping_count; slot++) {
        if (b->host_mapping[slot] == mapping_base &&
            b->host_mapping_bytes[slot] == mapping_bytes) break;
    }
    if (slot == b->mapping_count) {
        if (b->mapping_count >= GPUP_MAX_QUEUES) return 1;
        unsigned flags = mcHostRegisterMapped | mcHostRegisterIoMemory;
        fprintf(stderr, "GPUP_DB_IMPORT q=%u host_base=%p bytes=%u offset=%u flags=0x%x\n",
                queue, mapping_base, mapping_bytes, db_offset, flags);
        if (check(mcHostRegister(mapping_base, mapping_bytes, flags),
                  "mcHostRegister(IoMemory)")) return 1;
        b->host_mapping[slot] = mapping_base;
        b->host_mapping_bytes[slot] = mapping_bytes;
        b->host_device_base[slot] = nullptr;
        b->mapping_count++;
    }
    void *device_base = b->host_device_base[slot];
    if (!device_base) {
        if (check(mcHostGetDevicePointer(&device_base, mapping_base, 0),
                  "mcHostGetDevicePointer")) return 1;
        b->host_device_base[slot] = device_base;
    }
    if (!device_base || (uintptr_t)device_base > UINTPTR_MAX - db_offset) return 1;
    b->gpu_db[queue] = (volatile uint32_t *)((uintptr_t)device_base + db_offset);
    *gpu_db = (uintptr_t)b->gpu_db[queue];
    fprintf(stderr, "GPUP_DB_READY q=%u gpu_db=0x%llx\n",
            queue, (unsigned long long)*gpu_db);
    return 0;
}

static int attach_db(void *handle, void *mapping_base, uint32_t mapping_bytes,
                     uint32_t db_offset, uint64_t *gpu_db)
{
    return attach_db_q(handle, 0, mapping_base, mapping_bytes, db_offset, gpu_db);
}

static int init_payload(void *handle, uint32_t window_bytes)
{
    backend *b = (backend *)handle;
    if (!b || b->failed || !window_bytes || window_bytes > kPayloadBytes - 32u) return 1;
    fill_kernel<<<(window_bytes + 255u) / 256u, 256, 0, b->stream>>>(
        b->payload + 16u, window_bytes);
    if (check(mcGetLastError(), "launch fill") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    return 0;
}

static int put(void *handle, const gpup_request *request,
               gpuq_state *state, uint32_t wqe[16])
{
    backend *b = (backend *)handle;
    gpuq_wire_params wire;
    if (!b || !request || !state || !wqe || b->failed || b->inflight ||
        !b->gpu_db[0] || b->queues != 1 ||
        request->window_bytes > kPayloadBytes - 32u ||
        gpup_prepare_wire(request, &wire)) return 1;
    fprintf(stderr, "GPUP_SUBMIT src_offset=%u dst_offset=%u bytes=%u\n",
            request->src_offset, request->dst_offset, request->bytes);
    put_kernel<<<1, 1, 0, b->stream>>>(b->sq[0], b->states, b->gpu_db[0],
                                       *request, b->depth);
    if (check(mcGetLastError(), "launch put") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->states, sizeof(*state), mcMemcpyDeviceToHost), "read state")) {
        b->failed = true;
        return 1;
    }
    if (state->error) {
        fprintf(stderr, "GPUP_DEVICE_ERROR code=%u\n", state->error);
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(wqe, b->sq[0] + ((state->pi - 1u) & (b->depth - 1u)) * 16u,
                       64, mcMemcpyDeviceToHost), "read WQE")) {
        b->failed = true;
        return 1;
    }
    fprintf(stderr, "GPU_RING pi=%u\n", state->pi);
    return 0;
}

static int put_quiet(void *handle, unsigned jfs_id, const gpup_request *request,
                     uint32_t batch, uint32_t poll_limit, gpuq_state *state)
{
    backend *b = (backend *)handle;
    uint32_t total = 0;
    if (!b || !request || !state || b->failed || b->inflight || !b->gpu_db[0] ||
        b->queues != 1 || request->window_bytes > kPayloadBytes - 32u ||
        gpup_quiet_span_ok(request, batch, request->window_bytes, &total)) return 1;
    fprintf(stderr, "GPUP_QUIET_SUBMIT jfs=%u batch=%u bytes=%u total=%u poll_limit=%u\n",
            jfs_id, batch, request->bytes, total, poll_limit);
    quiet_kernel<<<1, 1, 0, b->stream>>>(b->sq[0], b->states, b->gpu_db[0], b->cq[0],
                                         b->depth, jfs_id, *request, batch, poll_limit,
                                         b->payload + 16u);
    if (check(mcGetLastError(), "launch quiet") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->states, sizeof(*state), mcMemcpyDeviceToHost),
              "read quiet state")) {
        b->failed = true;
        return 1;
    }
    fprintf(stderr, "GPUP_QUIET status=%u pi=%u sq_ci=%u cq_ci=%u error=%u\n",
            state->op_status, state->pi, state->sq_ci, state->cq_ci, state->error);
    return 0;
}

static int flush_put(void *handle, const uint32_t *jfs_ids, unsigned queues,
                     const gpup_request *request, uint32_t poll_limit,
                     gpuq_state states[GPUP_MAX_QUEUES])
{
    backend *b = (backend *)handle;
    uint32_t total = 0;
    if (!b || !jfs_ids || !request || !states || b->failed || b->inflight ||
        queues != b->queues || !queues || queues > GPUP_MAX_QUEUES ||
        request->window_bytes > kPayloadBytes - 32u ||
        gpup_quiet_span_ok(request, queues, request->window_bytes, &total)) return 1;
    for (unsigned q = 0; q < queues; q++) {
        if (!b->gpu_db[q]) return 1;
    }
    gpup_multi_queues mq = {};
    mq.count = queues;
    mq.depth = b->depth;
    for (unsigned q = 0; q < queues; q++) {
        mq.sq[q] = b->sq[q];
        mq.cq[q] = b->cq[q];
        mq.states[q] = b->states + q;
        mq.db[q] = b->gpu_db[q];
        mq.jfs[q] = jfs_ids[q];
    }
    fprintf(stderr, "GPUP_FLUSH_SUBMIT queues=%u bytes=%u total=%u poll_limit=%u\n",
            queues, request->bytes, total, poll_limit);
    flush_kernel<<<1, queues, 0, b->stream>>>(mq, *request, poll_limit,
                                              b->payload + 16u);
    if (check(mcGetLastError(), "launch flush") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(states, b->states, (size_t)queues * sizeof(*states),
                       mcMemcpyDeviceToHost), "read flush states")) {
        b->failed = true;
        return 1;
    }
    for (unsigned q = 0; q < queues; q++) {
        fprintf(stderr, "GPUP_FLUSH q=%u status=%u pi=%u sq_ci=%u cq_ci=%u error=%u\n",
                q, states[q].op_status, states[q].pi, states[q].sq_ci,
                states[q].cq_ci, states[q].error);
    }
    return 0;
}

static int read_wqe(void *handle, unsigned queue, uint32_t pi, uint32_t wqe[16])
{
    backend *b = (backend *)handle;
    if (!b || !wqe || queue >= b->queues || b->failed || b->inflight) return 1;
    if (check(mcMemcpy(wqe, b->sq[queue] + (pi & (b->depth - 1u)) * 16u,
                       64, mcMemcpyDeviceToHost), "read WQE")) {
        b->failed = true;
        return 1;
    }
    return 0;
}

static int read_payload(void *handle, uint32_t offset, void *host, uint32_t bytes)
{
    backend *b = (backend *)handle;
    if (!b || !host || !bytes || b->failed || b->inflight ||
        offset > kPayloadBytes || bytes > kPayloadBytes - offset) return 1;
    if (check(mcMemcpy(host, b->payload + offset, bytes, mcMemcpyDeviceToHost),
              "read payload")) {
        b->failed = true;
        return 1;
    }
    return 0;
}

static int poll(void *handle, unsigned jfs, gpuq_state *state)
{
    backend *b = (backend *)handle;
    if (!b || b->failed || b->inflight) return 1;
    poll_kernel<<<1, 1, 0, b->stream>>>(b->cq[0], b->states, b->depth, jfs);
    if (check(mcGetLastError(), "launch poll") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->states, sizeof(*state), mcMemcpyDeviceToHost),
              "read CQ state")) {
        b->failed = true;
        return 1;
    }
    if (state->error) {
        fprintf(stderr, "GPUP_CQE_ERROR code=%u dw0=%08x dw1=%08x dw2=%08x\n",
                state->error, state->last_cqe[0], state->last_cqe[1], state->last_cqe[2]);
        return 1;
    }
    return 0;
}

extern "C" const gpup_backend_api *gpup_get_backend_v3()
{
    static const gpup_backend_api api = {
        GPUP_BACKEND_ABI, open_backend, open_multi, attach_db, attach_db_q,
        init_payload, put, put_quiet, flush_put, read_wqe, read_payload, poll,
        close_backend
    };
    return &api;
}
