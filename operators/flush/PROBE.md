# `flush`（协作组排空多队列）单原语穿刺设计

**目标语义：** 一个 GPU cooperative group 对其负责的多个发送队列做集体排空，所有参与线程在返回前都能确认被分配队列上的先前请求已完成。

**当前状态：** 只有验收设计；本仓基线是一条 JFS，尚无多队列资源 bundle、队列分工或 cooperative flush kernel。因此先不能在单队列 `quiet` 通过时声称 `flush` 通过。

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
