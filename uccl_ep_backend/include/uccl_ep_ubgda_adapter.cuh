/* SPDX-License-Identifier: MIT
 * Drop-in UCCL-EP device-transfer shim for the UBGDA backend.
 *
 * Scope: the low-latency dispatch/combine data path in UCCL-EP, which calls
 * put_nbi_warp() for payload writes and atomic_nonfetch_add() for remote count
 * updates. The host must populate the channel-address array with pointers to
 * ubgda_ep_handle objects (one per remote rank/queue) instead of D2H handles.
 * The UBGDA adapter has its own device queue/completion lifecycle; the old CPU
 * proxy commands (QUIET/BARRIER/transfer commands) are not mixed into it.
 */
#ifndef UCCL_EP_UBGDA_ADAPTER_CUH
#define UCCL_EP_UBGDA_ADAPTER_CUH
#include <stddef.h>
#include "ubgda_uccl_ep_device.cuh"

namespace uccl_ep_ubgda {

__device__ static __forceinline__ struct ubgda_ep_handle *select_handle(
    uint64_t const *handles, int num_handles, int dst_rank, int expert_idx)
{
    if (!handles || num_handles <= 0) return nullptr;
    int idx = dst_rank >= 0 ? (dst_rank % num_handles)
                            : (expert_idx % num_handles);
    return reinterpret_cast<struct ubgda_ep_handle *>(
        static_cast<uintptr_t>(handles[idx]));
}

/* Mirrors UCCL-EP's put_nbi_warp parameter contract. req_lptr/req_rptr are
 * offsets relative to the local/remote registered UBGDA windows. */
template <bool use_normal_mode = false>
__device__ static __forceinline__ void put_nbi_warp(
    uint64_t req_rptr, uint64_t req_lptr, size_t bytes, int dst_rank,
    int expert_idx, int lane_id, int message_idx,
    uint64_t const *handles, int num_handles, bool is_combine,
    int low_latency_buffer_idx = 0, uint64_t atomic_offset = 0,
    uint64_t atomic_val = 0, int num_tokens = 1)
{
    (void)use_normal_mode;
    (void)message_idx;
    (void)is_combine;
    (void)low_latency_buffer_idx;
    (void)atomic_offset;
    (void)atomic_val;
    (void)num_tokens;
    if (lane_id != 0) return;
    struct ubgda_ep_handle *h =
        select_handle(handles, num_handles, dst_rank, expert_idx);
    if (!h || req_lptr > UINT32_MAX || req_rptr > UINT32_MAX ||
        bytes > UINT32_MAX) {
        if (h && h->put_q.state) h->put_q.state->error = 8u;
        return;
    }
    if (ubgda_ep_put_one(h, (uint32_t)req_lptr, (uint32_t)req_rptr,
                         (uint32_t)bytes, UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        if (h->put_q.state) h->put_q.state->error = 8u;
    }
}

/* Mirrors UCCL-EP's remote non-fetch atomic add. UCCL calls this after payload
 * writes; ubgda_ep_signal_add_one() drains the put queue first. */
template <bool use_normal_mode = false>
__device__ static __forceinline__ void atomic_nonfetch_add(
    uint64_t rptr, uint64_t atomic_base_addr, int const &value, int dst_rank,
    int warp_id, bool is_local_copy = false,
    uint64_t const *handles = nullptr, int num_handles = 0,
    bool is_combine = true, int low_latency_buffer_idx = 0,
    bool skip_remote = false)
{
    (void)is_combine;
    (void)low_latency_buffer_idx;
    if (is_local_copy) {
        atomicAdd(reinterpret_cast<unsigned long long *>(rptr),
                  static_cast<unsigned long long>(value));
        return;
    }
    if (use_normal_mode && skip_remote) return;
    if (rptr < atomic_base_addr) return;
    struct ubgda_ep_handle *h =
        select_handle(handles, num_handles, dst_rank, warp_id);
    if (!h) return;
    uint64_t off = rptr - atomic_base_addr;
    if (off > UINT32_MAX) {
        if (h->faa_q.state) h->faa_q.state->error = 9u;
        return;
    }
    /* UCCL low-latency internode counters are 64-bit. */
    uint64_t operand = static_cast<uint64_t>(static_cast<int64_t>(value));
    if (ubgda_ep_signal_add_one(h, (uint32_t)off, 8u, operand,
                                UBGDA_EP_DEFAULT_POLL_LIMIT)) {
        if (h->faa_q.state) h->faa_q.state->error = 9u;
    }
}

__device__ static __forceinline__ void quiet(uint64_t const *handles,
                                             int num_handles,
                                             int nvl_rank = -1,
                                             int label = -1)
{
    (void)nvl_rank;
    (void)label;
    if (!handles || num_handles <= 0) return;
    for (int i = 0; i < num_handles; ++i) {
        struct ubgda_ep_handle *h = reinterpret_cast<struct ubgda_ep_handle *>(
            static_cast<uintptr_t>(handles[i]));
        if (h) ubgda_ep_quiet(h, UBGDA_EP_DEFAULT_POLL_LIMIT);
    }
}

}  // namespace uccl_ep_ubgda
#endif
