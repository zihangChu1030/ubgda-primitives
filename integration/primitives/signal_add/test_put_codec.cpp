/* SPDX-License-Identifier: MIT */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "gpu_put_codec.h"

int main()
{
    gpup_request req{};
    req.base.src = 0x100000000ULL;
    req.base.dst = 0x200000000ULL;
    req.base.tp_id = 0x1234;
    req.base.segment_id = 0x456;
    req.base.token = 0xabcdef;
    req.window_bytes = 1024;
    gpuq_wire_params wire{};
    uint32_t w[16];
    for (uint32_t i = 0; i < 64; i++) {
        req.src_offset = i * 7;
        req.dst_offset = i * 5;
        req.bytes = 1 + (i % 127);
        assert(gpup_prepare_wire(&req, &wire) == 0);
        gpuq_encode(w, &wire, i, 1024, 0, 1);
        assert(((uint64_t)w[15] << 32 | w[14]) == req.base.src + req.src_offset);
        assert(((uint64_t)w[11] << 32 | w[10]) == req.base.dst + req.dst_offset);
        assert(w[12] == req.bytes);
        assert(w[8] == req.base.token && (w[2] & 0xffffffu) == req.base.tp_id);
    }
    req.src_offset = 0; req.dst_offset = 0; req.bytes = 0;
    assert(gpup_prepare_wire(&req, &wire) != 0);
    req.bytes = 1025;
    assert(gpup_prepare_wire(&req, &wire) != 0);
    req.bytes = 64; req.src_offset = 1000;
    assert(gpup_prepare_wire(&req, &wire) != 0);
    req.src_offset = 0; req.dst_offset = 1000;
    assert(gpup_prepare_wire(&req, &wire) != 0);
    req.dst_offset = 0; req.base.src = UINT64_MAX - 10; req.src_offset = 11;
    assert(gpup_prepare_wire(&req, &wire) != 0);

    gpup_signal_add_request sig{};
    sig.base.src = 0x100000000ULL; /* local old-value result base */
    sig.base.dst = 0x200000000ULL; /* remote counter base */
    sig.base.tp_id = 0x1234;
    sig.base.segment_id = 0x456;
    sig.base.token = 0xabcdef;
    sig.base.target_hint = 7;
    sig.base.flags = 32;
    sig.window_bytes = 1024;
    uint32_t w32[32];
    for (uint32_t i = 0; i < 64; i++) {
        sig.bytes = (i & 1u) ? 8u : 4u;
        sig.dst_offset = i * 5;
        sig.local_offset = i * 7;
        sig.operand = 0x1122334455667788ULL + i;
        assert(gpup_prepare_signal_add(&sig, &wire) == 0);
        gpuq_encode_faa(w32, &wire, i, 1024, sig.operand);
        assert(w32[1] == (7u | (0xbu << 8)));
        assert(w32[2] == ((0x1234u & 0xffffffu) | (1u << 24)));
        assert(w32[3] == 0x456u);
        assert(w32[8] == 0xabcdefu && w32[13] == 0);
        assert(w32[12] == sig.bytes);
        assert(((uint64_t)w32[11] << 32 | w32[10]) == sig.base.dst + sig.dst_offset);
        assert(((uint64_t)w32[15] << 32 | w32[14]) == sig.base.src + sig.local_offset);
        assert(w32[16] == (uint32_t)sig.operand);
        assert(w32[17] == (sig.bytes == 8u ? (uint32_t)(sig.operand >> 32) : 0u));
        assert((w32[0] & 65535u) == ((i + 2u) & 65535u));
        for (unsigned j = 18; j < 32; j++) assert(w32[j] == 0);
    }
    sig.bytes = 2; assert(gpup_prepare_signal_add(&sig, &wire) != 0);
    sig.bytes = 16; assert(gpup_prepare_signal_add(&sig, &wire) != 0);
    sig.bytes = 8; sig.dst_offset = 1020; assert(gpup_prepare_signal_add(&sig, &wire) != 0);
    sig.dst_offset = 0; sig.local_offset = 1020; assert(gpup_prepare_signal_add(&sig, &wire) != 0);
    sig.local_offset = 0; sig.base.dst = UINT64_MAX - 5; sig.dst_offset = 4;
    assert(gpup_prepare_signal_add(&sig, &wire) != 0);

    gpuq_state st{};
    st.pi = 2; st.wqe_bb = 2;
    uint32_t c[16] = {0};
    c[0] = 4; c[1] = (7u << 16); c[2] = 0;
    assert(gpuq_consume_bb(&st, c, 1024, 7, 2u) == 1);
    assert(st.sq_ci == 2 && st.cq_ci == 1);
    std::puts("PASS_SIGNAL_ADD_CODEC: 64 FAA dynamic requests, 2-BB CQE advance and range rejection");
}
