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
    s->wqe_bb = 1u;
    __threadfence_system();
    *ctx->db = pi + 1u;
    return 0;
}

/* One GPU-originated FAA (atomic add). 2 WQEBB; returns after MMIO store.
 * Caller must wait for the completion and verify the old-value local result. */
__device__ static inline int gpup_signal_add_one(const gpup_device_ctx *ctx,
                                                 const struct gpup_signal_add_request *request)
{
    gpuq_state *s = ctx->state;
    gpuq_wire_params wire;
    if (s->error || s->pi != s->sq_ci || !ctx->db ||
        gpup_prepare_signal_add(request, &wire)) {
        s->error = 4;
        return 1;
    }
    uint32_t pi = s->pi;
    uint32_t w[32];
    gpuq_encode_faa(w, &wire, pi, ctx->depth, request->operand);
    volatile uint32_t *first = ctx->sq + (pi & (ctx->depth - 1u)) * 16u;
    for (unsigned j = 1; j < 16; j++) first[j] = w[j];
    volatile uint32_t *second = ctx->sq + ((pi + 1u) & (ctx->depth - 1u)) * 16u;
    for (unsigned j = 0; j < 16; j++) second[j] = w[16 + j];
    __threadfence_system();
    first[0] = w[0];
    __threadfence_system();
    s->pi = pi + 2u;
    s->wqe_bb = 2u;
    __threadfence_system();
    *ctx->db = pi + 2u;
    return 0;
}

#endif
