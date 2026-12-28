# GPU Surface Paint Runtime

本目录的生产 GPU 路径为 `HierarchyAuthority`（Page receipt）；`Disabled` 表示未选择 GPU 权威路径。能力不足或工具不支持时保留原 CPU 流程。旧 Shadow、Preview、Commit 阶段及其 rollout/observe 选择入口已移除。

## 生产流程

```text
PainterScope：能力与工具门控，笔画开始前选择 GPU Page 或 CPU
  → PainterBrush / PainterQueue：冻结输入，保留尚待 Page 基线准备的笔画
  → StrokePipeline：验证并冻结 Page 前驱、版本、变换、精度和预算
  → SegmentBuilder / Working：私有分页计算、READY、归档检查点
  → CanonicalPageReceipt / CanonicalStoreValue：终端证据核验、原子发布与 Page 历史
  → PainterIntegration / PainterHistory：显示交接、下一笔、undo/redo
  → Compatibility：在 CPU 消费者边界派生 Store / TriangleSelector / Model annotation
```

生产 GPU 笔画只使用 Page receipt。初始默认模型和导入后的精确 CPU Store 可作为 Page 基线来源；转换 Pending 时保留输入，实际派发仍等待精确 Page 前驱。Page 无法准入时，仅安全的初始/导入基线能在首次 GPU 样本之前选择完整 CPU 操作，并先完成所有分件的 Model/registry/selector 精确同步。已接受的 GPU 笔画失败时保留前驱，禁止中途 Journal 回退或 CPU 重放。

Page undo/redo 当前由 residency 的 canonical owner 持有。任一 live/pending owner 存在历史、当前权威值或 `baseline.page_authority` 时，自动 CPU 准入在任何兼容发布之前拒绝，并保留 owner 和输入；撤销到历史起点仍有 redo，不能据此释放 owner。日志为 `gpu_paint_cpu_admission reason=page_history_requires_gpu_backend`。跨后端历史迁移尚未实现，不能承诺所有 GPU 失败都会自动切换 CPU。

Page 值及其不可变历史是 GPU 笔画的权威。CPU Structural Store 在 Page 提交后可以滞后，需在兼容输出边界重新投影。高度即时颜色和待处理笔画预览仅用于显示。稳定逻辑键、四叉中点细分、精度和 TriangleSelector 兼容语义保持原有契约。

## 模块职责

2026-10-08：Page handoff 从接收起保留项目级发布义务，保存/切片和退出快照等待所有相关 annotation 发布；失败不能退化成“没有待办”。Scene → Painter 交接同步编辑 revision，CPU mirror 仍需独立精确化；普通 Scene compact 接受经完整证明的 Page 来源。实现与人工验收见 [Page 发布义务与重新进入修复](../../../../doc/bugfixes/gpu-paint-page-publication-obligations-2026-10-08.md)。当前仅完成静态核查，尚未编译或运行验证。

### 目录分类（2026-09-28）

按职责划分为以下十类目录，文件名统一去掉 `GpuPaint` 前缀。类名、函数名、宏和模块逻辑保持不变；CMake 与 include 路径同步更新。

| 目录 | 收纳模块 | 职责 |
| --- | --- | --- |
| `Policy/` | `Acceleration`、`PathConfig`、`HierarchyRollout`、`MemoryBudget` | GPU 能力、CPU/GPU 路径选择与资源准入策略 |
| `Geometry/` | `Domain`、`DomainBuilder`、`SparseDomain`、`SparseFixedPoint`、`SparseCoverage`、`SparsePipeline` | 共用网格拓扑、Domain、数值精度、覆盖判断与几何准备 |
| `Operations/` | `HeightRange`、`RegionEdit`、`FillComponents` | 高度范围、区域修改、填充和缝隙填充的操作算法 |
| `Working/` | `StrokePipeline`、`PersistentHierarchySegmentBuilder`、`PersistentHierarchyWorking`、`PersistentHierarchyWorkingRuntime`、`PersistentHierarchyWorkingBridge`、`AppendRebase`、`DirtyAppend`、`HeightRootCompletion`、`WorkingArchiveCheckpoint.ipp` | 笔画执行、GPU 输入、私有工作集、计算推进与临时资源 |
| `Archive/` | `WorkingPageArchive`、`WorkingPageCache`、`CanonicalPageSource`、`CanonicalPageTraversal` | 分页结果保存、编码、按需供给与缓存 |
| `Authority/` | `CanonicalPageReceipt`、`CanonicalStoreValue`、`AuthorityBaseline`、`AuthorityBaselinePolicy`、`SparseHierarchyStoreBridge`、`SparseHierarchySeed`、`AuthorityProjectRegistry`、`AuthorityCommitDiagnostics` | 基线、提交资格核验、正式版本、逻辑状态与历史 |
| `Compatibility/` | `CompatibilityVolumeScope`、`HierarchyCompatibilityBridge`、`HierarchyCompatibilityTopology`、`CompatibilityProjectCoordinator`、`PainterCompatibility`、`PainterPagePreparation`、`PagePreparationPolicy` | 兼容数据转换与发布、拓扑准备、转换任务交接及旧消费者屏障 |
| `Rendering/` | `MeshResources`、`PagedStoreResidency`、`LegacyCompactDisplay`、`PersistentHierarchyImage`、`PersistentHierarchyRuntime`、`PersistentHierarchyBridge`、`SceneOverlayRenderer`、`PendingPreviewBounds`、`PendingPreviewCandidates` | 网格与层级显示资源、派生驻留、叠加绘制及待提交笔画预览 |
| `Integration/` | `PainterIntegration`、`PainterScope`、`PainterBrush`、`PainterQueue`、`PainterFill`、`PainterRegion`、`PainterHistory`、`GizmoBridge`、`StrokeQueue`、`ProgressSchedule`、`ProgressWakeup`、`AuthorityReloadImport`、`AuthorityRuntimeRestore` | Gizmo 交互、队列和流程调度、进入退出、导入恢复与应用层提交/撤销 |
| `Diagnostics/` | `MemoryDiagnostics`、`MemorySnapshot.ipp`、`BufferLifetimes.ipp` | 内存观测、资源生命周期与诊断统计 |

表中模块包含其现有的 `.cpp` / `.hpp` 文件；`.ipp` 仍由原实现包含，不单独编译。`CanonicalStoreValue` 管理 Page 权威与历史，`SparseHierarchyStoreBridge` 管理精确 CPU Store 投影，因此归入 Authority。`WorkingArchiveCheckpoint.ipp` 直接操作 WorkingRuntime 内部状态，随所属实现归入 Working；`AuthorityCommitDiagnostics` 含实际提交决策逻辑，保留在 Authority。`depreciated/` 继续存放不参加构建的历史实现。上述目录表示当前活动模块；2026-09-29 已继续归档无生产者的旧 CommitCoordinator/RootOverlay。

| 模块 | 职责 |
| --- | --- |
| `Integration/PainterIntegration.cpp` | Gizmo 集成、资源准备、渲染及最终提交调度 |
| `Integration/PainterScope.cpp` | 在笔画开始前选择完整 CPU 或 Authority 路径 |
| `Integration/PainterBrush.cpp` / `Integration/PainterQueue.cpp` | 笔刷、高度输入与混合笔画队列 |
| `Integration/PainterRegion.cpp` | 区域意图与首次 GPU 样本前的安全 CPU 准入、私有计算和 Model 发布 |
| `Integration/PainterHistory.cpp` / `Compatibility/PainterCompatibility.cpp` | Undo/Redo、重进恢复和兼容输出 |
| `Rendering/MeshResources.cpp/.hpp` | 持久网格资源、上传、绘制及缓存；原 Phase0 文件 |
| `Authority/AuthorityBaseline.cpp` / `Authority/AuthorityBaselinePolicy.hpp` | 精确初始化与不可变 Store 租用，不重放 CPU 对照笔画 |
| `Policy/PathConfig.*` / `Policy/HierarchyRollout.*` | 共用 Disabled / HierarchyAuthority 枚举；路径契约版本 4 |
| `Geometry/SparsePipeline.*` | 共用 CPU 拓扑准备和笔画几何规范化 |
| `Geometry/SparseFixedPoint.*` / `Geometry/SparseCoverage.*` | 工作 shader 共用的数值、精度及采样参数契约 |
| `Working/PersistentHierarchy*` / `Authority/CanonicalPageReceipt.*` / `Rendering/PersistentHierarchy*` | Page 工作集、终端收据核验和 READY 显示 |
| `Policy/MemoryBudget` / `Archive/WorkingPageArchive` / `Archive/WorkingPageCache` | 动态预算、分页驻留、归档和检查点 |
| `Authority/AuthorityProjectRegistry.*` / `Integration/AuthorityReloadImport.*` / `Integration/AuthorityRuntimeRestore.*` / `Compatibility/HierarchyCompatibility*` | 项目生命周期内的 CPU 权威与派生兼容数据 |

## 着色器与所有权

`resources/shaders/140/surface_paint/` 保留：

- `gpu_surface_paint_persistent_hierarchy_work.cs`：工作集计算、分类、细分、改色、Page 脏位图及核验（Working ABI 15，无过程 Journal）。
- `gpu_surface_paint_persistent_hierarchy_publish.cs`：规范层级图的显示发布及核验。
- `gpu_paint_source_body.vs/.fs`：indexed source body 显示与高度白线，已统一移入本目录；GLSL 声明仍为 150，加载仍要求 OpenGL 3.2。

旧独立 facet-state、sparse-allocate/classify/coverage/state-write shader 及加载器已删除。取消笔画丢弃私有工作集并使临时预览失效，不再通过旧显式 Journal 的 shader 回写状态。

GL 资源操作仍要求 GUI 渲染线程及当前上下文。CPU 核心不依赖 GUI 或 GL。GPU 能力门控保持原 OpenGL 等硬条件，本轮未增加原生 macOS GPU 后端。

Store 发布后禁止 CPU 重放该笔。显示或兼容输出失败仍保留权威值，并维持保存、切片所需的精确输出约束。CPU 几何、Store 核验、历史及兼容导出均为生产依赖，不能仅凭 CPU/reference 命名删除。

`CREALITY_PAINT_FULL_STORE_VERIFY` 在 CPU Store 中用于完整身份核验，旧环境变量名 `CREALITY_PAINT_FULL_JOURNAL_VERIFY` 仅作兼容别名；GUI 的 W1 笔画重放和候选树比较已删除。旧 GPU Journal 提交、块事务、后台回放和分配入口已退役；CPU 核心自己的历史/逻辑增量契约仍保留。完整显示镜像仍可能超过真实预算。

本轮只做源码与差异检查，未构建、未运行测试、未启动程序；不能据此认定此前“涂抹已暂停”已实测修复。

CPU 涂抹主存由 `libslic3r/SurfacePaint/SurfacePaintHostMemory` 独立记账，在笔画、分页检查点及后台提交准备边界按实际占用和可用主存动态刷新；`MemoryBudget` 负责 GPU 驻留快照，两者不能混读。最新大模型首笔暂停的日志分析与主存策略见 [动态主存预算说明](../../../../doc/bugfixes/gpu-paint-dynamic-host-ledger-budget.md)。该修改尚未构建或运行验证。


## 高度提交优化的当前路径

高度提交现接入不可变 Store 核验收据、冻结输入后的按根提前整理、GPU 完成数据合包，以及独立于整帧绘制的 GUI/GL 定时推进。`CanonicalPageSource` 从规范 CPU Store 按块编码页；`PagedStoreResidency` 负责显示、重入和下一笔基线的派生驻留，结构 Store 的显示恢复不再要求先建立完整细分页镜像。

已核验的提交 READY 保留到安全交接；跨驻留对象复用的颜色/深度缓存必须匹配真实 Store 版本和完整身份。高度即时预览不能成为提交权威，冷视角、单根准入和真实内存/驱动限制仍需考虑。实现与手工验证观察项见[核验收据与分页提交说明](../../../../doc/bugfixes/gpu-paint-height-commit-receipts-and-paged-store.md)。本轮仍未构建或运行验证。

## 绘制退出与后续操作（2026-09-28）

退出等待统一用于涂色、支撑、Z 缝和绒毛绘制：切片单盘/全部切片、预览、装配及工具栏切换均先经过当前绘制工具的转换钩子；有未完成工作时显示转换窗口，精确数据发布后关闭原工具并自动续接原操作。页面在转换期间保持原画布，失败时不执行后续动作。入口与手动验收见 [绘制退出与后续操作](../../../../doc/bugfixes/gpu-paint-exit-actions-conversion-2026-09-28.md)；本次仅静态检查，未编译或运行验证。

## CPU/GPU shader separation

CPU 绘制保留 `resources/shaders/140/mm_gouraud.*` 与 `mm_contour.fs`；GPU 绘制使用 `surface_paint/gpu_paint_gouraud.*`，程序名为 `gpu_paint_gouraud`。GPU 主链中的 TriangleSelector 用于精确兼容数据和 CPU 消费者交接，不能把显示缓存当作 Page 权威。CPU shader 与 GPU shader 的绑定和能力门控分别保留。

## Journal 后端退役（2026-09-28）

`PersistentHierarchyJournal.*`、`PersistentHierarchyJournalBlockStore.*`、`PainterCommit.cpp`、`LegacyJournalMemory.ipp`、`ReadbackValidation.hpp` 及旧实现片段已移至 `depreciated/`，生产和测试 CMake 均不编译这些文件。`PainterJournalHistory.ipp`、`StrokeJournalResources.ipp` 分别保存旧历史恢复与预览资源实现；现有 Page 历史导航、身份核验、CPU 重载及后台取消仍保留。WorkingRuntime 不再拥有 Journal 事务、记录块、HostJournalRecords 或 PrivateNextStoreWorker。

CPU 回退的 Model 发布失败时恢复目标 selector/annotation/inherited baseline 并保留队列输入；Model 成功后的显示镜像失败只触发资源重建，不允许重放笔画。目标旧 residency 仅在精确 CPU 发布成功后退休，且必须通过前述无 Page 历史保护。详细失败边界及手动检查见下文链接。

后续清理已将 Working ABI 升至 13：work shader 的 JournalRecord、JournalBuffer、JournalControlBuffer、索引/写入/压缩/校验分支及对应 uniform 已删除。C++ 同步移除记录占位、控制头、容量重试和诊断；完成回执只读层级头与 WorkingControl。绑定 9/10、模式 8 留空，其余编号保持，绑定 13 仍是 Page 脏位图（补丁派发时临时绑定历史补丁数据）。C++ 与运行目录中的 shader 必须配套更新；项目保存格式未变。

Working ABI 14 为增量 Brush 的有序批次增加显式 WORK 暂停状态，每批最多 32 个原始 descriptor。临时 frontier 从 64 扩为 96 字节；同一容量下两个队列的请求字节数增加 50%，准入和分配都按实际结构大小计费，原 scratch/residency 预算继续限制实际容量。主机与 work shader 必须配套更新；Page/Sparse 持久化格式保持。精确比较、预算恢复及实际锥体重放见 [锥体抬笔回归](../../../../tests/gpu_surface_paint/test_cone_penup_scratch_recovery.md)。

当前 Working ABI 为 15。精确 RegionCells 将同一 source facet 的地址按归一化 depth-16 Morton 区间排序，每个 span 最多 4096 cells；每个 descriptor 保留一个不可拆分的 span。48B root 的 `cx=2..4096` 表示 head 长度，`cx=0` 保留 singleton／member 语义，`cx=1` 非法，`bz` 继续保存每个 cell 的目标颜色。CPU 验证完整 span 的范围、facet、顺序、无重复和前缀互斥；shader 用区间二分进行精确 FULL／PARTIAL／OUTSIDE 查询，不用每个选中 cell 建立一个 descriptor。不同颜色、未选中间隙和断开的同色岛保持原语义。

每个 root 仍对应一个 dense history arena slot，只有 span head 链入 source facet 历史并参与 pinning／frontier；member 的 segment／next 为 INVALID，checkpoint rebase 保留该标记。Region 可复用已核验 READY 的 incremental history start，FULL_REPLAY 与 WORK continuation 保持原有语义。全部 span 仍发布为一笔 Page transaction／一次 Undo，不转入 CPU 编辑，也不改变 Page／Sparse 持久化格式、48B root、96B frontier、4M roots 上限或现有 scratch／residency 预算。该优化仍保留每个精确 cell 的 root 与 dense arena 记录；具体工作量和内存门禁见 [自动回归说明](../../../../tests/gpu_surface_paint/README.md)。本轮结果以完整 runner 的报告为准。

Page 脏位图、11/12 绑定的笔画输入历史链、CPU 核心的逻辑历史和 Page Undo/Redo 继续保留。清理前过程记录已经关闭，因此本次主要减少维护干扰，仅删除少量占位资源，不宣称降低大模型内存峰值。接口边界见 [Working shader 的 Journal 清理](../../../../doc/bugfixes/gpu-paint-working-shader-journal-removal-2026-09-28.md)。

详细说明及手动验收见 [Journal 后端退役](../../../../doc/bugfixes/gpu-paint-journal-backend-retirement-2026-09-28.md)。本轮不自动构建、运行测试或启动应用；静态检查不替代手动编译和 GPU 验证。

## 重进准入与显示缓存内存（2026-09-28）

共享 Page 已提交前驱下的新笔画，允许在尚无当前笔画结果时缩小空 COW/frontier 预留；不可变前驱、READY 种子及预算核算保持。权威 Page 提交不主动生成 CPU 树，兼容消费者通过 `require_cpu_*` 按需请求。CPU 显示按各颜色有效叶子分配，上传后释放主存数组；完整 Page compact 显示接管后释放旧 VBO。

上一轮日志 `pid=34796` 的暂停定位、256 个颜色槽造成的约 22.4 GiB 索引预留计算及手动复测步骤见 [重进暂停与旧显示缓存内存](../../../../doc/bugfixes/gpu-paint-reentry-startup-and-legacy-memory-2026-09-28.md)。

## 重进高度显示与分批上传（2026-09-28 后续）

用户最新日志 `pid=26956` 的 15 笔均提交成功，CPU 树投影按需延后，旧显示释放已执行；重进 private commit 仍从约 9–10 GB 增至 18–19 GB，后续追加的一次重进为 11.9→22.8 GB，但未再出现上轮约 47–50 GB 的量级。重进还原超过一亿个 CPU selector 节点，并展开约 3.9 GB 的旧显示暂存；追加记录达到 1.44 亿节点、5.3 GB 暂存。两轮工作量不同，不能据此给出同负载节省比例。

本次让 indexed body 支持高度白线，避免悬浮关闭 compact 显示；Page 原生高度绘制先建立本体深度；高度帧缓存按实际单分件 painter 范围隔离，避免辅助 scene volume 误使其失效。CPU 旧显示按颜色分批上传，顶点/索引暂存请求约束为 16+1 MiB；Triangle 标志位打包后布局从 40 B 减为 36 B，保留完整材质字段和原序列化格式。精确 CPU selector、GPU VBO 和 Page 历史仍有必要占用。

证据、具体边界和手动观察项见 [重进高度显示与内存峰值](../../../../doc/bugfixes/gpu-paint-reentry-height-render-and-staging-2026-09-28.md)。新增回归源码未执行，本次仍不自动构建或运行；上述新修改的实际帧耗时和内存峰值待用户复测。

## 大型 3MF 的擦除所有（2026-09-28）

单分件 MMU 的 Page 权威清空现在通过 `UniformReset` receipt 发布空状态，旧 Page 留在 Undo 历史中；不先转换将被清掉的旧绘制。清空后显示、下一笔与 CPU 消费者均使用新版本。多分件及未接入该队列的工具保留原事务路径。保留绘制时的 inherited 兼容转换改成有界面片批处理，并使用已有 streamed v5 计划；退出协调器独占 terminal 任务处理，避免失败被显示轮询吞掉后反复启动。实现边界、日志和待复测项见 [大型 3MF 擦除所有](../../../../doc/bugfixes/gpu-paint-clear-all-page-reset-2026-09-28.md)。本轮未编译或运行。

## 退出转换的并行批处理与验证复用（2026-09-28）

成功退出日志中约 37.6 秒等待有约 26.9 秒用于 streamed v5 计划。该入口现以最多 4 个局部 TBB 批次并行执行原有参考证明，再按原顺序合并；并发批次合计受原 256 MiB 工作区和已准入预算限制。预算不足或大单根先释放所有并发数组，再退回原串行额度；计划、哈希和精度契约保持。

精确共享快照通过元数据及完整不可变块区间匹配复用身份核验，普通 Page 投影进一步复用类型化 SnapshotReceipt 的整体校验和逻辑哈希。Inherited 合成的新值保留完整校验。新增并行宽度、并发工作区额度和证明复用日志；实现与手动验收见 [退出转换优化](../../../../doc/bugfixes/gpu-paint-close-conversion-parallel-2026-09-28.md)。本轮仅静态检查和补充测试源码，尚未构建或运行，实际提速待复测。

## CPU 核心 Journal 与旧提交协调器归档（2026-09-29）

已确认旧 `CommitCoordinator` 的提交、撤销、重做和重建均没有活动调用；Gizmo 只保留了清理空实例的代码。仅由它使用的 `RootOverlay`、Store snapshot publisher 及 `SurfacePaintStore::apply_journal` 一并退出活动链路。5 个核心 Journal 文件和 4 个旧 GUI 文件已归档至 `depreciated/`，两份 `sources.cmake` 同步移除；活动 include、空成员/失效调用与零值 Journal 内存诊断已清理。CPU 结构事务、兼容转换和 Page 历史仍保留。

本次用户测试日志 `pid=36812` 显示 7 次退出转换完成，四批并行及精确快照复用生效；Page 清空约 0.182 秒并跳过旧绘制转换。较大普通退出为 35.0 秒（1517 批），带色 3MF 的 inherited 合成仍使一次退出达到 156.9 秒，其中合成约 128.9 秒。与旧日志数据量不同，不能直接给出同负载加速倍数。详细引用、归档名单和验证边界见 [核心 Journal 归档与日志分析](../../../../doc/bugfixes/gpu-paint-core-journal-retirement-2026-09-29.md)。本轮归档仅静态检查，未自动构建或运行测试。

## 停笔提前准备与退出复用（2026-09-29）

`PainterPagePreparation` 在每次成功提交且队列排空/历史切换后的停笔间隙，提前生成当前 Page 的私有精确 Store 与兼容候选；退出复用 Ready 或继续等待同一个 Running 任务，Model 发布仍由原 close 屏障完成。完整身份包含历史位置和不可变 Page owner，Undo/Redo 后重新准备，不能仅凭版本号命中。

全局限一份任务/候选，按投影与计划两个顺序阶段的峰值准入，去除工作区重复计费；仍受 4 GiB、物理内存扣系统及独立 1 GiB 交互预留、主存账本三重限制。临时准入不足只保留轻量请求，按 1/2/4/5 秒退避重查，等待期间也校验完整 Undo/Redo 身份；已启动失败不自动循环重建。Ready 不按时间过期，当前绘制值有效且内存充足时持续保留；新输入、历史改变、生命周期失效和内存压力仍会取消。当前覆盖启用 streamed、无 Inherited 合成且已有共享拓扑的 Page；其他情况保持原退出流程。实现与手工验收见 [停笔提前准备说明](../../../../doc/bugfixes/gpu-paint-idle-page-preparation-2026-09-29.md)、[准入优化与重入内存持有关系](../../../../doc/bugfixes/gpu-paint-page-preparation-admission-2026-09-29.md)。停笔复用已有用户实测；本轮准入/重试改动未构建或运行验证。


## Page 查询故障恢复与低内存退出（2026-09-29 后续）

`pid=30876` 的第二笔重入拖曳已成功提交 Page，但随后的 GPU 层级查询失败，旧 CPU selector 又上传约 3.78 GiB 显示几何，之后才进入后台内存等待。本轮最终 CPU 回退必须证明 selector/Store 与当前 Page 完整身份一致；否则改走独立的受验证 Page compact 显示恢复。临时主体不作为完整颜色结果，不封存为精确帧、不确认待提交笔画；Page/Undo/Redo 权威保留。可选的小容量异步查询诊断用于定位原故障，不放宽查询校验。

强制退出先检查 Page→Store 节点负载的必要内存下界。明显不足时只尝试一次释放冗余显示几何，给驱动最多约 2 秒释放窗口，再明确报告内存不足，避免启动注定被拒绝的大转换；已运行的匹配任务仍接续，Ready 仍复用。投影失败现在区分内存、取消、页读取/代际、语义及 Store 校验。

空闲准入探测只计算本地候选额度，不刷新共享 host ledger；实际尝试启动时才在 `page_prepare_launch` 刷新一次并重查。单任务/候选、阶段预算、1/2/4/5 秒退避以及历史身份检查保留。本轮不延迟 CPU selector 的重入展开，因此约 4.76 GiB 的两大数组容量并未消除，也不能承诺任务管理器立即释放全部内存。详见 [故障、内存和手工回归说明](../../../../doc/bugfixes/gpu-paint-page-lookup-recovery-and-close-memory-2026-09-29.md)。未自动构建、运行测试或启动应用。


## P1 根片段增量预转换（2026-10-09）

停笔预转换新增两层精确根片段缓存：Page 根投影和 streamed v6 兼容输出各受进程总 32 MiB 额度限制；取消整份候选仍可保留已完成片段。完整 CPU 副本被可选准入拒绝时，后台按 64 根、24 MiB scratch 的局部批次推进。拖动相机、滚轮和笔刷输入暂停可选工作；可选兼容构建单 CPU lane，Windows worker 降低优先级。抬笔不添加整树扫描或转换。

Scene-first 退出接收已经 Ready 的精确派生结果，Model 发布保持完整 Scene/annotation/Page 检查。实现、内存限制、日志字段和手工验收范围见 [P1 根片段预转换](../../../../doc/bugfixes/gpu-paint-incremental-preparation-2026-10-09.md)。实际帧耗时、抬笔延迟和大模型重入内存仍需同负载实机复测。


## P1 最终编码片段与 Page 直接退出（2026-10-09 后续）

普通 MMU、无 Inherited 合成的 Page 现在在停笔后直接生成最终 TriangleSplittingData。CanonicalPageReceipt 按 facet 流式读取 Uniform/mixed 根；mixed 根通过独立 v8 编码器证明完整四叉树和原 selector 子树顺序，保存打包结果。退出协调器接收 Ready 候选，未完成时退休可选任务并接管剩余编码，跳过完整 CPUStore 投影和 v5/v7 展开式计划。旧的 32 MiB 输入镜像根缓存不再是该正常路径的主要消费格式。

缓存命中必须证明根描述及传递依赖的不可变 Raw/Cold/Lazy owner，不能仅凭 revision、哈希或节点数。缓存不强持原始 Page；变化根重新编码，取消后已完成根仍可复用。同 receipt 可复用整体 Store identity；新 revision 尚无完整 identity 时，仍需有界解码命中根并按旧格式累计 identity，但不必重读对应冷 Page。最终数组组装、输出证明和 Model 数组复制仍有成本；v8 输出证明和原 annotation token 已合并为一次数据读取，保持两个原哈希域不变。

可选最终编码、缓存元数据、候选输出、发布输出和已准入 Model 输出租约共用进程 512 MiB 池；根缓存另有 256 MiB 子额度，驱逐后仍被消费者持有的片段继续计费。单根 scratch 默认 24 MiB、最多 262144 节点，按实际 vector 容量及增长交叠预留。512 MiB 不代表整个软件的内存上限：规范 Page/冷存储、GPU 显示、原有 Model/Undo 深复制及旧缓存另属已有预算。Inherited 与超大单根保留显式旧消费者路径。当前 source 可选根缓存若阻塞最终消费者，先退休缓存，再最多重试一次并关闭回填；annotation 副本准入也允许一次回收后重试。仍被持有的根继续计费。

停笔准备保留单个可选后台槽、单 CPU lane、输入与相机暂停及 Windows worker 低优先级。普通停笔等待约 1 秒，历史切换约 4 秒；抬笔不新增全树编码。候选绑定不可变 Page、源 annotation timestamp、几何和规范拓扑，发布通过原 close/Scene 屏障。Registry 保留 Page authority 和发布证明，不强留旧 raw 基线；同值重进直接恢复 Page。外部 Undo/Redo 仅接受有界历史内的精确已发布检查点，以及经旧 Store 发布证明的首笔原点，私有预备后按 owner epoch 提交。未知或过期检查点明确拒绝，保留历史。Scene handoff 必须匹配 owner 当前 Page，防止旧显示覆盖刚恢复的历史值。

关键诊断为 gpu_paint_page_final_provider、gpu_paint_page_final_materialization 和 gpu_paint_page_runtime_restore。正常直接路径应看到 full_store_materialized_nodes=0、legacy_plan_materialized_nodes=0；结合 artifact_reused_nodes、identity_nodes、cold_read_bytes、output_capacity_bytes、pressure_retries 与整个 conversion 总耗时评估效果。回归源码为 tests/gpu_surface_paint/test_page_encoded_artifacts.cpp、test_page_final_artifacts.cpp 和 test_page_final_publication.cpp，机器可读结果在 out/gpu-paint-regression/p1-page-final-validation-summary.json。回归不替代同一 846 万面片模型的三笔高度、两笔拖曳、完整退出及重进 GPU 实测。


### 冷读取与发布后场景修正（2026-10-09）

发布后保留 Page 显示 owner 和原 GL 资源，通过生产共用的 PageDisplayLeaseState 将待发布凭证提升为已发布凭证。每帧核对精确 Registry Page 租约、annotation timestamp/token、owner、完整 baseline、几何及 context；发布不会把 Page 显示切换到要求 CPUStore 的租约。Undo/Redo、注解或 owner 变化仍使旧凭证失效。已发布 Page 不再参与退出前的待交接全局门禁，单次绘制完整性检查保留。

最终编码读取窗口从固定 2 块改为优先 64 块（约 20 MiB），根据最大单根物理访问上界、24 MiB scratch 余量和全局 headroom 缩小。受压时读取窗口最多使用当前全局可用额度的四分之一，为输出数组增长留出空间；最终分配仍由原 ledger 强制准入。该路径可消费已有展开根缓存，但只回填最终打包片段，避免再保留一份展开根副本。512 MiB 总池和 256 MiB 根缓存额度不变。

冷迁移逐块完整回读并 memcmp 验证后，cold descriptor 保存原 raw 控制块和地址的弱证明；同一根、依赖块、来源与域匹配时可以复用原打包片段，raw 释放后仍有效，不强持旧 raw。相同地址不同控制块、不同来源或修改内容均拒绝。新增启动、每秒进度、读取窗口、unique/reload 冷块及字节诊断。

回归包含真实冷迁移后零投影/零冷读复用、变色/擦除/新增/Undo 对独立参考输出、场景凭证发布后 64 次重复租约及失配拒绝，以及 192 根交叉读取 64 块的尺度测试。后者累计逻辑读取由 17.84 GB 降至 20.97 MB，重读 54400 降至 0，工作区峰值约 20.3 MiB；2 MiB scratch 和 4 MiB 全局新增额度均保持精确输出。场景状态回归不代替真实 GL 绘制和八百万面模型完整退出实测。

### 分块准入与同值 identity 续算（2026-10-09）

最终编码开始时，后台按每批最多 4096 个驻留根的元数据清理已证明失配的片段；每批检查取消与输入暂停。缓存满后，准入最多比较 64 个候选，按每字节可避免的节点/物理 Page 遍历量保留收益更高的片段，要求至少 25% 的密度改善，并先确认足够回收空间再逐出。当前消费者仍持有的条目不会作为回收候选，退休条目的费用持续到最后一个租约释放；256 MiB 子额度、512 MiB 总池与 24 MiB scratch 均不扩大。

每个完整根编码并追加成功后保存固定大小的旧格式 FNV identity builder；Uniform 区域按 4096 个 facet 合并检查点。后台取消后，同一不可变 Page 的退出转换继续拼装精确输出，但检查点之前不再解码和哈希。新笔画、历史新分支或独立创建的 receipt 不继承检查点；旧 FNV 头包含总节点数，不能直接拼接不同 revision 的单根哈希。经根目录、物理映射及私有 raw→cold 证明验证的冷重绑定共享同值检查点，释放旧 raw 后仍可续算。已经通过私有工厂证明的完整 CPU identity 可以直接使用；不匹配的 Shadow 仍需拒绝。

provider 日志新增 identity_prefix_reused_nodes/facets、identity_checkpoint_nodes/facets，以及根计数、Page 投影、根编码、identity 哈希、命中根解码、输出追加/完成的耗时。artifact_cache 字段报告实际驻留节点、载荷/元数据及容量、价值、依赖、全局池等拒绝原因；以 total 结尾的是同一 source 缓存的累计计数，pruned/evicted 的 charged bytes 表示退休条目费用，不等同于当场释放量。新回归要求取消续算、冷重绑定、预算失败和缓存淘汰前后的输出字节及旧 Store identity 完全一致。完整退出时延和实际覆盖率仍以大模型实测为准。

### Page 绘制借槽与缺失根优先预热（2026-10-09）

活跃 COW 的计算依赖固定后，原父页面绘制仍将全部固定块并入每个批次；192 块窗口固定 176 块时，绘制只剩 16 块轮转。新增 ParentOnly 访问策略，仅在顶点着色器已先排除当前 COW 所有权的父根绘制中借用完整窗口；固定集合和计算物理地址约定保持，后续当前层绘制及计算通过 prepare_active 恢复虚拟页映射并重新绑定主纹理。旧着色器缺少能力 uniform、compact mixed 和其他消费者继续保守保留固定块。模式进入批次计划键，并记录 parent_draw_pin_policy、parent_only_draw_batches、active_restore_calls/blocks。GPU 窗口与内存额度均不增加；超出窗口的完整父页面绘制仍可能上传，不能把批次数减少等同于所有帧零上传。

已封存 HeightRange 的等待显示改由 session 操作、冻结 bands、执行队列绑定和精确前置 Page 共同决定，Draining 或尚未发布的 PreparingCommittedDisplay 不再依赖后续工具选择及 background_wait。新输入、历史导航、失败、作用域或 owner 失配仍拒绝；队列仍提供 packed Pending 输入时继续走原完整显示，不在本轮改动中省略其输入编码。相机变化按当前矩阵重新绘制完整 compact 预览，发布后仅当前值的已采用快照可以确认提交帧。新增 gpu_paint_frozen_height_display_route 记录资格变化的具体原因。本轮旧日志无法单独证明快照中途释放是哪个资格变化引起，新计数用于区分。

可选最终编码先按显式根目录扫描最多 4096 根的窗口，优先处理未缓存且估算成本高的 Mixed 根，再进行最终 facet 有序组装。命中仅校验私有依赖证明，优先阶段不解码、不追加输出、不计算旧格式 identity；已完成根产物及窗口进度可在取消后保留，精确冷重绑定共享进度，跨 revision 只继承无证明效力的轮转提示。64 KiB 排序元数据计入原 scratch；连续 16 次准入拒绝结束本次优先阶段并转原有序流程，不能作为完整预热或最终结果 Ready 的证明。强制退出不运行优先阶段，仍逐项验证并有序消费已准备片段。原 24 MiB scratch、256 MiB 根缓存及 512 MiB 编码总池保持。

provider 的 priority_scanned_roots/cache_hits/cache_misses、priority_projected_roots/nodes、priority_cache_admitted/rejected、priority_decode_skipped_nodes、priority_elapsed_us、priority_complete/rejection_yield 分别报告本次扫描、实际产物、跳过解码量和调度结束原因。有序阶段仍维护原 identity 前缀检查点；优先阶段取消时尚未生成 identity 前缀是预期边界。验收比较完整抬笔和退出耗时、有效节点覆盖、重复上传及 GUI 排队，实际大模型收益仍需同负载复测。

### 已编码根的原 identity 直接校验（2026-10-09）

最终编码缓存命中后，退出和后台有序组装改走 surface_paint_append_compatibility_encoded_root_identity：先验证原 packed seal，再用每节点 4 字节的子树索引和两份逐层 frontier，按原 facet/level/child_path 顺序追加原 IdentityBuilder，同时复核原 canonical source_hash。没有完整 Snapshot 的展开、排序和第二份复制；没有改 identity 版本、哈希字段或输出格式。临时内存仍由原 host scope 计费，每根至多约 20 字节/节点加分配头，原 24 MiB scratch、256 MiB 根缓存和 512 MiB 编码总池不变。

整个根验证成功且未取消后才提交 builder 副本；失败不会污染已保存的 identity 前缀。当前 Page 的依赖证明仍由调用方的精确 artifact lease 校验，新 helper 不提供 Page 所有权证明。artifact_identity_us/roots/nodes/scratch_peak_bytes 报告新路径的完整校验成本；artifact_decode_us 为零仅表示没有调用旧 Snapshot decoder，身份计算仍随实际节点量增长。预热窗口排序和有序 identity 前缀策略保持原规则。

### 高度提交后的当前视角几何复用（2026-10-09）

完整前驱 compact 的冻结高度绘制成功后，保存本次原始 bands、局部坐标 z_row、目标状态和 stroke/revision；发布时再核对当前 HeightRange receipt、完整 Page 证据、前驱 identity、工作 serial、连续 revision 和当前 residency。资格成立时，原已上传的 GL buffers 移入现有 compact history；只保留弱 Page/receipt/geometry 依赖，不新增整模型几何副本，停放时释放旧 raw archive 和 CPU compact seed。bands 的实际 capacity 加分配头限制为 64 KiB，并计入 host ledger 和原 512 MiB history；8 项 history、128 MiB 可选帧缓存及其他内存额度不变。

相机、投影、模型、裁剪、引导或调色板改变后，旧像素仍按完整 context 检查并失效。render_page_height_snapshot 的已提交路径可以使用封印的几何 recipe，以当前视角重新完成 source body 和 mixed 两次绘制；原局部 z_row 不随新视角重算。该路径跳过 prepare_root_display_projection 和 prepare_compact_mixed_projection，既不读取旧冷 Page，也不重新上传根几何。必须仍匹配当前已发布 owner 和目标 Page，且没有新输入、shader 完整、无新增 lookup fault；实际新帧成功且非 provisional 后才允许原提交 barrier 确认。

这是单次 Height 操作的显示证明，不串接更旧 recipe 作为下一笔前驱；正常 Scene compact transfer 仍要求精确当前值的完整 flat compact。弱依赖失活、Undo/Redo 切换、history 淘汰、预算不足、shader 或 GL 绘制失败时回退原精确重建，不能把复用资格视为整个退出阶段已经完成。经原冷迁移证明的 owner 重绑定同步更新弱 key，其余身份变化不继承资格。

启用证据为 gpu_paint_page_frame_adoption 的 geometry_recipe_armed=1 / geometry_policy=sealed_height_compact_v1；新视角实际绘制为 proof=sealed_height_compact_recipe、geometry_camera_rebound=1、geometry_reused_no_upload=1、geometry_reused_no_cold_read=1，以及帧快照 committed_geometry_redraw=1。这些字段只描述该绘制路径，不能代替整笔抬笔和完整退出耗时。纯策略测试覆盖所有准入和确认拒绝条件；真实 OpenGL 与发布回归结果记录在本轮验证报告。

### 直接切片时的 Page 发布与重入（2026-10-10）

“切片单盘”等正常 UI 动作通过 `DeferredGizmoAction.hpp` 保留完整请求。正常关闭显式允许延后停用：先完成 Page 显示交接、模型标注发布和真实 Scene 帧，再生成 LeavingGizmo 快照，最后恢复原请求。续接绑定原项目和画布，重复回调只能执行一次。选择、历史载入等强制重置保留原同步取消语义。

Scene 返回 Painter 时，仅精确匹配当前模型标注的 Published Page 可以免除转换。未发布 Page 恢复关闭义务，即使没有新笔画也必须完成交接和发布。已发布判定复用缓存标注 token 与 Registry receipt，支持经过验证的纯冷迁移，不展开 CPU Store、不重新扫描完整标注。必须交接的 Page 未能移交时保留 Painter，按现有预算执行关闭回退；回退失败保留权威值并允许用户重试。

Failed 任务只在明确的新交接请求下重建，重新验证当前项目、对象、体积、mesh 所有者、Page 值、标注时间戳及应用快照。后台轮询不自动刷新失败任务的快照，发布时原有 epoch、identity 和完整帧检查继续有效。同作用域、同值的 Pending/Ready 重复交接保留等待动作；不同值和失效历史不能借用旧请求。

日志增加 `gpu_paint_slice_action` 的 requested/deferred/resumed/event_dispatched，以及 `gpu_paint_gizmo_action result=resumed`；发布拒绝记录 source/current snapshot，Page 重入记录 published_page_exact/compatibility_close_required，明确重试记录 explicit_same_value_retry。

回归位于 `test_page_final_publication.cpp` 及 `test_deferred_slice_action.ipp`、`test_page_close_reentry.ipp`，覆盖真实 Page 编码/发布、生产共用关闭调度、一次续接、失效作用域、未发布重入、Failed 同值重试、Undo/Redo 和原始数据过期后的冷迁移凭证。关闭调度使用 GUI 事件队列替身；完整界面按钮与实际切片线程仍需交互测试确认。

显示交接不可用时，当前 On 的 Painter 可以精确接管同值 Failed 任务并执行本地关闭：先校验当前选中对象、Page/mesh 所有者、标注时间戳和当前快照，再只移除对应体积的终止任务及失败记忆，保留其他项目动作。接管和关闭失败期间仍保留 Page 消费屏障；本地发布完成后才恢复关闭及原请求。经 owner 私有证明的冷迁移按同值处理，不能借物理存储变化绕过标注时间戳检查。

### 工具内擦除与已发布 Store 重入（2026-10-10）

内部“擦除所有绘制”使用独立的 InternalReset 续接目的，随队列、抬笔和发布等待一起保留。它先完成已接受笔画及准确的 Model 发布，再按原流程生成擦除前的 GizmoAction Undo 快照，最后擦除；全程保持 Painter On，不发起 Scene 交接或 LeavingGizmo 快照。真正退出和直接切片仍走 ExitPainter，保留 Off、完整 Scene 帧及项目发布校验。续接共享一次执行状态，取消时一起释放，避免后续请求继承旧目的。

重入区分 Published Page 与 Published StoreProjection。后者必须证明当前不可变 Store 来源、完整 baseline、当前 Registry 发布记录和 Model 标注一致，才能复用已有发布结果；不会因此获得 Page authority。精确发布证明也用于擦除前快照准备，直接保留 Model 原编码标注，避免为了立即擦除而展开整份 Store 或重建 selector。未发布、几何或标注变化、历史切换及错误 owner 均不能借用此证明。原有预算不变，不增加全模型缓存。

诊断区分 `gpu_paint_region_queue result=legacy_reset`、重入的 Store/Page 发布证明和内部续接完成；内部擦除不应产生 `waiting_scene`。对应回归使用真实编码发布及生产共用续接调度，覆盖擦除前值保留、Undo/Redo、一次执行、失效作用域与 Store/Page 发布证明拒绝；真实界面擦除和大模型耗时仍需交互测试确认。


## 擦除后的应用 Undo 门禁（2026-10-10）

最新测试 PID 38584 的原生 ClearAll 已保留擦除前 Page，冷迁移验证通过，应用 GC 仍报告可撤销快照且没有预算驱逐。此前回归只验证保留数据和 Page owner Undo，未覆盖 Plater 的前置发布门禁。Plater 在进入实际历史恢复前，把当前 Painter 的“未发布 Page”也当作必须先完成项目发布的条件，因此精确的 Page 历史切换无法进入原恢复流程。

Undo、Redo 和历史列表现在共用实际目标检查：仅空闲 Painter 内、同项目与对象、没有发布协调任务/关闭/Scene/转换/未完成输入、几何与 retained Page 上下文一致且单步方向凭证精确时，允许直接执行原应用 Undo/Redo。合成 topmost 的源 model_id 可以为零，目标仍须为已捕获快照；跨工具边界和未证明目标保持原屏障。保存、切片与关闭消费者的发布义务未修改，原快照加载、Page 历史恢复与完整帧校验仍执行。

新增无界面回归调用生产共用准入策略、历史目标选择与保留规划，覆盖原生 ClearAll、实际冷迁移后旧 raw 值释放、合成顶层源、实际 Page Undo/Redo 及编码字节一致性，以及忙碌/关闭/Scene/项目生产任务等拒绝条件。测试没有实例化 Plater 窗口或执行实际 Stack 序列化，真实按钮点击仍需交互复测。本次不增加全模型缓存或改变内存预算。

## 大模型 Brush 的批次与 scratch 恢复（2026-10-15）

Brush 的 Adaptive 调度先验证实际 facet 冲突，选择独立前缀与 Ordered32 中可处理命令更多的合法前缀；数量相同时采用独立模式。大型局部笔画不再因为可重入 READY 一律受 32 条限制，重复面仍保留有序精确执行。

ScratchBudget 恢复仅在没有 in-flight dispatch、WORK cursor 或 append relocation 时回收空 frontier 和临时 patch，保留完整已上传 descriptor、root、history arena 及 CPU facet 链。符合当前 generation、base、wire 前缀及布局证明的 inactive candidate 保留精确进度和实际 root 容量，按实际最低分配及迁移峰值收缩空 frontier；失效的闲置 candidate 才重新选择验证过的 seed。仍在显示的较大 READY 图像和证据位图按实际存活容量补计 residency，避免收缩下一 candidate 时漏计。Brush 几何历史不会因归档而退休；ScratchBudget 也不会每次归档后无条件恢复大批量并重复踩同一预算。Region 的恢复下限按 span heads 计算。预算保持原值，仍无法容纳完整最低输入时有限拒绝并保留权威和待处理输入。

联合回归及实模入口见 [大模型拖曳与预算恢复](../../../../tests/gpu_surface_paint/README.md)。`gpu_paint_scratch_prefix_recovery` 和 `gpu_paint_history_append_memory` 诊断分别记录回收的临时字节、保留前缀、历史重建／追加量。测试输出将终端 receipt 与测试用完整 projection 耗时分开，避免把 oracle 成本当作界面提交延迟。

在当前 slice 已合法可执行的基础上，Brush 还可按已接受完整 wire 的 exact 输入容量预留后续历史空间，再取当前／前瞻两个合法 frontier 拟合值中的较小值。队列下限仍是当前 slice，已观察到的 GPU demand 仍受保护；未来输入或预算无法拟合时退回当前方案，不提前拒绝笔画、不预上传未来输入。该前瞻用于减少累计追加导致的反复 frontier 释放／重分配，后续真实迁移峰值仍须重新准入。
