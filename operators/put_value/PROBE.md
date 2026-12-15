# `put_value` 单原语穿刺设计

**目标语义：** GPU 把一个 32-bit 值作为 inline payload 写到远端 4-byte slot。它验证的是“小值写入”，不是原子加，也不自动包含通知/完成语义。

**当前状态：** 本分支已经增加独立 inline WRITE encoder 和 `gpu_put_probe` 的 `GPUP_OP=put_value` 模式；尚未在真实 MACA/UB 环境编译或运行。它与普通 `put` 的 4-byte payload 不同：WQE 内直接携带 4-byte value，没有本地 source SGE。

首次上机的两端准备、构建、CPU 门铃基线和 GPU 原语顺序见 [统一双机测试步骤](https://github.com/zihangChu1030/ubgda-primitives/blob/main/TESTING.md)。

## 逐步做什么

1. **确认共同底座。** 在两端按 `operators/put/PUT_PROBE.md` 完成 `create` 和 4-byte 普通 `put`。保存两个端点日志、commit、UB/UDMA/MACA 版本和退出码。
2. **建立 CPU golden。** 程序通过扩展后的 `GPUQ_GOLDEN` 调 pinned UMDK provider builder；它构造 `URMA_OPC_WRITE` + `inline_flag=1`，源是 host 侧 32-bit 值，目标是已交换的远端 slot。provider 在 shadow SQ 生成参考 WQE；GPUQ golden 不提交它。
3. **提交前负向检查。** host 先生成 CPU golden、检查 CQ 进度，并要求接收端 slot 保持哨兵值。当前没有单独的“GPU 编码但不敲铃”运行模式：`gpup_put_value_one(ctx, request)` 在同一次 kernel 中写 inline WQE、发布 owner/control 字、做系统范围 fence 并写门铃。host 在 kernel 返回后读回 GPU SQ 与 CPU golden 逐字节比较，因此该对照不能作为提交前的拦截保护。
4. **一次 GPU 提交。** 两端设置相同 value/offset，重新建队列。GPU 提交一条 32-bit inline WRITE 并敲铃；GPU 观察一个成功 CQE。接收端检查目标 4 字节等于本轮指定值，左右 guard bytes 不变。CPU 不补敲。
5. **参数覆盖。** 每轮一个请求，换 `0x00000000`、`0xffffffff`、`0xdeadbeef` 和不同远端 offset。逐轮重启进程/队列；当前仍是单 outstanding，不测试连续 slot/队列绕回。

## 目标机运行

两端先在独立目录克隆 `feat/put_value`，按 [`put` 基线步骤](../put/PUT_PROBE.md) 完成本分支的环境准备和 `create`。A、B 都构建 host；发送端另外使用本分支的 prepare/backend/provider，不能复用 `feat/put` 的构建目录或共享库。两分支驱动补丁相同，已经匹配的实验模块不必仅因切原语再次重载。以下命令都在仓库的 `operators/put` 目录执行；接收端、发送端都设置一致参数：

```bash
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
export GPUP_ENABLE_MMIO=1
export GPUP_OP=put_value
export GPUP_VALUE=0xdeadbeef
export GPUP_SRC_OFFSET=0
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

两端 `run` 都需要 `GPUP_ENABLE_MMIO=1`；发送端还需按 `PUT_PROBE.md` 配置 MACA/runtime 环境并确认匹配驱动已装载。只有 `PASS_GPU_PUT_VALUE`、GPU WQE 与 UMDK golden 相等、成功 CQE、远端值/guard 正确、正常清理且双方退出码 0 才算通过。`GPUP_BYTES` 必须为 4；两端的 `GPUP_OP`/`GPUP_VALUE`/偏移和长度必须一致。

## 通过标准

CPU inline WRITE 对照成功；GPU WQE 与 CPU golden 一致；敲铃前没有 CQE/远端变化；敲铃后有成功 CQE、远端值准确、guard 完整；双方正常清理并退出。少一项都记录为未通过或 inconclusive。

## 代码入口和待补项

- 参考接口：DeepEP V2 `deep_ep/include/deep_ep/comm/handle.cuh::NCCLGin::put_value`。
- 参考实现语义：`third_party/upstream_uccl/experimental/uccl_gin/uccl_gin/uccl_gin.cuh::put_value`；其值先进入 `TransferCmd`，随后由 CPU proxy staging 并发出 WRITE，不能复用其 proxy 实现作为 UBGDA 代码。
- 设备格式来源：`third_party/umdk/src/urma/hw/udma/udma_u_jfs.c::udma_fill_write_sqe` 的 inline 分支，以及 `udma_u_jfs.h` 中控制字段。实验创建 JFS 时显式设 `max_inline_data=4`；目标 device cap 不支持至少 4 bytes 时应在 create 阶段停止。
- 当前限制：本分支扩展 `GPUQ_GOLDEN` 以接受 inline WRITE，并把私有 patch manifest 更新到新 SHA256；因此发送端构建时必须使用本分支自己的 `prepare_sources.py`，不要复用已构建的旧 provider。目标设备的 inline capability 和该分支的 MACA 编译仍未验证。
