# `put_value` 单原语穿刺设计

**目标语义：** GPU 把一个 32-bit 值作为 inline payload 写到远端 4-byte slot。它验证的是“小值写入”，不是原子加，也不自动包含通知/完成语义。

**当前状态：** 只有设计和验收门槛；本分支还没有 `put_value` device encoder、可运行 binary 或硬件结果。普通 `put` 设置 `GPUP_BYTES=4` 只能做准备性对照，不能记为 `put_value` 通过。

## 逐步做什么

1. **确认共同底座。** 在两端按 `operators/put/PUT_PROBE.md` 完成 `create` 和 4-byte 普通 `put`。保存两个端点日志、commit、UB/UDMA/MACA 版本和退出码。
2. **建立 CPU golden。** 发送端构造 `URMA_OPC_WRITE`，设置 `flag.bs.inline_flag=URMA_INLINE_ENABLE`，本地 SGE 指向一个 host 侧 `uint32_t` 值、长度为 4；远端 SGE 指向已交换的远端 slot。先由 pinned UMDK 生成 64-byte WQE 并确认 CQE 与远端值。若 provider/设备拒绝 inline WRITE，停在这里，记录返回码和 caps。
3. **扩展 golden 导出。** 修改 `GPUQ_GOLDEN` 的实验 ABI，使其允许 inline WRITE，并在 shadow SQ 上调用与运行库完全相同的 provider builder。检查 `inline_msg_len=4`、无普通源 SGE、远端 token/address 和 4-byte inline payload。不要手写猜测的 WQE 字段代替 CPU golden。
4. **GPU 写 WQE、先不敲铃。** 增加 `gpup_put_value_one(ctx, remote_offset, uint32_t value)`：将值放入 inline WQE 的数据区，发布 owner/control 字，做系统范围 fence。CPU 读回 SQ，与 CPU golden 逐字节比较；此阶段不写门铃，远端 slot 应保持哨兵值。
5. **一次 GPU 提交。** 新进程重新建队列，GPU 提交一条 32-bit inline WRITE 并敲铃；GPU 观察一个成功 CQE。接收端检查目标 4 字节等于本轮指定值，左右 guard bytes 不变。CPU 不补敲。
6. **参数覆盖。** 先每轮一个请求，换 `0x00000000`、`0xffffffff`、`0xdeadbeef` 和不同对齐的远端 slot；通过后再测连续多槽和队列绕回。当前单 outstanding 限制内，不把并发结果混进第一轮。

## 通过标准

CPU inline WRITE 对照成功；GPU WQE 与 CPU golden 一致；敲铃前没有 CQE/远端变化；敲铃后有成功 CQE、远端值准确、guard 完整；双方正常清理并退出。少一项都记录为未通过或 inconclusive。

## 代码入口和待补项

- 参考接口：DeepEP V2 `deep_ep/include/deep_ep/comm/handle.cuh::NCCLGin::put_value`。
- 参考实现语义：`third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin.cuh::put_value`；其值先进入 `TransferCmd`，随后由 CPU proxy staging 并发出 WRITE，不能复用其 proxy 实现作为 UBGDA 代码。
- 设备格式来源：`third_party/umdk/src/urma/hw/udma/udma_u_jfs.c::udma_fill_write_sqe` 的 inline 分支，以及 `udma_u_jfs.h` 中控制字段。
- 当前限制：`operators/put/patches/umdk-gpu-queues.patch` 的 `GPUQ_GOLDEN` 明确拒绝 inline WR；需要新增 ABI 检查和新 backend entry point，不能在旧 `put` binary 上仅换环境变量。
