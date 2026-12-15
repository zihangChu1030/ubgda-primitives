# 独立原语：首次双机测试

更新：2026-12-15。本说明整理已有代码的运行步骤，不代表这些步骤已在目标机器通过。

把测试拆成“能建资源 → CPU 敲铃能完成 → GPU 敲铃能完成 → 换一种 WQE”。每次只改变一个主要条件，失败时才能知道卡在哪一层。

## 0. 目前能测哪些

| 原语/路径 | 当前交付 | 上机能做什么 |
|---|---|---|
| 显存 SQ/CQ + CPU 门铃 | `feat/put` 保留基线程序 | 创建资源；单条 WRITE 对照 |
| GPU `put` | `feat/put` 有程序 | 显存源数据、GPU WRITE WQE/门铃/CQ、远端 DRAM 校验 |
| GPU `put_value` | `feat/put_value` 有程序 | 32-bit inline WRITE、GPU 门铃/CQ、远端值/guard 校验 |
| `signal_add`、`wait`、`wait_signal`、`quiet`、`flush`、`get`、`put_tail_add` | 各自分支只有 `PROBE.md` 设计 | 暂无对应 GPU 测试命令；不能记为 GPU 原语通过 |

以上两条 GPU 原语尚未完成真实 MACA backend 编译或 UB/GPU 实测。`build.sh test` 是 CPU 上的编码/边界自测，不会访问 UB/GPU。

## 1. 两台机器与环境门槛

- **A，发送端：** 鲲鹏/UDMA + 沐曦 GPU，MACA、GPU P2P/UMMU 基础和本实验匹配的 provider/UDMA 模块。
- **B，接收端：** 普通 URMA/UB 可用；本轮目标数据在 DRAM，不要求 B 有 GPU。
- 两端先跑通平台已验证的普通 CPU URMA WRITE。若 UB 设备尚不可识别或普通通信未通，先修复这一步；仍可运行源码/编码自测，但不能进行硬件验收。
- 准备各端自己的 URMA 设备名、EID 索引，以及 **B 的控制连接 IP**。两端设备名/EID 不必相同。

可用 `urma_admin show -a` 盘点设备。此命令成功不等于双机通信已通。

## 2. 获取 `put` 与构建

以下在 A、B 各执行一次。使用独立目录，保留已有可用环境：

```bash
git clone --branch feat/put --recurse-submodules \
  https://github.com/zihangChu1030/ubgda-primitives.git ubgda-put
cd ubgda-put/operators/put
python3 check_source.py
bash build.sh test
bash build.sh host
```

B 只需以上构建；需要系统 URMA 库与仓库固定头文件兼容。A 另外执行：

```bash
python3 prepare_sources.py --check
python3 prepare_sources.py
# 替换为本机实际 MACA SDK 路径。
export MACA_PATH=/opt/maca-3.9.0
export CUCC_PATH="$MACA_PATH/tools/cu-bridge"
bash build.sh backend
bash build.sh provider
# 替换为本机匹配的 kernel headers 和 MetaX 符号表路径。
export KDIR="/lib/modules/$(uname -r)/build"
export METAX_MODULE_SYMVERS="/lib/modules/$(uname -r)/extra/Module.symvers"
bash build.sh driver
```

每条构建命令成功后再执行下一条，失败保存完整输出。`prepare_sources.py` 修改本克隆的固定子模块源码；不要强制重置已打补丁的子模块。

**编译不会装载驱动。** A 必须按 [发送端加载模块](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/put/operators/put/README.md#发送端加载模块) 对齐并装载匹配模块、启用 `gpu_queue_experimental`。已有匹配实验模块时不必每轮重载。普通发行版 UDMA 或仅有 GDR 支持不等于已有显存队列私有 ABI。

下面所有命令仍在各自克隆的 `operators/put` 目录执行。两端设置：

```bash
# 各端分别替换；这里的设备名和 EID 只是示例。
export UB_DEV=udmac0d1e2
export UB_EID=0
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
export GPUQ_BATCH=1
export GPUQ_ROUNDS=1
export GPUP_OP=put
export GPUP_SRC_OFFSET=0
export GPUP_DST_OFFSET=0
export GPUP_BYTES=64
```

A 再设置 `export UB_PEER_IP=接收端实际IP`。每轮都先运行 B，再运行 A；一轮结束、两端正常退出后才开始下一轮。

## 3. 先验显存队列 + CPU 门铃

**3a，只创建、销毁。**

B：

```bash
bash run.sh create receiver "$UB_DEV" "$UB_EID"
echo "exit=$?"
```

A：

```bash
bash run.sh create sender "$UB_DEV" "$UB_EID" "$UB_PEER_IP"
echo "exit=$?"
```

通过条件：两端 `PASS_CREATE_ONLY`、正常清理、`exit=0`。这只验证资源创建，不证明设备读取过显存 SQ。

**3b，CPU 敲一次门铃，完成一条 WRITE。**

B：

```bash
bash run.sh run receiver "$UB_DEV" "$UB_EID"
echo "exit=$?"
```

A：

```bash
bash run.sh run sender "$UB_DEV" "$UB_EID" "$UB_PEER_IP"
echo "exit=$?"
```

通过条件：发送端参考编码对照 `golden_first_last=OK`、`CPU_RING`、GPU 完成及远端校验通过；两端 `PASS_GPU_QUEUE_CPU_DB`、清理成功、`exit=0`。

这条基线验证 GPU 编码显存 SQ、UDMA 取显存 WQE、完成写入显存 CQ 和 GPU 观察完成。payload 在 DRAM，门铃由 CPU 写。失败时先定位此路径。

## 4. 测 GPU `put`

**4a，只准备原语资源。** 此处增加显存 payload 注册和 GPU 门铃导入，不发生 GPU MMIO store。

B：

```bash
bash run_put.sh create receiver "$UB_DEV" "$UB_EID"
echo "exit=$?"
```

A：

```bash
bash run_put.sh create sender "$UB_DEV" "$UB_EID" "$UB_PEER_IP"
echo "exit=$?"
```

两端均需 `PASS_GPUP_CREATE`、清理成功、`exit=0`。

**4b，提交一条 64-byte GPU WRITE。** 两端都先设置：

```bash
export GPUP_ENABLE_MMIO=1
export GPUP_OP=put
export GPUP_SRC_OFFSET=0
export GPUP_DST_OFFSET=0
export GPUP_BYTES=64
```

B：

```bash
bash run_put.sh run receiver "$UB_DEV" "$UB_EID"
echo "exit=$?"
```

A：

```bash
bash run_put.sh run sender "$UB_DEV" "$UB_EID" "$UB_PEER_IP"
echo "exit=$?"
```

只有 GPU 提交与完成校验成功、WQE 与 provider 参考相同、远端数据及 guard 正确、两端 `PASS_GPU_PUT`、清理成功且 `exit=0`，才记为这一轮通过。CPU 不补敲门铃。

通过后两端改成相同参数：

```bash
export GPUP_SRC_OFFSET=128
export GPUP_DST_OFFSET=256
export GPUP_BYTES=96
```

再按 B→A 顺序重新运行 4b。源、目标的 offset + bytes 都不能超过 1024。每轮新进程、新连接、新队列，不能据此推断同一队列连续发送、回绕、并发或性能。

## 5. 测 GPU `put_value`

普通 `put` 通过后，A、B 从**另一个目录**克隆 `feat/put_value`：

```bash
git clone --branch feat/put_value --recurse-submodules \
  https://github.com/zihangChu1030/ubgda-primitives.git ubgda-put-value
cd ubgda-put-value/operators/put
```

相对路径取决于当前目录，可先回到自己存放仓库的父目录。按第 2 节重做该克隆的源码检查/自测和 host 构建，A 再做 prepare/backend/provider 构建。此分支 provider 增加 inline golden 支持，**不能复用 `feat/put` 的 `.build`、共享库或 backend**。两分支驱动补丁相同，已经匹配的模块不必仅因切原语再次重载。

在新目录重设第 2 节的设备、EID、接收端 IP、MACA 和队列环境。先做 `run_put.sh create`，再做一次 `GPUP_OP=put`、`GPUP_BYTES=4` 的普通 `put` 对照。命令与第 4 节相同；这有助于发现分支构建问题。

然后 A、B 都设置：

```bash
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
export GPUP_ENABLE_MMIO=1
export GPUP_OP=put_value
export GPUP_VALUE=0xdeadbeef
export GPUP_SRC_OFFSET=0
export GPUP_DST_OFFSET=64
export GPUP_BYTES=4
```

仍在 `operators/put`，按 4b 的 B→A 命令运行。通过条件：GPU inline WQE 与 provider 参考相同、GPU CQ 成功、远端指定 4 字节等于 `0xdeadbeef`、左右 guard 不变、两端 `PASS_GPU_PUT_VALUE`、清理成功、`exit=0`。

再逐轮换 `GPUP_VALUE=0`、`GPUP_VALUE=0xffffffff` 和不同目标偏移。两端参数保持相同，每轮重新启动两端进程。它验证 inline 小值写，不证明原子加或远端 GPU 的 signal 等待。

## 6. 其它原语以后各验什么

这些是后续实现的验收目标，目前没有对应 GPU runner：

| 原语 | 实现后主要验收点 |
|---|---|
| `signal_add` | 远端计数正确累加、未丢更新；先明确位宽/有符号与原子权限 |
| `wait(request)` | 等指定本地请求完成，返回后源 buffer 可按协议复用 |
| `quiet` | 排空单队列先前请求，源 buffer 立即复用仍不破坏已发数据 |
| `wait_signal` | 远端 GPU 看到期望序号后，也能读到此前写入的 payload |
| `flush` | 覆盖约定范围的多队列请求并正确协作同步 |
| `get` | GPU READ 回本地数据正确且完成后可见 |
| `put_tail_add` | payload 与计数更新符合声明的先后顺序及融合语义 |

可以先按 `feat/signal_add` / `feat/get` 的设计说明做 CPU `atomic_bw -A faa` / `read_bw` 对照，但这只能测 CPU URMA 能力，不能算 GPU 原语成功。

## 7. 记录与失败定位

每轮保留两端日志、退出码、commit、设备/EID、参数、机器型号、内核/MACA/UDMA/MetaX 版本和同时间段内核日志。`run.sh` 生成 `gpuq_*.log`；`run_put.sh` 生成 `gpup_*.log`。shell 中的 `echo "exit=$?"` 需要另行记录；看到 PASS 后还要检查清理和退出码。

- `BLOCKED_ABI`：查实际加载的 provider/驱动、私有 ABI 和实验开关。
- `BLOCKED_GDR`：查显存 payload 注册/P2P 基础。
- `BLOCKED_GPU_DB_IMPORT`：查 MMIO 导入。
- WQE 对照不符：查 encoder/所用 provider 版本。当前 GPU put/value 在 kernel 内连续编码并敲铃，host 的 WQE 比较在该 kernel 返回后执行；它不是提交前的拦截保护。
- CQ/kernel 超时或 `INCONCLUSIVE_HOLD`：结果未知，保留日志；按平台恢复流程确认 GPU/UDMA 停稳。不要把 CPU 补敲或强行杀进程后释放资源算作 GPU 成功。

首次上机先完成第 2 节构建和第 3a 节资源创建，记录结果，再推进到下一小步。
