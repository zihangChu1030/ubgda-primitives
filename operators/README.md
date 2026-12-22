# UBGDA device 原语验证清单

本仓库的目标是把一个 device 原语拆成独立穿刺：先证明对应 URMA 语义存在，再证明 GPU 能在显存 SQ 生成同义 WQE、敲铃、观察 CQ/远端结果。每条原语分支从 `feat/put` 的实验基线上分出；已有 `put` 是共同的队列/门铃底座，不代表其它原语已实现。

## 原语与分支

| 原语 | EP/GIN 对应 | 要单独证明什么 | 分支 | 当前状态 |
|---|---|---|---|---|
| `put` | `put_nbi_warp` / `gin.put` | GPU 写动态 WRITE WQE、敲铃、完成并得到远端 payload | [`feat/put`](put/PUT_PROBE.md) | 穿刺代码已写；待目标机验证 |
| `put_value` | DeepEP `gin.put_value` | 把一个 32-bit 值作为 inline WRITE 数据发到远端；验证 inline WQE，不把它当作 atomic | `feat/put_value` | 本文档定义验收；device WQE/runner 尚待实现 |
| `signal_add` | UCCL-EP `atomic_nonfetch_add`、GIN `red_add_rel` | 多个发送方对同一远端计数器做无丢失的原子加，并确认能力/内存序 | `feat/signal_add` | 本文档定义验收；atomic WQE/runner 尚待实现 |
| `wait` | DeepEP `gin.wait(request)` | GPU 等待一个异步通信 request 的本地完成；返回后 request 资源可按 contract 回收 | `feat/wait` | 本文档定义验收；request/设备端完成接口尚待实现 |
| `wait_signal` | DeepEP `gin.waitSignal` / UCCL-EP 接收计数轮询 | GPU 等远端 signal/计数达到指定 sequence，之后按 acquire 语义读 payload | `feat/wait_signal` | 本文档定义验收；设备端 signal polling 尚待实现 |
| `quiet` | UCCL-GIN `quiet` | 对某条发送队列排空先前请求；返回后本地 source buffer 可复用 | `feat/quiet` | 已补单队列多请求 GPU quiet + source 覆写验证；未实机验证，多队列 flush 另做 |
| `flush` | DeepEP `gin.flush` / UCCL-GIN `flush` | 一个 GPU cooperative group 排空其负责的所有队列 | `feat/flush` | 已补多队列 bundle + 单 block/每队列一线程 GPU flush + source 覆写验证；未实机验证，更大 group 待扩展 |
| `put_tail_add` | UCCL-GIN `put_tail_add` | payload WRITE 与远端计数更新能否有序融合为一个硬件请求 | `feat/put_tail_add` | 可选优化；必须等 `put` 和 `signal_add` 独立通过 |
| `get` | DeepEP `gin.get` | GPU 发起远端 READ，并在本地 GPU destination 收到完成数据 | `feat/get` | DeepEP API 有此调用；不是当前 UCCL-EP LL 主路径门槛 |

DeepEP V2 的 GIN wrapper 还暴露 `get` 和 `flush_async`，但当前 UCCL-EP low-latency dispatch/combine 的远端数据面扫描没有把网络 `get` 识别为第一阶段必需操作；`flush_async` 也需要独立的异步 request 生命周期契约。因此先把它们列为候选，不挡住第一阶段 put/signal/wait/completion 验证。

## 共用门槛和测试顺序

1. 先完成 `feat/put` 的目标机 `create` 和单条动态 `put`。如果显存队列、GPU doorbell 或 CQ 基线不通过，后续操作的失败无法归因到具体操作编码。
2. 每种操作先用 host URMA API/现有 provider 建立 CPU 参考：检查硬件 capability、准备 descriptor，并由远端数据或 counter 验证语义。普通 WRITE 成功不代表 atomic 能力存在。
3. 不敲门铃时，GPU 生成的 WQE 必须与同版本 UMDK provider 生成的 CPU golden WQE 一致；先满足这一项，再做一次 GPU 提交。
4. 一次 GPU 请求必须同时满足：GPU store 已执行、GPU 解析到成功 CQE、远端内容/计数正确、双方退出码为 0。CPU 补敲或 host proxy 代发不能算 GPU 原语通过。
5. 单请求通过后再验证重复提交、队列回绕、并发、排序和 buffer 复用；没有证据前不扩展结论。

## 共享代码事实和限制

- 当前 `operators/put/gpu_put_device.cuh::gpup_put_one` 只编码普通 WRITE；接口是单 producer、单 outstanding、单 SGE。
- 当前 `operators/put/patches/umdk-gpu-queues.patch` 的 `GPUQ_GOLDEN` 只接收非 inline `URMA_OPC_WRITE`，所以 inline WRITE、atomic 参考 descriptor 还不能直接通过这条 API。
- pinned UMDK 源码 `third_party/umdk/src/urma/hw/udma/udma_u_jfs.c` 能识别普通 inline WRITE、`URMA_OPC_FADD` 和 `URMA_OPC_WRITE_ATOMIC`；具体硬件能力仍由实际 UDMA caps 决定。源码中存在 opcode/编码器，不等于目标设备支持或 GPU 已能构造它。
- `third_party/upstream_uccl/experimental/uccl_gin` 的 `put_value`、`red_add_rel`、`quiet`、`flush` 是 API/验收参考；Rail 网络操作经过 CPU proxy，不是 UBGDA device-side WQE 实现。

## 每条分支

- [`put_value` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/put_value/operators/put_value/PROBE.md)
- [`signal_add` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/signal_add/operators/signal_add/PROBE.md)
- [`wait` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/wait/operators/wait/PROBE.md)
- [`wait_signal` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/wait_signal/operators/wait_signal/PROBE.md)
- [`quiet` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/quiet/operators/quiet/PROBE.md)
- [`flush` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/flush/operators/flush/PROBE.md)
- [`put_tail_add` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/put_tail_add/operators/put_tail_add/PROBE.md)
- [`get` 验收设计](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/get/operators/get/PROBE.md)
