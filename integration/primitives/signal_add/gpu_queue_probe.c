/* SPDX-License-Identifier: MIT
 * One RM JFS; GPU VRAM SQ/CQ; CPU MMIO only. Functional experiment, not a benchmark.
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
#include "gpu_backend_api.h"
#define GUARD 16u
#define TIMEOUT_MS 5000u
static const struct gpuq_backend_api *backend;
static void *backend_lib, *backend_handle;
static struct gpuq_response objects;
static bool pending;
static unsigned depth=1024, batch=1, rounds=1;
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
    if (p && (strstr(p,"urma") || strstr(p,"mcruntime") || strstr(p,"gpu_queue_backend")))
        fprintf(stderr,"GPUQ_LOADED_LIBRARY path=%s\n",p);
    return 0;
}
static int create_gpu_queues(urma_context_t *ctx,unsigned gpu) {
    struct gpuq_request q=request(GPUQ_QUERY);
    struct gpuq_response response;
    if (ctl(ctx,&q,&response)) {
        fprintf(stderr,"BLOCKED_ABI: matching patched provider + enabled driver required; no GPU pointer submitted\n");
        return 2;
    }
    const char *path=getenv("GPUQ_BACKEND");
    if (!path) path="./libgpu_queue_backend.so";
    backend_lib=dlopen(path,RTLD_NOW|RTLD_LOCAL);
    if (!backend_lib) { fprintf(stderr,"dlopen: %s\n",dlerror()); return 2; }
    dl_iterate_phdr(show_library,NULL);
    gpuq_get_api_fn get=(gpuq_get_api_fn)dlsym(backend_lib,"gpuq_get_backend_v1");
    if (!get || !(backend=get()) || backend->abi!=GPUQ_BACKEND_ABI) return 2;
    uint64_t sq=0,cq=0;
    if (backend->open(gpu,depth,&backend_handle,&sq,&cq)) return 2;
    q=request(GPUQ_CREATE); q.sq_va=sq; q.cq_va=cq; q.depth=depth;
    if (ctl(ctx,&q,&objects)) {
        /* Partial create / failed kernel teardown cannot be assumed safe. */
        hold("GPU queue create failed: retain VRAM until kernel mapping state is checked");
    }
    if (!objects.jfs || !objects.jfc || objects.depth!=depth || !objects.cpu_db) hold("invalid queue result");
    fprintf(stderr,"GPUQ_CREATED jfs=%u jfc=%u SQ=VRAM CQ=VRAM depth=%u cpu_db=0x%"PRIx64"\n",
        objects.jfs_id,objects.jfc_id,depth,objects.cpu_db);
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
static void make_wr(perftest_context_t *ctx,unsigned size, unsigned slot,
                    urma_jfs_wr_t *wr,urma_sge_t *src,urma_sge_t *dst) {
    memset(wr,0,sizeof(*wr)); memset(src,0,sizeof(*src)); memset(dst,0,sizeof(*dst));
    src->addr=(uintptr_t)ctx->local_buf[0]+ctx->buf_size+GUARD+(uint64_t)slot*size;
    src->len=size; src->tseg=ctx->local_tseg[0];
    dst->addr=ctx->remote_seg[0].ubva.va+GUARD+(uint64_t)slot*size;
    dst->len=size; dst->tseg=ctx->import_tseg[0];
    wr->opcode=URMA_OPC_WRITE; wr->flag.bs.complete_enable=1;
    wr->rw.src.sge=src; wr->rw.src.num_sge=1;
    wr->rw.dst.sge=dst; wr->rw.dst.num_sge=1;
    wr->tjetty=ctx->import_tjfr[0];
}
static int golden(perftest_context_t *ctx, unsigned size, unsigned slot,
                  uint32_t pi,uint32_t words[16]) {
    urma_jfs_wr_t wr; urma_sge_t src,dst;
    make_wr(ctx,size,slot,&wr,&src,&dst);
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
static unsigned char pattern(unsigned round,size_t n) {
    return (unsigned char)(round*29u+n*17u+(n>>8));
}
static void payload_init(perftest_context_t *ctx, unsigned size,bool sender,unsigned round) {
    unsigned char *p=(unsigned char *)ctx->local_buf[0]+(sender?ctx->buf_size:0);
    memset(p,0xcc,GUARD+(size_t)size*batch+GUARD);
    for (size_t n=0;n<(size_t)size*batch;n++) p[GUARD+n]=sender?pattern(round,n):0xa5;
    __sync_synchronize();
}
static int payload_check(perftest_context_t *ctx,unsigned size,unsigned round,bool changed) {
    volatile unsigned char *p=ctx->local_buf[0];
    size_t count=(size_t)size*batch;
    __sync_synchronize();
    for (size_t n=0;n<count+2*GUARD;n++) {
        unsigned char want=n<GUARD || n>=GUARD+count ? 0xcc :
            (changed?pattern(round,n-GUARD):0xa5);
        if (p[n]!=want) return 1;
    }
    return 0;
}
static int experiment(perftest_context_t *ctx,perftest_config_t *cfg,bool create_only) {
    bool sender=cfg->comm.server_ip!=NULL;
    int fd=cfg->comm.sock_fd[0],rc=0;
    struct gpuq_state state={0};
    uint32_t first[16]={0},last[16]={0},expected_first[16]={0},expected_last[16]={0};
    if ((size_t)cfg->size*batch+2*GUARD>ctx->buf_size) {
        fprintf(stderr,"PAYLOAD_BUFFER_TOO_SMALL bytes=%"PRIu64" need=%zu; lower GPUQ_BATCH or -s\n",
                ctx->buf_size,(size_t)cfg->size*batch+2*GUARD); rc=2;
    }
    if (agree(fd,1,1,rc)) return 2;
    uint32_t local[3]={htonl(batch),htonl(rounds),htonl(create_only)},remote[3];
    if (send_all(fd,local,sizeof(local)) || recv_all(fd,remote,sizeof(remote)) || memcmp(local,remote,sizeof(local))) return 2;
    if (sender) rc=create_gpu_queues(ctx->urma_ctx,cfg->gpu_dev_id);
    if (agree(fd,2,1,rc)) return 2;
    if (create_only) { puts("PASS_CREATE_ONLY: VRAM SQ/CQ accepted; no WQE or doorbell submitted"); return 0; }
    for (unsigned round=1;round<=rounds;round++) {
        payload_init(ctx,cfg->size,sender,round);
        if (agree(fd,10,1,0)) return 2;
        rc=0;
        if (sender) {
            uint32_t oldpi=state.pi;
            rc=golden(ctx,cfg->size,0,oldpi,expected_first);
            if (!rc) rc=golden(ctx,cfg->size,batch-1,oldpi+batch-1,expected_last);
            struct gpuq_wire_params p;
            params_from_golden(&p,expected_first,cfg->size);
            if (batch>1) expected_first[0]&=0xffff0000u;
            if (!rc) rc=backend->encode(backend_handle,&p,batch,&state,first,last);
            if (!rc && (state.pi!=oldpi+batch || state.sq_ci!=oldpi || state.cq_ci!=oldpi)) {
                fprintf(stderr,"GPUQ_STATE_MISMATCH: no submission doorbell written\n"); rc=1;
            }
            if (!rc && (memcmp(first,expected_first,64) || memcmp(last,expected_last,64))) {
                fprintf(stderr,"GOLDEN_MISMATCH: no submission doorbell written\n");
                for (unsigned i=0;i<16;i++) fprintf(stderr,"dw%02u gpu=%08x cpu=%08x last_gpu=%08x last_cpu=%08x\n",
                    i,first[i],expected_first[i],last[i],expected_last[i]);
                rc=1;
            }
            if (!rc) {
                fprintf(stderr,"GPUQ_ENCODED round=%u pi=%u batch=%u golden_first_last=OK\n",round,state.pi,batch);
                rc=backend->poll(backend_handle,objects.jfs_id,&state);
                if (!rc && state.sq_ci!=oldpi) rc=1;
            }
        }
        if (agree(fd,11,1,rc)) hold("encode / negative CQ check failed; no CPU fallback");
        usleep(50000);
        rc=sender?0:payload_check(ctx,cfg->size,round,false);
        if (agree(fd,12,1,rc)) hold("remote payload changed before intended ring");
        pending=true;
        if (sender) {
            struct gpuq_request r=request(GPUQ_RING); struct gpuq_response o;
            r.pi=state.pi;
            fprintf(stderr,"CPU_RING pi=%u; GPU does not access MMIO\n",r.pi);
            rc=ctl(ctx->urma_ctx,&r,&o);
            uint64_t end=now_ms()+TIMEOUT_MS;
            while (!rc && state.sq_ci!=state.pi && now_ms()<end) {
                rc=backend->poll(backend_handle,objects.jfs_id,&state); usleep(1000);
            }
            if (!rc && state.sq_ci!=state.pi) { fprintf(stderr,"GPUQ_CQE_TIMEOUT pi=%u sq_ci=%u cq_ci=%u\n",state.pi,state.sq_ci,state.cq_ci); rc=1; }
            if (!rc) {
                r=request(GPUQ_ACK);r.pi=state.pi;r.ci=state.cq_ci;
                rc=ctl(ctx->urma_ctx,&r,&o);
            }
        }
        if (agree(fd,13,1,rc)) hold("in-flight write/CQE failure; retain queue and remote payload");
        pending=false;
        rc=0;
        if (!sender) {
            uint64_t end=now_ms()+TIMEOUT_MS;
            do { rc=payload_check(ctx,cfg->size,round,true); if (!rc) break; usleep(1000); } while(now_ms()<end);
        }
        if (agree(fd,14,1,rc)) return 1;
        fprintf(stderr,"ROUND_PASS round=%u batch=%u payload_and_guards=OK\n",round,batch);
    }
    printf("PASS_GPU_QUEUE_CPU_DB: rounds=%u batch=%u SQ/CQ=VRAM; GPU encode/consume; CPU doorbell; no persistent-mode performance claim\n",rounds,batch);
    return 0;
}
int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0); setvbuf(stderr,NULL,_IONBF,0);
    if (argc<3 || (strcmp(argv[1],"create") && strcmp(argv[1],"run"))) {
        fprintf(stderr,"Usage: %s create|run write_bw -b -d DEV --eid_idx N -p 0 -s 64 [--server IP]\n",argv[0]); return 2;
    }
    const char *opt=getenv("GPUQ_EXPERIMENTAL");
    if (!opt || strcmp(opt,"1")) { fprintf(stderr,"Set GPUQ_EXPERIMENTAL=1 after reading README experiment prerequisites\n"); return 2; }
#if !defined(__aarch64__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    fprintf(stderr,"Requires little-endian AArch64 target\n"); return 2;
#endif
    depth=get_env("GPUQ_DEPTH",1024,1024,4096);
    batch=get_env("GPUQ_BATCH",1,1,32); rounds=get_env("GPUQ_ROUNDS",1,1,100000);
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
        fprintf(stderr,"Use simplex (-b), RM, one queue, plain host-payload WRITE, -s 64..1024; no extra perftest modes\n");rc=2;goto out;
    }
    if (establish_connection(&cfg)) { rc=2; goto out; } connected=true;
    struct timeval tv={.tv_sec=30};
    if (setsockopt(cfg.comm.sock_fd[0],SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)) ||
        setsockopt(cfg.comm.sock_fd[0],SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv))) { rc=2;goto out; }
    if (check_remote_cfg(&cfg)) { rc=2; goto out; }
    rc=create_ctx(&ctx,&cfg); if (rc) goto out; created=true;
    fprintf(stderr,"GPUQ role=%s mode=%s host_payload=1 depth=%u batch=%u rounds=%u\n",
            cfg.comm.server_ip?"sender":"receiver",argv[1],depth,batch,rounds);
    rc=experiment(&ctx,&cfg,!strcmp(argv[1],"create"));
out:
    if (pending) hold("pending DMA");
    if (created && destroy_gpu_queues(ctx.urma_ctx)) hold("queue teardown failed; do not free VRAM");
    if (backend_handle && backend->close(backend_handle)) hold("GPU backend teardown failed");
    if (backend_lib) dlclose(backend_lib);
    if (created) destroy_ctx(&ctx,&cfg);
    if (connected) close_connection(&cfg);
    destroy_cfg(&cfg);
    return rc;
}
