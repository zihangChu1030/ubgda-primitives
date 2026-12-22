/* SPDX-License-Identifier: MIT
 * Pinned UDMA format, not a generic URMA ABI. No C/C++ bitfields on GPU.
 */
#ifndef GPUQ_CODEC_H
#define GPUQ_CODEC_H
#include <stdint.h>
#ifdef __CUDACC__
#define GPUQ_HD __host__ __device__
#else
#define GPUQ_HD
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
    uint32_t wait_status;
};
GPUQ_HD static inline void gpuq_encode(uint32_t w[16], const struct gpuq_wire_params *p,
                                      uint32_t pi, uint32_t depth, uint32_t index,
                                      uint32_t count)
{
    uint64_t src=p->src+(uint64_t)index*p->stride;
    uint64_t dst=p->dst+(uint64_t)index*p->stride;
    for (unsigned i=0;i<16;i++) w[i]=0;
    /* Matches deferred-post: only the last WQE carries the advanced PI. */
    w[0]=((index+1==count ? pi+1 : 0)&65535u) |
         ((p->flags&127u)<<16) | ((p->token_en&1u)<<28) |
         ((p->remote_type&3u)<<29) | ((pi&depth) ? 0u : 0x80000000u);
    w[1]=(p->target_hint&255u)|(3u<<8);
    w[2]=(p->tp_id&0xffffffu)|(1u<<24);
    w[3]=p->segment_id&0xfffffu;
    for (unsigned i=0;i<4;i++) w[4+i]=p->eid[i];
    w[8]=p->token; w[10]=(uint32_t)dst; w[11]=(uint32_t)(dst>>32);
    w[12]=p->length; w[14]=(uint32_t)src; w[15]=(uint32_t)(src>>32);
}
/* READ (0x6): remote source address is in the ctl word pair 10/11, local
 * destination SGE VA is in dword pair 14/15. p->dst is the remote base and
 * p->src is the local destination base for this encoder; no stride. */
GPUQ_HD static inline void gpuq_encode_read(uint32_t w[16],
                                            const struct gpuq_wire_params *p,
                                            uint32_t pi, uint32_t depth)
{
    uint64_t remote=p->dst;
    uint64_t local=p->src;
    for (unsigned i=0;i<16;i++) w[i]=0;
    w[0]=((pi+1u)&65535u) | ((p->flags&127u)<<16) |
         ((p->token_en&1u)<<28) | ((p->remote_type&3u)<<29) |
         ((pi&depth) ? 0u : 0x80000000u);
    w[1]=(p->target_hint&255u)|(6u<<8);
    w[2]=(p->tp_id&0xffffffu)|(1u<<24);
    w[3]=p->segment_id&0xfffffu;
    for (unsigned i=0;i<4;i++) w[4+i]=p->eid[i];
    w[8]=p->token;
    w[10]=(uint32_t)remote; w[11]=(uint32_t)(remote>>32);
    w[12]=p->length; w[14]=(uint32_t)local; w[15]=(uint32_t)(local>>32);
}

/* 0=not ready, 1=accepted, negative=malformed/error completion.
 * V1 signals every WQE and requires in-order single-JFS completions. */
GPUQ_HD static inline int gpuq_consume(struct gpuq_state *s, const uint32_t c[16],
                                       uint32_t depth, uint32_t jfs_id)
{
    uint32_t owner=(c[0]>>2)&1u;
    if (owner==((s->cq_ci/depth)&1u)) return 0;
    for (unsigned i=0;i<16;i++) s->last_cqe[i]=c[i];
    if ((c[0]>>16) || (c[0]&0x83u)) { s->error=1; return -1; }
    if (((c[1]>>16)|((c[2]&15u)<<16))!=jfs_id) { s->error=2; return -2; }
    if (s->sq_ci==s->pi || (c[1]&(depth-1))!=(s->sq_ci&(depth-1))) {
        s->error=3; return -3;
    }
    s->sq_ci++; s->cq_ci++;
    return 1;
}
#endif
