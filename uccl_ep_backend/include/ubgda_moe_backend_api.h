/* SPDX-License-Identifier: MIT */
#ifndef UBGDA_MOE_BACKEND_API_H
#define UBGDA_MOE_BACKEND_API_H
#include <stdint.h>
#include "ubgda_ep_codec.h"
#include "ubgda_moe_layout.h"

#define UBGDA_MOE_BACKEND_ABI 1u
#define UBGDA_MOE_QUEUES 2u

struct ubgda_moe_backend_api {
    uint32_t abi;
    int (*open)(unsigned gpu, unsigned depth, void **handle,
                uint64_t sq[UBGDA_MOE_QUEUES], uint64_t cq[UBGDA_MOE_QUEUES],
                uint64_t *payload);
    int (*attach_db_q)(void *handle, unsigned queue, void *mapping_base,
                       uint32_t mapping_bytes, uint32_t db_offset,
                       uint64_t *gpu_db);
    int (*configure)(void *handle, const struct gpuq_wire_params *base_put,
                     const struct gpuq_wire_params *base_faa,
                     uint32_t window_bytes, uint32_t scratch_offset,
                     const uint32_t jfs_ids[UBGDA_MOE_QUEUES]);
    int (*run_phase)(void *handle, const struct ubgda_moe_layout *layout,
                     uint32_t poll_limit,
                     struct gpuq_state states[UBGDA_MOE_QUEUES]);
    int (*read_payload)(void *handle, uint32_t offset, void *host,
                        uint32_t bytes);
    int (*close)(void *handle);
};

typedef const struct ubgda_moe_backend_api *(*ubgda_moe_get_api_fn)(void);
#endif
