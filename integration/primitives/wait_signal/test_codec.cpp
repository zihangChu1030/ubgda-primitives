/* SPDX-License-Identifier: MIT */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <initializer_list>
#include "queue_codec.h"
#include "../wqe_layout.hpp"
int main() {
    const uint32_t depth=1024;
    const uint32_t edges[]={0,1,1023,1024,2047,65535,65536,0xfffffff0u};
    unsigned cases=0;
    for (auto start:edges) for (uint32_t batch: {1u,2u,17u,32u}) {
        gpuq_wire_params p{};
        p.flags=32;p.token_en=1;p.remote_type=1;p.target_hint=7;
        p.tp_id=0xfedcba;p.segment_id=0xa9876;p.token=0x12345678;
        p.eid[0]=0x1234;p.eid[1]=0x4567;p.eid[2]=0x89ab;p.eid[3]=0xcdef;
        p.src=0x1122334455660000ull;p.dst=0x9988776655440000ull;p.length=64;p.stride=64;
        for (uint32_t n=0;n<batch;n++) {
            uint32_t actual[16];gpuq_encode(actual,&p,start+n,depth,n,batch);
            wqe_probe::Params ref{};
            ref.sqe_index=n+1==batch ? ((start+n+1)&65535u):0;
            ref.pi=start+n;ref.depth=depth;ref.flags=p.flags;ref.token_en=p.token_en;
            ref.remote_type=p.remote_type;ref.target_hint=p.target_hint;ref.tp_id=p.tp_id;
            ref.segment_id=p.segment_id;ref.token_value=p.token;std::memcpy(ref.le_eid,p.eid,16);
            ref.source_va=p.src+n*p.stride;ref.remote_va=p.dst+n*p.stride;ref.length=p.length;
            auto expected=wqe_probe::cpu_reference(ref);
            assert(!std::memcmp(actual,&expected,64));cases++;
        }
        gpuq_state st{};st.pi=start+batch;st.sq_ci=start;st.cq_ci=start;
        for (unsigned n=0;n<batch;n++) {
            uint32_t c[16]={0};c[0]=((st.cq_ci/depth)&1u)?0:4;
            // Exercise both a slot index and a wrapping hardware counter.
            c[1]=(st.sq_ci&(n&1u ? depth-1 : 65535u))|(0x4567u<<16);c[2]=1;
            assert(gpuq_consume(&st,c,depth,0x14567)==1);
        }
        assert(st.sq_ci==st.pi && st.cq_ci==start+batch);
    }
    uint32_t c[16]={0};gpuq_state s{};s.pi=1;
    assert(gpuq_consume(&s,c,1024,7)==0); // empty owner
    c[0]=4;c[1]=7u<<16;assert(gpuq_consume(&s,c,1024,7)==1);
    s={};s.pi=1;c[0]=4|(1u<<24);assert(gpuq_consume(&s,c,1024,7)<0); // hardware error
    s={};s.pi=1;c[0]=4;c[1]=8u<<16;assert(gpuq_consume(&s,c,1024,7)==-2);
    s={};s.pi=1;c[1]=(7u<<16)|1u;assert(gpuq_consume(&s,c,1024,7)==-3);
    s={};s.pi=1;c[0]=4|128;c[1]=7u<<16;assert(gpuq_consume(&s,c,1024,7)<0); // flush
    std::printf("PASS_CODEC: %u WQE comparisons; SQ/CQ wrap, 16/32-bit rollover and error/owner checks\n",cases);
}
