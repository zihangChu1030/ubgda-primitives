/* SPDX-License-Identifier: MIT */
#ifndef GPU_PUT_CODEC_H
#define GPU_PUT_CODEC_H

#include "queue_codec.h"

struct gpup_request {
    struct gpuq_wire_params base;
    uint32_t src_offset;
    uint32_t dst_offset;
    uint32_t bytes;
    uint32_t window_bytes;
};

struct gpup_get_request {
    struct gpuq_wire_params base;
    uint32_t src_offset; /* remote source offset */
    uint32_t dst_offset; /* local VRAM destination offset */
    uint32_t bytes;
    uint32_t window_bytes;
};

#define GPUP_WAIT_PENDING 0u
#define GPUP_WAIT_DONE    1u
#define GPUP_WAIT_TIMEOUT 2u
#define GPUP_WAIT_ERROR   3u

/* Device-side request handle returned by an async submit. V1 is single JFS,
 * so queue identity is implicit; target_pi/target_cq pin completion identity. */
struct gpup_ticket {
    uint32_t target_pi;
    uint32_t target_cq;
    uint32_t status;
};

GPUQ_HD static inline uint8_t gpup_pattern(uint32_t n)
{
    return (uint8_t)(n * 17u + (n >> 8));
}

/* A single registered source/target window; no address or length truncation. */
GPUQ_HD static inline int gpup_prepare_wire(const struct gpup_request *req,
                                             struct gpuq_wire_params *out)
{
    if (!req || !out || !req->bytes || req->bytes > 1024 ||
        req->src_offset > req->window_bytes ||
        req->dst_offset > req->window_bytes ||
        req->bytes > req->window_bytes - req->src_offset ||
        req->bytes > req->window_bytes - req->dst_offset ||
        req->base.src > UINT64_MAX - ((uint64_t)req->src_offset + req->bytes) ||
        req->base.dst > UINT64_MAX - ((uint64_t)req->dst_offset + req->bytes))
        return 1;
    *out = req->base;
    out->src += req->src_offset;
    out->dst += req->dst_offset;
    out->length = req->bytes;
    out->stride = 0;
    return 0;
}

/* READ has the same two-window bounds contract as WRITE, but base.dst is the
 * remote source and base.src is the local destination VA. */
GPUQ_HD static inline int gpup_prepare_get_wire(const struct gpup_get_request *req,
                                                struct gpuq_wire_params *out)
{
    if (!req || !out || !req->bytes || req->bytes > 1024 ||
        req->src_offset > req->window_bytes ||
        req->dst_offset > req->window_bytes ||
        req->bytes > req->window_bytes - req->src_offset ||
        req->bytes > req->window_bytes - req->dst_offset ||
        req->base.dst > UINT64_MAX - ((uint64_t)req->src_offset + req->bytes) ||
        req->base.src > UINT64_MAX - ((uint64_t)req->dst_offset + req->bytes))
        return 1;
    *out = req->base;
    out->dst += req->src_offset; /* remote source */
    out->src += req->dst_offset; /* local destination */
    out->length = req->bytes;
    out->stride = 0;
    return 0;
}

#endif
