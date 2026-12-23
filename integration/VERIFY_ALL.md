# 集成验证手册（`integration/all-primitives`）

本分支把 9 个原语（`put`、`put_value`、`get`、`signal_add`、`wait`、`quiet`、`flush`、`wait_signal`、`put_tail_add`）的已验证实现收拢到一个分支，提供**一个集成探针二进制 + 统一 provider 补丁 + 统一构建/运行入口 + 上游监控脚本**，用于最终目标机完整验证。

## 1. 集成策略与现状

### 为什么保留各原语的已验证实现，而不是重写成一个 kernel/backend

目标机硬件验证已经确认了各分支的关键行为（含 `feat/flush-modified` 的平台 CQE 可见性 workaround）。在没有目标机可回归的条件下，把 9 条设备路径手工揉成一套新代码，会引入无法离线排除的回归风险。因此采用：

- `integration/primitives/<variant>/` 完整保留对应已验证分支的 `operators/put` 实现（仅做目录深度修正、统一 `gpu_queue_api.h`、quiet 移植已硬件验证的 settle-spin 修改）；
- 每个 variant 的 `gpu_put_probe.c` 以 `-Dmain=gpup_probe_<variant>_main` 编译，最终链接成**一个** `integration/gpu_put_probe`；启动器按 `GPUP_OP` 选择实现和对应的 `libgpu_put_backend_<variant>.so`；
- 所有 variant 共用一个 unified provider patch（`integration/patches/umdk-gpu-queues.patch`）和一份 stage 后的 runtime；
- `integration/run_put.sh` 对外呈现统一入口，仍设置 `GPUP_OP` 和原有环境变量；
- `integration/manifest.json` 记录每个 variant 的来源分支/提交、op 映射与已观察到的远端 refs。

### 本分支已实际验证 vs 仍需目标机验证

**已在构建服务器验证（2026-12-22）：**

- 8 个 variant 的 `make test`（CPU codec 测试）全部 PASS；
- 8 个 variant 的 `check_source.py` 全部 PASS；
- 集成 host probe 编译+链接 PASS（8 个 probe 实现 + dispatcher 链接成功，无符号冲突）；
- 启动器按 `GPUP_OP` 路由检查 PASS（`get`/`put`/`quiet` 等进入各自 usage 路径；非法 op 被拒绝）；
- unified provider patch 在 pinned `UMDK_Metax_snapshot` 上 `git apply --check` + `git apply` PASS；
- unified provider 的 `BETA_UDMA_SO` 编译 PASS，`stage_runtime.py` 产物包含 `liburma.so.0`/`liburma-udma.so`；
- 统一 `gpu_queue_api.h` 已同步到 provider 与 8 个 variant；
- `signal_add` variant 已合入 `origin/feat/signal_add-modified`（`6a6978b` probe changed 状态修复、`0062fd8` 多 WQEBB CQE entry_idx 修复），CPU 测试、source check 与集成 host probe 重新验证通过。

**尚未验证（必须在目标机执行）：**

- 8 个 `.cu` backend 在目标 MACA/cucc 环境下的编译（`bash integration/build.sh backend`）；
- 目标机双机 9 个原语的 `create` + `run` 实机运行（见第 3 节）；
- unified provider patch 的运行时行为（只验证了应用与编译；它是各已验证补丁的合并，但运行时组合未在硬件上跑过）；
- 移植了 settle-spin 的 quiet variant 的实机通过；
- 任何性能/收益数字：本集成分支不产生性能结论，先保证最终正确性验收。

> 不要把本文件的“已验证”误读为目标机硬件通过；最终结论以目标机日志与退出码为准。

## 2. 构建步骤（目标机/开发机）

前提：仓库子模块已按 pinned commit 初始化，目标机有 MACA/cucc 环境；遵循原有 `operators/put/PUT_PROBE.md` 的硬件前置与安全约束（不要在生产机、不要在 DMA 未停稳时强杀或强制卸载）。

```bash
git clone --branch integration/all-primitives <repo-url> ubgda-primitives
cd ubgda-primitives
git submodule update --init --recursive

# 1) 离线检查：8 个 variant CPU 测试 + source check + host probe 编译/链接（+ provider patch --check）
bash integration/build.sh test

# 2) 集成 host probe（也可单独运行）
bash integration/build.sh host

# 3) 8 个 variant 的 backend .so（需要 MACA/cucc；输出 integration/build/libgpu_put_backend_<variant>.so）
bash integration/build.sh backend

# 4) 应用统一 provider patch 并构建 runtime
bash integration/build.sh provider

# 5) 仅构建 driver（不自动安装/加载；按原有平台流程部署）
bash integration/build.sh driver
```

说明：

- `integration/build.sh provider` 使用 `integration/prepare_sources.py`，校验子模块 HEAD 与 pinned commit（`UMDK_Metax` `feb417a...`、`urma_driver_Metax` `722ac...`）以及 `integration/patches/manifest.json` 的 SHA256；已应用过补丁的树会提示 `already applied`。
- 构建产物目录：`integration/gpu_put_probe`、`integration/build/libgpu_put_backend_<variant>.so`；provider runtime 在仓库根 `.build/gpu-queues-runtime`。
- 若需要单独跑某个 variant 的原脚本，也可 `cd integration/primitives/<variant>` 后 `bash build.sh ...`（路径已修正为指向仓库根子模块）；但推荐用顶层统一入口。

## 3. 最终硬件验证 runbook

> 安全提醒：以下命令沿用原有探针协议；`INCONCLUSIVE_HOLD`、`*_TIMEOUT`、`*_ERROR`、`BLOCKED_*` 不允许当作通过，也不要在 pending DMA 时强杀或释放资源。完整注意事项见 `integration/primitives/<variant>/PUT_PROBE.md` 和原 `operators/put/PUT_PROBE.md`。

### 3.0 公共约定

两台机器（receiver / sender）执行相同环境变量和相同的 `create`/`run` 阶段；每轮 `create` 和 `run` 都是独立的新连接/新队列。

```bash
cd ubgda-primitives
export GPUQ_EXPERIMENTAL=1
# create 阶段不需要 GPUP_ENABLE_MMIO；run 阶段两端都 export GPUP_ENABLE_MMIO=1
export GPUP_OP=<op>
export <该原语额外环境变量，见下表，两端保持一致>
```

接收端（终端 A）：

```bash
bash integration/run_put.sh create receiver <DEV> <EID>
# 两端都结束后，再重新启动一对进程做 run：
bash integration/run_put.sh run receiver <DEV> <EID>
```

发送端（终端 B）：

```bash
bash integration/run_put.sh create sender <DEV> <EID> <RECEIVER_IP>
# 对应 run：
bash integration/run_put.sh run sender <DEV> <EID> <RECEIVER_IP>
```

每次执行会在 `integration/` 下生成 `gpup_<op>_<role>_<mode>_<timestamp>.log`，日志同时打印 `GPUP_INTEGRATION op=... variant=... backend=...`，便于确认走了正确的 variant/backend。

### 3.1 九个原语验收表

默认 `GPUQ_DEPTH=1024`，数据窗口 1024-byte；除注明外窗口偏移默认 0。下表的额外变量为建议的首轮用例（两端一致）；边界/负向参数可再按各 PROBE 文档扩展。

| `GPUP_OP` | variant / backend | 额外环境变量（示例） | 期望 stdout 标记 | 说明 |
|---|---|---|---|---|
| `put` | `put_value` / `libgpu_put_backend_put_value.so` | 默认即可（64 B） | `PASS_GPU_PUT` | 基线 64 B WRITE |
| `put_value` | `put_value` | `GPUP_BYTES=4 GPUP_VALUE=0x12345678` | `PASS_GPU_PUT_VALUE` | 必须 `GPUP_BYTES=4`；inline 32-bit |
| `get` | `get` | 默认（`GPUP_BYTES=64`） | `PASS_GPU_GET` | READ 反向读取 |
| `signal_add` | `signal_add` | `GPUP_BYTES=8 GPUP_VALUE=1` | `PASS_GPU_SIGNAL_ADD` | `bytes` 只能 4 或 8；FAA 2-WQEBB |
| `wait` | `wait` | `GPUP_WAIT_POLLS=200000 GPUP_WAIT_POLLS_NEG=1000` | `PASS_GPU_WAIT` | 含负向超时检查与正向完成检查 |
| `quiet` | `quiet` | `GPUP_BATCH=4 GPUP_QUIET_POLLS=200000` | `PASS_GPU_QUIET` | `bytes*batch<=1024`；已移植 settle-spin，需实机复验 |
| `flush` | `flush` | `GPUP_QUEUES=2 GPUP_QUIET_POLLS=200000 GPUP_FLUSH_POLLS=200000` | `PASS_GPU_FLUSH` | `queues` 1..4、`bytes*queues<=1024`；上游实机验证过 64B×2q、64B×4q、256B×3q |
| `wait_signal` | `wait_signal` | `GPUP_SRC_OFFSET=0 GPUP_DST_OFFSET=64 GPUP_BYTES=64 GPUP_SIGNAL_OFFSET=0 GPUP_SIGNAL_SRC_OFFSET=512 GPUP_SIGNAL_VALUE=1` | `PASS_GPU_WAIT_SIGNAL` | 默认 `dst=64`；payload 与 signal 区间不可重叠 |
| `put_tail_add` | `put_tail_add` | `GPUP_TAIL_OFFSET=256 GPUP_TAIL_DELTA=1` | `PASS_GPU_PUT_TAIL_ADD` | `tail_offset` 必须 8 字节对齐、delta 非零；若无 atomic-add 能力应显式得到 `BLOCKED_ATOMIC_ADD_CAP`，不能算通过 |

补充用例（建议按上游已验证配置复跑）：

- `quiet`：`GPUP_BATCH=1,2,3,4`（`bytes=64`，`total<=1024`），观察 settle-spin 前后与完成后 source 覆写/UAF 检查；
- `flush`：`GPUP_QUEUES=1/2/3/4`；尤其是 `GPUP_BYTES=64 GPUP_QUEUES=2`、`64×4`、`256×3`（与 `feat/flush-modified` 实机报告一致）；
- `put_value`：`GPUP_SRC_OFFSET=0 GPUP_DST_OFFSET=4 GPUP_BYTES=4`、非零 `GPUP_VALUE`、越界/未对齐负向；
- `put_tail_add`：`GPUP_BYTES=64`、`GPUP_DST_OFFSET=0`、`GPUP_TAIL_OFFSET=256`，以及 `GPUP_TAIL_DELTA=0`/非对齐拒绝；
- `wait_signal`：`GPUP_BYTES=4/64`、无效 signal 值、payload/guard 字节校验；
- `get`：不同 `GPUP_SRC_OFFSET`/`GPUP_DST_OFFSET` 与 `GPUP_BYTES`（不超过 1024 且与 guard 不重叠）。

### 3.2 单次验收记录模板

对每个 `(op, config)` 保存：

1. `op`、variant、commit、`GPUP_*` 全部环境变量、主机/设备/EID、MACA/驱动/模块版本；
2. 两端 `create` 日志：均需出现 `PASS_GPUP_CREATE`，退出码 0；
3. 两端 `run` 日志：均需出现 `GPUP_INTEGRATION` 与期望的 `PASS_GPU_*`，发送端有成功 CQ/`GPU_RING`，接收端数据及 guard 正确，退出码 0；
4. 任何 `BLOCKED_*`/`TIMEOUT`/`ERROR`/`INCONCLUSIVE_HOLD` 均单独记录为未通过或阻塞项，保留现场日志与恢复处理记录，不能改写为通过；
5. 结论只基于上述日志与退出码，不以“编译通过/内核没报错/某一行日志出现”代替。

## 4. 持续监控上游新分支/新修改

仓库已经配置 `.gitmodules` 与远端；在联网环境（或配置好可 fetch 的 remote）运行：

```bash
# 拉取 origin 并对比 integration/manifest.json 中记录的 observed_refs
python3 integration/scripts/watch_upstream.py

# 不联网，只看本地已有的 origin/* 引用
python3 integration/scripts/watch_upstream.py --no-fetch

# 需要查看变更内容时附带 operators/put 的完整 diff
python3 integration/scripts/watch_upstream.py --diff
```

脚本行为：

- 只读、不自动 merge/commit/push；
- 检测所有 `origin/feat/*`（包括新出现的 `origin/feat/<op>-modified`）相对 `integration/manifest.json` 中 `observed_refs` 的新增或更新；
- 打印提交 shortlog、diffstat（`--diff` 时打印 diff），并提示更新对应 `integration/primitives/<variant>` 与 manifest。

### 上游有新 `*-modified` 分支时的处理流程（人工/AI 后续执行）

1. **先判性质**：查看 `git log` / `git diff` 与提交说明，确认是否为目标机实测修复、是否改变 WQE/协议/ABI、是否只改某一原语；对照 `integration/MODIFICATION_REVIEW.md` 的记录标准（可编译性修复/硬件正确性修复可接受，性能/语义改动用实机证据判断）。
2. **只更新对应 variant**：从新 ref 取 `operators/put` 覆盖到对应 `integration/primitives/<variant>/`；不要直接覆盖顶层 `operators/` 或 main。
3. **重新套用集成层适配**（新分支若基于旧树）：
   - 将 `integration/include/gpu_queue_api.h` 复制为该 variant 的 `gpu_queue_api.h`（统一响应布局）；
   - 把 `build.sh`/`run.sh`/`run_put.sh` 的 `probe_root` 从 `../..` 改为 `../../..`；
   - 将 `Makefile` 默认 `UMDK_ROOT` 改为 `../../../UMDK_Metax`；
   - 将 `prepare_sources.py` 的 `ROOT=HERE.parents[1]` 改为 `HERE.parents[2]`；
   - 若新分支不含 quiet 的 settle-spin 修复且涉及 quiet/flush，确认是否保留/重新移植（并记录是否实机验证）；
   - 保持 `integration/primitives/wqe_layout.hpp` 存在。
4. **更新 manifest**：更新该 variant 的 `source_ref`/`source_commit`，并更新 `observed_refs` 中对应 ref 的 commit；记录集成日期/说明。
5. **重跑离线检查**：`bash integration/build.sh test`；再视变更范围在目标机复跑对应 op；提交一个新的 integration 分支 commit（不 force push、不改 main）。
6. 如果新分支只是修改了已在 integration 中保留的同一内容（如 `feat/flush-modified` 后续提交），先 `watch_upstream.py --diff` 确认差异，再决定是否同步；不要盲目覆盖已经统一过的 `gpu_queue_api.h` 或脚本。

## 5. 已知限制与下一步

1. 本分支是“**已验证实现的原样集成 + 统一入口**”，不是把 9 条设备路径重构成单一 unified backend；这样可最大限度保留各分支已被硬件验证的行为。是否/如何收敛为统一 API，应在目标机完成本轮验收、拿到性能数据后决定。
2. 统一 provider patch 只进行了应用与编译验证；目标机首次运行时若出现 `BLOCKED_ABI`/golden 不匹配，应按 variant 的原始补丁对照字段定位（`golden_wqe_bb`、`golden[32]`、ACK 条件、`atomic_add_en` 等）。
3. `quiet`/`flush` 的 settle-spin 是正确性 workaround，带约 100 us/新 CQE 槽位的开销；完成最终正确性验收后，应单独跟踪平台 CQ 缓存失效机制并做性能优化，不要把它包装成性能成果。
4. `integration/scripts/offline_check.sh` 在 UMDK 子模块存在时检查 pinned commit 并构建 host probe；若在无目标 MACA 的机器上执行，backend 构建需另行在目标机进行。
