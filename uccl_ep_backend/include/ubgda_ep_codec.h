/* SPDX-License-Identifier: MIT
 * Pinned UDMA WQE/CQE codec used by the UCCL-EP UBGDA backend adapter.
 * Kept byte-identical to the verified signal_add integration codec, plus a
 * device-origin op_status field for adapter drain diagnostics.
 */
#ifndef UBGDA_EP_CODEC_H
#define UBGDA_EP_CODEC_H
#include <stdint.h>
#ifdef __CUDACC__
#define UBGDA_EP_HD __host__ __device__
#else
#define UBGDA_EP_HD
#endif

struct gpuq_wire_params {
    uint32_t flags, token_en, remote_type, target_hint, tp_id, segment_id, token;
    uint32_t eid[4];
    uint64_t src, dst;
    uint32_t length, stride;
};

struct gpuq_state {
    uint32_t pi, sq_ci, cq_ci, error;
    uint32_t last_cqe[16];
    uint32_t wqe_bb;
    uint32_t op_status;
};

UBGDA_EP_HD static inline void gpuq_encode(uint32_t w[16],
                                           const struct gpuq_wire_params *p,
                                           uint32_t pi, uint32_t depth,
                                           uint32_t index, uint32_t count)
{
    uint64_t src = p->src + (uint64_t)index * p->stride;
    uint64_t dst = p->dst + (uint64_t)index * p->stride;
    for (unsigned i = 0; i < 16; i++) w[i] = 0;
    /* Matches deferred-post: only the last WQE carries the advanced PI. */
    w[0] = ((index + 1 == count ? pi + 1 : 0) & 65535u) |
           ((p->flags & 127u) << 16) | ((p->token_en & 1u) << 28) |
           ((p->remote_type & 3u) << 29) |
           ((pi & depth) ? 0u : 0x80000000u);
    w[1] = (p->target_hint & 255u) | (3u << 8);
    w[2] = (p->tp_id & 0xffffffu) | (1u << 24);
    w[3] = p->segment_id & 0xfffffu;
    for (unsigned i = 0; i < 4; i++) w[4 + i] = p->eid[i];
    w[8] = p->token;
    w[10] = (uint32_t)dst;
    w[11] = (uint32_t)(dst >> 32);
    w[12] = p->length;
    w[14] = (uint32_t)src;
    w[15] = (uint32_t)(src >> 32);
}

/* FAA (0xb): 2 WQEBB / 32 dwords. Control + SGE occupy dwords 0..15; the
 * atomic operand starts at byte 64 (dwords 16..17). p->dst is the remote
 * counter base and p->src is the local old-value result base. */
UBGDA_EP_HD static inline void gpuq_encode_faa(uint32_t w[32],
                                               const struct gpuq_wire_params *p,
                                               uint32_t pi, uint32_t depth,
                                               uint64_t operand)
{
    uint64_t remote = p->dst;
    uint64_t local = p->src;
    for (unsigned i = 0; i < 32; i++) w[i] = 0;
    w[0] = ((pi + 2u) & 65535u) | ((p->flags & 127u) << 16) |
           ((p->token_en & 1u) << 28) | ((p->remote_type & 3u) << 29) |
           ((pi & depth) ? 0u : 0x80000000u);
    w[1] = (p->target_hint & 255u) | (0xbu << 8);
    w[2] = (p->tp_id & 0xffffffu) | (1u << 24);
    w[3] = p->segment_id & 0xfffffu;
    for (unsigned i = 0; i < 4; i++) w[4 + i] = p->eid[i];
    w[8] = p->token;
    w[10] = (uint32_t)remote;
    w[11] = (uint32_t)(remote >> 32);
    w[12] = p->length;
    w[13] = 0;
    w[14] = (uint32_t)local;
    w[15] = (uint32_t)(local >> 32);
    w[16] = (uint32_t)operand;
    w[17] = (p->length == 8u) ? (uint32_t)(operand >> 32) : 0u;
}

/* 0=not ready, 1=accepted, negative=malformed/error completion. */
UBGDA_EP_HD static inline int gpuq_consume_bb(struct gpuq_state *s,
                                              const uint32_t c[16],
                                              uint32_t depth, uint32_t jfs_id,
                                              uint32_t wqe_bb)
{
    uint32_t owner = (c[0] >> 2) & 1u;
    if (owner == ((s->cq_ci / depth) & 1u)) return 0;
    for (unsigned i = 0; i < 16; i++) s->last_cqe[i] = c[i];
    if ((c[0] >> 16) || (c[0] & 0x83u)) {
        s->error = 1;
        return -1;
    }
    if (((c[1] >> 16) | ((c[2] & 15u) << 16)) != jfs_id) {
        s->error = 2;
        return -2;
    }
    if (!wqe_bb || wqe_bb > depth || s->sq_ci == s->pi ||
        wqe_bb > s->pi - s->sq_ci) {
        s->error = 3;
        return -3;
    }
    /* HW reports the CQE entry_idx of any WQEBB covered by the request
     * (observed on udmac0d1e2: last BB for 2-BB FAA, entry_idx=pi+1). */
    {
        uint32_t gq_idx = c[1] & (depth - 1);
        uint32_t gq_first = s->sq_ci & (depth - 1);
        uint32_t gq_hit = 0;
        for (uint32_t i = 0; i < wqe_bb; i++) {
            if (gq_idx == ((gq_first + i) & (depth - 1))) {
                gq_hit = 1;
                break;
            }
        }
        if (!gq_hit) {
            s->error = 3;
            return -3;
        }
    }
    s->sq_ci += wqe_bb;
    s->cq_ci++;
    return 1;
}

UBGDA_EP_HD static inline int gpuq_consume(struct gpuq_state *s,
                                           const uint32_t c[16],
                                           uint32_t depth, uint32_t jfs_id)
{
    return gpuq_consume_bb(s, c, depth, jfs_id, 1u);
}
#endif
