# UBGDA Primitives

用于在 UCCL-EP 之外逐个验证 URMA/GDA 通信原语的实验仓。首个原语是 `put`；代码仍处于目标硬件验证阶段。

## 集成分支（`integration/all-primitives`）

`integration/all-primitives` 分支把 9 个原语的已验证实现收拢到同一分支，提供统一探针入口、统一 provider 补丁、离线回归和上游新分支监控。入口文档见 [`integration/README.md`](integration/README.md)，最终目标机验收手册见 [`integration/VERIFY_ALL.md`](integration/VERIFY_ALL.md)。该分支不修改 `main` 或各独立 `feat/*` 分支。

## 分支约定

- `main`：可复用的实验基线、构建脚本和说明。当前基线是 GPU 写显存 SQ/CQ、CPU 通过 URMA provider 敲门铃。
- `feat/<primitive>`：对应原语的独立开发与验证分支。当前 `feat/put` 在基线上增加 GPU 生成单条动态 WQE、GPU 敲门铃并检查 CQ/远端数据的穿刺程序。
- 原语源码按 `operators/<primitive>/` 放置。分支用于隔离实验进度，目录用于保留已整理的代码；实验通过后再决定是否合并回 `main`。

## 当前 put 实验

阅读 [`operators/put/README.md`](operators/put/README.md) 了解显存队列 + CPU 门铃基线；切换到 `feat/put` 后，阅读 [GPU put 穿刺说明](https://github.com/zihangChu1030/ubgda-primitives/blob/feat/put/operators/put/PUT_PROBE.md) 了解 GPU 发起的 put 验证顺序。

`feat/put` 只覆盖单 RM JFS、单 producer、单 outstanding、单 SGE、1..1024-byte WRITE。它不依赖 UCCL-EP，也不是完整 GDA 后端。目标机上的 MACA/驱动构建、UDMA 显存队列访问、GPU MMIO 可达性和 CQ 可见性尚需分别验证；本地静态检查不能替代硬件结果。

## 其它 device 原语

原语列表、它们与 UCCL-EP 的对应关系以及逐项验收计划见 [`operators/README.md`](https://github.com/zihangChu1030/ubgda-primitives/blob/main/operators/README.md)。每个 `feat/<primitive>` 分支的 `operators/<primitive>/PROBE.md` 记录独立验收契约和当前代码缺口。除 `feat/put` 外，其它原语目前是待实现的验证设计，不能把文档当作可运行程序或硬件通过结论。

## 获取代码

```bash
git clone --recurse-submodules --branch feat/put \
  https://github.com/zihangChu1030/ubgda-primitives.git
cd ubgda-primitives/operators/put
python3 check_source.py
bash build.sh test
```

真正编译和运行还需要目标鲲鹏/沐曦/UB 环境及匹配的软件栈，具体前置条件和命令见上述实验文档。实验分支不会自动安装或加载内核模块。

## UCCL-EP backend adapter（feat/uccl-ep-adapter）

本分支新增 [`uccl_ep_backend/`](uccl_ep_backend/README.md)：基于已验证 UBGDA 原语的 UCCL-EP low-latency 设备适配层（`put_nbi_warp` / `atomic_nonfetch_add` / `quiet` 语义）与双机 MoE dispatch/combine 验收探针。`put_tail_add` 仍受固件能力位阻塞，MoE 路径使用已 PASS 的 `put + signal_add` 组合并显式保证 payload→计数顺序。

该目录目前是可独立目标机验证的适配层与探针，不是完整 `uccl.ep.Buffer` Python 集成；构建、运行命令、PASS 标记和未验证边界见 [`uccl_ep_backend/README.md`](uccl_ep_backend/README.md)。
