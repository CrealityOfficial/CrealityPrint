# GPU 涂抹自动回归

完整验收现在使用 [统一质量门槛](verification/README.md)：

```powershell
python tests/gpu_surface_paint/verification/run_gate.py --build-dir out/vscode-win-release/build --profile full
```

只有本轮 `gate-report.json` 同时满足 `status=passed` 和
`acceptance_complete=true`，才能称为完整验收通过。组件回归、GUI 真实流程、
来源审计和大模型性能分别验证；缺少资产、基线或必要证据不会被计为通过。
下文保留组件与专项诊断的使用说明，当前准确清单以
[regression_catalog.json](regression_catalog.json) 为准。

本目录用于持续验证涂抹输入、Page/Store、显示、内存策略、历史、兼容转换及项目数据链路。新增问题修复只有在对应回归和此前整套用例均通过后，才通过自动化验收。缺失、未配置、未执行、超时都不能视为通过。

## 每次修复

1. 在用例旁记录复现条件、出错状态、预期行为和修复边界；尽可能先确认用例能在修复前失败。
2. 使用实际生产模块及其所有权关系。需要隔离 GUI/GL 时，提取生产代码共用的最小策略；说明未覆盖的真实窗口、驱动或模型行为。
3. 保留与问题有关的颜色、拓扑、历史和失败原子性断言；接口变化需要更新测试夹具，并解释契约依据。
4. 记录相关操作耗时、进程内存和模块内存账本。新 CPU 场景可复用 `RegressionMetrics.hpp`；实际 GPU 显存、GPU 执行时间须由对应的真实测量提供，不能以 CPU 进程计数代替。
5. 将用例注册到本目录 `CMakeLists.txt`，运行下述完整入口，归档报告和诊断日志。尚有失败时，报告实际状态，继续定位。

既有用例已覆盖问题时，可保留并补充该用例的失败证据和说明，无需复制同样的测试。

## Windows 组件回归

在仓库根目录执行：

```powershell
cmake --preset vscode-win-release -DSLIC3R_BUILD_TESTS=OFF -DSLIC3R_BUILD_GPU_PAINT_TESTS=ON -DGPU_PAINT_ARCHIVE_GL_TESTS=ON
powershell -NoProfile -ExecutionPolicy Bypass -File tests/gpu_surface_paint/run_regression.ps1 -BuildDirectory out/vscode-win-release/build
```

入口默认先构建全部 `gpu_paint_regression_tests`，再发现并执行全部已注册 GPU 用例，同时核对源码注册清单。构建失败时不会使用旧二进制继续测试。`-SkipBuild` 仅用于明确已构建的诊断运行。

启用本目录的 Windows GL 配置后，完整 runner 应发现 55 项 CTest、151 个 metrics 场景；真实空入口、跨首次导入的 CPU 快照及此前全部用例均须通过。下文保留历次 55/148、54/53 项及更早运行的独立证据。可选实物探针另行报告，不计入该数量。

当前完整套件包含 Windows 隐藏上下文的真实 OpenGL 用例（两个测试 exe），需要对应的硬件与驱动支持。未启用 `GPU_PAINT_ARCHIVE_GL_TESTS` 时，完整 runner 会报告缺少用例。其他平台可直接使用 CTest 运行可用子集，并明确报告覆盖范围。

报告默认位于 `out/gpu-paint-regression/<运行时间>/`，可用 `-OutputDirectory` 指定独立目录。输出包括：

- `regression-report.json`：构建状态、每项结果、命令和环境（改写时同时保留原值）、硬件/驱动及测量范围。
- `regression-results.csv`：耗时、CPU 时间、进程提交内存峰值、工作集采样等便于比较的数据。
- 每项测试的标准输出、错误输出、启用 profiling 时的独立 trace，以及单笔输入测试的逐场景 metrics JSON；报告记录原始和实际日志路径。

测试进程计时包含启动和退出。工作集采样可能遗漏瞬时峰值；Windows Job 提交内存峰值与工作集分别记录。没有建立相同模型、机器、配置和操作步骤的基线时，测量仅作记录，不声明通过交互性能阈值。确定性的内存预算、队列数量和 owner 释放要求仍应写成硬断言。

## shader 文件读取差异

部分 Windows 工作区会对不同进程返回不同的文件内容；本机曾出现测试 exe 读到额外 4,096 字节头，而 PowerShell 读到正常 shader 正文的情况。此类环境可追加 `-StageShaderResources`：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tests/gpu_surface_paint/run_regression.ps1 -BuildDirectory out/vscode-win-release/build -StageShaderResources
```

该选项将可读 shader 正文逐字节暂存到本次输出目录，逐文件核对 SHA256，保存清单并记录实际 GL 参数；暂存过程不修改原 shader。读取、暂存或 GL 断言失败仍记为失败。

## 单笔输入限制

复现思路、18 个场景、逐场景测量方法及真实 wx/大模型验收边界见 [单笔输入回归说明](test_single_stroke_input.md)。

## 垂直与水平画笔

屏幕锁轴、GPU 准入及真实队列到 GPU wire 的 16 个场景见 [轴约束回归说明](test_axis_constrained_brush_input.md)。声明 `--metrics` 的用例由完整 runner 统一归档为 `<测试名>.metrics.json`，保留原始和实际参数；缺少新生成的指标产物不能视为通过。

## 退出后重入涂抹的内存准入

非最简 annotation 折叠、两阶段 host/GPU 预算、实际异步 worker 后验拒绝、durable Store/Page 复用及释放循环的 11 个场景见 [重入内存回归说明](test_entry_reentry_memory.md)。逐场景 metrics 另外记录真实 allocator 的 `paint_host_accounted_bytes`，与进程计数、队列字节分别解释；GPU headroom 注入值不等同于实测显存。

## 锥体拖曳抬笔的 scratch 恢复

日志实际容量、空 archive checkpoint 进展、完整 Brush geometry 历史、当前 96B frontier 预算、Independent/Ordered32 批次策略、缓存增长/owner 计费、满 COW 窗口提前归档与真实输入队列的 42 个 CPU 场景，以及原始 720-facet 锥体同 Sphere 画笔横/纵方向的真实 GL 重放，见 [锥体抬笔回归说明](test_cone_penup_scratch_recovery.md)。cacheGL 另有 absolute 70→102/bit31/FULL/WORK 的真实 ordered 与单段 oracle 对照、GPU 提交/访问计数断言，以及 owned-cache 漏计预算夹缝的拒绝/恢复/Undo/Redo 对照。实际锥体单独注册为 `gpu_paint_cone_penup_gl`，记录逐操作时间、内存、自动缓存扩容及 verified 替换前后的当前 owner 存活，并与高预算完整 Page 投影逐节点比较；它显式复现归档前缀与 frontier 偏好，不替代实际软件界面的鼠标操作验收。

## 涂抹后追加普通耗材

`gpu_paint_filament_palette_append` 的 12 个场景使用生产的耗材变更 dispatcher、PresetBundle、ModelVolume、真实不可变 Page receipt/history，以及 selector 调色板。验证无虚拟混料的合法物理追加只扩展调色板，已有笔画、颜色编号、annotation timestamp、兼容基线和 Undo/Redo 保持不变；新耗材仍可提交笔画。忙碌输入、项目发布、过期或重复回调，以及删除、混料、未同步混料定义、旧调色板范围之外的基础耗材编号、未知或越界状态分别验证拒绝和原有转换边界。

本次日志中三次“+”请求分别在 6713.597、6786.960、6832.871 ms 后被 `compatibility_prepare` 拒绝：不必要的旧 annotation 转换触及固定 256 MiB 分片工作区，总准入内存预算并未超限。修复不会提高该限额；实际保存、导出或需要颜色 ID 重映射的操作仍须满足原兼容转换约束。

用例通过 `RegressionMetrics.hpp` 和统一 runner 保存逐阶段耗时、进程 private/working set 及 paint host memory 计费。普通追加硬断言无需 tracked compatibility/Page materialization；CPU 进程计数不代表 GPU 显存。本用例不创建 wx 窗口、不执行真实鼠标点击，也不替代 3MF 导入及硬件 GUI 验收。

## 拖曳后连接同色填充

复现：导入单色锥体 3MF，完成几笔拖曳，切换填充的“连接相同颜色”，点击已涂区域。旧代码把可选 hover 快照／全叶分量图的预算失败缓存当成实际编辑不受支持，再尝试 CPU 编辑；已有 Page Undo 历史正确拒绝降级，最终保留待处理笔画并暂停。

`gpu_paint_connected_fill_cells` 使用原 bucket fill 的精确选中结果作为独立参照，验证有内存上限的只读连通查询：跨源面和不同细分深度、断开同色岛、角度边界、多种子并集、目标色 no-op、擦除、非法输入、预算／输出上限及失败原子性。完整选中的四叉子树只输出一个父级逻辑地址；细分树压力用例在相同预算下比较旧全叶图与新查询的准入结果，并检查 selector 颜色、拓扑、悬停选中标记和 revision 不变。

`gpu_paint_brush_page_connected_fill_gl` 在隐藏 OpenGL 上下文中执行生产 Brush → Page receipt → 精确 selector → 连接同色 RegionCells → Page publication 链路。用当前版本／角度的失败 hover 缓存复现日志中的前置状态，随后检查完整 canonical 输出、同色孤岛、撤销／重做、重复填充和历史分支。此用例必须在修复前的 resolver 上失败，不能通过放开 CPU 编辑历史门禁来通过。

两项用例通过 `RegressionMetrics.hpp` 和统一 runner 归档阶段耗时、进程 private／working set；只读查询另记实际工作区容量峰值、邻接表、位图、遍历队列和压缩后 cell 数。GL requested allocation 帐本与进程内存分别记录，均不冒充实际显存。本回归不自动操作真实软件鼠标或导入 3MF；原始 720 面锥体的既有真实 GL 重放仍在完整套件中执行。

## 连接同色填充的 Region span 性能回归

复现：720 面细长锥体拖曳几笔后执行连接同色填充，抬笔后长时间等待，显示只呈现已完成的前缀。PID 10324 的冻结日志中，只读选区约 1.337 s，产生 2,361,153 个精确地址；旧 producer 将它们扩成同等数量的 descriptor，随后反复 checkpoint 和复制整个未处理 suffix。576 s 的观察窗口内仍未提交；该窗口不等于最终完成时间。分析和原始记录位于 `out/gpu-paint-connected-fill-performance-20261015/` 的 `analysis.md`、`pid10324-summary.json`、`checkpoints.csv`、`wire_compaction.csv` 与 `critical-events.log`。

新增两项 CTest：

- `gpu_paint_region_span_transport`：直接调用生产 Region producer、wire append、partition 和准入。16,384 cells 的前置门禁要求最多 4 个 descriptor；2,360,000 cells 的压力场景要求同 facet 每 4096 cells 一个 span、总 descriptor 数为 `ceil(K/4096)`、wire payload 少于旧 singleton payload 的一半，且仍受原 4M-root 上限约束。混合深度、level-16 区间端点、多 facet、重复／祖先覆盖、非法 span 和失败原子性均有断言；partition 不得拆开 members。
- `gpu_paint_region_span_performance_gl`：隐藏 OpenGL 上下文中，以真实 Mixed red tree 的不可变 Page 为起点，用原 CPU bucket fill 结果逐节点比较 GPU Page。depth-5／depth-6 场景覆盖精确连通选择、多 span、WORK、实际中间 checkpoint、CPU／GPU history arena rebase、head-only 链、dummy members、Undo／Redo、擦除和历史分支。相同 128 keys 的 packed／singleton A/B 要求完整结果一致，实际 GPU batch 和 cell-test 数至少减少一半。

RED 诊断先将新测试链接至修复前的生产库，在仓库根目录执行：

```powershell
& .\out\vscode-win-release\build\tests\gpu_surface_paint\Release\gpu_paint_region_span_transport_tests.exe --legacy-producer-red --metrics out/gpu-paint-connected-fill-performance-20261015/red-region-span.json
```

此命令只运行小规模 descriptor 门禁；旧 producer 应以 `LEGACY_REGION_DESCRIPTOR_EXPANSION_RED` 失败并停止，避免创建旧版 2.36M descriptor 压力输入。该开关不会自动切换旧源码或旧库。已归档的 RED 日志为 `red-region-span.log`／`red-region-span-result.json`，仅证明旧 producer 的展开问题；修复是否通过仍须运行完整入口，不能把 RED 的预期失败计为通过。

两项用例用 `RegressionMetrics.hpp` 记录阶段时间、进程 private／working set；GL 另外打印 host 账本、requested scratch／residency、实际 GPU batch、visited cells、cell tests 和 checkpoint 数。令 `L=source_nodes+K×(depth+3)`，packed 路径要求 visited 不超过 `8L`、cell tests 不超过 `16L`，batch 受工作量公式限制，checkpoint 最多 1 次，显式 rebase 场景最多 2 次；requested GPU 分配不得超过未提高的生产预算。GL 单次流程有 90 s 有限完成门禁，CTest 超时为 CPU 120 s／GL 240 s；这些是终止门禁，不代表交互延迟指标已达标。运行耗时用于同环境比较，进程内存及 GL requested bytes 均不冒充实际显存。

完整 runner 将结果归档到 `out/gpu-paint-regression/<运行时间>/`，或通过 `-OutputDirectory` 指定独立目录；本轮证据统一放在 `out/gpu-paint-connected-fill-performance-20261015/`。逐场景指标为 `gpu_paint_region_span_transport.metrics.json` 与 `gpu_paint_region_span_performance_gl.metrics.json`，另保留标准输出、profile trace、`regression-report.json` 和 `regression-results.csv`。未运行完整套件或存在失败时，不宣称修复通过。此处压力量级验证 transport，GL 场景验证真实执行与历史；仍需用户用原始 3MF 复测实际涂抹和最终显示。
## 840 万面拖曳与预算恢复的联合回归

本轮 PID 15696 日志第三笔包含 129893 条源面批次命令；抬笔后约 307.5 s 提交失败。2725 次检查点中 2712 次仅推进 16 条，CPU 反复重建及上传完整历史；最终 scratch 超出固定 256 MiB 预算 16 B，总 residency 尚未超限。细长锥体的 Region span 优化没有混入这笔 Brush，但此前对所有可重入 Brush 强制 Ordered32，以及压力恢复清空完整 scratch 的组合，缺少大型独立源面场景覆盖。

新增 `gpu_paint_large_brush_performance`（5 个 CPU 场景）和 `gpu_paint_large_brush_performance_gl`（3 个真实 GL 场景）。前者验证 Adaptive 在 8192／32768 个独立面上保留完整批量，重复面仍使用较大的有序前缀；并覆盖绝对历史偏移、边界、非法输入、host 预算拒绝和原子性。后者建立真实 8461756-root Page 域、8192／32768 面局部网格，经生产 reachability／SegmentBuilder／archive-aware partition 执行连续两笔，检查首次 READY 后的实际推进量、完整 Page 结果、远端已有颜色和 Undo／Redo。这两个场景使用局部真实几何，明确不等同于完整 840 万面网格。

预算压力场景先通过真实 GPU 发布两个前缀，构造可重入的 inactive ping-pong image，再收紧 scratch。要求有限次数暂停内保留有效 candidate 的进度、缩小空 frontier，完整保留 descriptor／root／history 的 GPU 与 CPU 前缀；后续只上传追加后缀，且最终颜色、已有 Page 和历史完全正确。已观察到的 WORK／frontier overflow 下限不能被撤销。生产 scratch／residency 预算、完整 Brush 几何历史及 Region span 精确语义保持。

旧库 RED 使用新 GL 入口链接修复前的 `libslic3r_gui.lib`，必须实际报 `LEGACY_DISTINCT_BRUSH_32_CAP_RED` 或上传前缀保留断言失败；CPU 的 `--legacy-ordered-red` 仅运行旧显式策略参考。完整回归同时保留原锥体拖曳、同色填充 span、耗材追加、重入、Undo／Redo、3MF 及兼容产物用例，不能用单独局部测试通过代替完整验收。

可选的本地实模入口（缺文件明确失败，不静默跳过）：

```powershell
& .\out\vscode-win-release\build\tests\gpu_surface_paint\Release\gpu_paint_working_page_cache_gl_tests.exe .\resources\shaders\140 --actual-large-brush D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint.3mf --metrics out\gpu-paint-large-brush-performance-20261015\actual-large.metrics.json
```

`--actual-large-brush` 要求原有 3MF 涂抹能精确导入 Page；严格 importer 拒绝非 red legacy topology 时，只允许共享 normalizer 通过整数正面积 overlay 等价证明后继续，真实不等价必须失败且保留原 annotation。本地这份旧涂抹资产在 facet 234 无法精确表示，失败证据保留在 `actual-attempt4/`，不能据此声称已验证该 3MF 的已有颜色兼容性。

另一个明确分离的 `--actual-large-brush-stl-geometry` 模式加载同一资产的真实 8461756 面／4244886 顶点网格，在独立的单色 Page 上先执行两笔真实 GPU 涂抹，验证 STL 等效几何的连续笔画性能。原 3MF annotation 只读并核对 hash／timestamp，不作为该 Page 的已导入涂抹。它使用真实 mesh GL 分配并去重计费；采用已记录 seed facet 附近 129 个确定性连续表面样本、半径 8，而非重放缺失的原 409 个鼠标输入。同一冻结 wire 分别运行生产 256 MiB scratch 和较高预算参考，完整 canonical 快照、单次队列提交和真实 Page Undo／Redo必须通过。命令将上述入口改为 `--actual-large-brush-stl-geometry` 即可；缺失资产和错误不得静默跳过。

记录 setup、输入准备、工作排空、终端 receipt、发布／重入，以及测试 oracle projection 的独立耗时；projection 不算交互提交耗时。进程 commit／working set、host ledger、实际 GL buffer 分配和 requested scratch／residency 分开记录，均不冒充物理显存。本轮诊断和运行产物统一保留在 `out/gpu-paint-large-brush-performance-20261015/`；实际鼠标与显示帧体验仍需在 E 盘程序复测。

预算恢复用例另有实际 `old_success_peak−16 B`、单 descriptor 的精确边界，要求有限次暂停、保留完整前缀、只上传 448 B 新后缀，并验证最终 Page／Undo／Redo。双缓冲容量不一致时，仍在显示的较大 READY 图像和证据位图也须按实际存活容量计入 residency，不能只按较小的下一 candidate 估算；owned archive cache 的预算间隙通过真实 GL 大小及 ABI 独立总峰值核对，避免测试从生产报告自推导而掩盖漏计。

完整网格固定输入回放另对生产工作排空过程设置最多 8 次 `Paused + ScratchBudget` 恢复门禁，每次保持已上传输入、history、READY 和 owner／queue；COW 暂停及终端 checkpoint 分开计量。固定的两笔前置涂抹、129 个样本、125085 个 descriptor 和 1000194 个 roots 不变，可在同轨迹下比较前瞻预留加入前后的耗时与累计退休字节。局部 GL 用例还覆盖完整冻结输入分批追加跨 arena 容量的恢复，避免只在已有大容量缓冲中验证缩放。

另存的 `focused-v4/` 失败属于注入 80 KiB 工作预算、冷 COW root 窗口小于 512 个 distinct touched roots 时的 root-only COW overflow：当前 Runtime 的恢复分支主要处理 page 容量，该 root 扩容边界尚未在本轮修复。累计输入前瞻用例先以两个真实小前缀建立足够的双缓冲 root 存储容量，再在同一 80 KiB 预算下隔离 frontier 缩放；保留 512 个不同 roots、完整历史及精确 Page 断言，未通过重复少量 facets 或放松溢出验证替代。完整网格实测还保留独立最多 8 次恢复门禁。

## 细长锥体的源面点击与同色填充联合回归

本轮用户确认 8461756 面模型抬笔提交已恢复，但 720 面锥体在三笔拖曳后进行“连接相同颜色”填充时暂停。当前会话日志 `seq=42295..42301` 显示：队列接收后已取得 revision 4 的精确 Page/selector 投影，连通选择却返回 `invalid_seed`，随后 CPU 安全门禁因已有三条 Page 历史拒绝回退。选择尚未构建邻居表，不能把此前可选 hover graph 的预算失败当作本次主因。日志没有保存具体 seed facet 或完整射线，自动用例不声称重放了原鼠标轨迹。

`gpu_paint_connected_fill_cells` 新增原始 720 面锥体的源面点击场景，覆盖原始平移坐标、居中坐标及深至 level 16 的红细分。输入仍是原 source facet ID 与 float 命中点；独立双精度源面坐标证明舍入后的点严格位于预期逻辑 cell 内，测试不会用预解 leaf ID 或其世界坐标中心绕过入口。旧生产库 RED 的原坐标 depth-8 场景中，归一化 cell 边界余量为 0.331758，旧世界坐标定位返回 -1，真实连通查询报 `CONDITIONED_SOURCE_SEED_RED`；此前九个场景全部通过。失败证据单独保存在 `out/gpu-paint-cone-fill-seed-20261015/cpu-red/`，不计作修复通过。

生产修复仅改变 connected Fill 的源点定位：先以双精度保持旧正交投影语义，再求原三角形重心坐标，按版本化 red-tree 的 dyadic 子节点顺序迭代定位，避免对每个细长子三角重复执行单精度 Gram 判定。共享边采用确定的子节点优先级；源边界修正只允许传播的 float ULP/double 舍入包络，并限制到最细支持网格间距的四分之一。真实越界、非法输入、不可表示拓扑与预算不足仍原子失败；每个 seed 的叶缓存容量纳入 host workspace。Page/history 与原有 Brush 批量、scratch 恢复策略保持原验收条件。

回归记录 seed 定位、整树验证、邻居构建、连通遍历及输出压缩的耗时和各阶段进程内存；失败日志增加 seed index、source facet、精确 float 文本坐标、失败阶段及叶缓存字节。完整运行入口仍为 `run_regression.ps1`，必须联合通过大模型 Brush、原锥体横纵拖曳、connected Fill/Region span、Undo/Redo、耗材追加、重入及既有兼容用例。诊断和每轮结果统一保存在 `out/gpu-paint-cone-fill-seed-20261015/`；进程内存与 requested GL 分配不等同于实测显存。
CPU 场景还包含真实 AABB `float(t)` 命中见证：同一合法源点的法向残差约 `1e-5`，正交投影与直接丢坐标投影位于不同颜色子区域，必须选择旧语义对应的黄色区域。`gpu_paint_brush_page_connected_fill_gl` 保留原场景并新增三笔真实 GPU 拖曳后的原 720 面锥体填充，生产入口实际消费 sealed queue 中的 source-ray samples，验证填充、no-op、非法点击原子拒绝、断开同色区域及远端异色保留、Undo/Redo、擦除分支和队列释放。该 GL 轨迹显式限制 `max_lod=9` 以控制测试成本，不等同于日志的 1380 万 selector nodes。参考仅对几何作平移/XY 放大后使用原 CPU bucket flood；angle=-1 时拓扑与颜色连通性不变，源重心映射单独验证，避免用同一个失效的 float seed lookup 作为唯一正确性依据。
源边界另锁定三个独立数值门禁：平移后宽面的一 ULP 越界在允许舍入包络内可修正，窄面的一 ULP 越界超出最细网格四分之一则拒绝，宽面的多 ULP 越界超包络同样原子拒绝。期望值由 float 位距与源面宽度独立推导。

新增锥体 GL 场景的首轮失败单独保存在 `focused-gl/`：max_lod=6 无法满足 292 mm 长源边的 .75 mm 目标 cell size，触发 ERROR_PRECISION，尚未到 Fill。最终夹具使用 max_lod=9，并在运行前独立验证最长源边/2^lod 不超过目标 cell size；半径、精度要求、预算与所有语义断言保持。这是夹具精度设置修正，不将其失败计入生产修复的通过结果。

## 高度涂抹后切换单三角面片（Bug 18220）

复现：在软件生成的 722 面、35×35×35 mm 圆锥上进行高度范围涂抹，再切换三角面片工具并点击。用户日志中，高度 Page 已成功显示；旧单面片入口随后执行 `unsupported_fill_tool` CPU demotion，清理 GPU Store/Working 状态，却保留原生 Page/history owner，显示恢复因 residency 不匹配被拒绝，出现 preview incomplete。修复将单面片接入统一 RegionCells 队列及原生 Page/history 提交；仍仅修改源命中点对应的当前细分叶，而不是整张原始三角形或同色连通区域。只读查询复用 connected Fill 的源参数定位，沿最多 level 16 的单条路径返回逻辑地址，不构建整树邻接图。

统一 legacy-edit admission 同时检查所有已安装和待准备 volume 的 owner：当前可编辑 Page、保留的 Undo/Redo 历史或 Page authority baseline 任一存在时，普通 CPU 编辑均不得 demote；cursor 为零仍可能保留 redo。拒绝输入须消费直到抬笔，避免生成没有原生过渡证明的 CPU 快照。完整擦除仍通过既有 publication/snapshot/reset 边界清理状态，不以 reason 字符串绕过门禁。精确 selector 缓存及数据相等的快捷分支还要求几何已经展开；延迟 selector 必须先在独立候选中完成物化和验证，再交换为可查询的派生视图，不能因序列化相等而跳过。已有 Page Model 证明的完整擦除仍跳过该重建。实际 wx 鼠标手势、应用 Undo 栈和完整 gizmo 退出/进入还需界面验收。

`gpu_paint_height_triangle_gl` 在隐藏 OpenGL 上下文中，使用生产圆锥生成器、默认 .05 mm 高度精度、Height builder/shader、真实 Page receipt/history，随后将 sealed POINTER 输入交给生产 Triangle builder。旧库 RED 必须在高度提交成功后命中 `HEIGHT_TRIANGLE_NATIVE_ROUTE_RED`；首轮参考投影的 100 万节点夹具上限失败另行保留，不计作该 RED。参考快照显式限定 200 万节点，覆盖默认高度细分实际约 140 万节点，而不改变生产精度或工作预算。

用原 CPU bucket 的 `propagate=false` 结果逐点比较完整 canonical 输出，覆盖单叶、重复样本、多点拖曳、擦除、同色 no-op、非法输入原子性、Undo/Redo 和分支；随后执行真正的 Brush 和同色 Fill，再释放和重建 renderer/runtime residency。真实 renderer/FBO 检查模型非空、当前 Page 像素与独立参考一致，并放大被点击的细分叶验证新颜色。当前/redo owner 门禁使用实际 owner API 验证；用例不自动导入 3MF，也不驱动实际软件鼠标或 Plater Undo 栈。

`gpu_paint_connected_fill_cells` 的单叶查询场景另外覆盖四种 canonical 子路径直至 level 16、非法/延迟/非 red 输入、输出及 selector 状态不变，以及 1398101 节点树中只返回当前叶且不分配计费 host workspace。阶段耗时、进程 private/working set、队列及 paint host 计费、requested GL 分配和释放账本均通过统一 runner 归档；这些数值不代表物理显存，也不直接代表界面响应延迟。

单面片拖曳继续复用旧 Pointer 的屏幕采样间距、射线插值、分组及曲面简化；跨空隙时保留合法当前片段并断开后续连线。既有单笔输入回归追加导航、采样前缀和按钮归属场景：禁用右键时 ShiftRight 仍导航且不清 redo，无关按钮 Up 不结束当前笔画，丢失所属 Up 时只提交已接收前缀，通用释放及清队列不保留上一笔采样起点。纯输入策略和真实队列验证这些边界；实际 wx 射线及曲面简化仍以源码复用和界面复测核对。

本轮证据保存在 `out/gpu-paint-height-triangle-20261015/`。完整运行须联合验证此前的大模型 Brush、720 面细长锥体横纵拖曳及 connected Fill、Region span、耗材追加、历史和重入用例；针对性通过不能替代完整套件通过。

## 大模型连续第三笔高度擦除的私有前缀恢复

复现：导入 `D:/tmp2/test-gpu-paint-3mf/test-840M-model-large-area-paint-new-save-8.3mf`，使用高度 8 的 ShiftLeft 连续擦除，前两笔提交成功，第三笔暂停。PID 45264 的原日志中，冻结 Height 的私有 candidate 已验证到 160 条，READY 保持 64 条，二者属于同一 wire epoch；没有 WORK cursor、在途 dispatch 或重定位。追加 arena 的迁移计费使 scratch 需求达到 272613584 B，超过固定 256 MiB（268435456 B）4178128 B；总 residency 1200554196 B 仍低于 3154116608 B。旧 idle 恢复门禁要求 READY 不落后于 candidate，因而在尝试回收 frontier 前直接拒绝。原 Page 和历史虽保留，待处理擦除却进入 `exact_commit_failed`。

修复仅为已冻结、原生 Height 私有排空的合法前缀增加受限恢复条件：candidate 与 READY 都须通过原有完整输入、epoch、serial、target 和 prefix hash 校验，且没有 WORK、在途 GPU 操作或重定位。candidate 领先 READY 时，可以只退休空闲 frontier 和可重建 patch，再按原预算重试；两张 COW 图像、证据、Page/owner/history、已上传 descriptor/root/history arena 和已接收输入必须保留。生产 256 MiB scratch、总内存限额、Height 精度、Brush/Region 的恢复规则均未提高或放宽，不能容纳最小合法状态时仍明确失败。

新增 `gpu_paint_height_private_scratch_gl`，通过现有隐藏 OpenGL exe 的 `--height-private-scratch-only` 入口运行，一个场景记录完整阶段指标。旧库 RED 使用最初的 722 面圆锥夹具：先真实 GPU Height100 涂色，随后 Height8 擦除，经真实 checkpoint、wire compaction/rebase，得到 wire base 3、READY 1、已验证 candidate 2，再注入 16 MiB scratch。旧生产库精确失败为 `HEIGHT_PRIVATE_PREFIX_SCRATCH_RED`；该源码保存在 `HeightPrivateScratchReplay.red.hpp`，失败结果位于本轮 `gl-red/`，不计作通过。

正式 GREEN 用例进一步扩展为连续三笔：合法 root-uniform 涂色 annotation 经实际 `AuthorityReloadImport` 和 StoreProjection 成为 history0 前驱，同一 owner 顺序提交 lower-Z 为 5、13、21 的 Height8/target0 擦除。前两笔使用普通生产选项，第三笔以夹具限定的 checkpoint/slice 和 16 MiB quota 复现同一合法私有前缀状态；默认生产精度保持。私有状态必须来自真实 GPU poll，禁止手动设置验证标志。恢复前后逐字节核对四个已上传 GPU arena 前缀，并核对全部 CPU history、READY/candidate、owner 和队列不变。三条完全相同的冻结 wire 另在无压力参考 owner 中运行，每笔完整 canonical Page 必须相等；显式 400 万节点参考上限只约束测试投影。独立有理源重心查询验证擦除区域及远端原色 2，Undo3/Redo3 逐笔恢复完整快照和原 receipt，最终 native history3、队列清空且原 annotation 未改。

本机 `focused-gl/` 已通过该扩展场景：第三笔仅恢复一次，退休 50331968 B 临时缓冲，后续实际 scratch 峰值 16777160 B，保持在 16777216 B 夹具预算内。RED 与 GREEN 的前驱和执行长度不同，不能将故意提前失败的 RED 耗时与完整 GREEN 耗时计算性能速比。针对性通过仍须联合完整 53 项，包含已有大模型 Brush、原 720 面锥体拖曳/Fill、Region span、Height/Triangle 后续 Brush/Fill、耗材、重入和历史回归。

当前真实 3MF 与此前在 facet234 被严格 importer 拒绝的旧资产不同，不能借用旧 STL-equivalent 结果替代其已有涂色。可选 CPU target `gpu_paint_large_height_asset_probe` 直接使用生产 `load_bbs_3mf` 单次加载，再以实际 GUI 已准入的私有配额完整导入原 annotation；不丢弃涂色、不退到 geometry-only，也不自行重复读取或解析整份大 XML。它没有注册为 CTest，可单独构建和运行：

```powershell
cmake --build out/vscode-win-release/build --config Release --target gpu_paint_large_height_asset_probe
& .\out\vscode-win-release\build\tests\gpu_surface_paint\Release\gpu_paint_large_height_asset_probe.exe "D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf" out\gpu-paint-large-height-erase-20261015\actual-asset-import.metrics.json
```

本轮该 CPU 探针两项通过，进程总耗时 27.74 s；实际 8461756 面、4244886 顶点、2420040 个有 annotation 的源面，完整保留 99472248 个 source/canonical nodes，原 annotation token `15439889346104766820` 与 timestamp 不变，且未创建历史。证据为 `actual-asset-import.metrics.json` 和 `actual-asset-import.result.json`。这只证明当前资产的生产加载及原涂色精确导入；真实大模型连续三笔 GPU 擦除另行归档于 `actual-gpu-height-v3.*`；CPU 导入和 GPU 回放分别验收。

实物 GPU 回放的 V1/V2 曾关闭 native Height 作为参考，第一笔 logical/root 计数分别相差 25280/199；失败记录保留在 `actual-gpu-height.*` 和 `actual-gpu-height-v2.*`，不能计作通过。关闭该路径也会取消完整 Height 输入的精度证书，因此它不能作为要求逐节点完全相等的调度参照；既有 Height 精度用例仍按误差界验证这项优化。当前 V3 改为两个独立 owner 使用完全相同的生产选项、冻结证明和 typed wire，每笔先核对完整前驱与输入 hash，再要求完整 canonical Page、语义 identity、远端原涂色及 Undo/Redo 一致。它是实物可重复性的补充验证，不是独立压力 oracle；小型 CI 用例的压力/无压力精确参考仍保留。V3 已通过下述实物重复执行验收。

本轮所有原日志、旧库 RED、扩展 focused 结果、源码及预算证明保存在 `out/gpu-paint-large-height-erase-20261015/`。`RegressionMetrics.hpp`/统一 runner 分别记录 builder、partition、wire append、GPU 工作排空、receipt 准备、参考投影及 Undo/Redo 的阶段耗时、进程 commit/working set、paint host 计费和 requested GL 分配/释放账本；后者不是物理显存，参考投影和只读字节核验也不是界面点击延迟。有限超时及预算是硬门禁，没有据此宣称达到交互速度阈值。自动用例不驱动真实 wx ShiftLeft、完整应用 Undo 栈或 gizmo 退出/重入；722 面夹具以及实物的确定性输入均不声称重放缺失的原始鼠标轨迹。

实物 V3 的 5 个场景全部通过：原 3MF 完整涂色导入，三笔 8 mm 确定性 world-Z 擦除各自在两个独立 owner 中执行，三组完整 canonical snapshot、Page semantic identity 和远端原色相等，随后 Undo3/Redo3 恢复原 receipt。第一带实际触发一次空闲工作区回收，原生执行工作区峰值 267502912 B 小于固定 268435456 B；生产精度及 checkpoint/slice 默认选项保持。测试进程 151.44 s、Windows Job commit 峰值 10725220352 B，包含两条链、六次约一亿节点完整投影及比较成本，不能当作界面单次内存或物理显存。记录各笔 drain/receipt/投影时间并保留原 annotation token；这验证确定性输入，未重放日志中缺失的原始鼠标位置。完整 53 项结果以本轮 `full-regression/` 报告为准。

## 涂抹后调整剖面再执行填充

复现：35 mm、12 面立方体完成 Brush 或 Height 涂色后，调整剖面，再点击“边沿检测”或“连接相同颜色”填充。旧 native 入口直接拒绝活动剖面；既有 Page/history 的 CPU 降级门禁正确阻止随后回退，因此点击未进入有效队列。修复让有限剖面通过生产共享输入策略，将接受时的 plane 冻结到 queued stroke，再交给只读 leaf 连通查询和原 RegionCells GPU Page 提交；overhang-only 仍不支持，活动非有限 plane 仍拒绝。

选择规则沿用原 CPU bucket：seed leaf 无条件保留；传播到同色邻居前，检查该叶实际三个顶点，任一 `normal.dot(vertex)-offset > 0` 即拒绝该邻居。等号可见，不增加 epsilon、不裁切拓扑、不按源面或中心点整体过滤；零向量和非单位有限法线保留旧比较语义。多个 seed 的结果取有向可达集合的并集。生产精度、预算和此前 Height 私有前缀恢复的 Working Runtime 保持不变。

`gpu_paint_connected_fill_cells` 扩为 12 个场景，新增 aggregate 对照原 CPU bucket，验证跨剖面的 seed 例外、隐藏邻居阻断、精细可见子叶、平面等号、不同法线、多 seed、no-op、预算及非法 plane 的失败原子性。`gpu_paint_clipped_fill_gl` 的 4 个场景分别验证 Brush/Height 前驱与两种填充模式的全部组合：真实 GPU 前驱 Page、sealed clipping 输入、完整 canonical CPU 参照、clip 17.5→8 的重新选择和 redo 分支、no-op、Undo/Redo、隐藏区域原色保护，以及真实 renderer/FBO 当前颜色和隐藏像素；关闭剖面后原隐藏颜色须重新显示。该用例使用隐藏上下文和隔离配置，不自动驱动 wx 鼠标/剖面滑块，也不生成 ObjectClipper 截面盖帽。

旧库 RED 证据保存在 `out/gpu-paint-clipped-fill-20261016/`：CPU 12 场景仅新增场景失败，GL 4 个组合均触发 `CLIPPED_FILL_CONTEXT_RED`。同一 SFINAE 测试源码在旧 API 上实际执行选择和 GPU 提交，先确认结果等于未剖面 CPU 对照、再确认不同于剖面 CPU 参照，不能仅以缺少新参数判失败。完整旧 header 保存在 `ClippedFillReplay.old-red.hpp`；GREEN 仅额外检查实际共享 admission 策略，差异记录于 `green-policy-test-delta.json`，全部原 canonical/FBO/history 断言保留。RED 的预期失败不计作回归通过，最终结果以本轮完整 runner 报告和逐场景产物为准。

阶段 elapsed、进程 working set/commit、paint host 计费、CPU 选择 workspace 及 requested GL 分配分别记录；CPU workspace 证据还保留实际邻接、位图、frontier、seed cache 和输出容量。它们不代表物理显存；完整 oracle 投影、FBO 比较和进程启动成本也不等于单次界面点击延迟。此回归必须联合此前大模型 Brush、细长锥体 Fill、Region span、Height/Triangle、耗材、重入和历史用例验收。

## 大模型填充后的应用 Undo、退出和重入

复现链包含两个边界：应用序列化期间暂缓 native annotation import，却误进入新的 CPU Selector 扩展；以及真实 `ReadyImported` 的非空 StoreProjection 前驱经过 native Page 填充后，Model Undo 已完成 GPU residency 的 `Prepared`，但原 Published 注解证明不能完成私有 baseline/Registry 交接。另一个永久回归锁住第二笔只读 CPU 投影替换 Page Value 后，旧弱 checkpoint 仍能通过完整 Page 来源证明定位实际保留的新 Value。修复保持原 StoreProjection 权限类别、完整注解与 native redo，不通过保强引用、伪造拓扑或 CPU 回退掩盖问题；永久证明不匹配应明确拒绝，避免逐帧无限准备。真正独立 seal 的 FullTopology 证明只可在同源 CPU 层级、同值、同 token 且最终 Model epoch 仍有效时升级导入证明。 首次本地 compatibility 发布可按既有生产合同更新 annotation timestamp，测试严格核对 reported changed 标志、新 epoch 与 PublishedRecord 同步；已有 Published 同值基线则必须报告 unchanged 并保留 epoch。两类都要求 payload/token、owner 和历史不变，过期的捕获 epoch 均须在最终发布前原子拒绝。

`gpu_paint_page_projection_history_rebind` 包含 3 个计量场景：原 5 项合同聚合、真实 exact import → 两次 Page/Model 发布 → Model annotation assign → 私有注解/Registry/owner 交接 → Undo2/重入/Redo2，以及初次 CPU origin 和 Undo 返回 origin 的强证明升级、错误 token/mesh/等值独立副本/过期 epoch 的原子拒绝。`gpu_paint_entry_reentry_memory` 第 12 场景用真正 Restore API 验证序列化时仅延迟 import，之后恢复精确导入；共享 disposition 不选择不可承受的 CPU 扩展。新增 `gpu_paint_imported_origin_history_gl` 用真实 35 mm 立方体、已涂色 import 前驱、两次 sealed EdgeFill30 源命中、GPU Page/Model 发布、production pipeline Prepared→注解证明→owner commit→residency install，验证完整 CPU bucket canonical 参考、弱 Value 替换、Undo2/Redo2、退出资源释放/ReadyDurable 重入和当前 renderer/FBO 像素。自动化驱动生产 API 和应用历史方向策略，不直接驱动 wx 鼠标、Plater Undo 事件或完整应用序列化。

本轮证据在 `out/gpu-paint-large-fill-undo-20261016/`。有效旧库 CPU RED 是真实导入前驱丢失的 `IMPORTED_PROJECTION_ORIGIN_HISTORY_RED`；旧库 GL 诊断在两笔 native Fill、正确 Model token 和真实 GPU Prepared 后先发现 Page Value 弱 checkpoint 丢失，未到 origin RED marker。这两项分别记录，早期夹具前置失败也保留且不计为有效 RED。GREEN 新增 typed proof、升级/拒绝、Entry 和弱替换断言，差异保存在 `green-test-delta.json`；最终通过状态以归档 runner 和 metrics 为准。

可选完整 STL 验证使用同一 GL 入口，仅在进程设置下列环境变量时启用，须在全量回归前移除该变量：

```powershell
$env:CREALITY_GPU_PAINT_TEST_IMPORTED_ORIGIN_ASSET_PATH = 'D:/stls/test-orient-3.stl'
powershell -NoProfile -ExecutionPolicy Bypass -File tests/gpu_surface_paint/run_regression.ps1 -BuildDirectory out/vscode-win-release/build -TestRegex '^gpu_paint_imported_origin_history_gl$' -SkipBuild -StageShaderResources
Remove-Item Env:CREALITY_GPU_PAINT_TEST_IMPORTED_ORIGIN_ASSET_PATH
```

实物模式单独报告为 `gpu_paint_actual_imported_origin_history_gl` 的 3 个场景，不计入默认 55/151：一次完整加载/选区、既有非空涂色前驱链，以及独立的真实空白入口链。production 修复式 STL reader 保留完整 8461756 面并记录几何 hash，最多 32 个确定性源面重心候选用原 CPU Edge30 选择三个非空、互不相交且各不超过 65536 根的区域，首区实际 CPU 涂色作为精确 import 前驱，再以两个源 samples 驱动 native GPU 填充及同一 Undo/close/reentry/Redo/FBO 链。实际选中的源面、坐标、barycentric、区域大小和全部探测结果写 stdout；不存在合法见证时明确失败，不替换简化模型。完整参考上限 1600 万节点仅约束测试 oracle，production 精度、256 MiB scratch 和源几何计费后的采样总预算保持原合同。该确定性输入不声称还原日志缺失的鼠标轨迹或原 639381 根注解。阶段耗时分开记录投影、独立 CPU 参考、只读 region resolve、typed transport、GPU work、Model/Registry 发布、历史交接和 FBO；进程 working set/commit、paint host、requested GL 账本各自报告，均不等同物理 VRAM 或界面点击延迟。

## 空白 STL 两笔填充后的第二次 Undo

最新 PID 33884 的链与前述非空前驱问题不同：空注解入场返回 `EmptyLegacyValue/NotApplicable`，两笔填充的 `hierarchy_authority_volumes=0`，均走 CPU。第一次应用 Undo 后，序列化先延迟导入，再把第一笔的 968514 个涂色根导入为新的 Published、history0 前驱；第二次 Undo 回到此前真正的空 Model 快照，旧 Registry 在这个刚建立的导入 epoch 中找不到它，返回 `HistoryNoMatch/AnnotationMismatch`，随后退出涂抹。不能用“两笔 native Page 后 Undo”或预先发布 FullTopology 空 Store 的旧夹具代替此入口链。

显式 native 入口允许真正空注解经过正常 host/GPU 两阶段准入，生成精确 Published 空前驱；默认 legacy 空入口仍为 NotApplicable，非法 bits 和预算不足仍原子拒绝。跨首次导入的应用 CPU 快照使用 Registry 签发的短期导航凭证：实际快照方向/目标、Published exact-import seal、同一 CPU 层级的正式 StoreProjection 和未变化的 history0 必须同时成立。目标完整 exact CPU 值准备完成前，只在私有 Registry 中退役旧导入，保留 live Registry、旧 owner 和 Model；随后沿既有 per-volume 合同安装 CPU 目标及 Registry，再准备 GPU 显示，由 entry conversion gate 阻止未完成画面暴露。这不构成新增的 GPU 或全 volume 原子事务。当前 native Page、任何内部 Store/Page Undo/Redo、FullTopology 或过期 scope/token/epoch 均不得借此退休；无凭证的未知注解仍严格拒绝。生产默认精度、256 MiB scratch 和 Working Runtime 不变。

`gpu_paint_entry_reentry_memory` 由 12 扩为 14 场景：新增真实空注解 RuntimeRestore/严格发布准入，以及原 CPU bucket 两笔 Model 快照→Undo1 序列化延迟/实际异步导入 history0→Undo2 空快照→Redo2。额外门禁锁住正常 GPU/host 预留、非法空映射、独立等值 CPU 副本、跨边界或错误目标、旧 token/epoch/seed/Registry 凭证，以及目标导入失败后的输出/Model/Registry 原子性。`gpu_paint_imported_origin_history_gl` 由 1 扩为 2 场景；新增空 Model 经实际 RuntimeRestore 和 `stage_persistent_hierarchy_preview`/GPU poll 取得 Page owner，再完成两笔 sealed native EdgeFill30、完整独立 CPU canonical 对照、Undo2/Redo2、资源释放后的 ReadyDurable 重入和真实 renderer/FBO。该空入口没有手动 seed 或 FullTopology 预发布；native 当前状态和 cursor0 保留 redo 时均禁止 CPU 快照退休。

有效旧库 RED 保存在 `out/gpu-paint-second-undo-origin-20261016/old-red/`：Entry 原 12 场景通过，新增两场景分别精确触发 `EMPTY_ANNOTATION_NATIVE_ENTRY_RED`、`CPU_SNAPSHOT_BEFORE_NATIVE_IMPORT_RED`；GL 原非空链通过，新空入口触发 `EMPTY_ANNOTATION_NATIVE_GL_ENTRY_RED`。旧 GL 在入场即失败，不能声称它已执行后续两笔 native Fill。三份旧测试源码单独保存在 `valid-old-red-test-sources/`，GREEN 新字段、导航工厂及负向门禁的差异见 `green-test-delta.json`；最终结果以本轮 runner 及逐场景产物为准。

可选实物第 3 场景复用上述命令和一次生产 STL 加载，保留完整 8461756 面。它使用已独立确认的两个互不相交 Edge30 源面区域，从真正空注解执行同一 native 入场、两笔填充、Undo2/重入/Redo2 和独立 FBO 链；逐根核对颜色，并要求全部未选源面保持默认色。每个选区最多 65536 根、测试 oracle 最多 1600 万节点；这是完整几何上的有界选区验证，不声称重放原 968514/639381 根笔画或原鼠标轨迹。

自动化覆盖真实 Model 快照赋值、生产快照方向策略、Registry 凭证、RuntimeRestore、异步导入及 GPU/显示生命周期；未直接驱动 Plater Undo 事件、完整应用 serializer、私有 Gizmo heartbeat 或 wx 鼠标。应用回调和队列空闲接线另以源码与现场日志核对。阶段 elapsed、完整进程 working set/commit、host 所有权和 requested GL 高水位分开记录；含独立 oracle、FBO 和初始化成本，不是界面第二次 Undo 的点击延迟或物理显存。
