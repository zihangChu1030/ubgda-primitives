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

    gpup_request t{};
    t.tail_op = 1;
    t.base.src = 0x100000000ULL;
    t.base.dst = 0x200000000ULL;
    t.base.tp_id = 0x123456;
    t.base.segment_id = 0xabcde;
    t.base.token = 0x11223344;
    t.base.eid[0] = 0xaabbccdd;
    t.base.atomic_token_id = 0xabcde;
    t.base.atomic_token_value = 0x112233;
    t.window_bytes = 1024;
    t.src_offset = 32; t.dst_offset = 64; t.bytes = 300;
    t.tail_offset = 512; t.notify_data = 0x0102030405060708ULL;
    assert(gpup_prepare_tail_wire(&t, &wire) == 0);
    assert(wire.src == t.base.src + 32);
    assert(wire.dst == t.base.dst + 64);
    assert(wire.tail_dst == t.base.dst + 512);
    assert(wire.notify_data == t.notify_data && wire.length == 300);
    uint32_t tw[16] = {};
    gpuq_encode_tail_add(tw, &wire, 7, 1024);
    assert((tw[0] & 0xffffu) == 8u && (tw[0] >> 31) == 1u);
    assert(((tw[1] >> 8) & 0xffu) == 0x19u);
    assert((tw[2] & 0xffffffu) == 0x123456u && (tw[2] >> 24) == (300u & 0xffu));
    assert((tw[3] & 0xfffffu) == 0xabcdeu && ((tw[3] >> 20) & 0x3ffu) == (300u >> 8));
    assert(tw[4] == 0xaabbccdd && tw[5] == 0x11223344u);
    assert(tw[6] == (uint32_t)wire.dst && tw[7] == (uint32_t)(wire.dst >> 32));
    assert(tw[8] == 0xabcdeu && tw[9] == 0x112233u);
    assert(tw[10] == (uint32_t)wire.tail_dst && tw[11] == (uint32_t)(wire.tail_dst >> 32));
    assert(tw[12] == 0x05060708u && tw[13] == 0x01020304u);
    assert(tw[14] == (uint32_t)wire.src && tw[15] == (uint32_t)(wire.src >> 32));
    t.bytes = 1024; t.window_bytes = 2048; t.dst_offset = 0; t.tail_offset = 1024;
    assert(gpup_prepare_tail_wire(&t, &wire) == 0);
    gpuq_encode_tail_add(tw, &wire, 1023, 1024);
    assert((tw[0] & 0xffffu) == 1024u && (tw[0] >> 31) == 1u);
    assert((tw[2] >> 24) == 0u && ((tw[3] >> 20) & 0x3ffu) == 4u);
    t.tail_offset = 1025; assert(gpup_prepare_tail_wire(&t, &wire) != 0);
    t.tail_offset = 1024; t.tail_op = 0; assert(gpup_prepare_tail_wire(&t, &wire) != 0);
    t.tail_op = 1; t.bytes = 64; t.dst_offset = 480; t.tail_offset = 512;
    assert(gpup_prepare_tail_wire(&t, &wire) != 0);
    t.dst_offset = 0; t.tail_offset = 2044;
    assert(gpup_prepare_tail_wire(&t, &wire) != 0);
    t.tail_offset = 512; t.base.dst = UINT64_MAX - 10;
    assert(gpup_prepare_tail_wire(&t, &wire) != 0);
    std::puts("PASS_PUT_CODEC: 64 dynamic requests, put_tail_add 0x19 encoding plus range/overflow rejection");
}
