# `flush`（协作组排空多队列）单原语穿刺设计

**目标语义：** 一个 GPU cooperative group 对其负责的多个发送队列做集体排空，所有参与线程在返回前都能确认被分配队列上的先前请求已完成。

**当前状态：** 已补齐 `GPUP_OP=flush`：backend `open_multi` 建立最多 4 条独立 JFS/JFC 的多队列资源 bundle（每队列独立 SQ/CQ/state/DB mapping），`flush_put` 启动单 block、`blockDim=queues` 的 GPU kernel；每个线程负责一条队列：编码并写入该队列 WQE，队列内用 `gpup_quiet_loop` 消费 CQ，全部队列通过 `__syncthreads()` 集体 barrier 后，各线程才覆写自己队列的 source slice 并执行 `__threadfence_system()`；probe 对每个队列比较 provider golden WQE、检查 DONE/pi/cq_ci、逐队列 RECONCILE/ACK，并做 sender VRAM 源覆写与 receiver payload/guard 检查。**尚未在目标 MACA/UDMA 上编译和实机验证；当前 cooperative 路径只覆盖单 block、每队列一线程、1..4 队列的固定映射，更大 cooperative group/多线程分摊同一队列、queue wrap 与多发送端仍需上机扩展和确认。** 该分支包含其前置的 `feat/quiet` 单队列实现作为依赖。

## 逐步做什么

1. **先通过每队列 `quiet`。** 如果单队列 CQ drain 和 source reuse 尚未通过，不做 flush。
2. **建立两队列基线。** host 创建两个独立 JFS/JFC，GPU resource bundle 明确队列数与每个 queue 的 SQ/CQ/DB/state；两队列分别发不同远端 offset 的 payload，接收端可以区分队列来源。
3. **分配 cooperative work。** 使用固定大小的 block 或 warp；每个成员按 `rank, rank+group_size, ...` 领取队列，执行对应 quiet。barrier 前后必须全体参与，禁止仅部分线程进入协作 barrier。
4. **集体返回后重用。** 所有成员完成分配队列 drain 并做 group barrier 后，GPU 覆写所有 source buffers、复用 SQ slots。接收端验证旧 payload 完整、无跨队列遗漏。
5. **扩大队列与分组。** 从 2 队列开始，再测队列数大于 cooperative group size、不同 lane 映射和 queue wrap；为每队列设置超时/错误汇总，避免一个坏 CQ 导致无诊断死锁。

## 通过标准

每条队列的 CQE 都被消费，group barrier 完整，flush 有界返回；返回后所有 source 可重用，所有远端 payload 正确。单队列结果、主机循环 quiet 或 CPU proxy barrier 都不能替代 GPU cooperative flush 结果。

## 对照实现与依赖

- API 参考：DeepEP V2 `NCCLGin::flush`。
- UCCL proxy 参考：`third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin.cuh::flush(coop)` 将队列分给协作成员并在前后同步；实际每队列 quiet 仍等待代理 ack。
- 依赖 `feat/quiet` 已通过，并增加至少两个 GPU 可见 UDMA 队列；目标 MACA 的 cooperative group/barrier 与系统范围 CQ 读取语义需单独确认。

## 已实现运行入口

两端设置 `GPUQ_EXPERIMENTAL=1`；发送端设 `GPUP_ENABLE_MMIO=1`、`GPUP_OP=flush`，两端需匹配 `GPUP_QUEUES`（1..4，默认 2）、`GPUP_BYTES`（默认 64，`bytes*queues <= 1024` 且各偏移窗口内不重叠）、`GPUP_SRC_OFFSET`（默认 0）、`GPUP_DST_OFFSET`（默认 0）与 `GPUP_FLUSH_POLLS`（默认 200000）。sender 按 `GPUP_QUEUES` 依次创建 GPU 可见 UDMA 队列并导入各队列 MMIO doorbell；receiver 不创建队列。先做 CQ 预检、初始 VRAM pattern/本地 payload 检查；随后 sender 一次 `flush_put` 让每条队列发送 `bytes` 字节到 `dst_offset+q*bytes`，GPU 端在集体 barrier 后覆写所有 source slice 为 `0xc3`；sender 逐队列校验 WQE 与 CQ 状态并 RECONCILE/ACK，receiver 校验所有 slice 的 pattern 与 guard。任何 GPU/backend/队列失败仍进入 `INCONCLUSIVE_HOLD`。
