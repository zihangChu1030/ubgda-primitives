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
    uint32_t tail_offset;
    uint32_t tail_op;
    uint64_t notify_data;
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

/* WRITE_WITH_ATOMICSTORE_ADD: payload bytes at dst_offset, 8-byte aligned tail
 * counter at tail_offset in the same remote window. UMDK does not encode the
 * counter width; the probe follows UCCL's 8-byte aligned tail contract here. */
GPUQ_HD static inline int gpup_prepare_tail_wire(const struct gpup_request *req,
                                                  struct gpuq_wire_params *out)
{
    if (!req || !out || !req->tail_op || !req->bytes || req->bytes > 1024 ||
        req->src_offset > req->window_bytes ||
        req->dst_offset > req->window_bytes ||
        req->bytes > req->window_bytes - req->src_offset ||
        req->bytes > req->window_bytes - req->dst_offset ||
        (req->tail_offset & 7u) ||
        req->tail_offset > req->window_bytes ||
        req->window_bytes - req->tail_offset < 8u ||
        (((uint64_t)req->dst_offset + req->bytes > req->tail_offset) &&
         ((uint64_t)req->tail_offset + 8u > req->dst_offset)) ||
        req->base.src > UINT64_MAX - ((uint64_t)req->src_offset + req->bytes) ||
        req->base.dst > UINT64_MAX - ((uint64_t)req->dst_offset + req->bytes) ||
        req->base.dst > UINT64_MAX - ((uint64_t)req->tail_offset + 8u))
        return 1;
    *out = req->base;
    out->src += req->src_offset;
    out->dst += req->dst_offset;
    out->tail_dst = req->base.dst + req->tail_offset;
    out->notify_data = req->notify_data;
    out->length = req->bytes;
    out->stride = 0;
    return 0;
}

#endif
