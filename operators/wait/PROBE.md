# `wait`（等待异步 request 完成）单原语穿刺设计

**目标语义：** 某个 device 通信操作异步提交后返回 request；GPU 调用 `wait(request)` 等待其本地完成。返回后 request 可按 API contract 复用/销毁，且其对应的本地 destination（若为 GET）可读取。

**当前状态：** 已补齐 `get` 异步提交与 GPU 端 `wait(request)`：`gpu_put_codec.h::gpup_ticket` 保存 `target_pi/target_cq/status`，`gpu_put_device.cuh::gpup_wait_ticket` 在有界 poll 预算内轮询本地 CQ、消费目标 CQE、成功路径执行 acquire fence；`gpu_put_backend.cu` 增加 `wait_ticket`（ABI 3）与 `ticket_wait_kernel`；probe 的 `GPUP_OP=wait` 先对空队列验证有界超时（`GPUP_WAIT_TIMEOUT`、不留下 error），再提交 GET 并在发起端 GPU 上 `wait_ticket` 到 `GPUP_WAIT_DONE`，随后校验本地 VRAM 数据落点。**尚未在目标 MACA 上编译和实机验证；错误 CQE 注入与真实并发 producer/waiter 仍待实机。** 原 `poll_kernel` CPU 轮询路径保留给 put/get 旧模式。注：第 4 步原文“receiver GPU wait request”按本地 completion 语义实现为发起端 GPU 等待自己的 GET 请求完成；若后续需要 receiver 侧等待，应归入 `wait_signal`/跨端协议。

## 逐步做什么

1. **先选异步操作。** `put` 或 `get` 返回 request handle；同步操作没有 request 时就没有独立 `wait` 可测。第一轮选 `get`，因为 wait 完成前后可以直接观察本地 VRAM destination。
2. **建立 request contract。** 定义 request 保存的 JFS/JFC、CQ sequence、对应操作和状态；明确同一 request 能否多次 wait、何时可销毁、timeout/error 如何返回。单纯传一个 PI 整数无法表示多队列/错误完成时不要把它伪装成 request。
3. **先做本地超时/完成控制。** 不敲门铃时启动 GPU `wait(request)`，用有界循环返回 `NOT_READY/TIMEOUT`；提交一个有效本机完成事件后确认 `wait` 返回 `COMPLETE`。若目标 GPU 无法并发推进 request 的 producer/waiter，先设计安全的 kernel/CTA 测试布局。
4. **再等真实网络请求。** 发送端 GPU 提交远端 `get`，receiver GPU kernel wait request；收到成功 CQE 后再读 local VRAM buffer，确认 payload 已可见。此测试验证 request completion→destination visibility 的关系。
5. **错误与重复调用。** 通过无效 key/可安全触发的错误路径测试错误 CQE 的传播；检查重复 wait 是否返回同一完成状态，以及 request 是否只能释放一次。硬件错误注入若没有安全方式则记为待测，不为覆盖率制造危险 descriptor。

## 通过标准

device op 能返回 request；GPU `wait(request)` 在完成后返回准确状态，并在成功 GET 后保证本地数据可见；未完成时能有界返回或按正式 API 设计继续等待。CPU host polling/回填状态不能算 GPU wait 通过。

## 依赖和代码入口

- API 参考：DeepEP V2 `deep_ep/include/deep_ep/comm/handle.cuh::wait(request, memory_order_acquire)`。它与 `wait_signal` 是不同接口：前者等待本地操作请求完成，后者等待远端信号序号。
- 当前没有 GPU device request API、request storage、MACA CQ polling contract 或 GPU wait kernel。需要这些接口先有实现，才可写可运行测试。

## 已实现运行入口

两端设置 `GPUQ_EXPERIMENTAL=1`，发送端另设 `GPUP_ENABLE_MMIO=1`、`GPUP_OP=wait`、`GPUP_BYTES=1..1024`、`GPUP_WAIT_POLLS=<成功等待预算默认 200000>`、`GPUP_WAIT_POLLS_NEG=<空队列超时预算默认 1000>`；偏移含义与 `get` 相同（`GPUP_SRC_OFFSET` 远端源偏移，`GPUP_DST_OFFSET` 本地 VRAM 目标偏移）。发送端流程：创建队列/初始化 payload → 空队列调用 `wait_ticket(target_pi=1,target_cq=1)` 必须返回 `TIMEOUT` 且 `pi=sq_ci=cq_ci=0, error=0` → 提交 GET 并比对 WQE/golden → 不 host poll，直接 GPU `wait_ticket(target_pi=1,target_cq=1)` 必须返回 `DONE` → provider `RECONCILE/ACK` → 读回本地 VRAM 验证目标区已变为远端 `0xa5`、guard/其余 pattern 不变。重复 wait 因 `cq_ci>=target_cq` 直接返回 `DONE`。接收端仍是 CPU perftest 源窗口，不在接收端加载 GPU backend。
