# GPU 显存队列 + CPU 门铃：实验版 v1

**GPU 在显存 SQ 生成 WQE → CPU 敲 UDMA 门铃 → UDMA 取 WQE、执行 WRITE → UDMA 将 CQE 写进显存 CQ → GPU 解析完成、推进进度。**

本分支已写入这条链路所需的实验代码与驱动补丁，**尚未在目标 MACA/内核上编译和运行通过**。本地编码检查通过不等于硬件可用；原 doorbell_probe 保留。

## 实现了哪些部分

| 部分 | 本版实现 |
|---|---|
| SQ、CQ | MACA 分配的独立显存，64 KiB 对齐，地址配置到真实 UDMA queue context |
| WQE | GPU kernel 按固定 UDMA 格式编码，不把 CPU 参考 WQE 复制进真实 SQ |
| PI、CI | GPU 显存 state 维护，每批同步后 CPU 读取进度 |
| 门铃 | CPU 使用原 provider 写普通 32-bit PI，不走 Direct WQE |
| CQE | GPU 读取显存 CQ，验证 owner、状态、队列编号、槽位顺序 |
| CQ record | CPU 根据 GPU 返回的进度更新主机内存记录 |
| payload | 两端 DRAM，先单独验证显存队列 |
| 并发范围 | 单 RM JFS、单 SGE WRITE、每条有完成，一批全部完成后再发下一批 |

CPU 仍负责连接、资源管理、每批启动 kernel、参考值校验、敲门铃及同步。当前不是 persistent kernel、多生产者或性能优化版 GDA，不能用它的耗时评价最终吞吐。

流程：

1. CPU 建立普通 URMA 资源；发送端查询新增 ABI，拒绝不匹配的 provider/驱动。
2. MACA 分配并清零显存 SQ/CQ/state；驱动经 MetaX P2P bridge pin 显存，用 physical-SG UMMU 接口建立 context TID 下的映射。
3. 建立引用显存的 JFS/JFC，CPU 保留正常门铃地址。
4. GPU 编码一批 WQE；CPU 调真实 provider 在独立临时缓冲区生成首/末条参考值，与 GPU 编码逐字节比较。参考缓冲区不提交到硬件。
5. 敲铃前验证无 CQE、远端数据未改变；CPU 敲一次门铃。
6. GPU 消费 CQE，CPU 确认进度，接收端检查全部 payload 和保护字节。
7. 正常退出先销毁 UDMA 队列，再撤销映射/unpin，最后释放显存。

## 环境要求

**发送端（202）：** 小端 AArch64、鲲鹏 UDMA、C500、兼容的 MACA SDK/metax 内核驱动、本分支 provider/UDMA 补丁、匹配的 MetaX P2P bridge。需要 GCC/G++、CMake、Python 3、Git、UMDK 正常构建依赖（包括 libummu 头文件和库）。

**发送端重新需要 GDR 的内核基础**：必须导出 ummu_sva_matt_map_phys_sg 和 ummu_sva_matt_unmap_phys_sg。之前 local_db_map 只尝试把门铃映射给 GPU，本次要求 UDMA 访问显存队列；非 GDR 内核不能直接沿用。payload GDR 可用也不能证明 SQ/CQ 引擎支持显存，本实验就是验证此能力。

**接收端（204）：** 普通 URMA/UB 可用及本分支主程序即可，不需要 GPU、GDR 内核或 MACA 升级。

## 下载与准备（两端）

在两端分别克隆基线分支，保留旧测试环境：

```bash
git clone --branch main --recurse-submodules \
  https://github.com/zihangChu1030/ubgda-primitives.git
cd ubgda-primitives/operators/put
python3 check_source.py
python3 prepare_sources.py --check
python3 prepare_sources.py
```

上游两个子模块固定在已有提交；改动以 patches/ 补丁交付，不依赖未上传的子模块提交。prepare_sources.py 检查版本/本地修改，支持重复执行，不 reset、不安装。应用后不要执行 git submodule update --force。

## 编译

以下都在 `ubgda-primitives/operators/put` 目录执行。用 bash 调脚本，不要 source，失败只退出子脚本。

两端构建主程序、运行编码自测：

```bash
bash build.sh host
bash build.sh test
```

生成 gpu_queue_probe，复用 perftest 参数/连接/注册代码，链接现有 liburma 与 liburma_common。接收端只需要这一步。系统库接口须与固定头文件兼容。

发送端编译 GPU 后端：

```bash
export MACA_PATH=/opt/maca-3.9.0
export CUCC_PATH="$MACA_PATH/tools/cu-bridge"
bash build.sh backend
```

生成 **libgpu_queue_backend.so**，不是旧 libgpu_db_backend.so。脚本添加 cu-bridge 头文件目录，并从本机 g++ 获取 --gcc-install-dir，处理此前 macro_mxcc/tuple/type_traits 缺失。后端不调用 mcHostRegister/IoMemory，不执行 GPU MMIO。

发送端编译用户态库：

```bash
bash build.sh provider
```

私有库放到仓库 .build/gpu-queues-runtime/，含 liburma、liburma_common、UDMA provider。run.sh sender 选择它，不覆盖 /usr/lib64。

发送端编译内核模块：

```bash
export KDIR="/lib/modules/$(uname -r)/build"
export METAX_MODULE_SYMVERS="/lib/modules/$(uname -r)/extra/Module.symvers"
bash build.sh driver
```

若 MetaX 符号表在其它路径，必须指定当前 metax 驱动对应的构建产物，不能混版本。脚本检查 UMMU 内核导出，缺失则停止。主要产物是 urma_driver_Metax/urma/hw/udma/ 下的 udma.ko 和 udma_metax_p2p_bridge.ko。完整驱动树一起构建用于保证编译符号一致，不代表应替换所有模块。

## 发送端加载模块

维护窗口中先停止其它 UDMA 使用者，保存原驱动路径/版本和可恢复的启动环境。此前 GPU MMIO 导致过系统故障；本版虽然不执行 GPU MMIO，错误的 VRAM DMA 映射仍可能影响系统，只在可恢复测试机上运行。

只有当前 ubcore/ubase 与本驱动树匹配时才使用下列临时加载步骤。内建 UDMA 需走平台内核部署流程；被占用、Unknown symbol、CRC/vermagic 不匹配时停止，不 force，不关闭 UMMU。构建脚本不会自动执行卸载/加载。

```bash
bash <<'LOAD'
set -euo pipefail
probe_driver="$(realpath ../../urma_driver_Metax/urma/hw/udma)"
test -f "$probe_driver/udma.ko"
test -f "$probe_driver/udma_metax_p2p_bridge.ko"
printf 'Kernel: %s\n' "$(uname -r)"
modinfo -F vermagic "$probe_driver/udma.ko"
modinfo -F filename udma
# 会中断本机 UDMA 使用，必须已停止其它使用者。
if [ -d /sys/module/udma_metax_p2p_bridge ]; then
    modprobe -r udma_metax_p2p_bridge
fi
modprobe -r udma
insmod "$probe_driver/udma.ko" gpu_vendor=metax gpu_queue_experimental=1
insmod "$probe_driver/udma_metax_p2p_bridge.ko"
cat /sys/module/udma/parameters/gpu_queue_experimental
urma_admin show -a
LOAD
```

这个流程不安装模块，重启后不保证保留。加载失败应按已保存的原模块路径恢复原组合。基础模块不匹配时，先构建匹配平台的驱动栈，不能直接覆盖。

若本分支模块已经加载，在创建 context 前启用即可：

```bash
test -e /sys/module/udma/parameters/gpu_queue_experimental
printf 'Y\n' > /sys/module/udma/parameters/gpu_queue_experimental
```

ABI 成功只证明软件/开关匹配，不证明硬件能取显存队列。

## 三步运行

沿用已验证 CPU WRITE 的设备/EID。两端都用新程序；每轮先启动 204 接收端，再启动 202 发送端。两端先设置：

```bash
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
export GPUQ_BATCH=1
export GPUQ_ROUNDS=1
```

发送端还设置 MACA_PATH，默认 GPU 0。

**第一步：只创建、销毁。**

204：

```bash
bash run.sh create receiver udmac0d1e2 0
```

202：

```bash
bash run.sh create sender udmac0d1e2 0 141.61.17.204
```

需要 GPUQ_CREATED、PASS_CREATE_ONLY，并且两端最终正常退出。它不证明 UDMA 已读取过 SQ。

**第二步：一条 64-byte WRITE。** 第一步成功后重新启动两端。

204：

```bash
bash run.sh run receiver udmac0d1e2 0
```

202：

```bash
bash run.sh run sender udmac0d1e2 0 141.61.17.204
```

成功证据：golden_first_last=OK、CPU_RING、ROUND_PASS（GPU 已处理完成，远端数据/保护字节正确）、PASS_GPU_QUEUE_CPU_DB，**以及清理成功、退出码 0**。不会自动改回 CPU 写 SQ、CPU 轮询 CQ、主机队列或 GPU 门铃。

**第三步：批量与回绕。** 单条通过后，两端同时修改并重新按第二步运行：

```bash
export GPUQ_BATCH=32
export GPUQ_ROUNDS=65
```

共 2080 条 WRITE，跨越深度 1024 两次。支持 batch 1..32，depth 1024/2048/4096。每批有同步/校验和 50 ms 负向观察，这不是带宽测试。

## 失败看什么

| 日志 | 含义/下一步 |
|---|---|
| BLOCKED_ABI | 未提交显存队列地址；查 provider、实际驱动和开关 |
| GPUQ_API_ERROR | 查具体 MACA API/返回码 |
| GPUQ_MAP（内核） | 映射接口成功，不等于硬件 DMA 已成功 |
| 创建失败 | 查 P2P pin、SG 范围/对齐、UMMU 返回值、queue context |
| GOLDEN_MISMATCH / GPUQ_STATE_MISMATCH | 尚未敲发送门铃，编码或进度检查失败 |
| 敲铃前出现 CQE/数据变化 | 意外提交，负向门槛失败 |
| GPUQ_CQE_ERROR | 已读到 CQE，但状态/编号/顺序异常，保留 DWORD |
| GPUQ_CQE_TIMEOUT | 可能卡在取 SQ、执行、写 CQ 或 GPU 观察 CQ，不能直接归因权限 |
| GPUQ_REVOKED / GPUQ_UNMAP_FAILED | 生命周期异常，按平台恢复流程处理 |

保存 gpuq_*.log 和同一时段内核日志；记录内核、MACA、实际 metax/udma 版本。PASS 在部分清理之前打印，必须同时确认退出码。

INCONCLUSIVE_HOLD 会保留可能仍被硬件引用的资源，不自动重试/补敲。这不是成功，也不是隔离硬件。不要把 kill -9、强制卸载或提前 mcFree 当正常清理；需确认 GPU/UDMA 已停稳或受控重启。当前不承诺异常退出、reset、并发撤销的安全恢复。

## 验证边界

本地完成：416 个 WQE 字节对照；SQ/CQ owner、回绕、16/32-bit 计数边界、错误 CQE；主程序与修改 provider 的 AArch64 对象编译（provider 使用 UMMU 声明替身，未实际链接）；GPU 文件 CUDA host 侧语法检查（API 声明替身，不是 MACA 编译）；脚本和固定版本补丁检查。

仍须目标确认：

1. MACA GPU 编译、实际链接、匹配内核模块编译。
2. SQ 取指/CQ 写回引擎能否访问这些 VRAM 地址与 context TID。
3. 外部 DMA 与 GPU 缓存可见性。代码采用 fence、每批 kernel 完成、runtime 边界和有限轮询；volatile/fence 单独不保证外部 DMA 写入的缓存可见性，若平台需要专用 flush/invalidate，必须补厂商机制。
4. 异常撤销/reset、persistent kernel、多生产者及性能优化。正常释放顺序已实现，异常恢复尚未完备。

## 文件入口

- gpu_queue_probe.c：双机协调、参考值/负向门槛、CPU 提交与内容验收。
- gpu_queue_backend.cu、queue_codec.h：显存分配、GPU 编码与 CQE 消费。
- patches/umdk-gpu-queues.patch：私有 ABI、VRAM JFS/JFC、CPU ring/ack、阻止 CPU 解引用显存队列。
- patches/driver-gpu-queues.patch：P2P pin、UMMU 映射与正常释放。
- patches/manifest.json：基准提交与补丁 SHA256。
- build.sh、run.sh、prepare_sources.py：构建、双机运行、打补丁。

格式和调用链依据固定的 UMDK/UDMA 源码；硬件可达性和一致性需上机验证。
