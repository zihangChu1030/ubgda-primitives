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

#define GPUP_QUIET_PENDING 0u
#define GPUP_QUIET_DONE    1u
#define GPUP_QUIET_TIMEOUT 2u
#define GPUP_QUIET_ERROR   3u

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

/* A quiet batch uses request i at src_offset+i*bytes -> dst_offset+i*bytes. */
GPUQ_HD static inline int gpup_quiet_span_ok(const struct gpup_request *req,
                                             uint32_t batch,
                                             uint32_t window_bytes,
                                             uint32_t *out_total)
{
    if (!req || !batch || batch > 64u || !req->bytes) return 1;
    uint64_t total = (uint64_t)req->bytes * batch;
    if (total > window_bytes || req->src_offset > window_bytes ||
        req->dst_offset > window_bytes ||
        total > window_bytes - req->src_offset ||
        total > window_bytes - req->dst_offset) return 1;
    if (req->base.src > UINT64_MAX - (uint64_t)req->src_offset - total ||
        req->base.dst > UINT64_MAX - (uint64_t)req->dst_offset - total) return 1;
    if (out_total) *out_total = (uint32_t)total;
    return 0;
}

#endif
