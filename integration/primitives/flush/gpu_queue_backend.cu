/* SPDX-License-Identifier: MIT */
#include <cuda_runtime.h>
#include <mcr/mc_runtime.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include "gpu_backend_api.h"
struct backend {
    void *sq_raw, *cq_raw;
    uint32_t *sq, *cq;
    gpuq_state *state;
    mcStream_t stream;
    unsigned depth;
    bool stream_ready, inflight, failed;
};
static uint64_t ms() {
    timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000u+t.tv_nsec/1000000u;
}
static int api(mcError_t e,const char *name) {
    if (e!=mcSuccess) {
        fprintf(stderr,"GPUQ_API_ERROR api=%s code=%d text=%s\n",name,(int)e,mcGetErrorString(e));
        return 1;
    }
    return 0;
}
static int wait(backend *b) {
    b->inflight=true;
    uint64_t end=ms()+5000u;
    do {
        mcError_t e=mcStreamQuery(b->stream);
        if (e==mcSuccess) { b->inflight=false; return 0; }
        if (e!=mcErrorNotReady) { b->failed=true; return api(e,"mcStreamQuery"); }
        usleep(1000);
    } while(ms()<end);
    b->failed=true;
    fprintf(stderr,"GPUQ_KERNEL_TIMEOUT: retain allocations; no cleanup or CPU rescue\n");
    return 1;
}
__global__ static void encode_kernel(uint32_t *sq, gpuq_state *s,
                                    gpuq_wire_params p, unsigned depth, unsigned count)
{
    if (blockIdx.x || threadIdx.x) return;
    if (s->error || s->pi!=s->sq_ci || !count || count>=depth) { s->error=4; return; }
    for (unsigned n=0;n<count;n++) {
        uint32_t w[16];
        gpuq_encode(w,&p,s->pi+n,depth,n,count);
        volatile uint32_t *dst=sq+((s->pi+n)&(depth-1))*16u;
        for (unsigned j=1;j<16;j++) dst[j]=w[j];
        __threadfence_system();
        dst[0]=w[0];
    }
    __threadfence_system();
    s->pi+=count;
}
__global__ static void poll_kernel(const uint32_t *cq, gpuq_state *s,
                                  unsigned depth, unsigned jfs)
{
    if (blockIdx.x || threadIdx.x || s->error) return;
    /* Finite work: no persistent GPU spin while the device is stalled. */
    for (unsigned n=0;n<depth && s->sq_ci!=s->pi;n++) {
        volatile const uint32_t *src=cq+(s->cq_ci&(depth-1))*16u;
        uint32_t c[16]; c[0]=src[0];
        if (((c[0]>>2)&1u)==((s->cq_ci/depth)&1u)) return;
        __threadfence_system();
        for (unsigned j=1;j<16;j++) c[j]=src[j];
        if (gpuq_consume(s,c,depth,jfs)<=0) return;
    }
}
static int close_backend(void *handle) {
    backend *b=(backend *)handle;
    if (!b) return 0;
    if (b->inflight || b->failed) return 1;
    int rc=0;
    if (b->stream_ready) rc|=api(mcStreamDestroy(b->stream),"mcStreamDestroy");
    if (b->state) rc|=api(mcFree(b->state),"mcFree(state)");
    if (b->cq_raw) rc|=api(mcFree(b->cq_raw),"mcFree(cq)");
    if (b->sq_raw) rc|=api(mcFree(b->sq_raw),"mcFree(sq)");
    if (!rc) delete b;
    return rc;
}
static int open_backend(unsigned gpu,unsigned depth,void **handle,uint64_t *sq,uint64_t *cq) {
    *handle=nullptr; *sq=0; *cq=0;
    if (depth<1024 || depth>4096 || (depth&(depth-1))) return 1;
    backend *b=new backend{}; b->depth=depth;
    if (api(mcSetDevice(gpu),"mcSetDevice") ||
        api(mcMalloc(&b->sq_raw,(size_t)depth*64+65536),"mcMalloc(SQ)") ||
        api(mcMalloc(&b->cq_raw,(size_t)depth*64+65536),"mcMalloc(CQ)") ||
        api(mcMalloc((void **)&b->state,sizeof(*b->state)),"mcMalloc(state)")) goto error;
    b->sq=(uint32_t *)(((uintptr_t)b->sq_raw+65535u)&~(uintptr_t)65535u);
    b->cq=(uint32_t *)(((uintptr_t)b->cq_raw+65535u)&~(uintptr_t)65535u);
    if (api(mcMemset(b->sq,0,(size_t)depth*64),"zero SQ") ||
        api(mcMemset(b->cq,0,(size_t)depth*64),"zero CQ") ||
        api(mcMemset(b->state,0,sizeof(*b->state)),"zero state") ||
        api(mcDeviceSynchronize(),"initialization synchronize") ||
        api(mcStreamCreateWithFlags(&b->stream,mcStreamNonBlocking),"create stream")) goto error;
    b->stream_ready=true;
    *handle=b; *sq=(uintptr_t)b->sq; *cq=(uintptr_t)b->cq;
    fprintf(stderr,"GPUQ_VRAM sq=0x%llx cq=0x%llx bytes=%u depth=%u\n",
            (unsigned long long)*sq,(unsigned long long)*cq,depth*64,depth);
    return 0;
error:
    close_backend(b); return 1;
}
static int encode(void *handle,const gpuq_wire_params *p,unsigned count,
                  gpuq_state *state,uint32_t *first,uint32_t *last) {
    backend *b=(backend *)handle;
    if (b->failed || b->inflight || !count || count>=b->depth) return 1;
    if (api(mcGetLastError(),"before encode")) return 1;
    encode_kernel<<<1,1,0,b->stream>>>(b->sq,b->state,*p,b->depth,count);
    if (api(mcGetLastError(),"launch encode") || wait(b)) { b->failed=true; return 1; }
    if (api(mcMemcpy(state,b->state,sizeof(*state),mcMemcpyDeviceToHost),"read state")) return 1;
    if (state->error) return 1;
    unsigned start=state->pi-count;
    if (api(mcMemcpy(first,b->sq+(start&(b->depth-1))*16u,64,mcMemcpyDeviceToHost),"first WQE") ||
        api(mcMemcpy(last,b->sq+((state->pi-1)&(b->depth-1))*16u,64,mcMemcpyDeviceToHost),"last WQE")) return 1;
    return 0;
}
static int poll(void *handle,unsigned jfs,gpuq_state *state) {
    backend *b=(backend *)handle;
    if (b->failed || b->inflight) return 1;
    poll_kernel<<<1,1,0,b->stream>>>(b->cq,b->state,b->depth,jfs);
    if (api(mcGetLastError(),"launch poll") || wait(b)) { b->failed=true; return 1; }
    if (api(mcMemcpy(state,b->state,sizeof(*state),mcMemcpyDeviceToHost),"CQ state")) return 1;
    if (state->error) {
        fprintf(stderr,"GPUQ_CQE_ERROR kind=%u dw0=%08x dw1=%08x dw2=%08x pi=%u ci=%u\n",
            state->error,state->last_cqe[0],state->last_cqe[1],state->last_cqe[2],state->pi,state->sq_ci);
        return 1;
    }
    return 0;
}
extern "C" const gpuq_backend_api *gpuq_get_backend_v1() {
    static const gpuq_backend_api a={GPUQ_BACKEND_ABI,open_backend,encode,poll,close_backend};
    return &a;
}
