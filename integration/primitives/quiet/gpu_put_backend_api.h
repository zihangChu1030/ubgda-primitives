/* SPDX-License-Identifier: MIT */
#ifndef GPU_PUT_BACKEND_API_H
#define GPU_PUT_BACKEND_API_H

#include <stdint.h>
#include "gpu_put_codec.h"

#define GPUP_BACKEND_ABI 2u

struct gpup_backend_api {
    uint32_t abi;
    int (*open)(unsigned gpu, unsigned depth, void **handle,
                uint64_t *sq, uint64_t *cq, uint64_t *payload);
    int (*attach_db)(void *handle, void *mapping_base, uint32_t mapping_bytes,
                     uint32_t db_offset, uint64_t *gpu_db);
    int (*init_payload)(void *handle, uint32_t window_bytes);
    int (*put)(void *handle, const struct gpup_request *request,
               struct gpuq_state *state, uint32_t wqe[16]);
    int (*put_quiet)(void *handle, unsigned jfs_id, const struct gpup_request *request,
                     uint32_t batch, uint32_t poll_limit,
                     struct gpuq_state *state);
    int (*read_wqe)(void *handle, uint32_t pi, uint32_t wqe[16]);
    int (*read_payload)(void *handle, uint32_t offset, void *host, uint32_t bytes);
    int (*poll)(void *handle, unsigned jfs_id, struct gpuq_state *state);
    int (*close)(void *handle);
};

typedef const struct gpup_backend_api *(*gpup_get_api_fn)(void);

#endif
