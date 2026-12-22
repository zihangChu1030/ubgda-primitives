/* SPDX-License-Identifier: MIT */
#ifndef GPUQ_BACKEND_API_H
#define GPUQ_BACKEND_API_H
#include <stdint.h>
#include "queue_codec.h"
#define GPUQ_BACKEND_ABI 1u
struct gpuq_backend_api {
    uint32_t abi;
    int (*open)(unsigned gpu, unsigned depth, void **handle, uint64_t *sq, uint64_t *cq);
    int (*encode)(void *handle, const struct gpuq_wire_params *params,
                  unsigned count, struct gpuq_state *state, uint32_t *first, uint32_t *last);
    int (*poll)(void *handle, unsigned jfs_id, struct gpuq_state *state);
    int (*close)(void *handle);
};
typedef const struct gpuq_backend_api *(*gpuq_get_api_fn)(void);
#endif
