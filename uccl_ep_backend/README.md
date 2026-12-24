# UCCL-EP UBGDA backend adapter + MoE dispatch/combine probe

本目录是 `feat/uccl-ep-adapter` 分支新增的 **UCCL-EP backend 适配层**与最小 **MoE dispatch/combine 验收程序**。

目标：先用已验证的 UBGDA 原语（`put`/`signal_add`/`quiet`/`wait_signal` 代码路径）在目标机上跑通一个真实 MoE 数据流；适配层保持 UCCL-EP low-latency 数据面的两个核心设备调用语义：

- `put_nbi_warp`：远端 payload 写（相对本地/远端注册窗口的 offset + 长度）；
- `atomic_nonfetch_add`：远端计数更新（UAA/`signal_add` 8B FADD）。

> 当前定位是 **设备适配层 + 独立双机 MoE 探针**，不是已经完成的 `uccl.ep.Buffer` Python 全量集成。目标机仍需完成 MACA/cucc 编译和双机运行；本仓库不把离线验证当硬件通过。

## 为什么拆成两条 GPU 队列

已实机通过的 `put` 是 1 WQEBB，`signal_add`（FAA）是 2 WQEBB；两者混在同一条队列上需要额外验证 WQEBB 对齐/混合完成记账。适配层采用保守但清晰的设计：

| 队列 | 用途 | 特点 |
|---|---|---|
| `put_q` | payload WRITE | 每请求 1 WQEBB，SQ/CQ 独立 |
| `faa_q` | 远端计数 FADD/FAA | 每请求 2 WQEBB，`pi` 始终偶数，复用已验证完成路径 |

`put_nbi_warp` 只把 WRITE 放进 `put_q`；`atomic_nonfetch_add`/`signal_add_one` 在提交 FAA 前先 `quiet`/drain `put_q`，保证 **payload 完成后再发布远端计数**。这样不依赖未在目标机验证过的 WRITE→FAA 队列内重排行为。

其他实现约束：

- 设备端每队列一个原子自旋锁，串行化 WQE 构造、PI 推进和门铃写；这是首轮正确性优先，后续可扩展多队列/多 producer。
- CQE drain 保留 `feat/flush-modified` 的 settle-spin workaround（每个新 CQE 槽位首读前约 100us，目标机已验证正确性但性能代价明显，后续应改用平台缓存失效机制并复验）。
- `wait_signal32/64` 提供带 `__threadfence_system()` acquire fence 的有界轮询；FAA 的本地旧值结果写到窗口内 `scratch_offset` 保留区。
- `put_tail_add` 的融合写+原子路径仍受固件能力位限制（`BLOCKED_ATOMIC_ADD_CAP`）；本 MoE 路径使用已 PASS 的 **put + signal_add** 组合实现等价“写 payload 再发布计数”，不伪造 `put_tail_add` 直接路径。

## 文件结构

```text
uccl_ep_backend/
  include/
    ubgda_ep_codec.h            验证过的 WQE/FAA/CQE codec（原样复用 + op_status）
    ubgda_moe_layout.h           host/device 共享布局、确定路由和消息 pattern
    ubgda_uccl_ep_device.h       host/device handle ABI（put_q/faa_q）
    ubgda_uccl_ep_device.cuh     设备端 put/signal/quiet/wait_signal 实现
    uccl_ep_ubgda_adapter.cuh    UCCL-EP low-latency 设备调用 shim
    ubgda_moe_backend_api.h      host backend 动态库 API
  src/ubgda_moe_backend.cu       GPU MoE phase kernel + host backend
  moe_uccl_ep_probe.c            双机 sender/receiver 探针
  tests/test_layout.c            CPU 布局/路由/容量负向测试
  Makefile / build.sh            与 integration 分支一致的构建入口
```

## 构建

在已按 `integration/` 初始化的目标机仓库根执行（需要已应用的统一 provider/driver patch，和 `integration/verify` 相同的前置条件）：

```bash
bash uccl_ep_backend/build.sh test     # CPU 布局测试 + 负向用例
bash uccl_ep_backend/build.sh host     # 编译 moe_uccl_ep_probe
bash uccl_ep_backend/build.sh backend  # 编译 libubgda_moe_backend.so（需要 MACA/cucc）
```

若 `UMDK_Metax` 子模块不叫默认路径，设置 `UMDK_ROOT=/path/to/UMDK_Metax`。`GPUP_BACKEND` 默认是当前目录的 `./libubgda_moe_backend.so`。

## 目标机 MoE 验证

先跑 `create` 预检，再跑 `run`。两端环境变量必须一致；发送端多传 `--server <RECEIVER_IP>`。下面以 2 节点、单 GPU/节点、小尺寸烟雾配置为例：

```bash
# 两端共同环境变量（receiver 和 sender 都设置）
export GPUQ_EXPERIMENTAL=1
export GPUQ_DEPTH=1024
export GPUP_MOE_WINDOW=4096
export GPUP_MOE_TOKENS=8
export GPUP_MOE_TOPK=2
export GPUP_MOE_EXPERTS=4
export GPUP_MOE_HIDDEN_BYTES=64
export GPUP_MOE_MAX_TOKENS_PER_EXPERT=4
export GPUP_MOE_PHASE=dispatch
# 运行 run 前还要 export GPUP_ENABLE_MMIO=1

# receiver 节点（无 --server）
./uccl_ep_backend/moe_uccl_ep_probe create write_bw -b -d <DEV> --eid_idx <EID> -p 0 -s 1024

# sender 节点（加 --server）
./uccl_ep_backend/moe_uccl_ep_probe create write_bw -b -d <DEV> --eid_idx <EID> -p 0 -s 1024 --server <RECEIVER_IP>

# 两端都 export GPUP_ENABLE_MMIO=1 后，分别执行 run（receiver 先启动）
# receiver:
./uccl_ep_backend/moe_uccl_ep_probe run write_bw -b -d <DEV> --eid_idx <EID> -p 0 -s 1024
# sender:
./uccl_ep_backend/moe_uccl_ep_probe run write_bw -b -d <DEV> --eid_idx <EID> -p 0 -s 1024 --server <RECEIVER_IP>

# combine 对数验证：两端改 GPUP_MOE_PHASE=combine（topk/experts 由程序自动设为 1）
```

> `-s 1024` 是 perftest 参数占位；探针会用 `GPUP_MOE_WINDOW` 覆盖实际窗口大小。若目标机 perftest 对 size 上限有额外检查，按报错调整窗口配置。

期望标记：

- 预检：`PASS_UBGDA_MOE_CREATE`
- dispatch：`PASS_UBGDA_MOE_DISPATCH`
- combine：`PASS_UBGDA_MOE_COMBINE`

dispatch 场景做的事：

1. sender GPU kernel 在本地 VRAM payload 窗口生成 `tokens × topk` 条消息（16B 头 + hidden 数据 + padding）；
2. 通过 `put_q` 把每条消息写到 receiver 的 expert 槽位数组；
3. `signal_add_one` 先 drain `put_q`，再通过 `faa_q` 对每个 expert 的 64 位计数器做 FAA；
4. receiver 在 host 侧轮询计数器直到期望值，随后逐字节校验整个窗口（含 counters、槽位、前后 guard，未写区域必须保持哨兵值）。

`combine` 场景按 token 槽位写回并递增一个总计数，使用同一条适配路径。逻辑上的双向 MoE 通过两次交换 sender/receiver 角色来覆盖。

## 与 UCCL-EP 的接入方式

设备端 shim 在 `include/uccl_ep_ubgda_adapter.cuh`，函数签名对齐 `ep/include/uccl_transfer_device.cuh` 的 low-latency 路径：

```cpp
namespace uccl_ep_ubgda {
  put_nbi_warp(...);          // -> ubgda_ep_put_one
  atomic_nonfetch_add(...);   // -> ubgda_ep_signal_add_one (先 drain put_q)
  quiet(...);                 // -> ubgda_ep_quiet
}
```

接入步骤（尚未在本分支改动 UCCL-EP 主仓代码）：

1. 在 UCCL-EP `ep` 编译中加 `-DUCCL_EP_UBGDA_BACKEND`，在 `internode_ll.cu`/`internode_ll_dedup.cu` 的 low-latency 路径将 `uccl::put_nbi_warp`、`uccl::atomic_nonfetch_add` 路由到上面的 shim（或直接把 `uccl_transfer_device.cuh` 的这两个函数分派到 shim）。
2. 在 host 侧 `uccl_ep.cc::Buffer` 中替换 `d2h_channel_addrs` 的构造：按远端 rank 创建 UBGDA 队列/注册 `rdma_buffer_ptr` 窗口，交换远端 UBVA/segment/token 元数据，生成与 `uccl_ep_handle` 对应的设备指针数组；UCCL kernel 传入的 `req_lptr`/`req_rptr` 已经是相对 `rdma_buffer_ptr` 的偏移，正好作为本适配层的窗口 offset。
3. 选择 handle 的约定：当前 shim 用 `dst_rank % num_handles`；host 必须按 rank 索引填充数组。若现有 `d2h_channel_addrs` 是每 proxy 多 channel 布局，需要在 host 生成 UBGDA 专用数组时重排为“每远端 rank 一个 handle”。
4. 本阶段仅覆盖 low-latency dispatch/combine 的 `put + signal` 数据面。`quiet/sync_with_same_gpu_idx` 的旧 D2H proxy 控制命令未混入 UBGDA 队列；normal/dedup 路径与完整 Python `Buffer` 接入下一步完成，接入前不要宣称整个 UCCL-EP 已切换后端。

## 已做验证与边界

**已在本机/开发服务器完成：**

- `test_layout`：`PASS_UBGDA_MOE_LAYOUT`（布局、路由、容量负向、pattern）；
- `test_adapter_sim`：`PASS_UBGDA_EP_ADAPTER_SIM`（host 模拟 CQE，验证双队列提交、payload→FAA 顺序 drain、2-WQEBB FAA 完成记账、越界拒绝）；
- `moe_uccl_ep_probe`：host 对象编译/链接通过（使用 UMDK snapshot 头与 perftest 源）；
- 设备头 `ubgda_uccl_ep_device.cuh` + `uccl_ep_ubgda_adapter.cuh`：g++ stub 语法检查通过；
- 代码复用核对：WQE/FAA/CQE codec 与已通过验证的 `signal_add` 版本一致，仅增加 `op_status` 字段和适配层调度逻辑。

**尚未完成、必须目标机确认：**

- `cucc` 编译 `ubgda_moe_backend.cu` 并生成 `libubgda_moe_backend.so`；
- 目标机双机 `create` / `run` dispatch / `run` combine；
- 大 payload（>1KB、多 KB hidden）和队列绕回/满队列压力；
- 多 rank、多 producer 并发、真实 UCCL-EP `Buffer` 集成与性能对比；
- settle-spin 性能代价评估与替代缓存一致性机制。

任何 `PASS_UBGDA_MOE_*` 结论只来自目标机实际返回码、日志和数据逐字节比对，不能用本 README 代替运行记录。
