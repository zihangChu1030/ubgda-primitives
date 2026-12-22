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

/* GPU-side wait(ticket). It polls the local CQ with a bounded poll budget,
 * returns DONE only after the target CQE count is consumed, TIMEOUT if the
 * budget expires, ERROR on malformed CQE/device state. The successful path
 * includes an acquire fence before the caller reads a GET destination. */
__device__ static inline int gpup_wait_ticket(const uint32_t *cq,
                                              gpuq_state *s,
                                              uint32_t depth,
                                              uint32_t jfs_id,
                                              struct gpup_ticket ticket,
                                              uint32_t max_polls,
                                              uint32_t *out_status)
{
    if (!cq || !s || !out_status || s->error) {
        if (out_status) *out_status = GPUP_WAIT_ERROR;
        return 1;
    }
    if (s->cq_ci >= ticket.target_cq) {
        __threadfence_system();
        *out_status = GPUP_WAIT_DONE;
        return 0;
    }
    for (uint32_t poll = 0; poll < max_polls; poll++) {
        volatile const uint32_t *src = cq + (s->cq_ci & (depth - 1u)) * 16u;
        uint32_t c[16];
        c[0] = src[0];
        if (((c[0] >> 2) & 1u) == ((s->cq_ci / depth) & 1u)) continue;
        __threadfence_system();
        for (unsigned j = 1; j < 16; j++) c[j] = src[j];
        int r = gpuq_consume(s, c, depth, jfs_id);
        if (r < 0) {
            *out_status = GPUP_WAIT_ERROR;
            return 1;
        }
        if (r > 0) {
            __threadfence_system();
            if (s->cq_ci >= ticket.target_cq) {
                *out_status = GPUP_WAIT_DONE;
                return 0;
            }
        }
    }
    *out_status = GPUP_WAIT_TIMEOUT;
    return 0;
}

#endif
