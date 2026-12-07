/* SPDX-License-Identifier: MIT
 * WQE/SGE layout excerpt based on gjiee/UMDK_Metax
 * commit feb417a974c16f3fc7eefbc70a3716de5d19aff8:
 * src/urma/hw/udma/udma_u_jfs.h and udma_u_common.h.
 * Copyright (c) 2025 HiSilicon Technologies Co., Ltd. All rights reserved.
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * Probe-only layout; not a stable URMA public ABI or production encoder.
 */
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

namespace wqe_probe {
struct CpuControl {
    uint32_t sqe_bb_idx : 16;
    uint32_t flag : 7;
    uint32_t udf_flag : 1;
    uint32_t rsv0 : 3;
    uint32_t nf : 1;
    uint32_t token_en : 1;
    uint32_t rmt_jetty_type : 2;
    uint32_t owner : 1;
    uint32_t target_hint : 8;
    uint32_t opcode : 8;
    uint32_t rsv1 : 6;
    uint32_t inline_msg_len : 10;
    uint32_t tp_id : 24;
    uint32_t sge_num : 8;
    uint32_t rmt_jetty_or_seg_id : 20;
    uint32_t rsv2 : 12;
    uint8_t rmt_eid[16];
    uint32_t rmt_token_value;
    uint32_t udf_type : 8;
    uint32_t reduce_data_type : 4;
    uint32_t reduce_opcode : 4;
    uint32_t rsv3 : 16;
    uint32_t rmt_addr_l_or_token_id;
    uint32_t rmt_addr_h_or_token_value;
};
struct CpuSge { uint32_t length, token_id; uint64_t va; };
struct CpuWqe { CpuControl control; CpuSge sge; };
struct alignas(64) Bytes { uint32_t word[16]; };
struct Params {
    uint32_t sqe_index, pi, depth, flags, token_en, remote_type;
    uint32_t target_hint, tp_id, segment_id, token_value;
    uint8_t le_eid[16];
    uint64_t remote_va, source_va;
    uint32_t length;
};
static_assert(sizeof(CpuControl) == 48, "Unexpected host control layout");
static_assert(offsetof(CpuControl, rmt_eid) == 16, "Unexpected EID offset");
static_assert(offsetof(CpuControl, rmt_token_value) == 32, "Unexpected token offset");
static_assert(offsetof(CpuControl, rmt_addr_l_or_token_id) == 40, "Unexpected address offset");
static_assert(sizeof(CpuSge) == 16 && offsetof(CpuSge, va) == 8, "Unexpected SGE layout");
static_assert(sizeof(CpuWqe) == 64 && offsetof(CpuWqe, sge) == 48, "Unexpected WQE size");
static_assert(sizeof(Bytes) == 64, "Unexpected probe output size");

inline bool little_endian_host() {
    const uint32_t x = 1;
    return *reinterpret_cast<const uint8_t *>(&x) == 1;
}

inline Params params_for(uint32_t i) {
    static const uint32_t pi_edges[] = {0u,1u,255u,256u,511u,512u,65535u,65536u,0xfffffffeu};
    static const uint32_t lengths[] = {1u,4u,63u,64u,65u,4095u,4096u,1048576u};
    Params p{};
    p.pi = pi_edges[i % 9];
    p.depth = 256;
    // For the single-WQEBB deferred-post form, record the advanced PI.
    p.sqe_index = (p.pi + 1u) & 0xffffu;
    p.flags = 1u << 5; // Local completion enabled; no inline data.
    p.token_en = i & 1u;
    p.remote_type = i % 3u;
    p.target_hint = i & 0xffu;
    p.tp_id = (0xffff00u + i) & 0xffffffu;
    p.segment_id = (0xfff00u + i) & 0xfffffu;
    p.token_value = 0x89abcdefu ^ (i * 0x9e3779b9u);
    for (unsigned j = 0; j < 16; ++j) p.le_eid[j] = static_cast<uint8_t>(i * 17u + j * 11u);
    // Synthetic addresses only: NEVER submit this descriptor to a live device.
    p.source_va = UINT64_C(0x1234567800000000) + static_cast<uint64_t>(i) * 64;
    p.remote_va = UINT64_C(0x2345678900000000) + static_cast<uint64_t>(i) * 128;
    p.length = lengths[i % 8];
    return p;
}

inline Bytes cpu_reference(const Params &p) {
    CpuWqe w{};
    w.control.sqe_bb_idx = p.sqe_index;
    w.control.flag = p.flags;
    w.control.token_en = p.token_en;
    w.control.rmt_jetty_type = p.remote_type;
    w.control.owner = (p.pi & p.depth) == 0 ? 1 : 0;
    w.control.target_hint = p.target_hint;
    w.control.opcode = 3; // UDMA_OPCODE_WRITE in the pinned source revision.
    w.control.tp_id = p.tp_id;
    w.control.sge_num = 1;
    w.control.rmt_jetty_or_seg_id = p.segment_id;
    std::memcpy(w.control.rmt_eid, p.le_eid, 16);
    w.control.rmt_token_value = p.token_value;
    w.control.rmt_addr_l_or_token_id = static_cast<uint32_t>(p.remote_va);
    w.control.rmt_addr_h_or_token_value = static_cast<uint32_t>(p.remote_va >> 32);
    w.sge.length = p.length;
    // The selected WRITE builder does not assign this SGE word; use a zeroed queue.
    w.sge.token_id = 0;
    w.sge.va = p.source_va;
    Bytes bytes{};
    std::memcpy(&bytes, &w, sizeof(bytes));
    return bytes;
}
} // namespace wqe_probe
