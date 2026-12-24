/* SPDX-License-Identifier: MIT
 * Device-side UBGDA backend adapter used by both the standalone MoE probe
 * and the UCCL-EP low-latency kernel shim.
 *
 * Serialization: a per-queue spin lock serializes GPU WQE construction and
 * doorbell publication. This is intentionally conservative for the first
 * UCCL-EP integration: it avoids untested multi-producer WQE ring races while
 * preserving all payload-before-signal ordering guarantees.
 */
#ifndef UBGDA_UCCL_EP_DEVICE_CUH
#define UBGDA_UCCL_EP_DEVICE_CUH
#include "ubgda_uccl_ep_device.h"

__device__ static __forceinline__ int ubgda_ep_lock(struct ubgda_ep_queue *q,
                                                    uint32_t spin_limit)
{
    uint32_t spins = 0;
    while (atomicCAS((unsigned int *)&q->lock, 0u, 1u) != 0u) {
        if (++spins > spin_limit) return 1;
    }
    __threadfence_system();
    return 0;
}

__device__ static __forceinline__ void ubgda_ep_unlock(struct ubgda_ep_queue *q)
{
    __threadfence_system();
    atomicExch((unsigned int *)&q->lock, 0u);
}

/* Drain pending completions of one queue. Caller holds q->lock. */
__device__ static __forceinline__ int ubgda_ep_drain_locked(
    struct ubgda_ep_queue *q, uint32_t poll_limit)
{
    if (!q || !q->cq || !q->state || !q->pending_reqs) return 0;
    if (q->state->error) {
        q->state->op_status = UBGDA_EP_STATUS_ERROR;
        return 1;
    }
    if (!poll_limit) poll_limit = UBGDA_EP_DEFAULT_POLL_LIMIT;
    uint32_t settle = 1u;
    for (uint32_t poll = 0; q->pending_reqs && poll < poll_limit; ++poll) {
        volatile const uint32_t *src =
            q->cq + (q->state->cq_ci & (q->depth - 1u)) * 16u;
        uint32_t c[16];
        if (settle) {
            settle = 0u;
            /* Platform workaround carried from feat/flush-modified: the GPU
             * can cache a stale zero line before UDMA CQE write-back lands. */
            unsigned long long t0 = clock64();
            while (clock64() - t0 < UBGDA_EP_SETTLE_CYCLES) {}
        }
        c[0] = src[0];
        if (((c[0] >> 2) & 1u) == ((q->state->cq_ci / q->depth) & 1u))
            continue;
        __threadfence_system();
        for (unsigned j = 1; j < 16; j++) c[j] = src[j];
        int r = gpuq_consume_bb(q->state, c, q->depth, q->jfs_id,
                                q->pending_bb);
        if (r < 0) {
            q->state->op_status = UBGDA_EP_STATUS_ERROR;
            return 1;
        }
        if (r > 0) {
            if (q->pending_reqs) q->pending_reqs--;
            settle = 1u;
        }
    }
    if (q->pending_reqs) {
        q->state->op_status = UBGDA_EP_STATUS_TIMEOUT;
        return 1;
    }
    q->pending_bb = 0u;
    q->state->op_status = UBGDA_EP_STATUS_DONE;
    __threadfence_system();
    return 0;
}

__device__ static __forceinline__ int ubgda_ep_queue_ready(
    const struct ubgda_ep_queue *q)
{
    return q && q->sq && q->cq && q->state && q->db && q->depth >= 16u &&
           q->depth <= UBGDA_EP_MAX_DEPTH &&
           ((q->depth & (q->depth - 1u)) == 0u) && q->jfs_id != 0u;
}

__device__ static __forceinline__ int ubgda_ep_handle_ready(
    const struct ubgda_ep_handle *h)
{
    return h && h->abi == UBGDA_EP_ABI && h->window_bytes > 0u &&
           h->window_bytes <= UBGDA_EP_MAX_WINDOW &&
           ubgda_ep_queue_ready(&h->put_q) &&
           ubgda_ep_queue_ready(&h->faa_q) &&
           h->put_q.depth == h->faa_q.depth;
}

/* Submit one payload WRITE. Returns 0 once WQE and doorbell are published;
 * does not wait for completion unless the ring is full and must be drained. */
__device__ static __forceinline__ int ubgda_ep_put_one(
    struct ubgda_ep_handle *h, uint32_t src_offset, uint32_t dst_offset,
    uint32_t bytes, uint32_t poll_limit)
{
    if (!ubgda_ep_handle_ready(h) || !bytes ||
        src_offset > h->window_bytes || dst_offset > h->window_bytes ||
        bytes > h->window_bytes - src_offset ||
        bytes > h->window_bytes - dst_offset)
        return 1;
    struct ubgda_ep_queue *q = &h->put_q;
    int rc = 0;
    struct gpuq_wire_params wire = h->base_put;
    uint32_t w[16] = {0};
    uint32_t pi = 0u;
    volatile uint32_t *slot = nullptr;
    if (ubgda_ep_lock(q, UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        q->state->error = 6u;
        return 1;
    }
    if (q->state->error) {
        rc = 1;
        goto out;
    }
    if (q->pending_reqs >= q->depth ||
        q->state->pi - q->state->sq_ci + 1u > q->depth) {
        if (ubgda_ep_drain_locked(q, poll_limit)) rc = 1;
    }
    if (rc || q->pending_reqs >= q->depth ||
        q->state->pi - q->state->sq_ci + 1u > q->depth) {
        q->state->op_status = UBGDA_EP_STATUS_FULL;
        q->state->error = 7u;
        rc = 1;
        goto out;
    }
    if (h->base_put.src > UINT64_MAX - ((uint64_t)src_offset + bytes) ||
        h->base_put.dst > UINT64_MAX - ((uint64_t)dst_offset + bytes)) {
        q->state->op_status = UBGDA_EP_STATUS_BADARG;
        rc = 1;
        goto out;
    }
    wire.src = h->base_put.src + src_offset;
    wire.dst = h->base_put.dst + dst_offset;
    wire.length = bytes;
    wire.stride = 0u;
    pi = q->state->pi;
    gpuq_encode(w, &wire, pi, q->depth, 0u, 1u);
    slot = q->sq + (pi & (q->depth - 1u)) * 16u;
    for (unsigned j = 1; j < 16; j++) slot[j] = w[j];
    __threadfence_system();
    slot[0] = w[0];
    __threadfence_system();
    q->state->pi = pi + 1u;
    q->state->wqe_bb = 1u;
    __threadfence_system();
    *q->db = pi + 1u;
    __threadfence_system();
    q->pending_reqs++;
    q->pending_bb = 1u;
out:
    ubgda_ep_unlock(q);
    return rc;
}

/* Submit one remote FAA counter update. All previously submitted puts are
 * drained first so the remote payload is complete before the signal lands. */
__device__ static __forceinline__ int ubgda_ep_signal_add_one(
    struct ubgda_ep_handle *h, uint32_t dst_offset, uint32_t bytes,
    uint64_t operand, uint32_t poll_limit)
{
    if (!ubgda_ep_handle_ready(h) || (bytes != 4u && bytes != 8u) ||
        dst_offset > h->window_bytes ||
        bytes > h->window_bytes - dst_offset ||
        h->scratch_offset > h->window_bytes ||
        bytes > h->window_bytes - h->scratch_offset)
        return 1;

    /* Ordering point: wait until all payload WRITEs have CQ completions. */
    struct ubgda_ep_queue *pq = &h->put_q;
    if (ubgda_ep_lock(pq, UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        pq->state->error = 6u;
        return 1;
    }
    int rc = 0;
    if (pq->pending_reqs && ubgda_ep_drain_locked(pq, poll_limit)) rc = 1;
    if (pq->state->error) rc = 1;
    ubgda_ep_unlock(pq);
    if (rc) return 1;

    struct ubgda_ep_queue *q = &h->faa_q;
    struct gpuq_wire_params wire = h->base_faa;
    uint32_t w[32] = {0};
    uint32_t pi = 0u;
    volatile uint32_t *first = nullptr;
    volatile uint32_t *second = nullptr;
    if (ubgda_ep_lock(q, UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        q->state->error = 6u;
        return 1;
    }
    if (q->state->error) {
        rc = 1;
        goto out;
    }
    /* FAA is 2 WQEBB; drain this queue if the pair does not fit. */
    if (q->pending_reqs >= q->depth / 2u ||
        q->state->pi - q->state->sq_ci + 2u > q->depth ||
        (q->state->pi & 1u)) {
        if (ubgda_ep_drain_locked(q, poll_limit)) rc = 1;
    }
    if (rc || q->pending_reqs >= q->depth / 2u ||
        q->state->pi - q->state->sq_ci + 2u > q->depth ||
        (q->state->pi & 1u)) {
        q->state->op_status = UBGDA_EP_STATUS_FULL;
        q->state->error = 7u;
        rc = 1;
        goto out;
    }
    if (h->base_faa.src > UINT64_MAX - ((uint64_t)h->scratch_offset + bytes) ||
        h->base_faa.dst > UINT64_MAX - ((uint64_t)dst_offset + bytes)) {
        q->state->op_status = UBGDA_EP_STATUS_BADARG;
        rc = 1;
        goto out;
    }
    wire.src = h->base_faa.src + h->scratch_offset;
    wire.dst = h->base_faa.dst + dst_offset;
    wire.length = bytes;
    wire.stride = 0u;
    pi = q->state->pi;
    gpuq_encode_faa(w, &wire, pi, q->depth, operand);
    first = q->sq + (pi & (q->depth - 1u)) * 16u;
    for (unsigned j = 1; j < 16; j++) first[j] = w[j];
    second = q->sq + ((pi + 1u) & (q->depth - 1u)) * 16u;
    for (unsigned j = 0; j < 16; j++) second[j] = w[16 + j];
    __threadfence_system();
    first[0] = w[0];
    __threadfence_system();
    q->state->pi = pi + 2u;
    q->state->wqe_bb = 2u;
    __threadfence_system();
    *q->db = pi + 2u;
    __threadfence_system();
    q->pending_reqs++;
    q->pending_bb = 2u;
out:
    ubgda_ep_unlock(q);
    return rc;
}

__device__ static __forceinline__ int ubgda_ep_quiet(
    struct ubgda_ep_handle *h, uint32_t poll_limit)
{
    if (!ubgda_ep_handle_ready(h)) return 1;
    int rc = 0;
    struct ubgda_ep_queue *q = &h->put_q;
    if (ubgda_ep_lock(q, UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        q->state->error = 6u;
        return 1;
    }
    if (ubgda_ep_drain_locked(q, poll_limit)) rc = 1;
    if (q->state->error) rc = 1;
    ubgda_ep_unlock(q);
    if (rc) return 1;
    q = &h->faa_q;
    if (ubgda_ep_lock(q, UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        q->state->error = 6u;
        return 1;
    }
    if (ubgda_ep_drain_locked(q, poll_limit)) rc = 1;
    if (q->state->error) rc = 1;
    ubgda_ep_unlock(q);
    return rc;
}

/* Bounded remote signal wait with a system-scope acquire fence after observing
 * the target. Mirrors the verified wait_signal acquire contract. */
__device__ static __forceinline__ int ubgda_ep_wait_signal32(
    const uint32_t *signal_ptr, uint32_t target, uint32_t poll_limit)
{
    if (!signal_ptr || !poll_limit) return 1;
    for (uint32_t i = 0; i < poll_limit; ++i) {
        uint32_t v = *reinterpret_cast<volatile const uint32_t *>(signal_ptr);
        if (v >= target) {
            __threadfence_system();
            return 0;
        }
    }
    return 1;
}

__device__ static __forceinline__ int ubgda_ep_wait_signal64(
    const uint64_t *signal_ptr, uint64_t target, uint32_t poll_limit)
{
    if (!signal_ptr || !poll_limit) return 1;
    for (uint32_t i = 0; i < poll_limit; ++i) {
        uint64_t v = *reinterpret_cast<volatile const uint64_t *>(signal_ptr);
        if (v >= target) {
            __threadfence_system();
            return 0;
        }
    }
    return 1;
}
#endif
