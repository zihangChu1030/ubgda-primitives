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
    struct host_map {
        void *host;
        void *aligned;
        size_t size;
        bool used;
    } maps[4];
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

__global__ static void wait_signal_kernel(gpuq_state *s,
                                          const volatile uint32_t *signal_ptr,
                                          uint32_t target, uint32_t poll_limit,
                                          const uint8_t *payload_ptr,
                                          uint32_t payload_offset,
                                          uint32_t payload_len,
                                          uint32_t payload_src_offset)
{
    if (blockIdx.x || threadIdx.x) return;
    uint32_t status = GPUP_WAIT_SIGNAL_ERROR;
    gpup_wait_signal_poll(signal_ptr, target, poll_limit, payload_ptr,
                          payload_offset, payload_len, payload_src_offset, &status);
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
    for (unsigned i = 0; i < 4; i++) {
        if (b->maps[i].used) {
            rc |= check(mcHostUnregister(b->maps[i].aligned), "mcHostUnregister(map)");
            b->maps[i].used = false;
        }
    }
    if (rc) return 1;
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

static int write_payload(void *handle, uint32_t offset, const void *host, uint32_t bytes)
{
    backend *b = (backend *)handle;
    if (!b || !host || !bytes || b->failed || b->inflight ||
        offset > kPayloadBytes || bytes > kPayloadBytes - offset) return 1;
    if (check(mcMemcpy(b->payload + offset, host, bytes, mcMemcpyHostToDevice),
              "write payload")) {
        b->failed = true;
        return 1;
    }
    return 0;
}

static int host_map(void *handle, void *host_ptr, uint32_t bytes,
                    uint64_t *gpu_ptr, uint32_t *page_offset)
{
    backend *b = (backend *)handle;
    if (!b || !host_ptr || !bytes || !gpu_ptr || b->failed) return 1;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return 1;
    uintptr_t h = (uintptr_t)host_ptr;
    if (h > UINTPTR_MAX - bytes) return 1;
    uintptr_t end = h + bytes;
    uintptr_t aligned = h & ~((uintptr_t)page - 1u);
    uintptr_t end_aligned = (end + (uintptr_t)page - 1u) & ~((uintptr_t)page - 1u);
    size_t size = (size_t)(end_aligned - aligned);
    int slot = -1;
    for (unsigned i = 0; i < 4; i++) {
        if (b->maps[i].used && h >= (uintptr_t)b->maps[i].aligned &&
            end <= (uintptr_t)b->maps[i].aligned + b->maps[i].size) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        for (unsigned i = 0; i < 4; i++) {
            if (!b->maps[i].used) { slot = (int)i; break; }
        }
        if (slot < 0) return 1;
        fprintf(stderr, "GPUP_HOST_MAP host=%p aligned=0x%llx bytes=%zu flags=0x%x\n",
                host_ptr, (unsigned long long)aligned, size, (unsigned)mcHostRegisterMapped);
        if (check(mcHostRegister((void *)aligned, size, mcHostRegisterMapped),
                  "mcHostRegister(mapped)")) return 1;
        b->maps[slot].host = host_ptr;
        b->maps[slot].aligned = (void *)aligned;
        b->maps[slot].size = size;
        b->maps[slot].used = true;
    }
    void *dev = nullptr;
    if (check(mcHostGetDevicePointer(&dev, (void *)aligned, 0),
              "mcHostGetDevicePointer(mapped)"))
        return 1;
    if (!dev) return 1;
    *gpu_ptr = (uint64_t)((uintptr_t)dev + (h - aligned));
    if (page_offset) *page_offset = (uint32_t)(h - aligned);
    return 0;
}

static int host_unmap(void *handle, void *host_ptr)
{
    backend *b = (backend *)handle;
    if (!b || !host_ptr) return 1;
    for (unsigned i = 0; i < 4; i++) {
        if (b->maps[i].used &&
            (uintptr_t)host_ptr >= (uintptr_t)b->maps[i].aligned &&
            (uintptr_t)host_ptr < (uintptr_t)b->maps[i].aligned + b->maps[i].size) {
            if (check(mcHostUnregister(b->maps[i].aligned), "mcHostUnregister(mapped)"))
                return 1;
            b->maps[i].used = false;
            return 0;
        }
    }
    return 0;
}

static int wait_signal_start(void *handle, uint64_t gpu_signal_addr, uint32_t target,
                             uint32_t poll_limit, uint64_t gpu_payload_addr,
                             uint32_t payload_offset, uint32_t payload_len,
                             uint32_t payload_src_offset)
{
    backend *b = (backend *)handle;
    if (!b || b->failed || b->inflight || !gpu_signal_addr || !poll_limit) return 1;
    if (gpu_payload_addr &&
        (payload_offset > kPayloadBytes || payload_len > kPayloadBytes - payload_offset))
        return 1;
    b->inflight = true;
    fprintf(stderr, "GPUP_WAIT_SIGNAL_START signal=0x%llx target=%u polls=%u payload=0x%llx off=%u len=%u src_base=%u\n",
            (unsigned long long)gpu_signal_addr, target, poll_limit,
            (unsigned long long)gpu_payload_addr, payload_offset, payload_len,
            payload_src_offset);
    wait_signal_kernel<<<1, 1, 0, b->stream>>>(
        b->state, (const volatile uint32_t *)(uintptr_t)gpu_signal_addr, target,
        poll_limit, (const uint8_t *)(uintptr_t)gpu_payload_addr,
        payload_offset, payload_len, payload_src_offset);
    if (check(mcGetLastError(), "launch wait_signal")) {
        b->failed = true;
        b->inflight = false;
        return 1;
    }
    return 0;
}

static int wait_signal_end(void *handle, uint32_t *status)
{
    backend *b = (backend *)handle;
    if (!b || !status || b->failed) return 1;
    if (wait_kernel(b)) return 1;
    gpuq_state st;
    if (check(mcMemcpy(&st, b->state, sizeof(st), mcMemcpyDeviceToHost),
              "read wait_signal state")) {
        b->failed = true;
        return 1;
    }
    *status = st.wait_status;
    fprintf(stderr, "GPUP_WAIT_SIGNAL status=%u\n", *status);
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

extern "C" const gpup_backend_api *gpup_get_backend_v2()
{
    static const gpup_backend_api api = {
        GPUP_BACKEND_ABI, open_backend, attach_db, init_payload, put,
        read_payload, write_payload, host_map, host_unmap,
        wait_signal_start, wait_signal_end, poll, close_backend
    };
    return &api;
}
