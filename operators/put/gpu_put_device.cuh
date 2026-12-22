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

/* GPU-side wait_signal(acquire): bounded poll on a device-visible 32-bit
 * counter until it reaches target; after observing target, issue a system
 * fence and optionally validate that payload bytes match gpup_pattern. */
__device__ static inline int gpup_wait_signal_poll(const volatile uint32_t *signal_ptr,
                                                   uint32_t target,
                                                   uint32_t poll_limit,
                                                   const uint8_t *payload_ptr,
                                                   uint32_t payload_offset,
                                                   uint32_t payload_len,
                                                   uint32_t payload_src_offset,
                                                   uint32_t *out_status)
{
    if (!signal_ptr || !out_status || !poll_limit) {
        if (out_status) *out_status = GPUP_WAIT_SIGNAL_ERROR;
        return 1;
    }
    uint32_t status = GPUP_WAIT_SIGNAL_TIMEOUT;
    for (uint32_t poll = 0; poll < poll_limit; poll++) {
        uint32_t v = *signal_ptr;
        if (v >= target) {
            __threadfence_system();
            status = GPUP_WAIT_SIGNAL_DONE;
            break;
        }
    }
    if (status == GPUP_WAIT_SIGNAL_DONE && payload_ptr && payload_len) {
        bool ok = true;
        for (uint32_t i = 0; i < payload_len; i++) {
            if (payload_ptr[payload_offset + i] !=
                gpup_pattern(payload_src_offset + i)) {
                ok = false;
                break;
            }
        }
        if (!ok) status = GPUP_WAIT_SIGNAL_PAYLOAD_MISMATCH;
    }
    __threadfence_system();
    *out_status = status;
    return status == GPUP_WAIT_SIGNAL_DONE ? 0 : 1;
}

#endif
