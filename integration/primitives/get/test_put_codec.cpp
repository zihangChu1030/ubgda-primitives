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

    gpup_get_request get{};
    get.base.src = 0x100000000ULL; /* local destination base */
    get.base.dst = 0x200000000ULL; /* remote source base */
    get.base.tp_id = 0x1234;
    get.base.segment_id = 0x456;
    get.base.token = 0xabcdef;
    get.base.target_hint = 9;
    get.base.flags = 16;
    get.window_bytes = 1024;
    for (uint32_t i = 0; i < 64; i++) {
        get.src_offset = i * 7;   /* remote source offset */
        get.dst_offset = i * 5;   /* local VRAM destination offset */
        get.bytes = 1 + (i % 127);
        assert(gpup_prepare_get_wire(&get, &wire) == 0);
        gpuq_encode_read(w, &wire, i, 1024);
        assert(w[1] == ((9u & 255u) | (6u << 8)));
        assert(w[2] == ((0x1234u & 0xffffffu) | (1u << 24)));
        assert(w[3] == 0x456u);
        assert(w[8] == 0xabcdefu);
        assert(w[12] == get.bytes && w[13] == 0);
        assert(((uint64_t)w[11] << 32 | w[10]) == get.base.dst + get.src_offset);
        assert(((uint64_t)w[15] << 32 | w[14]) == get.base.src + get.dst_offset);
        assert(((w[0] >> 16) & 127u) == 16u);
        assert((w[0] & 65535u) == ((i + 1u) & 65535u));
    }
    get.src_offset = 0; get.dst_offset = 0; get.bytes = 0;
    assert(gpup_prepare_get_wire(&get, &wire) != 0);
    get.bytes = 1025;
    assert(gpup_prepare_get_wire(&get, &wire) != 0);
    get.bytes = 64; get.src_offset = 1000;
    assert(gpup_prepare_get_wire(&get, &wire) != 0);
    get.src_offset = 0; get.dst_offset = 1000;
    assert(gpup_prepare_get_wire(&get, &wire) != 0);
    get.dst_offset = 0; get.base.dst = UINT64_MAX - 10; get.src_offset = 11;
    assert(gpup_prepare_get_wire(&get, &wire) != 0);
    std::puts("PASS_PUT_CODEC: 64 dynamic WRITE + 64 dynamic READ requests plus range/overflow rejection");
}
