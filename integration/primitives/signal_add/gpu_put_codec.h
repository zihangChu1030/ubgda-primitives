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

struct gpup_signal_add_request {
    struct gpuq_wire_params base;
    uint32_t dst_offset;   /* remote counter offset */
    uint32_t local_offset; /* local old-value result offset */
    uint32_t bytes;        /* 4 or 8 */
    uint32_t window_bytes;
    uint64_t operand;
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

GPUQ_HD static inline int gpup_prepare_signal_add(const struct gpup_signal_add_request *req,
                                                  struct gpuq_wire_params *out)
{
    if (!req || !out || (req->bytes!=4u && req->bytes!=8u) ||
        req->dst_offset > req->window_bytes ||
        req->local_offset > req->window_bytes ||
        req->bytes > req->window_bytes - req->dst_offset ||
        req->bytes > req->window_bytes - req->local_offset ||
        req->base.dst > UINT64_MAX - ((uint64_t)req->dst_offset + req->bytes) ||
        req->base.src > UINT64_MAX - ((uint64_t)req->local_offset + req->bytes))
        return 1;
    *out = req->base;
    out->dst += req->dst_offset;   /* remote counter */
    out->src += req->local_offset; /* local old-value result */
    out->length = req->bytes;
    out->stride = 0;
    return 0;
}

#endif
