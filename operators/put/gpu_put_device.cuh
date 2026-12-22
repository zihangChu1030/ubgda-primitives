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
    if (s->error || s->pi != s->sq_ci || !ctx->db ||
        gpup_prepare_wire(request, &wire)) {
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

/* One GPU-originated URMA READ. Returns after MMIO store, not after completion. */
__device__ static inline int gpup_get_one(const gpup_device_ctx *ctx,
                                          const struct gpup_get_request *request)
{
    gpuq_state *s = ctx->state;
    gpuq_wire_params wire;
    if (s->error || s->pi != s->sq_ci || !ctx->db ||
        gpup_prepare_get_wire(request, &wire)) {
        s->error = 4;
        return 1;
    }
    uint32_t pi = s->pi;
    uint32_t w[16];
    gpuq_encode_read(w, &wire, pi, ctx->depth);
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

#endif
