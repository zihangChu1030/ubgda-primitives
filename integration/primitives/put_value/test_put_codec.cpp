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

    gpup_value_request value{};
    value.base.flags = 0x60; /* complete + inline */
    value.base.token_en = 1;
    value.base.remote_type = 1;
    value.base.target_hint = 7;
    value.base.tp_id = 0x123456;
    value.base.segment_id = 0x54321;
    value.base.token = 0x89abcdef;
    value.base.dst = 0x1234567800001000ULL;
    value.dst_offset = 12;
    value.value = 0xdeadbeef;
    value.window_bytes = 64;
    assert(gpup_prepare_value_wire(&value, &wire) == 0);
    gpuq_encode_inline_write(w, &wire, 3, 1024, value.value);
    assert((w[0] & 0xffffu) == 4u);
    assert(((w[0] >> 16) & 0x7fu) == 0x60u);
    assert(w[1] == (7u | (3u << 8) | (4u << 22)));
    assert((w[2] >> 24) == 0u);
    assert(w[8] == value.base.token);
    assert(((uint64_t)w[11] << 32 | w[10]) == value.base.dst + value.dst_offset);
    assert(w[12] == value.value);
    value.dst_offset = 61;
    assert(gpup_prepare_value_wire(&value, &wire) != 0);
    value.dst_offset = 0; value.base.dst = UINT64_MAX - 2;
    assert(gpup_prepare_value_wire(&value, &wire) != 0);
    std::puts("PASS_PUT_CODEC: dynamic WRITE + inline 32-bit WRITE layout/bounds");
}
