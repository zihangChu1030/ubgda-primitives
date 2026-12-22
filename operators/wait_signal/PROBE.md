# `wait_signal`（GPU 等远端信号）单原语穿刺设计

**目标语义：** GPU 等待一个远端 signal counter/sequence 达到本轮目标值；wait 返回时以 acquire 语义观察该 signal 之前发布的 payload。它与 `wait(request)` 不同：它等待远端协议状态，而非本地某条发送请求的 CQE。

**当前状态：** 已补齐 `GPUP_OP=wait_signal`：`gpu_put_device.cuh::gpup_wait_signal_poll` 在 GPU 端有界轮询 device-visible 32-bit counter，观测到 `target` 后执行 `__threadfence_system()` acquire，并可选校验 payload pattern；backend 增加 `host_map/host_unmap`（`mcHostRegisterMapped` + `mcHostGetDevicePointer`）、`wait_signal_start/wait_signal_end` 与 `write_payload`；probe 的 receiver 加载 backend 对自身 URMA 窗口做 GPU polling。先做 receiver 本地 timeout/CPU 更新完成对照，再做真实远端场景：发送端 GPU 先 put payload、再 put 4-byte signal sequence，receiver GPU wait kernel 观察到 signal 后校验 payload，receiver CPU 校验 signal 精确值/guard/其余区域。**尚未在目标 MACA/UDMA 上编译和实机验证；receiver 必须有可用 GPU，且 CPU host DRAM 经 `mcHostRegisterMapped` 与 UDMA 写共享的可见性/一致性需上机确认。** 调整点：PROBE 原建议用 `put_value` 写 4-byte signal，本分支改用已通过的普通 WRITE 4-byte（先 `write_payload` 把 signal 值写入 VRAM source，再 put）以保持单原语分支自包含；多轮/并发/回绕仍待实机。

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

## 已实现运行入口

两端设置 `GPUQ_EXPERIMENTAL=1`；发送端另设 `GPUP_ENABLE_MMIO=1`、`GPUP_OP=wait_signal`，receiver 也需能加载同一 backend（`GPUP_BACKEND`，需要 target GPU；否则 `BLOCKED_GPU`）。默认偏移：`GPUP_SRC_OFFSET=0`（VRAM payload 源）、`GPUP_DST_OFFSET=64`（receiver payload 目标）、`GPUP_SIGNAL_OFFSET=0`（receiver 4-byte signal counter 目标）、`GPUP_SIGNAL_SRC_OFFSET=512`（VRAM 中 4-byte signal 源）、`GPUP_BYTES=64`；要求 payload 与 signal 在源/目标窗口内各自不重叠。`GPUP_SIGNAL_VALUE=<目标 sequence 默认 1>`，`GPUP_WAIT_SIGNAL_POLLS=<成功轮询预算默认 20000000>`，`GPUP_WAIT_SIGNAL_POLLS_NEG=<本地超时预算默认 1000>`。receiver 先做本地映射 buffer 的 timeout/CPU 更新完成对照，再映射自身 URMA 窗口（`mcHostRegisterMapped`）启动 GPU wait；sender 依次提交 payload put（CQ 完成/ACK）与 4-byte signal put（CQ 完成/ACK），receiver GPU 观测到 signal 后校验 payload pattern，receiver CPU 校验 signal 精确值、payload pattern、guard 及其余窗口。sender 端口只在 receiver wait 已启动（phase 13）后才发网络请求；任何 GPU/backend 失败仍按 `INCONCLUSIVE_HOLD` 处理。
