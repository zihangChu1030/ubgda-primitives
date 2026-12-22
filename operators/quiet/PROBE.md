# `quiet`（单队列发送排空）单原语穿刺设计

**目标语义：** `quiet(queue)` 等待该发送队列在它之前提交的请求达到约定的本地完成点；返回后，本地 source buffer 可以安全复用。它不自动保证接收端应用已消费数据。

**当前状态：** 已补齐单队列 `GPUP_OP=quiet`：`gpu_put_device.cuh::gpup_quiet_loop` 在 GPU 端有界轮询并消费全部 CQE，`gpu_put_backend.cu::put_quiet` 在一个 kernel 内连续提交 `GPUP_BATCH` 条 PUT（多条 outstanding）、quiet 排空后立即把 source span 覆写为 `0xc3`；`gpuq_state::op_status` 记录 `DONE/TIMEOUT/ERROR`。probe 验证每条 WQE 与 provider golden 一致、`pi=sq_ci=batch`、`cq_ci=batch`、source/guard 覆盖正确且接收端仍收到旧 pattern。**尚未在目标 MACA/UDMA 上编译和实机验证；`feat/put` 的单 outstanding 检查在本分支放开为按队列深度限制。** 负向不等待对照和队列多轮复用仍可作为后续上机扩展。

## 逐步做什么

1. **确定完成点。** 用 UDMA CQE 定义本地发送完成；检查本地完成意味着 source 不再被 NIC 读取。若 provider 的 CQE 只表示 WQE 执行状态而未承诺 source 生命周期，记录未决，不可据此重用 buffer。
2. **GPU 端提交多条请求。** 在固定注册的 source ring 中准备不同 pattern，GPU 连续构造/发布 N 条已通过的 `put`，中间不让 CPU 轮询/推进队列。
3. **GPU 端 quiet。** GPU 发完后在同一个 device 执行上下文轮询自己的 CQ/完成状态，直到所有之前的 WQE 都完成或有界 timeout；返回前做必要的系统范围 acquire。
4. **马上覆盖 source。** `quiet` 返回后 GPU 立刻把 source ring 覆写成另一种 pattern。接收端应收到覆盖前的原始 pattern；这证明发送引擎已不再读旧 source。
5. **负向对照。** 另跑一组不等待完成就覆盖 source 的测试。若仍然一直成功，不能据此推断 quiet 无用（DMA 可能已抢先完成）；需要增加 payload、延迟或重复次数制造可观测差异。负向组只用于揭示竞态，不作为通过门槛。
6. **队列复用。** 单轮通过后循环提交、quiet、复用 source/SQ slot；验证 CQ owner 回绕、无 completion 丢失和无过早复用。

## 通过标准

GPU 完成消费能精确覆盖 quiet 之前的请求；quiet 有界返回；立即覆盖 source 后远端仍收到旧 pattern；CQE error/timeout 均不得 CPU 补救后计为成功。接收端是否已处理数据由独立远端 signal/ack 语义负责。

## 对照实现与改造边界

- `third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin.cuh::quiet_on_queue` 发 QUIET 命令并等 CPU proxy ack；`microbench.cu::verify_uccl_put_quiet` 在 quiet 后立即改写 source 并检查接收数据。
- 这些是代理式语义参考。UBGDA 直接路径应由 GPU 消费实际 UDMA CQE/CI，不能等待 UCCL D2H queue tail。
- 现有 `gpu_put_backend.cu::poll_kernel` 只处理一条请求且由 host 分次启动；需要新增 device-side drain loop 和超时/错误传播，以及 multi-request producer/receiver 测试。

## 已实现运行入口

两端设置 `GPUQ_EXPERIMENTAL=1`，发送端另设 `GPUP_ENABLE_MMIO=1`、`GPUP_OP=quiet`、`GPUP_BATCH=1..64`（默认 4）、`GPUP_BYTES=<每条请求字节>`、`GPUP_QUIET_POLLS=<有界轮询预算默认 200000>`，并保证 `GPUP_BATCH*GPUP_BYTES` 不越过窗口以及 `GPUP_SRC_OFFSET/GPUP_DST_OFFSET` 后的剩余窗口。第 i 条请求写入 `src_offset+i*bytes -> dst_offset+i*bytes`；GPU 在 quiet 成功返回后立即把整个 source span 覆写为 `0xc3`。接收端用连续的 `gpup_pattern(src_offset+offset-dst_offset)` 检查全部 batch slice；发送端检查全部 WQE golden、`op_status==DONE`、provider RECONCILE/ACK 以及 VRAM source span 已变 `0xc3`、其余区域/guard 不变。quiet 超时会设置 `GPUP_QUIET_TIMEOUT` 并按 pending 规则 hold；收到错误 CQE 会设置 `GPUP_QUIET_ERROR`。`GPUP_BATCH=1` 也可用于与普通 put 基线对照。
