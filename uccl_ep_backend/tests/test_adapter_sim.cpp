/* Host-side simulation of the UBGDA adapter queue protocol.
 * Compiles the device header with stubbed CUDA intrinsics and emulates UDMA
 * CQE write-back so queue indexing, payload->FAA ordering drains and mixed
 * WQEBB accounting are checked without claiming target hardware execution.
 */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static uint32_t g_clock = 0;
static inline uint32_t atomicCAS(unsigned int *p, unsigned int cmp,
                                 unsigned int val)
{
    return __sync_bool_compare_and_swap(p, cmp, val) ? cmp : *p;
}
static inline uint32_t atomicExch(unsigned int *p, unsigned int val)
{
    return __sync_lock_test_and_set(p, val);
}
static inline unsigned long long clock64()
{
    g_clock += 1000000u;
    return g_clock;
}
static inline void __threadfence_system() {}
static inline unsigned long long atomicAdd(unsigned long long *p,
                                           unsigned long long v)
{
    unsigned long long old = *p;
    *p += v;
    return old;
}

#define __device__
#define __host__
#define __forceinline__ inline
#include "ubgda_uccl_ep_device.cuh"

struct Queue {
    std::vector<uint32_t> sq;
    std::vector<uint32_t> cq;
    struct gpuq_state state;
    uint32_t db;
    uint32_t jfs_id;
};

static void init_queue(Queue *q, uint32_t depth, uint32_t jfs_id)
{
    q->sq.assign(depth * 16u, 0);
    q->cq.assign(depth * 16u, 0);
    memset(&q->state, 0, sizeof(q->state));
    q->db = 0;
    q->jfs_id = jfs_id;
}

/* Mimic NIC writing one successful CQE at a CQ ring index. The adapter
 * itself must consume it during drain; tests do not mutate gpuq_state. */
static void post_cqe(Queue *q, uint32_t cqe_idx, uint32_t entry_idx)
{
    uint32_t depth = (uint32_t)(q->cq.size() / 16u);
    uint32_t *c = q->cq.data() + (cqe_idx & (depth - 1u)) * 16u;
    memset(c, 0, 16u * sizeof(uint32_t));
    uint32_t parity = (cqe_idx / depth) & 1u;
    c[0] = ((parity ^ 1u) << 2); /* owner bit for current generation */
    c[1] = (entry_idx & 0xffffu) | ((q->jfs_id & 0xffffu) << 16);
    c[2] = (q->jfs_id >> 16) & 0xfu;
}

int main()
{
    const uint32_t depth = 16u;
    Queue putq, faaq;
    init_queue(&putq, depth, 0x11u);
    init_queue(&faaq, depth, 0x22u);
    struct ubgda_ep_handle h;
    memset(&h, 0, sizeof(h));
    h.abi = UBGDA_EP_ABI;
    h.window_bytes = 4096u;
    h.scratch_offset = 1024u;
    h.base_put.flags = 5u;
    h.base_put.token_en = 1u;
    h.base_put.remote_type = 1u;
    h.base_put.target_hint = 7u;
    h.base_put.tp_id = 3u;
    h.base_put.segment_id = 9u;
    h.base_put.token = 0x1234u;
    for (int i = 0; i < 4; ++i) h.base_put.eid[i] = 0x100u + i;
    h.base_put.src = 0x100000ull;
    h.base_put.dst = 0x200000ull;
    h.base_faa = h.base_put;
    h.put_q.sq = putq.sq.data();
    h.put_q.cq = putq.cq.data();
    h.put_q.state = &putq.state;
    h.put_q.db = &putq.db;
    h.put_q.depth = depth;
    h.put_q.jfs_id = putq.jfs_id;
    h.faa_q = h.put_q;
    h.faa_q.sq = faaq.sq.data();
    h.faa_q.cq = faaq.cq.data();
    h.faa_q.state = &faaq.state;
    h.faa_q.db = &faaq.db;
    h.faa_q.jfs_id = faaq.jfs_id;

    /* Two payload writes; verify SQ offsets and defer completion. */
    assert(ubgda_ep_put_one(&h, 0u, 32u, 80u, 1000u) == 0);
    assert(ubgda_ep_put_one(&h, 80u, 112u, 80u, 1000u) == 0);
    assert(putq.state.pi == 2u);
    assert(putq.db == 2u);
    assert(putq.state.sq_ci == 0u);
    /* WQE 0 fields: dst=0x200020, src=0x100000, len=80. */
    uint32_t *w0 = putq.sq.data();
    assert(w0[10] == 0x200020u && w0[11] == 0u);
    assert(w0[12] == 80u);
    assert(w0[14] == 0x100000u && w0[15] == 0u);
    /* WQE 1 deferred-post PI=2. */
    uint32_t *w1 = putq.sq.data() + 16u;
    assert((w1[0] & 65535u) == 2u);
    assert(w1[10] == 0x200070u); /* 0x200000 + 112 */

    /* Simulate CQ write-back of both puts before FAA; the adapter itself must
     * consume them (pending_reqs still 2) before publishing the FAA. */
    post_cqe(&putq, 0u, 0u);
    post_cqe(&putq, 1u, 1u);
    assert(putq.state.sq_ci == 0u && putq.state.cq_ci == 0u);
    assert(ubgda_ep_signal_add_one(&h, 0u, 8u, 7u, 1000u) == 0);
    assert(putq.state.sq_ci == 2u && putq.state.pi == 2u);
    assert(putq.state.cq_ci == 2u && putq.state.error == 0u);
    assert(h.put_q.pending_reqs == 0u); /* internal field via h copy */
    assert(faaq.state.pi == 2u && faaq.db == 2u && faaq.state.sq_ci == 0u);
    uint32_t *f0 = faaq.sq.data();
    assert((f0[0] & 65535u) == 2u);
    assert(((f0[1] >> 8) & 0xffu) == 0xbu);
    assert(f0[10] == 0x200000u); /* counter offset 0 */
    assert(f0[12] == 8u);
    assert(f0[14] == 0x100400u); /* 0x100000 + scratch_offset 1024 */
    assert(f0[16] == 7u && f0[17] == 0u); /* operand in second WQEBB */

    /* Quiet drains FAA (2 WQEBB) using the verified completion path. */
    post_cqe(&faaq, 0u, 1u); /* HW reports last covered WQEBB for 2-BB FAA */
    assert(ubgda_ep_quiet(&h, 1000u) == 0);
    assert(faaq.state.sq_ci == 2u && faaq.state.pi == 2u);
    assert(faaq.state.cq_ci == 1u && faaq.state.error == 0u);
    assert(faaq.state.wqe_bb == 2u);
    assert(faaq.state.op_status == UBGDA_EP_STATUS_DONE);
    assert(putq.state.op_status == UBGDA_EP_STATUS_DONE);

    /* Invalid window bounds are rejected without touching the rings. */
    uint32_t pi_before = putq.state.pi;
    assert(ubgda_ep_put_one(&h, 4090u, 0u, 80u, 10u) == 1);
    assert(putq.state.pi == pi_before);

    puts("PASS_UBGDA_EP_ADAPTER_SIM");
    return 0;
}
