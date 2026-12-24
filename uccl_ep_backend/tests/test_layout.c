#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ubgda_moe_layout.h"

static void fill_expected_dispatch(struct ubgda_moe_layout const *l,
                                   uint8_t *window, uint32_t *counts)
{
    memset(counts, 0, sizeof(uint32_t) * UBGDA_MOE_MAX_EXPERTS);
    for (uint32_t t = 0; t < l->num_tokens; ++t) {
        for (uint32_t k = 0; k < l->topk; ++k) {
            uint32_t e = ubgda_moe_expert_for_token(t, k, l->topk,
                                                     l->num_experts);
            uint32_t slot = counts[e]++;
            uint8_t *dst = window + l->slots_offset +
                           ((size_t)e * l->max_tokens_per_expert + slot) *
                               l->msg_bytes;
            ubgda_moe_fill_message(dst, l->phase, t, e, k, l->hidden_bytes,
                                   l->msg_bytes);
        }
    }
}

int main(void)
{
    struct ubgda_moe_layout l;
    assert(ubgda_moe_layout_compute(UBGDA_MOE_DISPATCH, 8, 2, 4, 64, 4, 4096,
                                    &l) == 0);
    assert(l.msg_bytes == 80);
    assert(l.slots_offset == 32);
    assert(l.slots_bytes == 4 * 4 * 80);
    assert(l.remote_total_bytes == 32 + 4 * 4 * 80);
    assert(l.source_slots_bytes == 16 * 80);
    assert(l.scratch_offset % 16 == 0);
    assert(l.source_total_bytes <= 4096);
    assert(l.counters_count == 4);

    uint8_t window[4096];
    memset(window, 0xa5, sizeof(window));
    uint32_t counts[UBGDA_MOE_MAX_EXPERTS];
    fill_expected_dispatch(&l, window, counts);
    uint32_t sum = 0;
    for (uint32_t e = 0; e < l.num_experts; ++e) {
        assert(counts[e] <= l.max_tokens_per_expert);
        sum += counts[e];
    }
    assert(sum == 8 * 2);

    /* Header must encode little-endian magic/token/expert/seq. */
    uint8_t *msg0 = window + l.slots_offset;
    uint32_t hdr[4];
    memcpy(hdr, msg0, sizeof(hdr));
    assert(hdr[0] == UBGDA_MOE_MAGIC_DISPATCH);
    assert(hdr[1] == 0 && hdr[2] == 0 && hdr[3] == 0);

    /* Combine layout: one counter and token-indexed slots. */
    assert(ubgda_moe_layout_compute(UBGDA_MOE_COMBINE, 8, 0, 1, 64, 8, 4096,
                                    &l) == 0);
    assert(l.counters_count == 1);
    assert(l.slots_offset == 16);
    assert(l.slots_bytes == 8 * 80);
    assert(l.source_total_bytes <= 4096);

    /* Capacity rejection: 8 tokens * topk 2 over 4 experts needs at least 4
     * slots per expert for the deterministic balanced routing above. */
    assert(ubgda_moe_layout_compute(UBGDA_MOE_DISPATCH, 8, 2, 4, 64, 2, 4096,
                                    &l) < 0);
    /* Window rejection. */
    assert(ubgda_moe_layout_compute(UBGDA_MOE_DISPATCH, 8, 2, 4, 64, 4, 512,
                                    &l) < 0);
    /* Pattern is deterministic and phase-dependent. */
    assert(ubgda_moe_payload_byte(1, 2, 3, 4) ==
           ubgda_moe_payload_byte(1, 2, 3, 4));
    assert(ubgda_moe_payload_byte(1, 2, 3, 4) !=
           ubgda_moe_payload_byte(2, 2, 3, 4));

    puts("PASS_UBGDA_MOE_LAYOUT");
    return 0;
}
