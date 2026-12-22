/* SPDX-License-Identifier: MIT
 * One GPU-originated WRITE: VRAM payload/SQ/CQ and GPU MMIO. Not a benchmark.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <link.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "urma_api.h"
#include "urma_opcode.h"
#include "perftest_parameters.h"
#include "perftest_resources.h"
#include "gpu_queue_api.h"
#include "gpu_put_backend_api.h"
#define GUARD 16u
#define TIMEOUT_MS 5000u
static const struct gpup_backend_api *backend;
static void *backend_lib, *backend_handle;
static struct gpuq_response objects;
static urma_token_id_t *payload_token;
static urma_target_seg_t *payload_seg;
static uint64_t payload_va;
static bool pending;
static unsigned depth=1024, src_offset, dst_offset, bytes=64;
static bool op_ws;
static unsigned signal_offset, signal_src_offset=512, signal_value=1;
static unsigned ws_polls=20000000u, ws_polls_neg=1000u;
static void *mapped_host;
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static void hold(const char *why) {
    fprintf(stderr, "\nINCONCLUSIVE_HOLD pid=%ld: %s\n"
        "No CPU rescue, no unmap/free/destroy. Preserve both processes until "
        "GPU work and UDMA have been quiesced by the platform procedure.\n",
        (long)getpid(), why);
    fflush(NULL);
    for (;;) pause();
}
static int send_all(int fd, const void *v, size_t size) {
    const unsigned char *p=v;
    while (size) {
        ssize_t n=send(fd,p,size,MSG_NOSIGNAL);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return -1;
        p+=n; size-=(size_t)n;
    }
    return 0;
}
static int recv_all(int fd, void *v, size_t size) {
    unsigned char *p=v;
    while (size) {
        ssize_t n=recv(fd,p,size,0);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return -1;
        p+=n; size-=(size_t)n;
    }
    return 0;
}
/* Both peers call each phase. Socket data coordinates checks only; it never
 * carries the test payload, the GPU doorbell mapping, or a remote CPU ring. */
static int agree(int fd, unsigned phase, unsigned mode, int status) {
    uint32_t a[4]={htonl(GPUQ_ABI),htonl(phase),htonl(mode),htonl((unsigned)status)};
    uint32_t b[4];
    if (send_all(fd,a,sizeof(a)) || recv_all(fd,b,sizeof(b))) {
        fprintf(stderr,"CONTROL_CHANNEL_ERROR phase=%u errno=%d\n",phase,errno);
        return 2;
    }
    if (ntohl(b[0])!=GPUQ_ABI || ntohl(b[1])!=phase || ntohl(b[2])!=mode) {
        fprintf(stderr,"PEER_PROTOCOL_MISMATCH phase=%u\n",phase);
        return 2;
    }
    unsigned other=ntohl(b[3]);
    if (status || other) {
        fprintf(stderr,"PHASE_STOP phase=%u local=%d peer=%u\n",phase,status,other);
        return status ? status : (int)other;
    }
    return 0;
}

static unsigned get_env(const char *name,unsigned fallback,unsigned lo,unsigned hi) {
    const char *s=getenv(name); char *end=NULL;
    if (!s) return fallback;
    errno=0; unsigned long n=strtoul(s,&end,0);
    if (errno || !*s || *end || n<lo || n>hi) {
        fprintf(stderr,"Invalid %s: range %u..%u\n",name,lo,hi); exit(2);
    }
    return (unsigned)n;
}
static int ctl(urma_context_t *ctx,struct gpuq_request *r,struct gpuq_response *o) {
    r->abi=GPUQ_ABI;
    urma_user_ctl_in_t in={.addr=(uintptr_t)r,.len=sizeof(*r),.opcode=GPUQ_CTL};
    urma_user_ctl_out_t out={.addr=(uintptr_t)o,.len=sizeof(*o)};
    memset(o,0,sizeof(*o));
    int rc=urma_user_ctl(ctx,&in,&out);
    fprintf(stderr,"GPUQ_CTL action=%u rc=%d abi=%08x\n",r->action,rc,o->abi);
    return rc || o->abi!=GPUQ_ABI;
}
static struct gpuq_request request(unsigned action) {
    struct gpuq_request r={.abi=GPUQ_ABI,.action=action,.jfs=objects.jfs,.jfc=objects.jfc};
    return r;
}
static int show_library(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size; (void)data;
    const char *p=info->dlpi_name;
    if (p && (strstr(p,"urma") || strstr(p,"mcruntime") || strstr(p,"gpu_put_backend")))
        fprintf(stderr,"GPUP_LOADED_LIBRARY path=%s\n",p);
    return 0;
}
static int create_gpu_queues(perftest_context_t *ctx,const perftest_config_t *cfg) {
    struct gpuq_request q=request(GPUQ_QUERY);
    struct gpuq_response response;
    if (ctl(ctx->urma_ctx,&q,&response)) {
        fprintf(stderr,"BLOCKED_ABI: matching patched provider + enabled driver required; no GPU pointer submitted\n");
        return 2;
    }
    const char *path=getenv("GPUP_BACKEND");
    if (!path) path="./libgpu_put_backend.so";
    backend_lib=dlopen(path,RTLD_NOW|RTLD_LOCAL);
    if (!backend_lib) { fprintf(stderr,"dlopen: %s\n",dlerror()); return 2; }
    dl_iterate_phdr(show_library,NULL);
    gpup_get_api_fn get=(gpup_get_api_fn)dlsym(backend_lib,"gpup_get_backend_v2");
    if (!get || !(backend=get()) || backend->abi!=GPUP_BACKEND_ABI) return 2;
    uint64_t sq=0,cq=0;
    if (backend->open(cfg->gpu_dev_id,depth,&backend_handle,&sq,&cq,&payload_va)) return 2;
    q=request(GPUQ_CREATE); q.sq_va=sq; q.cq_va=cq; q.depth=depth;
    if (ctl(ctx->urma_ctx,&q,&objects)) {
        /* Partial create / failed kernel teardown cannot be assumed safe. */
        hold("GPU queue create failed: retain VRAM until kernel mapping state is checked");
    }
    if (!objects.jfs || !objects.jfc || objects.depth!=depth ||
        !objects.cpu_db || !objects.db_map_base || objects.db_map_bytes < 4u ||
        objects.cpu_db < objects.db_map_base ||
        objects.cpu_db - objects.db_map_base > objects.db_map_bytes - 4u)
        hold("invalid queue or doorbell mapping result");
    fprintf(stderr,"GPUP_CREATED jfs=%u jfc=%u SQ=VRAM CQ=VRAM depth=%u cpu_db=0x%"PRIx64"\n",
        objects.jfs_id,objects.jfc_id,depth,objects.cpu_db);
    q=request(GPUQ_RECONCILE); q.pi=0;
    if (ctl(ctx->urma_ctx,&q,&response)) {
        fprintf(stderr,"BLOCKED_PROVIDER: GPUQ_RECONCILE not supported\n");
        return 2;
    }
    payload_token=urma_alloc_token_id(ctx->urma_ctx);
    if (!payload_token) return 2;
    urma_seg_cfg_t seg_cfg={0};
    seg_cfg.va=payload_va;
    seg_cfg.len=65536u;
    seg_cfg.token_id=payload_token;
    seg_cfg.token_value.token=0xABCDEF;
    seg_cfg.flag.bs.access=URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;
    seg_cfg.flag.bs.token_policy=cfg->token_policy;
    seg_cfg.flag.bs.cacheable=URMA_NON_CACHEABLE;
    seg_cfg.flag.bs.token_id_valid=URMA_TOKEN_ID_VALID;
    seg_cfg.is_gpu_seg=1;
    payload_seg=urma_register_seg(ctx->urma_ctx,&seg_cfg);
    if (!payload_seg) { fprintf(stderr,"BLOCKED_GDR: VRAM source registration failed\n"); return 2; }
    uint64_t gpu_db=0;
    uint32_t db_offset=(uint32_t)(objects.cpu_db-objects.db_map_base);
    if (backend->attach_db(backend_handle,(void *)(uintptr_t)objects.db_map_base,
                           objects.db_map_bytes,db_offset,&gpu_db)) {
        fprintf(stderr,"BLOCKED_GPU_DB_IMPORT: UDMA MMIO mapping unavailable\n");
        return 2;
    }
    fprintf(stderr,"GPUP_READY source=VRAM gpu_db=0x%"PRIx64"\n",gpu_db);
    return 0;
}
static int load_backend_only(unsigned gpu_dev_id) {
    const char *path=getenv("GPUP_BACKEND");
    if (!path) path="./libgpu_put_backend.so";
    backend_lib=dlopen(path,RTLD_NOW|RTLD_LOCAL);
    if (!backend_lib) { fprintf(stderr,"dlopen: %s\n",dlerror()); return 2; }
    gpup_get_api_fn get=(gpup_get_api_fn)dlsym(backend_lib,"gpup_get_backend_v2");
    if (!get || !(backend=get()) || backend->abi!=GPUP_BACKEND_ABI) return 2;
    uint64_t sq=0,cq=0,payload=0;
    if (backend->open(gpu_dev_id,depth,&backend_handle,&sq,&cq,&payload)) {
        fprintf(stderr,"BLOCKED_GPU: wait_signal receiver backend open failed (needs target GPU)\n");
        return 2;
    }
    return 0;
}
static int destroy_gpu_queues(urma_context_t *ctx) {
    if (!objects.jfs && !objects.jfc) return 0;
    struct gpuq_request r=request(GPUQ_DESTROY);
    struct gpuq_response o;
    if (ctl(ctx,&r,&o)) return 1;
    memset(&objects,0,sizeof(objects));
    return 0;
}
static void make_wr(perftest_context_t *ctx,unsigned size,
                    unsigned source_offset,unsigned target_offset,
                    urma_jfs_wr_t *wr,urma_sge_t *src,urma_sge_t *dst) {
    memset(wr,0,sizeof(*wr)); memset(src,0,sizeof(*src)); memset(dst,0,sizeof(*dst));
    src->addr=payload_va+GUARD+source_offset;
    src->len=size; src->tseg=payload_seg;
    dst->addr=ctx->remote_seg[0].ubva.va+GUARD+target_offset;
    dst->len=size; dst->tseg=ctx->import_tseg[0];
    wr->opcode=URMA_OPC_WRITE; wr->flag.bs.complete_enable=1;
    wr->rw.src.sge=src; wr->rw.src.num_sge=1;
    wr->rw.dst.sge=dst; wr->rw.dst.num_sge=1;
    wr->tjetty=ctx->import_tjfr[0];
}
static int golden(perftest_context_t *ctx, unsigned size,
                  unsigned source_offset,unsigned target_offset,
                  uint32_t pi,uint32_t words[16]) {
    urma_jfs_wr_t wr; urma_sge_t src,dst;
    make_wr(ctx,size,source_offset,target_offset,&wr,&src,&dst);
    struct gpuq_request r=request(GPUQ_GOLDEN);
    struct gpuq_response o;
    r.wr=(uintptr_t)&wr; r.pi=pi;
    if (ctl(ctx->urma_ctx,&r,&o)) return 1;
    memcpy(words,o.golden,64); return 0;
}
static void params_from_golden(struct gpuq_wire_params *p,const uint32_t w[16],unsigned size) {
    memset(p,0,sizeof(*p));
    p->flags=(w[0]>>16)&127u; p->token_en=(w[0]>>28)&1u;
    p->remote_type=(w[0]>>29)&3u; p->target_hint=w[1]&255u;
    p->tp_id=w[2]&0xffffffu; p->segment_id=w[3]&0xfffffu;
    memcpy(p->eid,w+4,16); p->token=w[8];
    p->src=(uint64_t)w[14]|((uint64_t)w[15]<<32);
    p->dst=(uint64_t)w[10]|((uint64_t)w[11]<<32);
    p->length=size; p->stride=size;
}
static void receiver_init(perftest_context_t *ctx,unsigned window) {
    unsigned char *p=(unsigned char *)ctx->local_buf[0];
    memset(p,0xcc,GUARD+window+GUARD);
    memset(p+GUARD,0xa5,window);
    __sync_synchronize();
}
static int payload_check(perftest_context_t *ctx,unsigned window,bool changed,bool report) {
    volatile unsigned char *p=ctx->local_buf[0];
    __sync_synchronize();
    for (size_t n=0;n<window+2u*GUARD;n++) {
        unsigned char want=0xcc;
        if (n>=GUARD && n<GUARD+window) {
            unsigned offset=(unsigned)n-GUARD;
            want=changed && offset>=dst_offset && offset-dst_offset<bytes ?
                gpup_pattern(src_offset+offset-dst_offset) : 0xa5;
        }
        if (p[n]!=want) {
            if (report) fprintf(stderr,"GPUP_DATA_MISMATCH offset=%zu got=%02x want=%02x\n",n,(unsigned)p[n],want);
            return 1;
        }
    }
    return 0;
}
static unsigned get_env_u32(const char *name,unsigned fallback) {
    const char *s=getenv(name); if (!s) return fallback;
    char *end=NULL; errno=0; unsigned long v=strtoul(s,&end,0);
    if (errno || !*s || *end || v>0xffffffffUL) {
        fprintf(stderr,"Invalid %s\n",name); exit(2);
    }
    return (unsigned)v;
}
static int ws_initial_check(perftest_context_t *ctx,unsigned window,bool report) {
    volatile unsigned char *p=ctx->local_buf[0];
    __sync_synchronize();
    for (size_t n=0;n<window+2u*GUARD;n++) {
        unsigned char want=0xcc;
        if (n>=GUARD && n<GUARD+window) {
            unsigned off=(unsigned)n-GUARD;
            want=(off>=signal_offset && off-signal_offset<4u) ? 0x00 : 0xa5;
        }
        if (p[n]!=want) {
            if (report) fprintf(stderr,"GPUP_WS_INITIAL_MISMATCH offset=%zu got=%02x want=%02x\n",
                                n,(unsigned)p[n],want);
            return 1;
        }
    }
    return 0;
}
static int ws_final_check(perftest_context_t *ctx,unsigned window,bool report) {
    volatile unsigned char *p=ctx->local_buf[0];
    __sync_synchronize();
    for (size_t n=0;n<window+2u*GUARD;n++) {
        unsigned char want=0xcc;
        if (n>=GUARD && n<GUARD+window) {
            unsigned off=(unsigned)n-GUARD;
            if (off>=dst_offset && off-dst_offset<bytes)
                want=gpup_pattern(src_offset+off-dst_offset);
            else if (off>=signal_offset && off-signal_offset<4u)
                want=(unsigned char)((signal_value>>(8u*(off-signal_offset)))&0xffu);
            else want=0xa5;
        }
        if (p[n]!=want) {
            if (report) fprintf(stderr,"GPUP_WS_FINAL_MISMATCH offset=%zu got=%02x want=%02x\n",
                                n,(unsigned)p[n],want);
            return 1;
        }
    }
    return 0;
}
static int ws_local_test(void) {
    void *buf=NULL;
    if (posix_memalign(&buf,4096,4096)) return 1;
    memset(buf,0,4096);
    uint64_t gpu=0; uint32_t off=0,status=0;
    int rc=0;
    if (backend->host_map(backend_handle,buf,4096,&gpu,&off)) { free(buf); return 1; }
    if (backend->wait_signal_start(backend_handle,gpu,1u,ws_polls_neg,0,0,0,0) ||
        backend->wait_signal_end(backend_handle,&status)) rc=1;
    else if (status!=GPUP_WAIT_SIGNAL_TIMEOUT) {
        fprintf(stderr,"GPUP_WS_LOCAL_TIMEOUT_UNEXPECTED status=%u\n",status); rc=1;
    }
    if (!rc && backend->wait_signal_start(backend_handle,gpu,1u,ws_polls,0,0,0,0)) rc=1;
    if (!rc) {
        usleep(5000);
        *(volatile uint32_t *)buf=1u;
        __sync_synchronize();
        if (backend->wait_signal_end(backend_handle,&status)) rc=1;
        else if (status!=GPUP_WAIT_SIGNAL_DONE) {
            fprintf(stderr,"GPUP_WS_LOCAL_DONE_UNEXPECTED status=%u\n",status); rc=1;
        }
    }
    if (backend->host_unmap(backend_handle,buf)) rc=1;
    free(buf);
    if (rc) fprintf(stderr,"GPUP_WS_LOCAL_TEST_FAILED\n");
    return rc;
}
static int ws_send_put(perftest_context_t *ctx,perftest_config_t *cfg,
                       const struct gpup_request *put,const uint32_t expected[16],
                       uint32_t want_pi,uint32_t want_sq_ci,uint32_t want_cq_ci,
                       struct gpuq_state *state) {
    (void)ctx;
    uint32_t wqe[16]={0};
    int rc=backend->put(backend_handle,put,state,wqe);
    if (!rc && (state->pi!=want_pi || state->sq_ci!=want_sq_ci ||
                state->cq_ci!=want_cq_ci || memcmp(wqe,expected,64))) {
        fprintf(stderr,"GPUP_WQE_MISMATCH pi=%u sq_ci=%u cq_ci=%u\n",
                state->pi,state->sq_ci,state->cq_ci);
        for (unsigned i=0;i<16;i++)
            fprintf(stderr,"dw%02u gpu=%08x cpu=%08x\n",i,wqe[i],expected[i]);
        return 1;
    }
    uint64_t end=now_ms()+TIMEOUT_MS;
    while (!rc && state->sq_ci!=state->pi && now_ms()<end) {
        rc=backend->poll(backend_handle,objects.jfs_id,state); usleep(1000);
    }
    if (!rc && state->sq_ci!=state->pi) {
        fprintf(stderr,"GPUP_CQE_TIMEOUT pi=%u sq_ci=%u cq_ci=%u\n",
                state->pi,state->sq_ci,state->cq_ci);
        return 1;
    }
    if (!rc) {
        struct gpuq_request r=request(GPUQ_RECONCILE); struct gpuq_response o;
        r.pi=state->pi; rc=ctl(ctx->urma_ctx,&r,&o);
        if (!rc) {
            r=request(GPUQ_ACK); r.pi=state->pi; r.ci=state->cq_ci;
            rc=ctl(ctx->urma_ctx,&r,&o);
        }
    }
    (void)cfg;
    return rc;
}
static int experiment_ws(perftest_context_t *ctx,perftest_config_t *cfg,bool create_only) {
    bool sender=cfg->comm.server_ip!=NULL;
    unsigned mode=2u;
    int fd=cfg->comm.sock_fd[0],rc=0;
    struct gpuq_state state={0};
    uint32_t exp_payload[16]={0},exp_signal[16]={0},base[16]={0};
    uint64_t need=(uint64_t)cfg->size+2u*GUARD;
    if (need>ctx->buf_size || src_offset>cfg->size || dst_offset>cfg->size ||
        signal_offset>cfg->size || signal_src_offset>cfg->size ||
        bytes>cfg->size-src_offset || bytes>cfg->size-dst_offset ||
        4u>cfg->size-signal_offset || 4u>cfg->size-signal_src_offset ||
        !(dst_offset+bytes<=signal_offset || signal_offset+4u<=dst_offset) ||
        !(src_offset+bytes<=signal_src_offset || signal_src_offset+4u<=src_offset)) {
        fprintf(stderr,"GPUP_WS_INVALID_WINDOW: size=%u src=%u dst=%u bytes=%u sig=%u sig_src=%u\n",
                cfg->size,src_offset,dst_offset,bytes,signal_offset,signal_src_offset);
        rc=2;
    }
    if (agree(fd,1,mode,rc)) return 2;
    uint32_t local[7]={htonl(src_offset),htonl(dst_offset),htonl(bytes),
                       htonl(cfg->size),htonl(create_only),htonl(signal_offset),
                       htonl(signal_value)},remote[7];
    if (send_all(fd,local,sizeof(local)) || recv_all(fd,remote,sizeof(remote)) ||
        memcmp(local,remote,sizeof(local))) return 2;
    if (sender) rc=create_gpu_queues(ctx,cfg);
    else rc=load_backend_only(cfg->gpu_dev_id);
    if (agree(fd,2,mode,rc)) return 2;
    if (create_only) { puts("PASS_GPUP_CREATE: GPU wait_signal resources ready; no remote signal yet"); return 0; }
    if (sender) {
        rc=backend->init_payload(backend_handle,cfg->size);
        uint32_t sv=signal_value;
        if (!rc) rc=backend->write_payload(backend_handle,GUARD+signal_src_offset,&sv,4u);
        if (rc) hold("GPU payload initializer/write may still access VRAM");
    } else {
        receiver_init(ctx,cfg->size);
        memset((unsigned char *)ctx->local_buf[0]+GUARD+signal_offset,0,4u);
        __sync_synchronize();
    }
    if (agree(fd,10,mode,rc)) return 2;
    if (sender) {
        rc=golden(ctx,64,0,0,0,base);
        if (!rc) rc=golden(ctx,bytes,src_offset,dst_offset,0,exp_payload);
        if (!rc) rc=golden(ctx,4u,signal_src_offset,signal_offset,1u,exp_signal);
        if (!rc) {
            rc=backend->poll(backend_handle,objects.jfs_id,&state);
            if (rc) hold("GPU CQ preflight may still access VRAM");
        }
        if (!rc && (state.pi || state.sq_ci || state.cq_ci)) rc=1;
    } else rc=ws_initial_check(ctx,cfg->size,true);
    if (agree(fd,11,mode,rc)) return 2;
    usleep(50000);
    if (!sender) {
        if (!rc) rc=ws_local_test();
        if (!rc) rc=ws_initial_check(ctx,cfg->size,true);
    }
    if (agree(fd,12,mode,rc)) return 2;
    if (!sender) {
        if (!rc) {
            uint64_t gpu=0; uint32_t off=0;
            rc=backend->host_map(backend_handle,ctx->local_buf[0],(uint32_t)need,&gpu,&off);
            if (!rc) {
                mapped_host=ctx->local_buf[0];
                rc=backend->wait_signal_start(backend_handle,gpu+GUARD+signal_offset,
                                              signal_value,ws_polls,gpu+GUARD,
                                              dst_offset,bytes,src_offset);
            }
        }
    }
    if (agree(fd,13,mode,rc)) return 2;
    if (sender) {
        pending=true;
        struct gpup_request put={0};
        params_from_golden(&put.base,base,64);
        put.src_offset=src_offset; put.dst_offset=dst_offset;
        put.bytes=bytes; put.window_bytes=cfg->size;
        rc=ws_send_put(ctx,cfg,&put,exp_payload,1u,0u,0u,&state);
        if (!rc) {
            struct gpup_request sig={0};
            params_from_golden(&sig.base,base,64);
            sig.src_offset=signal_src_offset; sig.dst_offset=signal_offset;
            sig.bytes=4u; sig.window_bytes=cfg->size;
            rc=ws_send_put(ctx,cfg,&sig,exp_signal,2u,1u,1u,&state);
        }
        if (rc) hold("GPU wait_signal producer put failed; no CPU rescue");
        pending=false;
    }
    if (agree(fd,14,mode,rc)) { if (sender && rc) hold("wait_signal peer failed"); return 1; }
    if (!sender) {
        uint32_t st=GPUP_WAIT_SIGNAL_ERROR;
        if (!rc) rc=backend->wait_signal_end(backend_handle,&st);
        if (!rc && st!=GPUP_WAIT_SIGNAL_DONE) {
            fprintf(stderr,"GPUP_WS_WAIT_UNEXPECTED status=%u\n",st); rc=1;
        }
        if (!rc) rc=ws_final_check(ctx,cfg->size,true);
        if (mapped_host) {
            if (backend->host_unmap(backend_handle,mapped_host)) rc=1;
            mapped_host=NULL;
        }
    }
    if (agree(fd,15,mode,rc)) return 1;
    printf("PASS_GPU_WAIT_SIGNAL: payload bytes=%u src_offset=%u dst_offset=%u signal_offset=%u value=%u polls=%u GPU_WAIT=1\n",
           bytes,src_offset,dst_offset,signal_offset,signal_value,ws_polls);
    return 0;
}
static int experiment(perftest_context_t *ctx,perftest_config_t *cfg,bool create_only) {
    if (op_ws) return experiment_ws(ctx,cfg,create_only);
    bool sender=cfg->comm.server_ip!=NULL;
    int fd=cfg->comm.sock_fd[0],rc=0;
    struct gpuq_state state={0};
    uint32_t wqe[16]={0},expected[16]={0},base[16]={0};
    if ((uint64_t)cfg->size+2u*GUARD>ctx->buf_size ||
        src_offset>cfg->size || dst_offset>cfg->size ||
        bytes>cfg->size-src_offset || bytes>cfg->size-dst_offset) {
        fprintf(stderr,"GPUP_INVALID_WINDOW: size=%u src=%u dst=%u bytes=%u local_buf=%"PRIu64"\n",
                cfg->size,src_offset,dst_offset,bytes,ctx->buf_size); rc=2;
    }
    if (agree(fd,1,1,rc)) return 2;
    uint32_t local[5]={htonl(src_offset),htonl(dst_offset),htonl(bytes),
                       htonl(cfg->size),htonl(create_only)},remote[5];
    if (send_all(fd,local,sizeof(local)) || recv_all(fd,remote,sizeof(remote)) || memcmp(local,remote,sizeof(local))) return 2;
    if (sender) rc=create_gpu_queues(ctx,cfg);
    if (agree(fd,2,1,rc)) return 2;
    if (create_only) { puts("PASS_GPUP_CREATE: VRAM queues/source and GPU DB mapping ready; no MMIO store"); return 0; }
    if (sender) {
        rc=backend->init_payload(backend_handle,cfg->size);
        if (rc) hold("GPU payload initializer may still access VRAM");
    }
    else receiver_init(ctx,cfg->size);
    if (agree(fd,10,1,rc)) return 2;
    if (sender) {
        rc=golden(ctx,64,0,0,0,base);
        if (!rc) rc=golden(ctx,bytes,src_offset,dst_offset,0,expected);
        if (!rc) {
            rc=backend->poll(backend_handle,objects.jfs_id,&state);
            if (rc) hold("GPU CQ preflight may still access VRAM");
        }
        if (!rc && (state.pi || state.sq_ci || state.cq_ci)) rc=1;
    }
    else rc=payload_check(ctx,cfg->size,false,true);
    if (agree(fd,11,1,rc)) return 2;
    usleep(50000);
    rc=sender?0:payload_check(ctx,cfg->size,false,true);
    if (agree(fd,12,1,rc)) return 2;
    pending=true;
    if (sender) {
        struct gpup_request put={0};
        params_from_golden(&put.base,base,64);
        put.src_offset=src_offset; put.dst_offset=dst_offset;
        put.bytes=bytes; put.window_bytes=cfg->size;
        rc=backend->put(backend_handle,&put,&state,wqe);
        if (!rc && (state.pi!=1 || state.sq_ci || state.cq_ci || memcmp(wqe,expected,64))) {
            fprintf(stderr,"GPUP_WQE_MISMATCH pi=%u ci=%u\n",state.pi,state.sq_ci);
            for (unsigned i=0;i<16;i++) fprintf(stderr,"dw%02u gpu=%08x cpu=%08x\n",i,wqe[i],expected[i]);
            rc=1;
        }
        uint64_t end=now_ms()+TIMEOUT_MS;
        while (!rc && state.sq_ci!=state.pi && now_ms()<end) {
            rc=backend->poll(backend_handle,objects.jfs_id,&state); usleep(1000);
        }
        if (!rc && state.sq_ci!=state.pi) {
            fprintf(stderr,"GPUP_CQE_TIMEOUT pi=%u sq_ci=%u cq_ci=%u\n",state.pi,state.sq_ci,state.cq_ci);
            rc=1;
        }
        if (!rc) {
            struct gpuq_request r=request(GPUQ_RECONCILE); struct gpuq_response o;
            r.pi=state.pi;
            rc=ctl(ctx->urma_ctx,&r,&o);
            if (!rc) {
                r=request(GPUQ_ACK); r.pi=state.pi; r.ci=state.cq_ci;
                rc=ctl(ctx->urma_ctx,&r,&o);
            }
        }
    }
    if (agree(fd,13,1,rc)) hold("GPU put or CQ failed; no CPU rescue or unsafe release");
    pending=false;
    rc=0;
    if (!sender) {
        uint64_t end=now_ms()+TIMEOUT_MS;
        do { rc=payload_check(ctx,cfg->size,true,false); if (!rc) break; usleep(1000); } while(now_ms()<end);
        if (rc) payload_check(ctx,cfg->size,true,true);
    }
    if (agree(fd,14,1,rc)) return 1;
    printf("PASS_GPU_PUT: bytes=%u src_offset=%u dst_offset=%u GPU_WQE=1 GPU_DB=1 GPU_CQ=1 source=VRAM\n",
           bytes,src_offset,dst_offset);
    return 0;
}
int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0); setvbuf(stderr,NULL,_IONBF,0);
    if (argc<3 || (strcmp(argv[1],"create") && strcmp(argv[1],"run"))) {
        fprintf(stderr,"Usage: %s create|run write_bw -b -d DEV --eid_idx N -p 0 -s 1024 [--server IP]\n",argv[0]); return 2;
    }
    const char *opt=getenv("GPUQ_EXPERIMENTAL");
    if (!opt || strcmp(opt,"1")) { fprintf(stderr,"Set GPUQ_EXPERIMENTAL=1 after reading README experiment prerequisites\n"); return 2; }
    if (!strcmp(argv[1],"run")) {
        opt=getenv("GPUP_ENABLE_MMIO");
        if (!opt || strcmp(opt,"1")) { fprintf(stderr,"Set GPUP_ENABLE_MMIO=1 to run the GPU doorbell experiment\n"); return 2; }
    }
#if !defined(__aarch64__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    fprintf(stderr,"Requires little-endian AArch64 target\n"); return 2;
#endif
    const char *op=getenv("GPUP_OP");
    if (!op || !strcmp(op,"put")) op_ws=false;
    else if (!strcmp(op,"wait_signal")) op_ws=true;
    else { fprintf(stderr,"GPUP_OP must be put or wait_signal\n"); return 2; }
    depth=get_env("GPUQ_DEPTH",1024,1024,4096);
    src_offset=get_env("GPUP_SRC_OFFSET",0,0,1024);
    dst_offset=get_env("GPUP_DST_OFFSET",op_ws?64u:0u,0,1024);
    bytes=get_env("GPUP_BYTES",64,1,1024);
    signal_offset=get_env("GPUP_SIGNAL_OFFSET",0,0,1024);
    signal_src_offset=get_env("GPUP_SIGNAL_SRC_OFFSET",512,0,1024);
    signal_value=get_env_u32("GPUP_SIGNAL_VALUE",1);
    ws_polls=get_env("GPUP_WAIT_SIGNAL_POLLS",20000000,1,1000000000);
    ws_polls_neg=get_env("GPUP_WAIT_SIGNAL_POLLS_NEG",1000,1,1000000000);
    if (depth&(depth-1)) return 2;
    signal(SIGPIPE,SIG_IGN);
    perftest_context_t ctx={0}; perftest_config_t cfg={0};
    bool connected=false,created=false;
    int rc=perftest_parse_args(argc-1,argv+1,&cfg);
    if (rc) goto out;
    if (check_local_cfg(&cfg)) { rc=2; goto out; }
    if (cfg.cmd!=PERFTEST_WRITE_BW || cfg.jetty_mode!=PERFTEST_JETTY_SIMPLEX ||
        cfg.trans_mode!=URMA_TM_RM || cfg.jettys!=1 || cfg.pair_num!=1 ||
        cfg.jfs_post_list!=1 || cfg.sge_num!=1 || cfg.size<64 || cfg.size>1024 ||
        cfg.wr_split || cfg.warm_up || cfg.bidirection || cfg.use_jfce || cfg.enable_credit ||
        cfg.enable_notify || cfg.enable_imm || cfg.use_flat_api || cfg.use_bonding ||
        cfg.enable_aggr_mode || cfg.enable_async_import || cfg.enable_write_dirty ||
        cfg.enable_user_tp || cfg.all || cfg.gpu_mode!=PERFTEST_GPU_MODE_NONE) {
        fprintf(stderr,"Use simplex (-b), RM, one queue, -s 64..1024; no extra perftest modes\n");rc=2;goto out;
    }
    if (establish_connection(&cfg)) { rc=2; goto out; } connected=true;
    struct timeval tv={.tv_sec=30};
    if (setsockopt(cfg.comm.sock_fd[0],SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)) ||
        setsockopt(cfg.comm.sock_fd[0],SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv))) { rc=2;goto out; }
    if (check_remote_cfg(&cfg)) { rc=2; goto out; }
    rc=create_ctx(&ctx,&cfg); if (rc) goto out; created=true;
    fprintf(stderr,"GPUP role=%s op=%s mode=%s source=VRAM depth=%u window=%u src=%u dst=%u bytes=%u sig=%u sig_src=%u sig_val=%u polls=%u/%u\n",
            cfg.comm.server_ip?"sender":"receiver",op_ws?"wait_signal":"put",argv[1],
            depth,cfg.size,src_offset,dst_offset,bytes,signal_offset,signal_src_offset,
            signal_value,ws_polls,ws_polls_neg);
    rc=experiment(&ctx,&cfg,!strcmp(argv[1],"create"));
out:
    if (pending) hold("pending DMA");
    if (created && destroy_gpu_queues(ctx.urma_ctx)) hold("queue teardown failed; do not free VRAM");
    if (payload_seg && urma_unregister_seg(payload_seg)) hold("GPU source Segment unregistration failed");
    if (payload_token && urma_free_token_id(payload_token)) hold("GPU source token release failed");
    if (mapped_host && backend_handle && backend->host_unmap(backend_handle,mapped_host)) hold("GPU host mapping unmap failed");
    mapped_host=NULL;
    if (backend_handle && backend->close(backend_handle)) hold("GPU backend teardown failed");
    if (backend_lib) dlclose(backend_lib);
    if (created) destroy_ctx(&ctx,&cfg);
    if (connected) close_connection(&cfg);
    destroy_cfg(&cfg);
    return rc;
}
