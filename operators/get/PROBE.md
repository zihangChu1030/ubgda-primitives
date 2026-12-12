# `get`（GPU 发起远端 READ）单原语穿刺设计

**目标语义：** GPU 生成一个 URMA READ 请求，从远端注册区读取一段数据到本地 GPU 显存；本地 CQE 到达后，目标 GPU buffer 内容正确且可见。

**当前状态：** 只有验收设计；当前 UBGDA `feat/put` 只实现 WRITE。DeepEP V2 GIN wrapper 有 `get`，但本仓固定 UCCL-EP low-latency dispatch/combine 数据路径没有将网络 GET 识别为第一阶段必需调用，因此它不阻挡先打通 put/signal/completion。

## 逐步做什么

1. **先通过显存队列/门铃基线。** 确认 `feat/put` 共同底座正常；`get` 改变 WQE opcode、SGE 方向和完成端数据落点，不能用 WRITE 的成功代替。
2. **准备只读远端窗口。** 接收端初始化并注册远端源区，发送端为 GET 准备本地已注册 GPU 目标区；交换远端地址和 key。运行前检查地址范围、长度、目标 segment 的 READ 权限和队列 capability。
3. **CPU READ 连通性对照。** 两端先用 UMDK 自带 READ 测试确认普通网络 READ。server 端：

   ```bash
   urma_perftest read_bw -d udmac0d1e2 -s 64 -n 1000
   ```

   client 端：

   ```bash
   urma_perftest read_bw -d udmac0d1e2 -s 64 -n 1000 -S <server_ip>
   ```

   把设备和 IP 替换成现场值并保存完整输出。perftest 只证明 CPU READ 传输；再由 host URMA API 读取固定 pattern，明确目标 seg 权限、CQE 与数据结果，为 GPU GET 做语义对照。
4. **导出 READ golden WQE。** 扩展实验 ABI，在不提交硬件的 shadow SQ 上用同版本 UMDK builder 生成 READ WQE。确认 READ 的 control length、SGE 顺序、remote address/token 及 WQEBB count；不要把 WRITE encoder 的字段布局套用到 READ。
5. **GPU 生成并先做静态比对。** 以目标偏移和长度为参数在 GPU SQ 写 READ WQE，不敲铃；读取 SQ 与 CPU golden 逐字节比对。远端/本地内容此时不应变化。
6. **一次 GPU GET。** 新建队列，GPU 提交一条 READ、敲铃并消费 CQE；随后 GPU/host 将本地 VRAM buffer 拷出验证完整 payload 和 guard bytes。避免在 CQE 前读取目标数据。
7. **扩展长度与重复请求。** 先 4、64、1024 bytes，再多请求/队列回绕。只有单请求通过后才扩展 scatter-gather、并发和流水。

## 通过标准

CPU READ 对照成功；GPU READ WQE 与 UMDK golden 一致；敲铃前无本地数据变化；敲铃后成功 CQE、本地 GPU buffer 内容正确、guard 完整；正常清理且无 CPU 代发。结论只覆盖所测方向、长度、权限和设备版本。

## 依赖和参考

- DeepEP API surface：`third_party/upstream_deepep_v2/deep_ep/include/deep_ep/comm/handle.cuh::NCCLGin::get`。
- UDMA WQE 来源：`third_party/umdk/src/urma/hw/udma/udma_u_jfs.c` 的 `URMA_OPC_READ` 编码分支及 `udma_fill_read_sqe`。
- 目标设备 READ 能力、GPU target buffer 的注册/映射、地址权限以及 CQE 后 GPU cache 可见性都待实机验证。
