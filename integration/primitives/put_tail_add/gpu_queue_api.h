/* SPDX-License-Identifier: MIT */
#ifndef UDMA_GPU_QUEUE_API_H
#define UDMA_GPU_QUEUE_API_H
#include <stdint.h>
#include "urma_types.h"
#define GPUQ_ABI 0x47515131u
/* Private opcode, pinned to the bundled provider patch. */
#define GPUQ_CTL 14u
enum gpuq_action { GPUQ_QUERY=0, GPUQ_CREATE, GPUQ_GOLDEN, GPUQ_RING,
                   GPUQ_ACK, GPUQ_DESTROY, GPUQ_RECONCILE };
struct gpuq_request {
    uint32_t abi, action;
    uint64_t sq_va, cq_va, jfs, jfc, wr;
    uint32_t depth, pi, ci;
};
/* Unified response ABI: all integrated primitive variants and the single
 * unified provider patch use this layout.  Older stand-alone branches had a
 * smaller golden[16] array (for one-WQEBB requests); the integrated provider
 * fills golden_wqe_bb and up to 32 dwords so multi-WQEBB FAA golden data is
 * also available. */
struct gpuq_response {
    uint32_t abi, depth, jfs_id, jfc_id;
    uint64_t jfs, jfc, cpu_db, cq_record, db_map_base;
    uint32_t db_map_bytes;
    uint32_t golden_wqe_bb;
    uint32_t golden[32];
};
#endif
