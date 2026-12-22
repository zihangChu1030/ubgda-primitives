# `put_tail_add`（payload + 尾计数融合）验证设计

**目标语义：** 一条 payload WRITE 在远端数据落地的有序位置推进一个 tail/count。它是 UCCL 某些数据路径的融合优化，不是第一版 EP backend 的必需原语。

**当前状态：** 已补齐 `GPUP_OP=put_tail_add`，并把较新 UMDK 的 `URMA_OPC_WRITE_ATOMIC` → `UDMA_OPCODE_WRITE_WITH_ATOMICSTORE_ADD (0x19)` 编码路径 backport 到 pinned provider patch：`udma_u_jfs.c/.h` 增加 1-WQEBB fill/golden 路径、18-bit payload length 拆分、`atomic_add_en` 能力传递（`udma_u_ops.c` 从 `udma_create_ctx_resp` 复制）；provider `GPUQ_GOLDEN` 对 `URMA_OPC_WRITE_ATOMIC` 要求 `atomic_add_en` 为真，否则返回 `EOPNOTSUPP`，probe 明确打印 `BLOCKED_ATOMIC_ADD_CAP` 并在 GPU 提交前停止。GPU 端 `gpuq_encode_tail_add` 生成 64-byte WQE 并与 provider golden 逐字节比较；probe 用 `URMA_OPC_WRITE_ATOMIC`（1 个 local src SGE、2 个 remote dst SGE：payload 与 8 字节对齐 tail counter）生成 golden，sender 提交后接收端在 sender 等 CQ 的同时轮询 tail counter 从 `TAIL_INIT` 加到 `TAIL_INIT+GPUP_TAIL_DELTA`，一观测到目标值立即校验 payload pattern、完整窗口与 guard。**尚未在目标 MACA/UDMA 上编译和实机验证；UDMA WQE 不编码 tail counter 宽度，当前探针按 UCCL 的 8-byte aligned int64 tail 契约固定 8 字节 counter，硬件真实加法宽度、payload-before-tail 中间顺序、capability/driver 行为与性能收益都需上机确认。** 该分支尚未做 `put + signal_add` 分解对照和性能对比；可分别在对应分支验证后再合测。

## 逐步做什么

1. **写明协议契约。** payload 长度/目标、tail counter 宽度/位置、每个请求的 delta、重复/乱序处理、接收端消费规则都要固定。首版建议单请求 delta=1。
2. **跑分解对照。** 同一 payload 先单独 `put`，再单独 `signal_add`；接收端等 signal 后验证 payload。保存作为正确性基线。
3. **确认硬件复合语义。** 根据 pinned UMDK `udma_fill_write_with_atomic_add` 的确切字段、设备 capability 和 URMA API contract，确认它对哪个远端地址执行加法、是否同时写 payload、执行顺序、支持的数据类型/长度。CPU 使用真实 URMA API 先提交一个复合请求，验证远端 payload 与 counter。
4. **生成 GPU golden 并核对。** 扩展测试 ABI 针对该 URMA opcode 生成 CPU reference；对 WQE 长度/队列占用、SQ PI 增量、CQE entry index 做静态及运行时对照。复合 op 可能消耗与普通 WRITE 不同数量的 WQEBB，不能复用“PI 每请求加 1”的假设。
5. **GPU 单次提交。** GPU 生成一条融合 WQE 并敲铃；接收端观察 counter 变化后校验 payload。对照组应能稳定复现分解路径的协议结果。
6. **最后测优化价值。** 只在正确性相同后，比较一条融合请求与 `put + signal_add` 两条请求的端到端延迟/doorbell 数量；没有性能收益时可以保留分解原语。

## 通过标准

CPU 复合 URMA 操作成功；源码 contract 和接收端实验都确认 signal 不会早于 payload 可见；GPU descriptor 与 CPU golden 一致；远端 payload/counter 正确。若只观察最终两个值都正确、未验证中间顺序，不足以证明可用于 EP 通知协议。

## 参考与边界

- UCCL-GIN 参考 `third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin_rail.cuh::rail_put_tail_add`：它把 WRITE 与 tail 更新编码在 TransferCmd，由 CPU proxy 决定网络 posting 顺序；不是 UDMA GPU-side 融合 WQE。
- UMDK 候选 `third_party/umdk/src/urma/hw/udma/udma_u_jfs.c::udma_fill_write_with_atomic_add` 和 `UDMA_OPCODE_WRITE_WITH_ATOMICSTORE_ADD` 必须对照目标 UMDK/UDMA 版本与设备 caps；本分支 provider patch 逐字段 backport 自该实现。
- 不要把“融合写 + 更新”与 `put_value`、单独 FADD、或普通 WRITE 混为同一语义。

## 已实现编码字段（backport 自 newer UMDK，未硬件验证）

- 每个请求 1 WQEBB（64 bytes），SQ PI +1；`w0` owner bit31/`sqe_bb_idx=pi+1`、`flags[6:0]`、`token_en`、`rmt_jetty_type` 与普通 WRITE 相同。
- `w1`: `target_hint[7:0]`, `opcode=0x19` at bits 8..15；`w2`: `tp_id[23:0]`, payload length low 8 bits at bits 24..31；`w3`: 远端 payload segment tid `[19:0]`, payload length high 10 bits (`(len>>8)&0x3ff`) at bits 20..29。
- `w4`: `le_eid` 前 4 字节；`w5`: payload 远端 token value；`w6/7`: payload 远端地址；`w8`: tail token id low 20 bits；`w9`: tail token value low 24 bits；`w10/11`: tail 远端地址；`w12/13`: `notify_data` 64-bit delta；`w14/15`: 本地 payload 源地址。
- 该布局差异（`w4..w9` 与普通 WRITE 不同）由 provider golden 逐字节校验；不要用普通 WRITE 的 `w8` token 位置套用。

## 已实现运行入口

两端设置 `GPUQ_EXPERIMENTAL=1`；发送端设 `GPUP_ENABLE_MMIO=1`、`GPUP_OP=put_tail_add`，两端需匹配 `GPUP_TAIL_OFFSET`（默认 256，8 字节对齐，窗口内保留 8 字节且不与 payload 目标区间重叠）、`GPUP_TAIL_DELTA`（默认 1，64-bit 非零）、`GPUP_BYTES`（1..1024）、`GPUP_SRC_OFFSET`、`GPUP_DST_OFFSET`。receiver 初始化 tail counter 为固定非零 sentinel；sender 先通过普通 WRITE golden 取得公共字段，再由 `golden_tail` 生成 0x19 参考 WQE（需要 provider `atomic_add_en=1`），GPU 提交单条融合 WQE 并校验 64-byte WQE/CQ/ACK；receiver 在 sender 等 CQ 期间轮询 tail 达到精确期望值后立即校验 payload pattern、tail 精确值（64-bit modular add；默认 sentinel 低 32 位全 1，delta=1 可检测高 32 位进位，从而暴露只更新 32 位实现）以及 guard/其余窗口未变。任何 GPU/backend/CQ/tail/数据失败进入 `INCONCLUSIVE_HOLD`；capability 不足在提交前返回 `BLOCKED_ATOMIC_ADD_CAP`。
