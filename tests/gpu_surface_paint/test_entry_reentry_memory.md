# 大模型退出后重入涂抹的内存准入回归

对应问题：大模型完成涂抹、退出后，再次点击入口被 `This model exceeds the current memory limits for painting. Your painting is retained` 拒绝。用户反馈来自旧版本、NVIDIA 独显和较小内存机器；没有该机器日志。因此本测试记录当前代码中可确定复现的预算误判与重入约束，不将它等同于已经复现测试同事的完整界面故障。

## 复现思路

源 annotation 的遍历节点数量是解码工作上界，不能当作折叠后的 canonical Store/Page 大小。测试用一个深度 5、1,365 个源节点的非最简同色四叉树，实际生产 decoder 将其精确折叠为一个 canonical 节点。用较小输入和精准预算重现误拒，避免为复现预算问题分配巨型模型。

先在保留旧预算行为的代码上运行同一测试源码：只无行为提取 publication policy helper、补充真实保留根数量报告，旧 preparation 仍将源节点数计入下游预算。修复后保持测试源码不变，改为解码前授予有限额度、解码后按实际 canonical 根/节点数量再次准入。红绿结果由 runner 产物记录，本文不预写通过结论。

## 11 个场景

| 场景 | 验证内容 |
| --- | --- |
| 非最简输入精确折叠 | 真实 decoder：1,365 源节点变为一个 canonical 根；原输入不变，新 Store 无 Undo/Redo 历史；释放后 ledger 回到起点。 |
| 精准 GPU 预算 | GPU headroom 恰好容纳折叠后结果，解码前不应因源节点数量误拒；真实 decode 和 publication 后验都必须通过。实际异步 worker 还须成功转移精确 owner、保持 revision 和空历史，销毁后 ledger 回到起点。 |
| 有限且紧张的 host 预算 | 剩余 host 空间只包含真实下游需求、输入副本和 8 MiB 解码额度；仍有有限 quota，真实解码不超额。 |
| 实际 worker 后验 GPU 不足 | 深度 4、多色、341 个真实保留节点；GPU 比实际 publication 需求少一字节。实际异步 worker 应完成解码后拒绝，并释放候选、保留输入。 |
| 实际结果的 host/GPU 边界 | 真实多色 decoder 结果传入 policy；精确剩余预算通过，host 或 GPU 各少一字节都拒绝，已拥有 ledger 字节只计一次。 |
| 已知零 GPU headroom | 实际异步入口在取得单 worker 槽位后、复制输入前拒绝，未解码，没有完成根数量和私有分配峰值；允许构造必要控制元数据，销毁后账本回到起点。 |
| 低 RAM、溢出与 CPU fallback | 注入低可用内存时解码前拒绝；饱和算术溢出不能放行；大模型不能借 fallback 无界展开，小模型准入保留。 |
| 有限 quota 失败的原子性 | 旧 Store 先建立真实 Redo 分支，再用一字节 quota 导入新值；失败后旧 identity、revision、共享 hierarchy owner、Undo/Redo、输入和 ledger 均不变。 |
| durable Store 重入 | 已 Published 的 Store 仅获 64 KiB 控制元数据额度、零 GPU 导入 headroom，保留同一共享 hierarchy owner，不重建 projection，不改 annotation；临时元数据销毁后账本回到起点。 |
| durable Page 重入 | 复用与已有 published-consumer 测试共用的真实 Page fixture，在同样压力下恢复精确 Page owner/receipt/history，不产生新解码或 compatibility obligation。 |
| 32 次入口/释放循环 | 真实解码、Page projection 和 seed；每轮销毁全部 owner，ledger 必须精确回到初始值，不制造 Undo 历史。 |

## 测量与自动化

CTest 名称 `gpu_paint_entry_reentry_memory`；独立构建目标 `gpu_paint_entry_reentry_memory_tests`。完整 `gpu_paint_regression_tests` 自动包含该目标，`run_regression.ps1` 自动发现并归档其 `--metrics` 输出，无需维护另一份测试名单。

```powershell
powershell -ExecutionPolicy Bypass -File tests/gpu_surface_paint/run_regression.ps1 `
  -BuildDirectory out/vscode-win-release/build -Configuration Release `
  -TestRegex '^gpu_paint_entry_reentry_memory$' `
  -OutputDirectory out/gpu-paint-entry-reentry-memory/focused
```

参数名以 [runner](run_regression.ps1) 当前声明为准；完整回归应取消 `-TestRegex`。新问题验收要求完整已注册用例全部通过，不能只运行新增用例。

每个场景使用 `steady_clock` 记录包含采样开销的耗时，采集 CPU 进程 Working Set/Private Usage 和进程生命周期 Working Set 峰值。额外的 `paint_host_accounted_bytes`/`paint_host_peak_accounted_bytes` 记录实际生产 allocator ledger 的已有字节；`queue_*` 字段保持原队列语义，不复用来表示 host 内存。没有 host 采样的旧测试场景该新增字段为 `null`。

进程内存采样可能遗漏采样点之间的峰值；系统生命周期峰值不能解释成单场景峰值。policy 的模拟 headroom 是注入的决策条件，不是实际分配量。实际 worker 的后验 GPU 场景注入 GPU headroom，host 部分仍读取本机系统遥测；低 RAM 与精准 host 场景只注入纯 policy。

## 验收边界

这些场景实际运行 production decoder、异步入口、registry、Store/Page owner 和分配 ledger；不启动 wx GUI，不导入测试同事的巨型 STL，不执行 OpenGL，不测 GPU VRAM。durable 场景只授予有限控制元数据额度，验证权威恢复可以复用已有 owner；不能推断同样额度下还能完成后续 GL 显示准备或继续涂抹，这些后续分配仍须通过实时准入。它们不能证明原测试机器所有驱动/内存条件均已修复，也不代表真实界面重入耗时。完整 suite 中已有的真实 GL 用例另行运行。

真实界面验收还应覆盖：大模型涂抹后退出、重新进入；重复多次；Undo/Redo 后退出重入；保存并重开 3MF；机器确实可用内存不足时保留原涂抹并正确拒绝。若旧机仍失败，应采集 `gpu_paint_entry_import` 的阶段、host/GPU 准入和 source/canonical 数量日志区分真实不足与误估。

## 本轮运行记录

2026-10-14 正式修复前，构建成功，11 场景中 8 项通过、3 项捕获旧预算误拒。相同测试源码在修复后 11/11 通过，包含该目标的完整 GPU suite 42/42 通过（含两个真实 GL 用例）。新测试进程墙钟 1,238.946 ms，private commit 峰值 32,804,864 字节；内部场景及 host ledger 指标另列。

报告、源码 SHA、分阶段 allocator 数据与验收边界见 [修复记录](../../doc/bugfixes/paint-large-model-reentry-memory-2026-10-14.md) 和 [完整回归报告](../../out/gpu-paint-reentry-memory-20261014/full-regression/regression-report.json)。这些数据是本轮记录，不是大模型界面性能基线。
