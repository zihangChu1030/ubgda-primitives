# `wait_signal`（GPU 等远端信号）单原语穿刺设计

**目标语义：** GPU 等待一个远端 signal counter/sequence 达到本轮目标值；wait 返回时以 acquire 语义观察该 signal 之前发布的 payload。它与 `wait(request)` 不同：它等待远端协议状态，而非本地某条发送请求的 CQE。

**当前状态：** 只有验收设计；需要一端提供远端 signal 写入，另一端 GPU 可见地轮询目标内存或 NIC signal state。没有 MACA 实机一致性机制的源码/实验依据，不能先假定 `volatile` 足够。

## 逐步做什么

1. **固定最小协议。** 两端各分配一段数据窗口和一个对齐 32-bit/64-bit counter；初始化本轮 sequence 为 0。明确发送端先写 payload，再 signal increment；接收端只在看到目标 sequence 后消费 payload。
2. **先验证本机 GPU polling。** 启动 GPU 有界 wait kernel，由 CPU 经平台支持的可见路径更新 counter。记录 MACA load/acquire/cache 操作。此步只证明 device polling 的局部可见性，不算网络通过。
3. **验证远端 signal 的写入端。** 先用已独立通过的 `put_value` 写固定 counter，或用 `signal_add` 做加一；CPU 在 receiver 侧确认数值。此处先不启动 GPU waiter，避免把发送和读取同时调试。
4. **GPU waiter 观察远端更新。** receiver GPU kernel 等待 target sequence，设置 timeout/diagnostic；发送端延迟提交 signal。GPU 应退出 wait，receiver CPU 或下一 GPU kernel读取 counter 并检查精确值。
5. **验证 payload-before-signal。** 发送端对 payload 发 `put`，再按被验证的 UDMA ordering/fence contract 发 signal。receiver GPU `wait_signal(acquire)` 返回后检查 payload pattern。重复多轮并改变 sequence，证明旧 signal 不会使新轮误通过。
6. **并发和回绕。** 最后测多个发送端更新共享 counter、多个 channel 分别维护 sequence，以及计数器回绕策略。需要原子累加时，依赖 `signal_add` 已通过，不能用普通 `put_value` 覆盖并发写入。

## 通过标准

GPU 端看到真实远端更新并及时返回；超时可诊断；看到 signal 后 payload 已按协议可见；重复轮次无旧值误触发。CPU 轮询成功而 GPU waiter 卡住时，说明网络 signal 通了但 `wait_signal` 未通，分开记录。

## 源码依据和限制

- DeepEP V2 `deep_ep/include/deep_ep/comm/handle.cuh::wait_signal` 使用 rolling counter、`getSignalShadowPtr`、`waitSignal` 和 acquire order；这是 NCCL GIN API 语义，不等于普通 GPU load 一个 URMA segment。
- UCCL-EP `internode_ll.cu` 的接收/dispatch 流程有 GPU 侧计数观察和远端 `atomic_nonfetch_add`；这给出 EP 协议参考，但当前 remote transport 由 CPU proxy 推进。
- 目标 UB/GPU 是否支持 GPU 直接轮询对端 signal memory、需不需要 cache invalidation/特殊 load、如何与 WQE ordering 建立 release/acquire，均待实机确认。
