/* SPDX-License-Identifier: MIT
 * UCCL-EP-style MoE dispatch/combine device kernel + host backend for the
 * UBGDA two-queue adapter. Target hardware validation is required; this code
 * intentionally reuses the verified WQE/FAA codec and completion workaround.
 */
#include <cuda_runtime.h>
#include <mcr/mc_runtime.h>
#include <mcr/mc_runtime_api.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include "ubgda_moe_backend_api.h"
#include "ubgda_uccl_ep_device.cuh"

static constexpr uint32_t kPayloadBytes = 65536u;
static constexpr uint32_t kGuardBytes = 16u;

struct moe_backend {
    void *sq_raw, *cq_raw, *payload_raw;
    uint32_t *sq[UBGDA_MOE_QUEUES];
    uint32_t *cq[UBGDA_MOE_QUEUES];
    uint8_t *payload;
    struct gpuq_state *states;
    struct ubgda_ep_handle *d_handle;
    volatile uint32_t *gpu_db[UBGDA_MOE_QUEUES];
    void *host_mapping[UBGDA_MOE_QUEUES];
    void *host_device_base[UBGDA_MOE_QUEUES];
    uint32_t host_mapping_bytes[UBGDA_MOE_QUEUES];
    unsigned mapping_count;
    unsigned depth;
    bool configured;
    bool stream_ready;
    bool inflight;
    bool failed;
    mcStream_t stream;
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
    fprintf(stderr, "UBGDA_MOE_API_ERROR api=%s code=%d text=%s\n", name,
            (int)e, mcGetErrorString(e));
    return 1;
}

static int wait_kernel(moe_backend *b)
{
    b->inflight = true;
    uint64_t end = now_ms() + 10000u;
    do {
        mcError_t e = mcStreamQuery(b->stream);
        if (e == mcSuccess) {
            b->inflight = false;
            return 0;
        }
        if (e != mcErrorNotReady) {
            b->failed = true;
            return check(e, "mcStreamQuery");
        }
        usleep(1000);
    } while (now_ms() < end);
    b->failed = true;
    fprintf(stderr, "UBGDA_MOE_KERNEL_TIMEOUT: retain mappings until quiesced\n");
    return 1;
}

/* Threads cooperatively fill the local source window messages. */
__global__ static void moe_phase_kernel(struct ubgda_ep_handle *h,
                                        uint8_t *local_window,
                                        struct ubgda_moe_layout layout,
                                        uint32_t poll_limit)
{
    uint32_t const tid = threadIdx.x;
    uint32_t const nthreads = blockDim.x;
    uint32_t msgs = layout.phase == UBGDA_MOE_DISPATCH
                        ? layout.num_tokens * layout.topk
                        : layout.num_tokens;
    uint32_t total = msgs * layout.msg_bytes;
    for (uint32_t idx = tid; idx < total; idx += nthreads) {
        uint32_t m = idx / layout.msg_bytes;
        uint32_t off = idx % layout.msg_bytes;
        uint32_t token, expert, seq;
        if (layout.phase == UBGDA_MOE_DISPATCH) {
            token = m / layout.topk;
            seq = m % layout.topk;
            expert = ubgda_moe_expert_for_token(token, seq, layout.topk,
                                                layout.num_experts);
        } else {
            token = m;
            seq = 0u;
            expert = 0u;
        }
        uint8_t *msg = local_window + (size_t)m * layout.msg_bytes;
        if (off < UBGDA_MOE_HEADER_BYTES) {
            uint32_t magic =
                layout.phase == UBGDA_MOE_DISPATCH
                    ? UBGDA_MOE_MAGIC_DISPATCH
                    : UBGDA_MOE_MAGIC_COMBINE;
            uint32_t hdr[4] = {magic, token, expert, seq};
            msg[off] = ((uint8_t *)hdr)[off];
        } else if (off < UBGDA_MOE_HEADER_BYTES + layout.hidden_bytes) {
            msg[off] = ubgda_moe_payload_byte(
                layout.phase, token, expert,
                off - UBGDA_MOE_HEADER_BYTES);
        } else {
            msg[off] = (uint8_t)(0xd0u ^ (layout.phase * 13u) ^ token ^
                                 (expert << 3) ^ off);
        }
    }
    __threadfence_system();
    __syncthreads();

    if (tid != 0u || !h) return;

    int rc = 0;
    if (layout.phase == UBGDA_MOE_DISPATCH) {
        uint32_t counts[UBGDA_MOE_MAX_EXPERTS];
        for (uint32_t e = 0; e < layout.num_experts; ++e) counts[e] = 0u;
        for (uint32_t t = 0; t < layout.num_tokens && !rc; ++t) {
            for (uint32_t k = 0; k < layout.topk && !rc; ++k) {
                uint32_t e = ubgda_moe_expert_for_token(
                    t, k, layout.topk, layout.num_experts);
                uint32_t slot = counts[e]++;
                uint32_t m = t * layout.topk + k;
                uint32_t src_off = m * layout.msg_bytes;
                uint32_t dst_off =
                    layout.slots_offset +
                    ((size_t)e * layout.max_tokens_per_expert + slot) *
                        layout.msg_bytes;
                if (ubgda_ep_put_one(h, src_off, dst_off, layout.msg_bytes,
                                     poll_limit)) {
                    rc = 1;
                    break;
                }
            }
        }
        /* ubgda_ep_signal_add_one drains all puts before publishing counts. */
        for (uint32_t e = 0; e < layout.num_experts && !rc; ++e) {
            if (!counts[e]) continue;
            uint32_t off = layout.counters_offset + e * 8u;
            if (ubgda_ep_signal_add_one(h, off, 8u, counts[e], poll_limit)) {
                rc = 1;
                break;
            }
        }
    } else {
        for (uint32_t t = 0; t < layout.num_tokens && !rc; ++t) {
            uint32_t src_off = t * layout.msg_bytes;
            uint32_t dst_off = layout.slots_offset + t * layout.msg_bytes;
            if (ubgda_ep_put_one(h, src_off, dst_off, layout.msg_bytes,
                                 poll_limit)) {
                rc = 1;
                break;
            }
        }
        if (!rc && ubgda_ep_signal_add_one(h, layout.counters_offset, 8u,
                                           layout.num_tokens, poll_limit))
            rc = 1;
    }
    if (!rc && ubgda_ep_quiet(h, poll_limit)) rc = 1;
    if (rc) {
        if (h->put_q.state && !h->put_q.state->error)
            h->put_q.state->error = 10u;
        printf("[UBGDA_MOE] phase=%u kernel rc=%d put_error=%u faa_error=%u "
               "put_status=%u faa_status=%u\n",
               layout.phase, rc, h->put_q.state ? h->put_q.state->error : 0u,
               h->faa_q.state ? h->faa_q.state->error : 0u,
               h->put_q.state ? h->put_q.state->op_status : 0u,
               h->faa_q.state ? h->faa_q.state->op_status : 0u);
    }
}

static int open_backend(unsigned gpu, unsigned depth, void **handle,
                        uint64_t sq[UBGDA_MOE_QUEUES],
                        uint64_t cq[UBGDA_MOE_QUEUES], uint64_t *payload)
{
    if (handle) *handle = nullptr;
    if (payload) *payload = 0;
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        if (sq) sq[q] = 0;
        if (cq) cq[q] = 0;
    }
    if (!handle || !payload || !sq || !cq || depth < 1024u ||
        depth > UBGDA_EP_MAX_DEPTH || (depth & (depth - 1u)))
        return 1;
    moe_backend *b = new moe_backend{};
    b->depth = depth;
    size_t queue_bytes = (size_t)depth * 64u;
    size_t sq_region = (size_t)UBGDA_MOE_QUEUES * queue_bytes + 65536u;
    size_t cq_region = (size_t)UBGDA_MOE_QUEUES * queue_bytes + 65536u;
    uintptr_t sq_base = 0, cq_base = 0;
    if (check(mcSetDevice(gpu), "mcSetDevice") ||
        check(mcMalloc(&b->sq_raw, sq_region), "mcMalloc(SQ)") ||
        check(mcMalloc(&b->cq_raw, cq_region), "mcMalloc(CQ)") ||
        check(mcMalloc(&b->payload_raw, kPayloadBytes + 65536u),
              "mcMalloc(payload)") ||
        check(mcMalloc((void **)&b->states,
                       UBGDA_MOE_QUEUES * sizeof(*b->states)),
              "mcMalloc(states)") ||
        check(mcMalloc((void **)&b->d_handle, sizeof(*b->d_handle)),
              "mcMalloc(handle)") ||
        check(mcMemset(b->states, 0,
                       UBGDA_MOE_QUEUES * sizeof(*b->states)),
              "zero states") ||
        check(mcMemset(b->d_handle, 0, sizeof(*b->d_handle)),
              "zero handle"))
        goto error;
    sq_base = ((uintptr_t)b->sq_raw + 65535u) & ~(uintptr_t)65535u;
    cq_base = ((uintptr_t)b->cq_raw + 65535u) & ~(uintptr_t)65535u;
    b->payload = (uint8_t *)(((uintptr_t)b->payload_raw + 65535u) &
                             ~(uintptr_t)65535u);
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        b->sq[q] = (uint32_t *)(sq_base + (uintptr_t)q * queue_bytes);
        b->cq[q] = (uint32_t *)(cq_base + (uintptr_t)q * queue_bytes);
    }
    if (check(mcMemset((void *)sq_base, 0,
                       UBGDA_MOE_QUEUES * queue_bytes),
              "zero SQ") ||
        check(mcMemset((void *)cq_base, 0,
                       UBGDA_MOE_QUEUES * queue_bytes),
              "zero CQ") ||
        check(mcMemset(b->payload, 0xcc, kPayloadBytes), "zero payload") ||
        check(mcDeviceSynchronize(), "init synchronize") ||
        check(mcStreamCreateWithFlags(&b->stream, mcStreamNonBlocking),
              "create stream"))
        goto error;
    b->stream_ready = true;
    *handle = b;
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        sq[q] = (uintptr_t)b->sq[q];
        cq[q] = (uintptr_t)b->cq[q];
    }
    *payload = (uintptr_t)b->payload;
    fprintf(stderr,
            "UBGDA_MOE_VRAM sq0=0x%llx sq1=0x%llx cq0=0x%llx cq1=0x%llx "
            "payload=0x%llx depth=%u\n",
            (unsigned long long)sq[0], (unsigned long long)sq[1],
            (unsigned long long)cq[0], (unsigned long long)cq[1],
            (unsigned long long)*payload, depth);
    return 0;
error:
    if (b->stream_ready) mcStreamDestroy(b->stream);
    if (b->d_handle) mcFree(b->d_handle);
    if (b->states) mcFree(b->states);
    if (b->payload_raw) mcFree(b->payload_raw);
    if (b->cq_raw) mcFree(b->cq_raw);
    if (b->sq_raw) mcFree(b->sq_raw);
    delete b;
    return 1;
}

static int attach_db_q(void *handle, unsigned queue, void *mapping_base,
                       uint32_t mapping_bytes, uint32_t db_offset,
                       uint64_t *gpu_db)
{
    moe_backend *b = (moe_backend *)handle;
    if (!b || !gpu_db || queue >= UBGDA_MOE_QUEUES || b->failed ||
        b->inflight || !mapping_base || mapping_bytes < 4u ||
        db_offset > mapping_bytes - 4u ||
        (uintptr_t)mapping_base > UINTPTR_MAX - db_offset ||
        (((uintptr_t)mapping_base + db_offset) & 3u))
        return 1;
    *gpu_db = 0;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || ((uintptr_t)mapping_base % (uintptr_t)page) ||
        (mapping_bytes % (uint32_t)page))
        return 1;
    unsigned slot = 0;
    for (; slot < b->mapping_count; ++slot) {
        if (b->host_mapping[slot] == mapping_base &&
            b->host_mapping_bytes[slot] == mapping_bytes)
            break;
    }
    if (slot == b->mapping_count) {
        if (b->mapping_count >= UBGDA_MOE_QUEUES) return 1;
        unsigned flags = mcHostRegisterMapped | mcHostRegisterIoMemory;
        if (check(mcHostRegister(mapping_base, mapping_bytes, flags),
                  "mcHostRegister(IoMemory)"))
            return 1;
        b->host_mapping[slot] = mapping_base;
        b->host_mapping_bytes[slot] = mapping_bytes;
        b->host_device_base[slot] = nullptr;
        b->mapping_count++;
    }
    void *device_base = b->host_device_base[slot];
    if (!device_base) {
        if (check(mcHostGetDevicePointer(&device_base, mapping_base, 0),
                  "mcHostGetDevicePointer"))
            return 1;
        b->host_device_base[slot] = device_base;
    }
    if (!device_base || (uintptr_t)device_base > UINTPTR_MAX - db_offset)
        return 1;
    b->gpu_db[queue] = (volatile uint32_t *)((uintptr_t)device_base + db_offset);
    *gpu_db = (uintptr_t)b->gpu_db[queue];
    return 0;
}

static int configure_backend(void *handle,
                             const struct gpuq_wire_params *base_put,
                             const struct gpuq_wire_params *base_faa,
                             uint32_t window_bytes, uint32_t scratch_offset,
                             const uint32_t jfs_ids[UBGDA_MOE_QUEUES])
{
    moe_backend *b = (moe_backend *)handle;
    if (!b || !base_put || !base_faa || !jfs_ids || b->failed ||
        b->inflight || !window_bytes || window_bytes > kPayloadBytes - 32u ||
        scratch_offset > window_bytes) return 1;
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        if (!b->gpu_db[q] || !jfs_ids[q]) return 1;
    }
    struct ubgda_ep_handle h{};
    h.abi = UBGDA_EP_ABI;
    h.window_bytes = window_bytes;
    h.scratch_offset = scratch_offset;
    h.base_put = *base_put;
    h.base_faa = *base_faa;
    struct ubgda_ep_queue *qs[UBGDA_MOE_QUEUES] = {&h.put_q, &h.faa_q};
    for (unsigned q = 0; q < UBGDA_MOE_QUEUES; ++q) {
        qs[q]->sq = b->sq[q];
        qs[q]->cq = b->cq[q];
        qs[q]->state = b->states + q;
        qs[q]->db = b->gpu_db[q];
        qs[q]->depth = b->depth;
        qs[q]->jfs_id = jfs_ids[q];
        qs[q]->lock = 0u;
        qs[q]->pending_reqs = 0u;
        qs[q]->pending_bb = 0u;
    }
    if (check(mcMemcpy(b->d_handle, &h, sizeof(h), mcMemcpyHostToDevice),
              "copy device handle") ||
        check(mcDeviceSynchronize(), "configure sync"))
        return 1;
    b->configured = true;
    return 0;
}

static int run_phase(void *handle, const struct ubgda_moe_layout *layout,
                     uint32_t poll_limit,
                     struct gpuq_state states[UBGDA_MOE_QUEUES])
{
    moe_backend *b = (moe_backend *)handle;
    if (!b || !layout || !states || b->failed || b->inflight ||
        !b->configured || layout->window_bytes > kPayloadBytes - 32u ||
        layout->remote_total_bytes > layout->window_bytes ||
        layout->source_total_bytes > layout->window_bytes)
        return 1;
    if (!poll_limit) poll_limit = UBGDA_EP_DEFAULT_POLL_LIMIT;
    fprintf(stderr,
            "UBGDA_MOE_LAUNCH phase=%u tokens=%u topk=%u experts=%u "
            "hidden=%u msg=%u window=%u\n",
            layout->phase, layout->num_tokens, layout->topk,
            layout->num_experts, layout->hidden_bytes, layout->msg_bytes,
            layout->window_bytes);
    moe_phase_kernel<<<1, 128, 0, b->stream>>>(
        b->d_handle, b->payload + kGuardBytes, *layout, poll_limit);
    if (check(mcGetLastError(), "launch moe kernel") || wait_kernel(b)) {
        b->failed = true;
        return 1;
    }
    if (check(mcMemcpy(states, b->states,
                       UBGDA_MOE_QUEUES * sizeof(*states),
                       mcMemcpyDeviceToHost),
              "read states"))
        return 1;
    return 0;
}

static int read_payload(void *handle, uint32_t offset, void *host,
                        uint32_t bytes)
{
    moe_backend *b = (moe_backend *)handle;
    if (!b || !host || !bytes || b->failed || b->inflight ||
        offset > kPayloadBytes || bytes > kPayloadBytes - offset)
        return 1;
    if (check(mcMemcpy(host, b->payload + offset, bytes,
                       mcMemcpyDeviceToHost),
              "read payload"))
        return 1;
    return 0;
}

static int close_backend(void *handle)
{
    moe_backend *b = (moe_backend *)handle;
    if (!b) return 0;
    if (b->inflight || b->failed) return 1;
    int rc = 0;
    if (b->stream_ready)
        rc |= check(mcStreamDestroy(b->stream), "mcStreamDestroy");
    if (rc) return 1;
    for (unsigned j = 0; j < b->mapping_count; ++j)
        rc |= check(mcHostUnregister(b->host_mapping[j]), "mcHostUnregister");
    if (rc) return 1;
    if (b->d_handle) rc |= check(mcFree(b->d_handle), "mcFree(handle)");
    if (b->states) rc |= check(mcFree(b->states), "mcFree(states)");
    if (b->payload_raw) rc |= check(mcFree(b->payload_raw), "mcFree(payload)");
    if (b->cq_raw) rc |= check(mcFree(b->cq_raw), "mcFree(cq)");
    if (b->sq_raw) rc |= check(mcFree(b->sq_raw), "mcFree(sq)");
    if (!rc) delete b;
    return rc;
}

extern "C" const struct ubgda_moe_backend_api *ubgda_moe_get_backend(void)
{
    static const struct ubgda_moe_backend_api api = {
        UBGDA_MOE_BACKEND_ABI,
        open_backend,
        attach_db_q,
        configure_backend,
        run_phase,
        read_payload,
        close_backend,
    };
    return &api;
}
