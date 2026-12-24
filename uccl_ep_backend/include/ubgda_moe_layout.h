/* SPDX-License-Identifier: MIT
 * Shared host/device layout and deterministic routing contract for the
 * UCCL-EP-style MoE dispatch/combine smoke workload.
 */
#ifndef UBGDA_MOE_LAYOUT_H
#define UBGDA_MOE_LAYOUT_H
#include <stdint.h>

#ifdef __CUDACC__
#define UBGDA_MOE_HD __host__ __device__
#else
#define UBGDA_MOE_HD
#endif

#define UBGDA_MOE_DISPATCH 1u
#define UBGDA_MOE_COMBINE 2u
#define UBGDA_MOE_MAGIC_DISPATCH 0x4d4f4531u
#define UBGDA_MOE_MAGIC_COMBINE 0x4d4f4532u
#define UBGDA_MOE_HEADER_BYTES 16u
#define UBGDA_MOE_ALIGN 16u
#define UBGDA_MOE_MAX_EXPERTS 64u
#define UBGDA_MOE_GUARD 16u

struct ubgda_moe_layout {
    uint32_t phase;
    uint32_t num_tokens;
    uint32_t topk;
    uint32_t num_experts;
    uint32_t hidden_bytes;
    uint32_t msg_bytes;
    uint32_t max_tokens_per_expert;
    uint32_t counters_offset;
    uint32_t counters_bytes;
    uint32_t counters_count;
    uint32_t slots_offset;
    uint32_t slots_bytes;
    uint32_t slot_count;
    uint32_t source_slots_bytes;
    uint32_t scratch_offset;
    uint32_t source_total_bytes;
    uint32_t remote_total_bytes;
    uint32_t window_bytes;
};

UBGDA_MOE_HD static inline uint32_t ubgda_moe_align16(uint32_t v)
{
    return (v + (UBGDA_MOE_ALIGN - 1u)) & ~(UBGDA_MOE_ALIGN - 1u);
}

UBGDA_MOE_HD static inline uint32_t ubgda_moe_expert_for_token(
    uint32_t token, uint32_t k, uint32_t topk, uint32_t num_experts)
{
    return (token * topk + k) % num_experts;
}

UBGDA_MOE_HD static inline uint8_t ubgda_moe_payload_byte(
    uint32_t phase, uint32_t token, uint32_t expert, uint32_t idx)
{
    uint32_t x = phase * 0x9e3779b1u ^ token * 0x85ebca6bu ^
                 expert * 0xc2b2ae35u ^ idx * 0x27d4eb2fu;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return (uint8_t)(x ^ 0x5au);
}

UBGDA_MOE_HD static inline void ubgda_moe_fill_message(
    uint8_t *dst, uint32_t phase, uint32_t token, uint32_t expert,
    uint32_t seq, uint32_t hidden_bytes, uint32_t msg_bytes)
{
    uint32_t magic = phase == UBGDA_MOE_DISPATCH
                         ? UBGDA_MOE_MAGIC_DISPATCH
                         : UBGDA_MOE_MAGIC_COMBINE;
    uint32_t hdr[4] = {magic, token, expert, seq};
    for (uint32_t i = 0; i < 16u && i < msg_bytes; ++i)
        dst[i] = ((uint8_t *)hdr)[i];
    for (uint32_t i = UBGDA_MOE_HEADER_BYTES;
         i < UBGDA_MOE_HEADER_BYTES + hidden_bytes && i < msg_bytes; ++i)
        dst[i] = ubgda_moe_payload_byte(phase, token, expert,
                                        i - UBGDA_MOE_HEADER_BYTES);
    /* Padding bytes are deterministic too; receiver compares the whole slot. */
    for (uint32_t i = UBGDA_MOE_HEADER_BYTES + hidden_bytes; i < msg_bytes; ++i)
        dst[i] = (uint8_t)(0xd0u ^ (phase * 13u) ^ token ^ (expert << 3) ^ i);
}

/* Returns 0 on success, negative on invalid configuration/capacity. */
UBGDA_MOE_HD static inline int ubgda_moe_layout_compute(
    uint32_t phase, uint32_t num_tokens, uint32_t topk,
    uint32_t num_experts, uint32_t hidden_bytes,
    uint32_t max_tokens_per_expert, uint32_t window_bytes,
    struct ubgda_moe_layout *out)
{
    if (!out || (phase != UBGDA_MOE_DISPATCH && phase != UBGDA_MOE_COMBINE) ||
        !num_tokens || !hidden_bytes || !window_bytes)
        return -1;
    if (phase == UBGDA_MOE_DISPATCH) {
        if (!topk || !num_experts || num_experts > UBGDA_MOE_MAX_EXPERTS ||
            !max_tokens_per_expert || topk > num_experts)
            return -2;
    } else {
        if (topk != 0 && topk > num_experts) return -3;
        num_experts = 1;
        max_tokens_per_expert = num_tokens;
        topk = 1;
    }
    uint32_t msg_bytes = ubgda_moe_align16(UBGDA_MOE_HEADER_BYTES + hidden_bytes);
    if (msg_bytes < UBGDA_MOE_HEADER_BYTES || msg_bytes < hidden_bytes ||
        msg_bytes > 16384u)
        return -4;

    uint32_t counters_count = phase == UBGDA_MOE_DISPATCH ? num_experts : 1u;
    uint32_t msgs = phase == UBGDA_MOE_DISPATCH ? num_tokens * topk : num_tokens;
    uint64_t counters_bytes64 = ubgda_moe_align16(counters_count * 8u);
    if (counters_bytes64 < 16u) counters_bytes64 = 16u;
    uint32_t counters_bytes = (uint32_t)counters_bytes64;
    uint32_t slot_count = phase == UBGDA_MOE_DISPATCH
                              ? num_experts * max_tokens_per_expert
                              : num_tokens;

    /* Simulate routing to reject configurations that overflow an expert. */
    uint32_t counts[UBGDA_MOE_MAX_EXPERTS];
    for (uint32_t i = 0; i < UBGDA_MOE_MAX_EXPERTS; ++i) counts[i] = 0;
    if (phase == UBGDA_MOE_DISPATCH) {
        for (uint32_t t = 0; t < num_tokens; ++t)
            for (uint32_t k = 0; k < topk; ++k) {
                uint32_t e = ubgda_moe_expert_for_token(t, k, topk, num_experts);
                if (++counts[e] > max_tokens_per_expert) return -5;
            }
    }

    uint64_t slots_bytes64 = (uint64_t)slot_count * msg_bytes;
    uint64_t source_slots64 = (uint64_t)msgs * msg_bytes;
    uint64_t scratch64 = ubgda_moe_align16((uint32_t)source_slots64);
    uint64_t remote_total64 = counters_bytes + slots_bytes64;
    uint64_t source_total64 = scratch64 + 16u;
    if (source_slots64 > 0xffffffffu || slots_bytes64 > 0xffffffffu ||
        remote_total64 > window_bytes || source_total64 > window_bytes ||
        slots_bytes64 + counters_bytes > 0xffffffffu)
        return -6;

    out->phase = phase;
    out->num_tokens = num_tokens;
    out->topk = topk;
    out->num_experts = phase == UBGDA_MOE_DISPATCH ? num_experts : 1u;
    out->hidden_bytes = hidden_bytes;
    out->msg_bytes = msg_bytes;
    out->max_tokens_per_expert =
        phase == UBGDA_MOE_DISPATCH ? max_tokens_per_expert : num_tokens;
    out->counters_offset = 0;
    out->counters_bytes = counters_bytes;
    out->counters_count = counters_count;
    out->slots_offset = counters_bytes;
    out->slots_bytes = (uint32_t)slots_bytes64;
    out->slot_count = slot_count;
    out->source_slots_bytes = (uint32_t)source_slots64;
    out->scratch_offset = (uint32_t)scratch64;
    out->source_total_bytes = (uint32_t)source_total64;
    out->remote_total_bytes = (uint32_t)remote_total64;
    out->window_bytes = window_bytes;
    return 0;
}
#endif
