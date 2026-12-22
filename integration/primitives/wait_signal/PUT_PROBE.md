# 独立 GPU `put` 穿刺（待目标机验证）

这个程序不依赖 UCCL-EP。发送端 CPU 只建连、创建显存 SQ/CQ、注册显存源数据并导入本 JFS 的门铃映射；一次 `gpu_put_probe run` 中，GPU kernel 根据 `src_offset`、`dst_offset`、`bytes` 在显存 SQ 写一条 UDMA WRITE，并向导入的 UDMA 门铃写 32 位绝对 PI。发送端 GPU 解析显存 CQE，接收端 CPU 检查目标区和保护字节。CPU **不调用 `GPUQ_RING`，失败时不补敲**。

这是从 `feature/gpu-queues-cpu-doorbell` 出发的实验实现。原分支的目标 MACA 编译、驱动编译和显存队列传输尚未验证；此前另一门铃探针的 GPU MMIO 尝试超时且目标机重启，原因未定。本仓代码和以下步骤都不构成硬件成功结论。请在可恢复的测试环境中按顺序执行。

## 先理解运行模式

| 模式 | 会做什么 | 通过后只证明什么 |
|---|---|---|
| 原 `gpu_queue_probe create` / `run` | 显存 SQ/CQ、GPU WQE、CPU 门铃、DRAM payload | 原有显存队列对照；与本程序的 GPU MMIO 故障隔离 |
| `gpu_put_probe create` | 创建显存 SQ/CQ，注册显存源数据，导入门铃映射；**不写 MMIO** | 初始化及映射接口可用，不证明 GPU 能敲门铃 |
| `gpu_put_probe run` | 一条 GPU WQE + GPU MMIO + GPU CQ + 对端数据校验 | 仅在完整成功日志和退出码 0 下，证明本次参数的单请求 `put` |

`put` 的动态参数来自环境变量，双方必须相同：`GPUP_SRC_OFFSET`、`GPUP_DST_OFFSET`、`GPUP_BYTES`。它们相对本次已注册/交换的 1024-byte 数据窗口，不是对端进程的 CPU 指针。首版只允许单 RM JFS、单 producer、单 outstanding、单 SGE、1..1024-byte WRITE；没有远端通知原语或 UCCL-EP 集成。每次独立运行一个请求，改参数再启动新一轮。

## 获取与构建

两端分别下载这个分支：

```bash
git clone --branch feat/put --recurse-submodules \
  https://github.com/zihangChu1030/ubgda-primitives.git
cd ubgda-primitives/operators/put
python3 check_source.py
bash build.sh test
bash build.sh host
```

发送端另外执行：

```bash
python3 prepare_sources.py --check
python3 prepare_sources.py
export MACA_PATH=/opt/maca-3.9.0
export CUCC_PATH="$MACA_PATH/tools/cu-bridge"
bash build.sh backend
bash build.sh provider
export KDIR="/lib/modules/$(uname -r)/build"
export METAX_MODULE_SYMVERS="/lib/modules/$(uname -r)/extra/Module.symvers"
bash build.sh driver
```

`prepare_sources.py` 只给仓库内固定版本的 UMDK/驱动子模块打实验补丁，校验原始提交和补丁 SHA256；脚本不会安装或重载模块。构建失败时保留第一条报错和完整输出，不要强制混用不同版本的库/模块。发送端的模块装载及匹配条件见 [显存队列基线 README](README.md#发送端加载模块)。这里新增的 provider 动作 `GPUQ_RECONCILE` 只在 GPU 完成后同步主机影子 PI，**没有门铃写**；原 `GPUQ_RING` 仍仅供 CPU 对照程序使用。

## 双机验证顺序

先按[原显存队列基线](README.md#三步运行)完成 `create` 和单条 `run`。若它未通过，先定位显存 SQ/CQ 映射及 DMA；不要把后续 `put` 失败直接归因于 GPU 门铃。

以下命令在两端的 `ubgda-primitives/operators/put` 目录执行；把设备、EID、接收端 IP 替换为实际值。每轮先启动接收端，再启动发送端。

首先只创建资源、注册显存数据并导入门铃；这一步不发生 GPU MMIO store：

```bash
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
bash run_put.sh create receiver udmac0d1e2 0
```

发送端另一个终端：

```bash
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
bash run_put.sh create sender udmac0d1e2 0 141.61.17.204
```

必须两端均有 `PASS_GPUP_CREATE`、正常清理且退出码 0。然后重新启动两端做第一条 64-byte `put`。两端均设置：

```bash
export GPUQ_EXPERIMENTAL=1 GPUP_ENABLE_MMIO=1
export GPUP_SRC_OFFSET=0 GPUP_DST_OFFSET=0 GPUP_BYTES=64
```

接收端执行 `bash run_put.sh run receiver udmac0d1e2 0`，发送端执行 `bash run_put.sh run sender udmac0d1e2 0 141.61.17.204`。只有两端退出码均为 0、发送端记录 `GPU_RING pi=1` 和成功 CQE、两端记录 `PASS_GPU_PUT`、接收端目标数据及保护字节正确，才把这次请求记为通过。`mcHostRegister` 成功或 GPU kernel 结束都不能单独算通信成功。

第一条通过后，两端逐次设置相同参数，分别重新运行，例如：

```bash
export GPUP_SRC_OFFSET=128 GPUP_DST_OFFSET=256 GPUP_BYTES=96
```

`GPUP_BYTES + GPUP_SRC_OFFSET` 和 `GPUP_BYTES + GPUP_DST_OFFSET` 必须各自不超过 1024。每轮是新连接和新队列；当前不证明同一队列连续复用、多 producer 或性能。

## 日志、失败与结论范围

`run_put.sh` 在当前目录生成 `gpup_sender_*` / `gpup_receiver_*` 原始日志，包含时间、主机、内核、代码 commit、MACA 版本、参数、库路径和程序输出。另保存相同时段内核日志、实际 UDMA/MetaX 模块路径与版本、UB/GPU 型号；实验记录按 `llm-wiki/experiments/README.md` 填写。日志只显示 `GPUP_DB_READY` 说明 GPU 得到了映射地址；必须再看 CQE、对端数据和退出码。

`BLOCKED_ABI` 表示 provider/驱动未匹配，`BLOCKED_GDR` 是显存源数据注册失败，`BLOCKED_GPU_DB_IMPORT` 是 GPU 无法导入本 JFS 门铃。`GPUP_KERNEL_TIMEOUT`、`GPUP_CQE_TIMEOUT`、`GPUP_CQE_ERROR` 或 `INCONCLUSIVE_HOLD` 都不能算失败后“设备一定没执行”；程序不会 CPU 补敲，也不会在 DMA 结果未知时释放仍可能被引用的资源。保留日志，按测试机的平台恢复流程让 GPU/UDMA 停稳；不要靠 `kill -9` 或强制卸载来完成正常清理。

源码入口：`gpu_put_probe.c` 负责 host 控制和双机验收；`gpu_put_backend.cu` 分配显存、导入 MMIO、启动测试 kernel 与消费 CQ；`gpu_put_device.cuh::gpup_put_one` 是 GPU 可调用的单请求提交原语；`gpu_put_codec.h` 验证动态地址范围；原 `queue_codec.h` 编码固定 UDMA WQE 格式。`GPUQ_RECONCILE` 与 doorbell mapping 元数据由 `patches/umdk-gpu-queues.patch` 提供。**设备读取显存 WQE、GPU MMIO store 到达 UB、写入顺序、CQE 可见性都须目标机验证。**
