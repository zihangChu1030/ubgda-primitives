# `put_tail_add`（payload + 尾计数融合）验证设计

**目标语义：** 一条 payload WRITE 在远端数据落地的有序位置推进一个 tail/count。它是 UCCL 某些数据路径的融合优化，不是第一版 EP backend 的必需原语。

**当前状态：** 只有设计；必须先让独立 `put`、`signal_add`、顺序测试通过。不能因 UMDK 中存在名为 `WRITE_WITH_ATOMICSTORE_ADD` 的 opcode，就直接认定它等价于 UCCL 的 tail 更新。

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
- UMDK 候选 `third_party/umdk/src/urma/hw/udma/udma_u_jfs.c::udma_fill_write_with_atomic_add` 和 `UDMA_OPCODE_WRITE_WITH_ATOMICSTORE_ADD` 必须对照目标 UMDK/UDMA 版本与设备 caps。
- 不要把“融合写 + 更新”与 `put_value`、单独 FADD、或普通 WRITE 混为同一语义。
