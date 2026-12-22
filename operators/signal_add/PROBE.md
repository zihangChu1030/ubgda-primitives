# `signal_add`（远端计数器原子加）单原语穿刺设计

**目标语义：** GPU 对远端已注册 counter 执行原子加，接收端看到每个更新恰好生效一次。它对应 UCCL-EP `atomic_nonfetch_add` 的网络分支和 GIN `red_add_rel` 的意图；普通 32-bit `put_value` 不等价。

**当前状态：** 已补齐单次 GPU FAA 原语：`queue_codec.h::gpuq_encode_faa`（2 WQEBB/128-byte，operand 4 或 8 byte）、`gpu_put_device.cuh::gpup_signal_add_one`、provider `GPUQ_GOLDEN` 的 FADD golden（`golden_wqe_bb=2`，扩展 golden 到 32 dword）、`GPUQ_ACK` 多 WQEBB 计数校验、probe 的 `GPUP_OP=signal_add`（远端 counter 初始化/最终值、本地旧值结果区与 guard 检查、golden 对照）以及 CPU codec 自测。**尚未在目标 MACA/UDMA 上编译和实机验证；多 producer 并发、payload-before-signal 语序和实际 `atomic_add_en` cap 仍待实机确认。**

## 逐步做什么

1. **先过 `put` 共同门槛。** 用单条 GPU `put` 确认 SQ/CQ、门铃和 CQE 路径工作。
2. **查实际能力。** 从目标 UDMA context/device caps 记录 `atomic_add_en`、支持的 atomic opcode/宽度、目标 segment 注册权限和任何对齐限制。pinned UMDK 的 `udma_u_ops.c` 会把 `atomic_add_en` 放进 context；`udma_u_jfs.c` 在 opcode 选择时检查该开关。源码出现 `URMA_OPC_FADD` 不代表当前设备启用了它。
3. **CPU atomic 连通性对照。** 两端先跑 UMDK 自带的 8-byte FAA 测试，确认当前已安装的 URMA stack 有基础 atomic transport。server 端：

   ```bash
   urma_perftest atomic_bw -d udmac0d1e2 -s 8 -n 1000 -A faa
   ```

   client 端：

   ```bash
   urma_perftest atomic_bw -d udmac0d1e2 -s 8 -n 1000 -A faa -S <server_ip>
   ```

   把设备和 IP 替换成现场值；保存 `urma_perftest --help`、实际二进制/库版本和完整输出。该工具只证明 CPU URMA FAA 路径，不证明 GPU SQ/WQE 或 `atomic_nonfetch_add` 的完整协议。随后才用 host URMA API 对齐的远端 64-bit counter 从 0 加 1，并检查返回旧值、远端最终值、segment atomic 权限和完成状态。若 provider/设备拒绝，停在这里记录返回码与 caps。
4. **导出 CPU golden。** 扩展实验 ABI 支持 FADD/目标操作类型；让 pinned UMDK 在独立 shadow SQ 生成 reference WQE。GPU 编码器只在字段与 WQE 长度已由 reference 确认后实现。当前队列 encoder 固定 64-byte WRITE；atomic 的 WQEBB 数、operand/返回值布局和 completion index 需要从同一 provider 版本确认。
5. **GPU 单次 atomic。** counter 初始化为 0，GPU 发一个 `+1`，再由 GPU 观察本地完成，由接收端读取恰好 1。若使用 FADD，单独注册/配置返回旧值的本地结果区并验证它为 0；若采用无返回结果的硬件 op，记录准确 URMA opcode/capability。
6. **并发原子性。** 单次通过后，安排多个独立发送队列/producer 同时对一个 counter 加 1，预期结果为 producer 数 × 每 producer 更新数。先确认队列可并发提交和 CQE 可区分；本仓 `feat/put` 的单 producer/单 outstanding 约束不能拿来宣称并发原子性。
7. **语序测试。** payload WRITE 后对同一 rail/queue 发 signal_add；接收端观察到计数更新后再检查 payload。若顺序不成立，先确认 UDMA 的 order/fence/atomic 能力，不要仅在 CPU/GPU 代码中增加一个普通 store 并称其等价。

## 通过标准

设备 capability 支持目标操作；CPU 对照与 GPU 单次结果一致；GPU WQE 与 UMDK golden 一致；多 producer 无丢失/重复；CQ 成功且远端最终值正确。若 EP 还要求 payload-before-signal，则接收端看到 signal 后 payload 必须已可见。

## 源码依据与边界

- UCCL-EP 调用点：`third_party/upstream_uccl/ep/include/uccl_transfer_device.cuh::atomic_nonfetch_add`，`ep/src/internode_ll.cu` 的 dispatch/combine 网络路径。
- GIN 语义参考：`third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin.cuh::red_add_rel` 和 `uccl_gin_rail.cuh::rail_red_add`。它走 CPU proxy 的 ordered atomic 路径，不是 UDMA GPU WQE 编码。
- URMA 参考：`third_party/umdk/src/urma/hw/udma/udma_u_jfs.c::udma_check_sge_num_and_opcode`、`udma_fill_faa_sqe`、`udma_fill_write_with_atomic_add`。
- 未决：目标设备启用何种 atomic opcode、宽度、remote segment 权限、GPU 可见顺序、CQE 对多 WQEBB 的索引约定。先用 CPU 对照与 capability 把这些问题收窄，再写直接 WQE。

## 已实现运行入口

两端设置 `GPUQ_EXPERIMENTAL=1`，发送端另设 `GPUP_ENABLE_MMIO=1`、`GPUP_OP=signal_add`、`GPUP_BYTES=4|8`（默认 8）、`GPUP_VALUE=<十六进制/十进制增量，默认 1>`、`GPUP_SRC_OFFSET=<本地旧值结果区偏移>`、`GPUP_DST_OFFSET=<远端 counter 偏移>`。发送端先验证 VRAM payload 初始 pattern 与本地结果区不变，再生成 FADD golden/提交 2-BB WQE、轮询 CQE；完成后本地结果区必须写入旧值 0。接收端初始把目标 counter 置 0，完成后验证 counter 精确等于增量、其余窗口保持 `0xa5`、guard 保持 `0xcc`。目前 single JFS / single outstanding；多 producer 并发与语序测试需在多队列分支继续补齐。2-BB CQE 的 `entry_idx` 先按 WQE 起始 BB index 校验（与 CPU codec 模型一致），实机若 provider 返回其它约定需据 golden/抓包修正并记录。
