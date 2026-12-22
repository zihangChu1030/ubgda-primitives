# 上游修改审查记录（`origin/feat/flush-modified`）

审查日期：2026-12-22；审查对象：`origin/feat/flush-modified`（`c43120d`，基于 `feat/flush` `469d734`）。

## 发现的两笔提交

### 1. `c43120d` fix(backend): hoist sq base declaration above first goto in open_multi_backend

**结论：合理，必须保留。**

- `open_multi_backend` 在第一个 `goto error` 之后声明 `uintptr_t base`，在 C++ 中属于 “jump to label crosses initialization of `uintptr_t base`”，目标编译器会报错。
- 提交仅把 `base` 声明移到 `goto error` 之前，行为不变，属于确定的编译修复。
- 之前分支只做过 `gpu_put_probe.c` 的语法检查，`.cu` backend 未在目标 MACA 环境编译，因此该问题未被提前暴露；集成分支以 `feat/flush-modified` 为基线，已包含此修复。

### 2. `3b9a877` fix(device): settle-spin before first read of each new CQE slot in gpup_quiet_loop

**结论：作为硬件验证过的正确性 workaround 接受并合入；但不是最终性能方案，保留技术债标记。**

提交说明记录了在目标机上的现象与验证结果：

- 同一 kernel 内提交并立即轮询新 CQE 槽位时，GPU 不 snoop UDMA 写回 VRAM 的 CQE，可能在硬件写回前把旧的 0 cache line 读进缓存，之后一直看不到更新。
- 修复在第一次读每个新 CQE 槽位前增加约 `200000` 个 `clock64()` 周期的等待（约 100 us，取决于 GPU 频率），并把 `feat/flush` 的 `GPUP_OP=flush` 三组配置在目标机验证通过（报告结果：R1 64 B × 2q、R2 64 B × 4q、R3 256 B × 3q 均 `PASS_GPU_FLUSH` 且退出码 0）。
- 该现象与“为什么单独的 wait kernel 未触发、同一 kernel 内立即轮询的 quiet/flush 触发”一致：等待时间窗口不同；因此接受为当前可验证的正确性修复。

**保留意见 / 技术债：**

1. **性能代价**：每个新 CQE 槽位首次读取约 100 us 忙等，会显著拖慢 quiet/flush 的完成等待，不能把这个延迟当作性能基线，更不能用于性能收益宣传。
2. **机制性**：靠延时规避缓存一致性问题不是最终方案；需要平台提供/确认 CQ 缓存失效、非缓存映射、系统范围 acquire 或把 CQ 放到可 snoop 位置等真正机制，再移除或缩小 settle-spin。
3. **代码重复**：`3b9a877` 在 `gpup_quiet_loop` 中出现了重复的 `__threadfence_system(); for (j=1..15) c[j]=src[j];` 片段。为了保证与已经硬件通过的代码逐字一致，集成分支**原样保留**，没有在集成时顺手删改；建议在目标机上清理并用实机复验 quiet/flush（尤其 2–4 个 outstanding 的小 batch 和 1/2/3/4 队列配置）。
4. **对 quiet 分支的移植**：`feat/quiet` 的 `gpup_quiet_loop` 与修改前 `feat/flush` 相同，存在同一风险。集成分支将 `feat/flush-modified` 中该设备头文件（只差这一处 settle-spin 修改）移植到 `integration/primitives/quiet/gpu_put_device.cuh`；`feat/quiet` 原分支未被改写。该移植后的 quiet 仍需目标机最终复验；如果上游后续推送 `feat/quiet-modified`，`watch_upstream.py` 会提示更新。
5. **未复核项**：集成端只做了本地 patch 应用/编译、CPU codec 测试、源码检查与 host probe 链接验证；没有目标 GPU 硬件，未能独立重跑提交中声称的 flush 实机结果。最终是否通过以用户目标机验收日志为准。

## 对集成的处理

- 新分支 `integration/all-primitives` 从 `origin/feat/flush-modified` 出发，保留上述两笔修改。
- 不修改 `main`、`feat/put`、`feat/put_value` 或任何已有 `feat/*` 分支；其余原语按各自最新已验证分支原样收进 `integration/primitives/`。
- 统一 provider 补丁在 `feat/put_tail_add` 补丁的基础上合并了 WRITE（含 inline）、READ、FADD 的 golden 生成，以及支持 2-WQEBB FAA 的 ACK 条件；统一了 `gpu_queue_api.h` 的响应布局。该统一补丁已通过应用与 `BETA_UDMA_SO` 编译，但仍需目标机最终联调确认。
