/* SPDX-License-Identifier: MIT
 * Single-producer GPU WRITE + GPU MMIO probe. Target hardware is unverified.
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
    void *sq_raw, *cq_raw, *payload_raw;
    uint32_t *sq, *cq;
    uint8_t *payload;
    gpuq_state *state;
    volatile uint32_t *gpu_db;
    void *host_mapping;
    mcStream_t stream;
    unsigned depth;
    bool stream_ready, registered, inflight, failed;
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

__global__ static void get_kernel(uint32_t *sq, gpuq_state *s,
                                  volatile uint32_t *db, gpup_get_request request,
                                  uint32_t depth)
{
    if (blockIdx.x || threadIdx.x) return;
    gpup_device_ctx ctx = {sq, s, db, depth};
    gpup_get_one(&ctx, &request);
}

__global__ static void ticket_wait_kernel(const uint32_t *cq, gpuq_state *s,
                                          uint32_t depth, uint32_t jfs,
                                          gpup_ticket ticket, uint32_t max_polls)
{
    if (blockIdx.x || threadIdx.x) return;
    uint32_t status = GPUP_WAIT_ERROR;
    gpup_wait_ticket(cq, s, depth, jfs, ticket, max_polls, &status);
    s->wait_status = status;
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
    if (b->registered) rc |= check(mcHostUnregister(b->host_mapping), "mcHostUnregister");
    if (rc) return 1;
    if (b->state) rc |= check(mcFree(b->state), "mcFree(state)");
    if (b->payload_raw) rc |= check(mcFree(b->payload_raw), "mcFree(payload)");
    if (b->cq_raw) rc |= check(mcFree(b->cq_raw), "mcFree(cq)");
    if (b->sq_raw) rc |= check(mcFree(b->sq_raw), "mcFree(sq)");
    if (!rc) delete b;
    return rc;
}

static int open_backend(unsigned gpu, unsigned depth, void **handle,
                        uint64_t *sq, uint64_t *cq, uint64_t *payload)
{
    *handle = nullptr; *sq = 0; *cq = 0; *payload = 0;
    if (depth < 1024 || depth > 4096 || (depth & (depth - 1u))) return 1;
    backend *b = new backend{};
    b->depth = depth;
    if (check(mcSetDevice(gpu), "mcSetDevice") ||
        check(mcMalloc(&b->sq_raw, (size_t)depth * 64u + 65536u), "mcMalloc(SQ)") ||
        check(mcMalloc(&b->cq_raw, (size_t)depth * 64u + 65536u), "mcMalloc(CQ)") ||
        check(mcMalloc(&b->payload_raw, kPayloadBytes + 65536u), "mcMalloc(payload)") ||
        check(mcMalloc((void **)&b->state, sizeof(*b->state)), "mcMalloc(state)")) goto error;
    b->sq = (uint32_t *)(((uintptr_t)b->sq_raw + 65535u) & ~(uintptr_t)65535u);
    b->cq = (uint32_t *)(((uintptr_t)b->cq_raw + 65535u) & ~(uintptr_t)65535u);
    b->payload = (uint8_t *)(((uintptr_t)b->payload_raw + 65535u) & ~(uintptr_t)65535u);
    if (check(mcMemset(b->sq, 0, (size_t)depth * 64u), "zero SQ") ||
        check(mcMemset(b->cq, 0, (size_t)depth * 64u), "zero CQ") ||
        check(mcMemset(b->payload, 0xcc, kPayloadBytes), "zero payload") ||
        check(mcMemset(b->state, 0, sizeof(*b->state)), "zero state") ||
        check(mcDeviceSynchronize(), "initialization synchronize") ||
        check(mcStreamCreateWithFlags(&b->stream, mcStreamNonBlocking), "create stream")) goto error;
    b->stream_ready = true;
    *handle = b;
    *sq = (uintptr_t)b->sq;
    *cq = (uintptr_t)b->cq;
    *payload = (uintptr_t)b->payload;
    fprintf(stderr, "GPUP_VRAM sq=0x%llx cq=0x%llx payload=0x%llx depth=%u\n",
            (unsigned long long)*sq, (unsigned long long)*cq,
            (unsigned long long)*payload, depth);
    return 0;
error:
    close_backend(b);
    return 1;
}

static int attach_db(void *handle, void *mapping_base, uint32_t mapping_bytes,
                     uint32_t db_offset, uint64_t *gpu_db)
{
    backend *b = (backend *)handle;
    if (!b || !gpu_db || b->registered || !mapping_base ||
        mapping_bytes < 4u || db_offset > mapping_bytes - 4u ||
        (uintptr_t)mapping_base > UINTPTR_MAX - db_offset ||
        (((uintptr_t)mapping_base + db_offset) & 3u)) return 1;
    *gpu_db = 0;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((uintptr_t)mapping_base % (uintptr_t)page) ||
        (mapping_bytes % (uint32_t)page)) return 1;
    unsigned flags = mcHostRegisterMapped | mcHostRegisterIoMemory;
    fprintf(stderr, "GPUP_DB_IMPORT host_base=%p bytes=%u offset=%u flags=0x%x\n",
            mapping_base, mapping_bytes, db_offset, flags);
    if (check(mcHostRegister(mapping_base, mapping_bytes, flags), "mcHostRegister(IoMemory)"))
        return 1;
    b->registered = true;
    b->host_mapping = mapping_base;
    void *device_base = nullptr;
    if (check(mcHostGetDevicePointer(&device_base, mapping_base, 0),
              "mcHostGetDevicePointer")) return 1;
    if (!device_base || (uintptr_t)device_base > UINTPTR_MAX - db_offset) return 1;
    b->gpu_db = (volatile uint32_t *)((uintptr_t)device_base + db_offset);
    *gpu_db = (uintptr_t)b->gpu_db;
    fprintf(stderr, "GPUP_DB_READY gpu_db=0x%llx\n", (unsigned long long)*gpu_db);
    return 0;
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
    if (!b || !request || !state || !wqe || b->failed || b->inflight || !b->gpu_db ||
        request->window_bytes > kPayloadBytes - 32u ||
        gpup_prepare_wire(request, &wire)) return 1;
    fprintf(stderr, "GPUP_SUBMIT src_offset=%u dst_offset=%u bytes=%u\n",
            request->src_offset, request->dst_offset, request->bytes);
    put_kernel<<<1, 1, 0, b->stream>>>(b->sq, b->state, b->gpu_db, *request, b->depth);
    if (check(mcGetLastError(), "launch put") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->state, sizeof(*state), mcMemcpyDeviceToHost), "read state")) {
        b->failed = true;
        return 1;
    }
    if (state->error) {
        fprintf(stderr, "GPUP_DEVICE_ERROR code=%u\n", state->error);
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(wqe, b->sq + ((state->pi - 1u) & (b->depth - 1u)) * 16u,
                       64, mcMemcpyDeviceToHost), "read WQE")) {
        b->failed = true;
        return 1;
    }
    fprintf(stderr, "GPU_RING pi=%u\n", state->pi);
    return 0;
}

static int get(void *handle, const gpup_get_request *request,
               gpuq_state *state, uint32_t wqe[16])
{
    backend *b = (backend *)handle;
    gpuq_wire_params wire;
    if (!b || !request || !state || !wqe || b->failed || b->inflight || !b->gpu_db ||
        request->window_bytes > kPayloadBytes - 32u ||
        gpup_prepare_get_wire(request, &wire)) return 1;
    fprintf(stderr, "GPUP_GET_SUBMIT remote_src_offset=%u local_dst_offset=%u bytes=%u\n",
            request->src_offset, request->dst_offset, request->bytes);
    get_kernel<<<1, 1, 0, b->stream>>>(b->sq, b->state, b->gpu_db, *request, b->depth);
    if (check(mcGetLastError(), "launch get") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->state, sizeof(*state), mcMemcpyDeviceToHost), "read state")) {
        b->failed = true;
        return 1;
    }
    if (state->error) {
        fprintf(stderr, "GPUP_DEVICE_ERROR code=%u\n", state->error);
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(wqe, b->sq + ((state->pi - 1u) & (b->depth - 1u)) * 16u,
                       64, mcMemcpyDeviceToHost), "read WQE")) {
        b->failed = true;
        return 1;
    }
    fprintf(stderr, "GPU_RING pi=%u\n", state->pi);
    return 0;
}

static int wait_ticket_api(void *handle, unsigned jfs_id, gpup_ticket ticket,
                           uint32_t max_polls, gpuq_state *state)
{
    backend *b = (backend *)handle;
    if (!b || !state || b->failed || b->inflight) return 1;
    if (!ticket.target_cq) return 1;
    fprintf(stderr, "GPUP_WAIT_KERNEL target_pi=%u target_cq=%u max_polls=%u\n",
            ticket.target_pi, ticket.target_cq, max_polls);
    ticket_wait_kernel<<<1, 1, 0, b->stream>>>(b->cq, b->state, b->depth,
                                               jfs_id, ticket, max_polls);
    if (check(mcGetLastError(), "launch wait") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->state, sizeof(*state), mcMemcpyDeviceToHost),
              "read wait state")) {
        b->failed = true;
        return 1;
    }
    if (state->error) {
        fprintf(stderr, "GPUP_DEVICE_ERROR code=%u wait_status=%u\n",
                state->error, state->wait_status);
        b->failed = true;
        return 1;
    }
    fprintf(stderr, "GPUP_WAIT status=%u pi=%u sq_ci=%u cq_ci=%u\n",
            state->wait_status, state->pi, state->sq_ci, state->cq_ci);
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
    poll_kernel<<<1, 1, 0, b->stream>>>(b->cq, b->state, b->depth, jfs);
    if (check(mcGetLastError(), "launch poll") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(state, b->state, sizeof(*state), mcMemcpyDeviceToHost), "read CQ state")) {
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
        GPUP_BACKEND_ABI, open_backend, attach_db, init_payload, put, get,
        wait_ticket_api, read_payload, poll, close_backend
    };
    return &api;
}
