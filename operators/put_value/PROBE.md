# `put_value` 单原语穿刺设计

**目标语义：** GPU 把一个 32-bit 值作为 inline payload 写到远端 4-byte slot。它验证的是“小值写入”，不是原子加，也不自动包含通知/完成语义。

**当前状态：** 本分支已经增加独立 inline WRITE encoder 和 `gpu_put_probe` 的 `GPUP_OP=put_value` 模式；尚未在真实 MACA/UB 环境编译或运行。它与普通 `put` 的 4-byte payload 不同：WQE 内直接携带 4-byte value，没有本地 source SGE。

## 逐步做什么

1. **确认共同底座。** 在两端按 `operators/put/PUT_PROBE.md` 完成 `create` 和 4-byte 普通 `put`。保存两个端点日志、commit、UB/UDMA/MACA 版本和退出码。
2. **建立 CPU golden。** 程序通过扩展后的 `GPUQ_GOLDEN` 调 pinned UMDK provider builder；它构造 `URMA_OPC_WRITE` + `inline_flag=1`，源是 host 侧 32-bit 值，目标是已交换的远端 slot。provider 在 shadow SQ 生成参考 WQE；GPUQ golden 不提交它。
3. **GPU 写 WQE、先不敲铃。** `gpup_put_value_one(ctx, request)` 把值放入 inline WQE 数据区，发布 owner/control 字并做系统范围 fence。程序读回 GPU SQ 与 CPU golden 逐字节比较；敲铃前远端 slot 必须保持哨兵值。
4. **一次 GPU 提交。** 两端设置相同 value/offset，重新建队列。GPU 提交一条 32-bit inline WRITE 并敲铃；GPU 观察一个成功 CQE。接收端检查目标 4 字节等于本轮指定值，左右 guard bytes 不变。CPU 不补敲。
5. **参数覆盖。** 每轮一个请求，换 `0x00000000`、`0xffffffff`、`0xdeadbeef` 和不同远端 offset。逐轮重启进程/队列；当前仍是单 outstanding，不测试连续 slot/队列绕回。

## 目标机运行

两端先按 [`put` 基线步骤](../put/PUT_PROBE.md) 完成环境准备和 `create`。以下命令都在仓库的 `operators/put` 目录执行；接收端、发送端都设置一致参数：

```bash
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
export GPUP_OP=put_value
export GPUP_VALUE=0xdeadbeef
export GPUP_BYTES=4
export GPUP_DST_OFFSET=64
```

随后先在接收端终端启动：

```bash
bash run_put.sh run receiver udmac0d1e2 0
```

再在发送端终端启动：

```bash
bash run_put.sh run sender udmac0d1e2 0 <receiver_ip>
```

发送端仍需按 `PUT_PROBE.md` 设置 `GPUP_ENABLE_MMIO=1`、MACA/runtime 环境并完成当前分支的 host/backend/provider/driver 构建。只有 `PASS_GPU_PUT_VALUE`、GPU WQE 与 UMDK golden 相等、成功 CQE、远端值/guard 正确且双方退出码 0 才算通过。`GPUP_BYTES` 必须为 4；两端的 `GPUP_VALUE`/`GPUP_DST_OFFSET` 必须一致。

## 通过标准

CPU inline WRITE 对照成功；GPU WQE 与 CPU golden 一致；敲铃前没有 CQE/远端变化；敲铃后有成功 CQE、远端值准确、guard 完整；双方正常清理并退出。少一项都记录为未通过或 inconclusive。

## 代码入口和待补项

- 参考接口：DeepEP V2 `deep_ep/include/deep_ep/comm/handle.cuh::NCCLGin::put_value`。
- 参考实现语义：`third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin.cuh::put_value`；其值先进入 `TransferCmd`，随后由 CPU proxy staging 并发出 WRITE，不能复用其 proxy 实现作为 UBGDA 代码。
- 设备格式来源：`third_party/umdk/src/urma/hw/udma/udma_u_jfs.c::udma_fill_write_sqe` 的 inline 分支，以及 `udma_u_jfs.h` 中控制字段。实验创建 JFS 时显式设 `max_inline_data=4`；目标 device cap 不支持至少 4 bytes 时应在 create 阶段停止。
- 当前限制：本分支扩展 `GPUQ_GOLDEN` 以接受 inline WRITE，并把私有 patch manifest 更新到新 SHA256；因此发送端构建时必须使用本分支自己的 `prepare_sources.py`，不要复用已构建的旧 provider。目标设备的 inline capability 和该分支的 MACA 编译仍未验证。
