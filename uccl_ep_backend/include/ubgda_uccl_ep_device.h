/* SPDX-License-Identifier: MIT
 * Host/device ABI for the UCCL-EP UBGDA backend adapter.
 *
 * Two independent GPU queues are used per peer:
 *   put_q: one-WQEBB RDMA WRITE payload operations;
 *   faa_q: two-WQEBB remote FADD (FAA) counter updates.
 * Keeping FAA on its own queue means pi is always even and the verified
 * 2-WQEBB completion path is never mixed with 1-WQEBB writes. The adapter
 * drains put_q before submitting an FAA so remote payload is complete before
 * its count/tail signal is published.
 */
#ifndef UBGDA_UCCL_EP_DEVICE_H
#define UBGDA_UCCL_EP_DEVICE_H
#include <stdint.h>
#include "ubgda_ep_codec.h"

#define UBGDA_EP_ABI 1u
#define UBGDA_EP_MAX_DEPTH 4096u
#define UBGDA_EP_MAX_WINDOW 65504u
#define UBGDA_EP_DEFAULT_POLL_LIMIT 20000000u
#define UBGDA_EP_SETTLE_CYCLES 200000ULL

/* device-origin op_status values (queue/quiet diagnostics) */
#define UBGDA_EP_STATUS_IDLE 0u
#define UBGDA_EP_STATUS_DONE 1u
#define UBGDA_EP_STATUS_TIMEOUT 2u
#define UBGDA_EP_STATUS_ERROR 3u
#define UBGDA_EP_STATUS_FULL 4u
#define UBGDA_EP_STATUS_BADARG 5u

struct ubgda_ep_queue {
    uint32_t *sq;
    const uint32_t *cq;
    struct gpuq_state *state;
    volatile uint32_t *db;
    uint32_t depth;
    uint32_t jfs_id;
    /* Device-side producer lock and pending completion accounting. */
    uint32_t lock;
    uint32_t pending_reqs;
    uint32_t pending_bb;
    uint32_t reserved;
};

struct ubgda_ep_handle {
    uint32_t abi;
    uint32_t window_bytes;
    uint32_t scratch_offset; /* local window offset for FAA old-value result */
    uint32_t reserved[5];
    struct gpuq_wire_params base_put;
    struct gpuq_wire_params base_faa;
    struct ubgda_ep_queue put_q;
    struct ubgda_ep_queue faa_q;
};
#endif
