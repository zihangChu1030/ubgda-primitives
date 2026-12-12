# `wait`（等待异步 request 完成）单原语穿刺设计

**目标语义：** 某个 device 通信操作异步提交后返回 request；GPU 调用 `wait(request)` 等待其本地完成。返回后 request 可按 API contract 复用/销毁，且其对应的本地 destination（若为 GET）可读取。

**当前状态：** 只有验收设计；当前 `gpu_put_backend.cu::poll_kernel` 由 CPU 反复 launch 检查本地 CQ，不会从 device op 返回 request，也不是 GPU `wait(request)`。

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
