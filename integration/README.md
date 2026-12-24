# UBGDA 集成入口（`integration/all-primitives`）

本目录是 `ubgda-primitives` 的集成交付层：把 9 个原语的已验证实现（`put`、`put_value`、`get`、`signal_add`、`wait`、`quiet`、`flush`、`wait_signal`、`put_tail_add`）收拢到同一分支，提供一个集成探针二进制、统一 provider 补丁和统一构建/运行入口。

## 快速开始

先读：

- [`VERIFY_ALL.md`](VERIFY_ALL.md)：构建命令、9 个原语最终硬件验收表与记录模板、上游监控与后续合入流程；
- [`MODIFICATION_REVIEW.md`](MODIFICATION_REVIEW.md)：对 `origin/feat/flush-modified` 两笔提交的审查结论与保留意见；
- [`manifest.json`](manifest.json)：每个 variant 的来源分支/提交、`GPUP_OP` 映射与已观察远端 refs。

常用命令（在仓库根执行）：

```bash
bash integration/build.sh test      # 离线：各 variant CPU 测试 + source check + host probe（有 UMDK 时）
bash integration/build.sh host      # 集成 host probe
bash integration/build.sh backend   # 8 个 variant backend .so（需 MACA/cucc）
bash integration/build.sh provider  # 应用统一 provider patch 并构建 runtime
bash integration/build.sh driver    # 仅构建 driver，不自动安装/加载

# 运行单个原语（GPUP_OP 选择原语；详细环境变量见 VERIFY_ALL.md）
export GPUQ_EXPERIMENTAL=1 GPUP_OP=get
bash integration/run_put.sh create receiver <DEV> <EID>   # 接收端
bash integration/run_put.sh run receiver <DEV> <EID>
# 发送端把 role 换成 sender 并在末尾加 <RECEIVER_IP>；run 前两端 export GPUP_ENABLE_MMIO=1

# 监控上游新推送的 feat/* 分支
python3 integration/scripts/watch_upstream.py
```

## 目录结构

```text
integration/
  build.sh / run_put.sh         统一构建与运行入口
  Makefile                       集成 host probe 与各 variant backend 的构建规则
  gpu_put_probe_all.c            按 GPUP_OP 分发的单一探针入口
  prepare_sources.py             统一 provider/driver patch 应用与 manifest 校验
  stage_runtime.py               将 provider 构建产物整理成运行库目录
  include/gpu_queue_api.h        统一 provider/探针 ABI 头
  patches/                       统一 umdk patch、driver patch、manifest
  primitives/<variant>/          各原语已验证实现（原样保留 + 路径/头文件适配）
  scripts/offline_check.sh       离线回归入口
  scripts/watch_upstream.py      只读监控上游 refs
  manifest.json                  集成来源与观察基线
```

## 重要边界

- 本分支没有在目标机硬件上运行最终验证；`VERIFY_ALL.md` 明确区分了已完成的离线/编译验证与仍需目标机确认的项目。
- `quiet`/`flush` 的 settle-spin 是上游在目标机上验证过的正确性 workaround，但带明显性能开销和待清理的重复代码；详见 `MODIFICATION_REVIEW.md`。
- 集成分支不修改 `main`、`feat/put`、`feat/put_value` 或现有 `feat/*` 分支；新验证结果和后续修改请落在 integration 分支的新提交上。

## UCCL-EP backend adapter

`uccl_ep_backend/`（仓库根目录）在已验证原语之上提供 UCCL-EP low-latency 设备适配层和 MoE dispatch/combine 双机探针；说明与边界见 [`uccl_ep_backend/README.md`](../uccl_ep_backend/README.md)。
