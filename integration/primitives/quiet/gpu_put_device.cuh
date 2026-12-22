/* SPDX-License-Identifier: MIT */
#ifndef GPU_PUT_DEVICE_CUH
#define GPU_PUT_DEVICE_CUH

#include "gpu_put_codec.h"

struct gpup_device_ctx {
    uint32_t *sq;
    gpuq_state *state;
    volatile uint32_t *db;
    uint32_t depth;
};

/* One GPU producer and at most one uncompleted request. Returns after MMIO store,
 * not after network completion. External-DMA visibility needs target validation. */
__device__ static inline int gpup_put_one(const gpup_device_ctx *ctx,
                                          const gpup_request *request)
{
    gpuq_state *s = ctx->state;
    gpuq_wire_params wire;
    if (s->error || !ctx->db || gpup_prepare_wire(request, &wire) ||
        (uint32_t)(s->pi - s->sq_ci) >= ctx->depth) {
        s->error = 4;
        return 1;
    }
    uint32_t pi = s->pi;
    uint32_t w[16];
    gpuq_encode(w, &wire, pi, ctx->depth, 0, 1);
    volatile uint32_t *dst = ctx->sq + (pi & (ctx->depth - 1u)) * 16u;
    for (unsigned j = 1; j < 16; j++) dst[j] = w[j];
    __threadfence_system();
    dst[0] = w[0];
    __threadfence_system();
    s->pi = pi + 1u;
    __threadfence_system();
    *ctx->db = pi + 1u;
    return 0;
}

/* Drain all previously submitted requests from this queue's CQ on the GPU.
 * Bounded by poll_limit; sets op_status to DONE/TIMEOUT/ERROR. */
__device__ static inline int gpup_quiet_loop(const uint32_t *cq, gpuq_state *s,
                                             uint32_t depth, uint32_t jfs_id,
                                             uint32_t poll_limit)
{
    if (!cq || !s || s->error) {
        if (s) s->op_status = GPUP_QUIET_ERROR;
        return 1;
    }
    /* PATCHED_SETTLE_SPIN: on this platform the GPU does not snoop UDMA
     * CQE writes into VRAM. Reading a CQE slot before the hardware write
     * lands caches a stale zero line that never updates, so the first read
     * of each new slot must be delayed until the CQE has certainly landed
     * (~100us spin). */
    uint32_t settle = 1u;
    for (uint32_t poll = 0; poll < poll_limit; poll++) {
        if (s->sq_ci == s->pi) {
            s->op_status = GPUP_QUIET_DONE;
            __threadfence_system();
            return 0;
        }
        volatile const uint32_t *src = cq + (s->cq_ci & (depth - 1u)) * 16u;
        uint32_t c[16];
        if (settle) {
            settle = 0u;
            unsigned long long t0 = clock64();
            while (clock64() - t0 < 200000ULL) {}
        }
        c[0] = src[0];
        if (((c[0] >> 2) & 1u) == ((s->cq_ci / depth) & 1u)) continue;
        __threadfence_system();
        for (unsigned j = 1; j < 16; j++) c[j] = src[j];
        settle = 1u;
        __threadfence_system();
        for (unsigned j = 1; j < 16; j++) c[j] = src[j];
        int r = gpuq_consume(s, c, depth, jfs_id);
        if (r < 0) {
            s->op_status = GPUP_QUIET_ERROR;
            return 1;
        }
    }
    if (s->sq_ci == s->pi) {
        s->op_status = GPUP_QUIET_DONE;
        __threadfence_system();
        return 0;
    }
    s->op_status = GPUP_QUIET_TIMEOUT;
    return 1;
}

#endif
