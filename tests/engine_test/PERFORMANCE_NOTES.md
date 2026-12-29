# 切片引擎性能优化记录

本文是历史实验记录，保留当时的提交、埋点名称、目录和命令，不代表当前测试框架接口或基线状态。当前框架以性能回归和模块回归为核心，G-code 对比、稳定性分析、多核分析、资源统计为辅助能力；现行用法见 [README.md](README.md)，实现约定见 [DESIGN.md](DESIGN.md)。历史实验目录不保证仍存在，不应作为主构建依赖或新的输出位置。

## 本轮收尾与提交范围（2026-10-15）

本节只整理当日相对 HEAD 尚未提交的改动；后文的历史累计优化不重复计入本轮收益。

- 算法：仅保留有机树影响区域的合并子树调度。相邻桶配对、叶桶大小、奇数桶进位、AABB 排列
  和几何业务条件不变；父任务等待自己的两个子树，不再等待同一轮的全部桶。
- 诊断：现有传播性能作用域补齐 object_id 与 sample_id，便于区分对象和层；这不是独立算法收益。
  原来的 merge.leaves / merge.rounds 被 merge.tasks 替代，整体 merge 指标保持不变。
- 文件：代码仅涉及 TreeSupport3D.cpp / TreeSupport3D.hpp，文档仅涉及本文件；没有基线更新。
- 收益：既有 ABBA 各 6 次采样中，organic2 / multiobject 关键对象的 merge 分别下降 19.7% / 17.6%。
  整段 process + export 的观测变化含导出波动，不将其全部归因于本次优化。
- 验证：已有 6 个支撑模块回归通过记录；最近撤销路线探针并恢复编译后，3 个有机树案例再次通过。
  合并归约树在 1～1000 个桶时与原逐轮配对一致。收尾只清理空白与文档，不重新编译或重跑同一实验。
- 撤销：多对象准备/支撑流水线、increase 复制/重复计算、局部查询缓存和候选路线均未进入保留代码。
  相关临时开关、探针、TLS 绑定、候选缓存和额外函数参数均已撤销。
- 追溯：原始补丁、DLL、日志、Tracy 与 JSON 数据保留于已被 Git 忽略的
  build_Release/perf-experiments/20261015，不作为产品源码或本轮提交内容，也不在本次收尾中删除。

## 有机树候选骨架路线的覆盖率评估（2026-10-15，未实施新算法）

本轮只做 shadow study，不将候选路线写入支撑输出。候选仅使用 generate_initial_areas 之后保存的
初始状态与初始影响区内选出的接触点，不使用原算法最终骨架或落点来构造路线。模式 1 尝试垂直
直达热床；模式 9 在失败后尝试 8 个固定方向的直线，根部偏移限制为 10 mm 和慢速移动锥半径
一半的较小值。它不是带绕障搜索和共享树干的新路由算法，失败不能证明其他路由算法不可行。

验证沿整条候选路线逐层进行：使用原半径公式增长未合并树枝，按原规则计算底部增粗；每个层间
段以相邻层较大实际半径作包络，检查两层的 collision 和 FastSafe/buildplate avoidance；斜向段
还检查 wall restriction、慢速移动上限及 dont_move_until。检查包含端点、所有轮廓边交叉和边界
接触，不能只检查端点。XY 使用常规间距，raft 场景不接受候选。半径包络与安全模式较保守，
所以统计是该有限候选集的可认证覆盖率，不是所有几何可行路线的上限。

原路径传播完成后才运行验证，以免影响原传播工作计时；查询可能受原过程缓存预热，因此验证
耗时不是冷启动新算法耗时。未生成新支撑、未验证新输出的最终覆盖/材料/实物质量；6 个模块
回归通过只证明 shadow probe 没有改变原算法输出，不能解释为候选支撑通过了质量验收。

三个有机树案例各重复 3 次。斜向模式另补齐顶端禁止提前移动约束后，再独立重复 3 次，候选
通过数不变；最终斜向数据取 motion-checked。下表是接触点通过数/总数与验证墙钟中位数，
多对象各对象并发，不能把其耗时相加作为整段等待时间。

| 案例/对象 | 垂直通过 | 最多 9 条直线通过 | 垂直验证 | 9 候选验证 |
| --- | ---: | ---: | ---: | ---: |
| organic2 / 0 | 1620/2522（64.2%） | 1718/2522（68.1%） | 120.691 ms | 439.839 ms |
| multiobject / 0 | 1620/2522（64.2%） | 1718/2522（68.1%） | 120.534 ms | 467.958 ms |
| multiobject / 1 | 41/879（4.7%） | 55/879（6.3%） | 3.427 ms | 4.950 ms |
| multiobject / 2 | 316/580（54.5%） | 374/580（64.5%） | 15.871 ms | 72.180 ms |
| organic / 0 | 41/879（4.7%） | 55/879（6.3%） | 2.031 ms | 4.428 ms |

第一版设计要求候选对象失败时整体回退。本轮所有对象都有未通过的接触点，因此在这个回退契约
下，没有一个完整对象可以跳过原传播；可实际替代的对象数为 0，不能据接触点通过率预测加速。

为解释共享树干的影响，还使用原传播图做离线归因，绝不将其当作候选搜索输入。organic2 原图
有 92 个带初始接触点的连通分量；垂直模式只有 37 个分量的全部接触点通过，包含 443 个点；
9 候选为 38 个分量、461 个点。虽然通过点数达到 68.1%，完整分量对应的 increase 节点累计
工作计时占比仍仅约 16.1%。multiobject 对象 0 相应为约 16.2%，对象 2 约 24.7%，对象 1 与
organic 均为 0。所有这些案例均没有“原本只有一个接触点且已连接热床”的合格独立分量。

节点累计计时含 TBB 调度/抢占影响，且不含 merge 的空间任务成本，不是阶段墙钟，也不能按比例
直接计算 process + export 收益。原图分量是在执行原算法后才知道的；即使全部点通过，也尚未
证明可以提前识别并替代该分量，同时保持原合并质量。不能把 16.1% 当作已经可实现的节省。

对全部通过的分量，独立候选枝干的截面体积代理约为原传播图的 3.1～5.9 倍。该代理只按节点
半径积分，未扣除枝干交叠、未包含实际切片和挤出，不是耗材增长测量；它仅提示“每个接触点
独立落地”可能丢失共享树干的效益，不能据此宣称真实材料增加相同比例。

结论：不实施这种有限直达路线作为通用骨架替代器。完整认证并不免费，而局部通过又与未通过
接触点共享树干；整对象回退下没有可替代对象。若未来继续研究，必须真正解决绕障、模型落点、
共享树干与半径重新验证，而不是继续增加直线方向、放宽安全条件或把已知骨架当作可免费获得。
本次未修改正式基线、未提交；探针、节点计时、TLS 绑定与环境开关均撤销，并验证源码归一化
哈希与实验前一致。原始采样、临时补丁和 summary.json 位于
`build_Release/perf-experiments/20261015/route-study`。

## 有机树局部差集查询的包围盒复用（2026-10-15，未保留）

本轮只测量 `create_layer_pathing` 的 increase 路径中，8 处局部 `diff_clipped` 调用点；
未覆盖整个切片引擎所有 Clipper 调用。原函数先按 subject 包围盒裁剪 clip，但每次仍扫描全部
clip 顶点。临时探针分别计时原裁剪、后续 diff、包围盒准备和候选裁剪，并逐项比较裁剪结果。
两案例各测量 3 次，所有裁剪结果比较均一致；探针始终返回原算法结果。

| 每次切片的工作量 | organic2 | multiobject（全部对象合计） |
| --- | ---: | ---: |
| 局部差集查询次数 | 169586 | 242204 |
| 原扫描顶点累计 | 104963412 | 112057590 |
| 包围盒候选顶点累计 | 24346610 | 27536805 |
| 可排除顶点比例 | 76.8% | 75.4% |
| 原裁剪累计计时中位数 | 426.724 ms | 502.718 ms |
| 候选裁剪累计计时中位数 | 264.193 ms | 340.287 ms |
| 原 diff 累计计时中位数 | 690.038 ms | 969.554 ms |

以上计时是各查询分段的累计墙钟时间，包含线程调度影响，不是阶段墙钟，不能直接除以整段
`process + export` 宣称收益。初始共用 map 的逐查询互斥查找累计成本高，因此未拿这种方案
作为正式 A/B 原型。每次查询平均只有约 6 个轮廓，也不足以支持直接引入重型空间树。

随后只验证一个轻量原型：在本次对象传播生命周期内，各工作线程复用不可变轮廓的包围盒；
少于 4 个轮廓走原函数，其他查询先做包含边界的包围盒筛选，再按原轮廓顺序调用完全相同的
裁剪和 diff。包围盒包含整个查询区域的轮廓、孔洞绕向、safe_union、偏移及薄区域保护均不变。
工作线程各自缓存仅包围盒、不复制多边形，避免逐查询共享锁；缓存准备/查询/销毁成本均计入 A/B。

同一 DLL 使用等长临时环境值 0/1 切换，两个路径分别预热，然后 ABBA × 3，每路径每案例
采样 6 次。原型全部 6 个支撑模块回归通过。以下阶段数据固定取 object_id=0；整段数据先按
每次 process 与 export 相加，再取中位数。

| 指标 | organic2 原版 → 原型 | multiobject 原版 → 原型 |
| --- | ---: | ---: |
| increase 各层累计 | 367.132 → 291.002 ms | 417.157 → 380.073 ms |
| create_layer_pathing | 602.203 → 537.325 ms | 660.160 → 660.756 ms |
| 对象支撑总耗时 | 2330.635 → 2290.230 ms | 2619.333 → 2590.871 ms |
| Print::process | 3631.026 → 3584.723 ms | 4770.749 → 4721.244 ms |
| process + export | 6206.279 → 6064.113 ms | 8326.546 → 8289.578 ms |

单对象 increase 中位数下降 20.7%，三组配对均下降；process 下降约 1.28%，不能否认局部有效。
但整段下降 2.29% 还包含未修改的 export 波动，不能全部归因于本次查询优化。多对象的完整传播
阶段几乎不变（+0.09%），process 三组配对为回退 0.30%、回退 2.74%、改善 0.93%；整段三组
为改善 0.09%、回退 6.24%、回退 0.74%。其整段中位数仅减少 36.968 ms（0.44%），小于原版
MAD 170.929 ms，不能据此确认通用净收益。

结论：存在局部扫描浪费，但没有验证出足够稳定、能覆盖多对象的整体收益，不引入通用几何查询
缓存，不继续调阈值或更换空间树。已撤销本轮探针、缓存、函数参数及环境开关，保留此前已验证
的合并子树优化；未更新正式基线、未提交。脚本、补丁、查询计数、同二进制标识和所有采样位于
`build_Release/perf-experiments/20261015/geometry-query`，其中 `runtime-ab` 为正式性能对比。

## 多对象准备/支撑流水线（2026-10-15，未保留）

确认 `Print::process` 已并发执行填充与支撑，各对象支撑也已经并行。新的候选点是全局
prepare_infill 屏障：多对象案例的首对象准备完成后，约等待后续对象 128～151 ms 才启动支撑。
准备阶段只修改各自对象的分层/填充区域；overhang_optimization、无支撑对象和增量重切的
原有串行回退条件均保持不变。实验只允许对象自身准备完成后启动其支撑，仍按原顺序生成填充，
并保留后续 ironing / lift / simplify / wipe tower 前的等待。

第一版把准备好的支撑提交给 TBB。两构建 A/B 看似使多对象整机减少 0.85%，但未命中新分支的
单对象对照也减少 6.8%，不能可靠归因。因此改为同一 DLL 中用等长的临时值 0/1 切换旧/新调度，
预热后执行 ABBA × 3，每路径每案例各采样 6 次。第二版进一步用等长值 0/2 对照：首个实际切片
对象的支撑留在调用线程，其他对象的准备、支撑和填充在后台进行；隔离根对象内部的 TBB 等待，
避免其等待时执行无关的后台长任务。

以下是多对象案例各自同二进制对照的中位数，不跨不同轮次相减；阶段数据固定取 object_id=0。

| 指标 | 提交工作线程：旧 → 新 | 保留调用线程：旧 → 新 |
| --- | ---: | ---: |
| 准备结束到支撑启动 | 131.788 → 0.069 ms | 136.979 → 0.030 ms |
| 对象支撑总耗时 | 2489.705 → 2758.363 ms | 2687.633 → 2800.300 ms |
| Print::process | 4664.062 → 4731.758 ms | 4849.994 → 4825.642 ms |
| process + export_gcode | 8097.735 → 8288.845 ms | 8866.533 → 8897.885 ms |

前者整机中位数回退 2.36%；后者 process 仅减少约 0.5%，整机变化约 +0.35%，小于 MAD。
两版都真实消除了启动等待，但支撑自身耗时增长，没有形成可保留的净收益。不能把对象准备后的
等待直接当作同等的可节省整机时间，也不能仅凭两次构建的总时间认定调度收益。

两版各自 6 个支撑模块回归通过，多对象完整语义 G-code 与临时对照一致。最终撤销所有流水线
原型、临时运行开关和两个观察点，不修改项目基线，不提交代码。源码补丁、二进制标识、日志和
完整 CSV/Tracy/逐次数据位于 `build_Release/perf-experiments/20261015/object-pipeline`；
其中 `runtime-ab` 和 `caller-ab` 才是各自排除构建差异后的正式实验依据。

## 有机树 increase 单次尝试去重与去复制实验（2026-10-15，未保留）

本轮基准包含已经验证的合并子树调度优化。先核对历史记录：约 95.5% 的元素第一次策略即成功，
所以不再重复策略重试缓存实验。随后验证半径检查生成的原始差集能否在最终采用半径时复用，
并保留原来的 safe_union 规范化步骤。单对象 organic2 只命中 69 次，多对象合计 193 次，
工作量太小，不值得增加节点局部缓存，原型和临时原子计数、日志均已撤销。

另独立实验普通扩张几何借用只读视图、只有异常超速偏移才持有独立结果，以避免每个尝试复制
已准备好的 offset/父节点轮廓。实验版 6 个支撑模块回归全部通过；两案例各版本先预热一次，
再执行 ABBA × 3，各版本各案例采样 6 次。阶段数据固定取 object_id=0，整机时间按每次
process 与 export_gcode 相加后取中位数。

| 指标 | organic2 原版 → 视图版 | multiobject 原版 → 视图版 |
| --- | ---: | ---: |
| 各层 increase 累计 | 221.699 → 221.863 ms | 260.484 → 284.541 ms |
| 对象支撑总耗时 | 2091.903 → 2115.774 ms | 2349.046 → 2381.279 ms |
| process + export_gcode | 6134.769 → 6223.003 ms | 8170.318 → 8163.580 ms |

单对象 increase 三组配对变化分别为减少 10.3%、增加 4.3%、增加 3.4%；不能只取第一组
作为收益。多对象 increase 中位数增加 9.2%，整机变化不足以确认收益，因此视图原型已撤销。
维持原有几何所有权与策略顺序，不更新任何基线，不提交。复现实验脚本、补丁、计数日志和全部
采样保存在 `build_Release/perf-experiments/20261015/increase-radius` 与 `increase-view`。

## 有机树路径传播交替 A/B 与合并子树调度（2026-10-15）

先单独验证 `safe_offset_inc` 的空碰撞裁剪缓存与空差集跳过。两案例、两版本各预热一次，
按 ABBA 顺序执行 3 组，每个版本每案例采样 6 次。`process + export_gcode` 中位数分别从
6303.280 ms 降至 6238.653 ms（support-organic2，约 1.0%），从 8270.872 ms 降至
8245.623 ms（support-organic-multiobject，约 0.3%）。多对象最后一组方向反转，目标传播
阶段收益也落在波动范围内，因此没有确认足够稳定的收益，已撤销这两处改动。

随后以撤销后的同一版本为对照，单独实验 `create_layer_pathing` 的合并任务结构：保留现有
AABB 排列、叶桶大小、相邻桶配对、奇数桶进位和几何判断，只把逐轮全局屏障换为递归子树依赖。
每个父任务在自己的左右子树完成后立即执行原有合并函数；小于等于 4 个叶桶的子树内联执行。
各子树只写自己的连续存储范围，不复制候选几何、不增加推测合并，也不改变逐层传播依赖。

同样执行 ABBA × 3，以下均为每版本 6 次采样的中位数。多对象阶段数据固定取 object_id=0
（该案例支撑关键对象），不能把重叠执行的对象耗时相加当作墙钟耗时。

| 指标 | organic2 原版 → 子树调度 | 下降 | multiobject 原版 → 子树调度 | 下降 |
| --- | ---: | ---: | ---: | ---: |
| 各层 merge 累计 | 210.961 → 169.311 ms | 19.7% | 224.133 → 184.587 ms | 17.6% |
| create_layer_pathing | 493.899 → 439.874 ms | 10.9% | 572.221 → 549.462 ms | 4.0% |
| 对象支撑总耗时 | 2248.610 → 2084.830 ms | 7.3% | 2533.131 → 2414.054 ms | 4.7% |
| process + export_gcode | 6268.332 → 6182.875 ms | 1.4% | 8389.158 → 8036.914 ms | 4.2% |

总耗时按每次 process 与 export 相加后再取中位数。export 未修改，仍存在明显波动，不能把整机
下降全部归因于合并优化。仅将减少的 merge 耗时除以整机基准，分别约为 0.66% 和 0.47%。
单对象三组配对的 merge 均下降；多对象关键对象六次 merge 均小于对应原版，其他对象仍存在
调度长尾和局部回退，不能据此宣称每个对象的每个阶段都改善。

原版与原型各自 6 个支撑模块回归通过，原型另追加两轮 organic2 和 multiobject 模块回归。
同时对 1～1000 个桶验证递归树与原逐轮配对树完全一致。子树调度保留，未更新模块/性能基线，
未提交代码。原始 CSV、Tracy 捕获、逐次数据、A/B 脚本及补丁位于构建目录下
`build_Release/perf-experiments/20261015/safe-offset` 与 `merge-dag`，避免再次重复这些实验。

本文记录已经完成验证的性能优化及后续候选热点。这里的数据用于开发决策，不代替
`performance-record` 建立的正式性能基线。

## 研究方向索引

这份索引用于区分已经实施、已经验证但不采用以及尚未系统研究的方向，避免后续重复实验。

### 已提交并保留

- `draw_circles` 按层并行、首层安全偏移并行，以及经过几何审查的局部 Clipper2 偏移。
- `generate_toolpaths` 空轮廓提前退出、下层覆盖按已知需求并行准备、裁剪几何包围盒缩减、常规路径逐层独立调度，以及跳过无效的最小墙数 offset。
- `drop_nodes` 碰撞与避让缓存复用、Polygon 重叠包围盒预筛选、平滑输入复用、空组跳过和整层传播任务化。
- 树支撑中间区域从 `SupportLayer` 解耦到 `TreeSupportAreas`，并采用独立结果槽和确定性发布。
- 支撑模块指纹、阶段性能采集和线程数扩展性分析已经能够为结构重构提供正确性与性能约束。

### 已验证但不采用

- 对 `support_new` 中的 Clipper1 `offset2_ex` 做全局 Clipper2 替换：输出发生变化且没有确认整体收益。
- 为 `plan_contour_support_paths` 预计算所有层的下层覆盖：会重新引入大量无需求层的空算。
- 继续优化 `resolve_contour_support_edge_graph`：它不是 contour plan 的主要耗时来源。
- 将 contour plan 直接按层并行：本层产生的 `paths_to_support` 是下一层输入，存在真实的向下传播依赖。
- 按传播链或空间连通分量并行 contour plan：有效任务宽度和重计算成本不足以支持复杂重构。
- 将 `draw_circles` 与常规路径生成做跨阶段流水线：依赖边界复杂，理论上限不足以支撑这次重构。
- 将 `drop_nodes` 改为按连通分量跨层 wavefront：重计算量集中在少数大分量，低层大量小分量并不承载主要耗时。
- 将 `drop_nodes` 的节点创建改为 `PropagationNodeDraft`，再统一创建和发布：已经完成实验但未形成可保留的确认收益。
- 围绕 `drop_nodes` 节点创建锁做线程本地所有权和统一发布：锁等待存在，但替代结构没有形成稳定的阶段收益。
- 将已经处理的节点延迟到全部传播完成后统一清理：1、8、16 线程下均没有形成确认收益。
- 对 `detect_overhangs` 的 `prepare_layers`、分区器、Clipper2、cluster 构建和 finalize 分别优化：真正的逐层检测已经具有较好扩展性，剩余瓶颈主要是几何操作和固定串行阶段，已有方案没有形成可保留的整体收益。
- 将 infill、支撑和 lift 改为先后执行：现有实现已经并发启动这些任务，串行化不会改善支撑关键路径。

### 本轮已结束的后续评估（2026-10-15）

- 多对象准备完成后提前启动支撑：两种调度原型均未形成确认净收益，已撤销。
- increase 单次尝试去复制、半径校验结果复用：收益不足或工作量太小，已撤销。
- 局部差集查询包围盒复用：单对象局部有效，多对象未确认整体收益，已撤销。
- 初始接触点到热床的有限直线候选：所有对象仍需整体回退，不实施新路由算法。

以上结论与合并子树调度的保留结果分别见前文，不再将这些已完成的方向列为待研究任务。
早期的诊断基础设施、逐层结果槽和有机树阶段拆分也不再列为当前未提交改动；本次范围见开头。
本阶段先收尾，不继续自动开展新的热点实验。有限候选失败不代表所有算法级重构都不可行，
但新的方向应先给出明确的工作量削减和质量依据，不能直接沿用历史记录中的“下一步”建议。

## 有机树分支平滑（2026-09-22）

以 `support-organic2` 为代表案例，对 `generate_tree_support_3D` 完成阶段拆分后，确认
`organic_smooth_branches_avoid_collisions` 的主要浪费来自：每一轮、每个球体都会重新查询相同的
碰撞线段，以及每个球体都执行原子计数、取消检查和进度上报。

保留的优化包括：

1. 为每个 `CollisionSphere` 缓存上次完整碰撞检查位置及保守安全距离。球体在该距离内移动时跳过
   AABB 查询；距离由真实最近线段距离推导，因此不是近似碰撞判断。
2. 完整查询使用额外 1 mm 的探测范围，安全距离取各相关层 `线段距离 - 球体半径` 的最小值；一旦
   检测到碰撞立即清零缓存。
3. 将取消检查、完成计数和进度上报从“每个球体一次”改为“每个 TBB blocked range 一次”，几何
   计算及结果发布顺序不变。
4. 平滑迭代的进度刷新不再在每一轮起止强制执行，仍保留节流上报和最终完成上报。

优化前采样 3 次，优化后采样 5 次；以下使用中位数。两组均为同一 RelWithDebInfo 构建和同一案例：

| 指标 | 优化前 | 优化后 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| 平滑迭代 | 711.923 ms | 67.900 ms | 644.023 ms | 90.5% |
| `smooth_branches` | 746.558 ms | 100.390 ms | 646.168 ms | 86.6% |
| `draw_branches` | 1363.625 ms | 780.410 ms | 583.215 ms | 42.8% |
| 支撑总耗时 | 3394.895 ms | 2814.652 ms | 580.243 ms | 17.1% |
| `Print::process` | 4696.427 ms | 4065.073 ms | 631.354 ms | 13.4% |
| `Print::export_gcode` | 2395.497 ms | 2387.706 ms | 7.791 ms | 无确认变化 |
| process + export | 7091.924 ms | 6423.644 ms | 668.280 ms | 9.4% |

优化后 5 次采样中，process + export 的 MAD 为 101.030 ms，支撑总耗时 MAD 为 44.766 ms，
`smooth_branches` MAD 为 4.830 ms。导出阶段基本不变，收益集中在支撑和平滑阶段。

以下实验因没有收益或改变结果而撤销：

- 修改 nudge 距离公式以及交换碰撞处理与平滑顺序：仍执行 100 次迭代，输出改变且没有性能收益。
- 将每轮融合循环拆成碰撞、平滑两个并行循环：增加一道 barrier，迭代耗时反而上升约 18%。
- 节流 `create_layer_pathing` 的逐层状态更新、用 `small_vector` 保存增长策略：没有确认收益。
- 删除 finalize 中看似重复的 union：`support-organic` 模块输出发生变化，说明两次 union 语义不等价。

最终对 `support-hybrid`、`support-hybrid-ePolygon`、`support-normal`、`support-organic` 和
`support-organic2` 执行支撑模块回归，5 个案例全部通过。当前有机树剩余主要阶段为
`create_layer_pathing` 约 764 ms、碰撞/避让预计算约 553 ms、分支切片约 365 ms；继续优化需要
数据流或任务结构级调整，不再属于低风险局部优化。

## 有机树路径传播与预计算（2026-09-22）

继续以 `support-organic2` 为代表案例，对 `create_layer_pathing` 和 `precalculate` 做独立细分与
多核扩展性测试。最终保留三项不改变几何语义的优化：

1. `create_layer_pathing` 最终发布前，各元素的 `safe_union` 先写入独立结果槽并行计算，再按原顺序
   串行构造下一层元素。输出顺序、父子关系和错误检查顺序保持不变。
2. `precalculate` 将半径任务和 avoidance 任务按预计处理层数从大到小排列，使长链任务更早进入
   TBB 调度；相同工作量使用稳定的类型、半径次序作为 tie-break。
3. 普通 collision 完成后，彼此独立的 hole-free collision 与 placeable area 并行计算；二者完成后
   再进入依赖这些缓存的 avoidance 传播。

优化前、优化后均采样 5 次，以下为中位数：

| 指标 | 优化前 | 优化后 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| `create_layer_pathing` | 764.030 ms | 712.200 ms | 51.830 ms | 6.8% |
| `precalculate` | 553.140 ms | 514.820 ms | 38.320 ms | 6.9% |
| 支撑总耗时 | 2814.652 ms | 2711.558 ms | 103.094 ms | 3.7% |
| `Print::process` | 4065.073 ms | 3952.248 ms | 112.825 ms | 2.8% |

`Print::export_gcode` 不受本轮代码影响，两个采样批次间存在约 260 ms 的独立波动，因此不使用
process + export 判断这三项改动。两个目标阶段、支撑总耗时和 `Print::process` 的变化方向一致。

扩展性测试说明了剩余边界：

- `precalculate` 从 1 线程的 6783 ms 降至 16 线程的 707 ms，加速约 9.6 倍。最长 avoidance
  单任务约 332 ms，而高并行度下 avoidance 阶段约 345 ms，已经接近由逐层依赖决定的关键路径。
- `create_layer_pathing` 的 increase 子阶段从 1 线程 2894 ms 降至 16 线程 346 ms，加速约 8.4 倍；
  但 merge 仅从 415 ms 降至 331 ms。它逐层依赖，而且单层分治合并的有效并行宽度有限。
- 尝试把 merge 限制到 4 线程时，如果使用 4 线程桶划分会改变合并优先顺序和模块输出；保持原桶
  划分则 merge 回退至约 441 ms。因此该实验撤销。

模型表面查询缓存和多读共享锁也未形成收益，均已撤销。若继续显著优化这两个阶段，应重新设计
merge 的“候选计算—确定性仲裁—统一应用”流程，或改进 avoidance 单条逐层传播链中的几何算法，
而不是继续增加线程或缓存。

## 有机树影响区域合并（2026-09-23）

继续以 `support-organic2` 为代表案例分析 `create_layer_pathing` 的 merge 阶段。计数实验显示，旧实现
会在两个待合并集合之间执行完整笛卡尔积扫描：一次切片调用合并判断约 801 万次，其中约 799 万次
仅通过总包围盒检查便被拒绝，真正进入几何相交计算的候选约 1.17 万个。

最终保留五项不改变合并业务条件和优先顺序的优化：

1. 将状态和包围盒等低成本拒绝条件移到模型表面查询之前，只有几何上可能相交的候选才查询近垂直墙面。
2. 在两个集合合并时，为当前目标集合维护动态包围盒索引。索引只负责筛掉必不相交的元素；候选仍按
   原容器索引排序，第一次成功合并后的继续扫描、尾元素换位以及合并后包围盒更新均保持原顺序语义。
3. 对通过总包围盒筛选的候选继续执行 Polygon 分量包围盒检查。较小半径侧按真实半径差扩张；若所有
   分量仍无法到达另一侧，`safe_offset_inc + intersection` 的结果必为空，因此可以跳过 Clipper 运算。
4. 合并后若 `to_model_areas` 的两个输入分别与 `influence_areas` 完全相同，直接复用已经计算出的
   `influence_areas`。代表案例中该条件命中 2334 / 2433 次，避免重复执行同一组增长、相交和合并运算。
5. 若 `influence_areas` 的两个输入就是本次主合并输入，复用主相交结果，并只对这一份结果执行
   `safe_union`，不再重复计算相交后再将两个相同来源的结果合并。代表案例中命中 2292 / 2433 次。
6. 为 `BoxIndex::query` 增加可复用输出缓冲区的重载，merge 的每轮空间查询复用同一
   `std::vector<BoxIndexEl>`，避免在高频查询路径上反复分配和释放临时向量。

空间索引把合并判断调用数从 8,014,590 降至 156,446，减少约 98.0%。优化前后进入模型表面查询、
几何相交、面积拒绝、细薄区域拒绝以及最终成功合并的次数完全一致，说明索引没有漏掉有效候选。

同一案例各采样 5 次，以下为中位数：

| 指标 | 优化前 | 优化后 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| merge | 374.112 ms | 258.016 ms | 116.096 ms | 31.0% |
| `create_layer_pathing` | 745.732 ms | 688.357 ms | 57.375 ms | 7.7% |
| 支撑总耗时 | 2920.056 ms | 2674.971 ms | 245.085 ms | 8.4% |

`Print::process` 和 G-code 导出在采样批次间存在大于局部收益的独立波动，因此不据此宣称总流程收益；
能够直接归因的是 merge 本身约 116 ms 的局部下降。分量包围盒过滤相对仅使用空间索引的版本又使
merge 从 281.837 ms 降至 258.016 ms，增量提升约 8.5%。最终执行全部 5 个支撑模块案例，均通过回归。

在上述三项基础上继续隔离重复几何后，`to_model_areas` 复用使 merge 的 5 次采样中位数降至
237.607 ms；主相交结果复用后进一步降至 211.887 ms。相对三项优化后的 258.016 ms 又减少
46.129 ms（17.9%），相对最初的 374.112 ms 累计减少 162.225 ms（43.4%）。

输出缓冲区复用采用紧邻反向 A/B 验证：merge 从 244.804 ms 降至 230.567 ms（5.8%），其中
`merge.rounds` 从 171.687 ms 降至 161.295 ms（6.1%）。该改动不改变查询结果与候选顺序。

以下实验没有保留：

- 把模型表面查询进一步移动到 Clipper 相交之后：几何计算增加，merge 回退到约 349 ms。
- 为每个元素缓存模型表面查询：收益落在运行波动范围内，并增加元素状态和内存占用。
- 对相同半径候选绕过 `safe_offset_inc`：改变 `support-organic` 与 `support-organic2` 的模块输出。
- 将零偏移且局部碰撞为空的 `diff` 直接省略：模块输出一致，但会改变后续几何的规范化形态，merge
  中位数回退到约 244 ms，因此撤销。
- 为零偏移结果增加按输入多边形缓存：命中率只有约 14%，维护缓存没有形成确认收益。
- 给边界增加线段距离预筛选、缓存聚合包围盒、按半径建立多棵空间索引、裁剪候选 ROI：均增加了
  额外扫描或索引维护，未形成收益。
- 将增长策略容器改为 `small_vector`、缓存空 offset 结果、只读引用代替面积判断前的多边形复制：
  都通过模块回归，但收益落在运行波动内，不作为性能改动保留。
- `increase_areas_one_layer` 的策略计数显示，53,876 个元素中 51,474 个（95.5%）第一次尝试即成功，
  第二次成功 1,654 个、后续成功 748 个，因此不值得为少量重试引入复杂的策略结果缓存。尝试利用上层
  已发布的规范化区域，跳过 `safe_offset_inc` 开头的 `safe_union`，两个有机树模块案例输出一致；但紧邻
  反向 A/B 中 `increase` 中位数由原实现的 315.400 ms 增至 337.170 ms（回退 6.9%）。前置 union
  虽有自身成本，却会降低后续 offset 的几何复杂度，因此该实验已撤销。
- 尝试把最终影响区域的嵌套 `safe_union(A, safe_union(B, C))` 合并成一次三集合安全并集。
  `support-organic` 输出一致，但 `support-organic2` 从 influence area 开始即发生变化，说明中间规范化
  对极薄区域的舍入保护具有业务语义，因此撤销。
- `draw_branches.finalize_layers` 中曾尝试直接用 `layer->lslices` 的多边形作为模型裁剪体，省去每层一次
  `union_`。两个有机树模块案例输出一致；但受机器负载大幅漂移影响，首次 A/B 呈现约 6% 局部收益，
  紧邻 A/B/A 的后两批仅为 222.090 ms 对 220.140 ms（约 0.9%，落入噪声），支撑总耗时仅变化 0.4%。
  该实验没有确认收益，已撤销。
- `generate_branch_slices` 的任务分布统计为 88 棵树、4,930 条分支和 58,806 个路径点；最重树有
  2,809 个路径点，约为平均值的 4.2 倍。仅按路径点数让重树优先进入 TBB 后，分支切片中位数只下降
  约 1.2%，因此撤销该调度实验。后续按分支拆分独立结果槽的结构优化见下节。

### 有机树分支级并行（2026-09-23）

原实现以树为 TBB 任务，同一棵树内部的所有分支串行执行网格挤出、切片和碰撞后处理。代表案例中
虽然有 88 棵树，但 4,930 条分支分布不均，细分报告显示 `slice_mesh + postprocess` 累计 CPU 时间约
6.28 s，而阶段墙钟约 391 ms；28 逻辑核下并行效率只有约 57%。

现实现采用两阶段数据流：

1. 建立扁平的 `(tree_id, branch_idx)` 任务表，每条分支并行写入唯一的 `BranchSliceResult`。
2. 分支计算全部完成后，再按树并行、按原始分支顺序把结果发布到 `Tree::slices`。

因此重计算获得分支级并行宽度，而多边形追加顺序、树内分支顺序和后续 Clipper 输入均保持不变。
全部 5 个支撑模块案例均通过回归；`support-organic2` 三轮无基线稳定性分析中，G-code 和 7 条内部
指纹全部稳定。`support-organic2` 连续两批各 5 次采样，
扁平版本的局部阶段结果一致；以下使用第二批中位数与改动前相邻批次比较：

| 指标 | 改动前 | 分支级并行 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| `generate_branch_slices` | 294.960 ms | 185.150 ms | 109.810 ms | 37.2% |
| `draw_branches` | 709.350 ms | 582.390 ms | 126.960 ms | 17.9% |
| 支撑总耗时 | 2361.750 ms | 2230.904 ms | 130.846 ms | 5.5% |
| `Print::process` | 3626.560 ms | 3501.381 ms | 125.179 ms | 3.5% |

较小的 `support-organic` 也没有任务管理回退：`generate_branch_slices` 从 49.21 ms 降至 24.35 ms，
`draw_branches` 从 87.21 ms 降至 61.31 ms。曾先实现“按树外层并行、树内分支嵌套并行”，随后扁平化
全局分支任务又使代表案例的 `generate_branch_slices` 从 197.11 ms 降至约 184 ms，并去掉每棵树的
嵌套 barrier，最终只保留扁平任务结构。

## 有机树分支切片后处理（2026-09-23）

`draw_branches` 会把每条三维分支切成逐层二维轮廓，再依次裁剪碰撞区域与热床区域。代表案例
`support-organic2` 有 4930 条分支，细分观察表明，`generate_branch_slices` 的主要开销不是网格挤出，
而是每个切片逐层执行碰撞与热床布尔运算。

最终保留两类严格快速路径：

1. 预先计算每层碰撞区域包围盒；若分支切片包围盒与其不相交，跳过 `diff` 以及后续连通分量筛选。
2. 识别轴对齐矩形热床，并为一般凸热床保留顶点包含测试；若切片已完整位于热床内，跳过
   `diff + intersection`。无法证明完全位于热床内时仍执行原逻辑。

使用相同细分观察点的 5 次采样中位数对比：

| 指标 | 优化前 | 优化后 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| 碰撞与热床后处理 | 324.2 ms | 251.8 ms | 72.4 ms | 22.3% |
| `generate_branch_slices` | 337.5 ms | 265.0 ms | 72.5 ms | 21.5% |
| `draw_branches` | 774.2 ms | 690.8 ms | 83.4 ms | 10.8% |
| 支撑总耗时 | 2658.2 ms | 2544.3 ms | 113.9 ms | 4.3% |
| `Print::process` | 3978.5 ms | 3865.8 ms | 112.7 ms | 2.8% |

移除临时细分观察点后的最终 5 次采样中位数为：支撑总耗时 2548.0 ms，`Print::process`
3880.0 ms。全部 5 个支撑模块案例通过回归。

曾实验在外层已按分支并行时，让每个小网格内部使用串行 `slice_mesh`。内部切片阶段可缩短约
7%～10%，但 A/B/A 中没有转化为 `draw_branches` 或支撑总耗时收益，且需要侵入通用网格切片接口，
因此完整撤销。

也实验过把 `calculateWallRestrictions` 的“半径外层并行 + 层内并行”扁平为统一的
`(半径, 层)` 任务域。`wall_restrictions` 仅下降约 12.9 ms（4.0%），`precalculate` 下降约
12.6 ms（2.3%），支撑总耗时没有确认收益；相对增加的任务映射与缓存发布代码不值得保留，已撤销。

将 `RadiusLayerPolygonCache` 从独占 `mutex` 改为 `shared_mutex` 的实验同样未保留。首轮样本看似使
支撑总耗时下降 3.8%，但 A/B/A 的第二组共享锁相对独占锁为 `precalculate` +2.3%、支撑总耗时
+0.6%；共享锁管理开销抵消了并发读取收益，首轮差异属于运行波动。

也尝试让 `calculateAvoidance` 在每个任务开始时一次性取得连续层的碰撞与可放置区域，消除逐层
加锁和 `map` 查询。两个有机树模块案例均通过回归，但 `support-organic2` 的 5 次采样中，
`avoidance` 从 348.1 ms 上升到 356.9 ms，支撑总耗时也没有收益。由此确认缓存读取不是该阶段
的主要矛盾；该实验已撤销，后续应针对逐层几何传播产生的工作量和严格等价快速路径。

工作量剖析显示，`support-organic2` 的 avoidance 共传播 5058 层，每层恰好执行一次 offset；碰撞
区域与 offset 结果均不为空，但 2349 层的可放置区域为空。对空 clip 执行 `diff` 不改变几何，因而
增加严格等价的空差集快速路径。两个有机树模块案例均通过回归。固定 TBB 为 1 线程的反向 A/B 中，
`avoidance` 从 3435.4 ms 降至 3146.8 ms（8.4%），`precalculate` 下降 6.6%，支撑总耗时下降 5.8%；
不限制线程时 avoidance 墙钟下降约 1.3%，说明收益主要是减少 CPU 工作，在低核心设备上更明显。

任务级剖析进一步发现，相同类型与半径的 `to_build_plate` / `to_model` 传播链都从相同的第 0 层
碰撞区域出发，而代表案例直到第 105 层才首次出现非空可放置区域。因此两条链的前 104 层计算完全
相同。现在仅对“键完全相同、且都从第 1 层开始”的任务共享此前缀；遇到首个非空可放置区域后，
使用 TBB 并行计算两条后缀。增量缓存或无法成对的任务仍走原路径。两项 avoidance 改动累计使
`avoidance` 从 348.1 ms 降至 294.4 ms（15.4%），`precalculate` 从 531.2 ms 降至 469.0 ms
（11.7%），支撑总耗时从 2480.3 ms 降至 2447.2 ms（1.3%）。全部 5 个支撑模块案例通过回归；
`support-organic2` 连续 3 轮无基线稳定性分析中，G-code 与 7 条内部指纹均稳定。

## TreeSupport::draw_circles

### 优化内容

1. 按支撑层并行构建面积，每个任务只修改对应的 `SupportLayer`。
2. 首层节点先按原顺序准备几何，再并行执行互相独立的 `safe_offset_inc`，最后按原顺序应用结果。
3. 普通顶面和首层顶面的两次 offset 改用 Clipper2。轮廓与孔洞分别 offset，每轮结束后以
   `NonZero` 规则合并，从而保留 ExPolygon 的孔洞语义。

### 正确性结论

- `support-hybrid` 与 `support-hybrid-ePolygon` 的 ExPolygon 和孔洞数量保持一致。
- `support-hybrid` 的累计对称差面积比例为 `0.011%～0.016%`，最大单层差异为 `0.0743%`。
- `support-hybrid-ePolygon` 的累计对称差面积比例小于 `0.00015%`，最大单层差异为 `0.00251%`。
- 差异来自 Clipper1 与 Clipper2 的边界取整和顶点简化，不存在孔洞丢失或拓扑数量变化。

## plan_contour_support_paths

当上层没有待支撑轮廓时，提前结束当前层处理，避免构造下层轮廓以及执行无效的 offset。
同时为空的几何输入保留显式快速路径，避免进入 diff 和 intersection。

曾实验将所有层的下层覆盖 offset 提前并行计算。`support-hybrid` 中该方案将
`plan_contour_support_paths` 从约 104.8 ms 降至约 60.8 ms，但它会绕过上述按需跳过：
`support-hybrid-ePolygon` 从约 6.75 ms 回退至约 29 ms；严格恢复旧顺序后，执行全部无效
offset 约需 331 ms。因此不采用全层预计算。后续并行化必须保留按需计算语义，例如有限前瞻，
不能仅按全部下层几何规模决定是否预计算。

### 按已知需求并行准备下层覆盖

在进入逐层传播前，根据上层已有的 `layer_contours`、`input_paths` 和入口时已有的
`paths_to_support`，识别一定会消费下层覆盖的层，并行准备这些层的 `lower_contours` 与
`lower_supported`。只能由传播过程动态产生需求的层仍在主循环中按需计算，因此不会重新引入
全层预计算的空算问题。每个并行任务只写入对应层的独立缓存，主循环通过移动消费缓存结果。

`support-hybrid` 与 `support-hybrid-ePolygon` 相对同一代码状态的优化前基线，支撑模块输入和
输出指纹完全一致；`support-normal` 与 `support-organic` 也通过模块回归。修改前后各采样 5 次，
使用中位数比较：

| 案例与指标 | 修改前 | 修改后 | 变化 |
| --- | ---: | ---: | ---: |
| `support-hybrid` `plan_contour_support_paths` | 104.803 ms | 57.887 ms | -44.8% |
| `support-hybrid` `generate_toolpaths` | 120.184 ms | 73.470 ms | -38.9% |
| `support-hybrid` 支撑总耗时 | 359.000 ms | 310.594 ms | -13.5% |
| `support-hybrid` `Print::process + Print::export_gcode` | 1269.156 ms | 1222.239 ms | -3.7% |
| `support-hybrid-ePolygon` `plan_contour_support_paths` | 6.754 ms | 5.261 ms | -22.1% |
| `support-hybrid-ePolygon` `generate_toolpaths` | 58.919 ms | 55.605 ms | -5.6% |
| `support-hybrid-ePolygon` 支撑总耗时 | 319.332 ms | 321.969 ms | 无确认收益 |
| `support-hybrid-ePolygon` `Print::process + Print::export_gcode` | 843.336 ms | 839.458 ms | 无确认收益 |

## 干净 A/B 性能结果

以下结果来自同一工作区、同一 RelWithDebInfo 配置和同一台机器。未优化版与优化版各采样
7 次，表格使用逐轮耗时的中位数。`总计` 为每一轮 `Print::process` 与
`Print::export_gcode` 相加后再取中位数。

| 案例与指标 | 未优化 | 优化后 | 提升 |
| --- | ---: | ---: | ---: |
| `support-hybrid` 支撑总耗时 | 545.088 ms | 355.816 ms | 34.7% |
| `support-hybrid` `Print::process` | 915.192 ms | 723.797 ms | 20.9% |
| `support-hybrid` `Print::export_gcode` | 555.108 ms | 552.666 ms | 0.4% |
| `support-hybrid` 总计 | 1479.045 ms | 1274.619 ms | 13.8% |
| `support-hybrid-ePolygon` 支撑总耗时 | 701.011 ms | 343.997 ms | 50.9% |
| `support-hybrid-ePolygon` `Print::process` | 834.129 ms | 470.027 ms | 43.7% |
| `support-hybrid-ePolygon` `Print::export_gcode` | 378.381 ms | 383.152 ms | -1.3% |
| `support-hybrid-ePolygon` 总计 | 1215.857 ms | 849.077 ms | 30.2% |

`Print::export_gcode` 的变化处于采样波动范围内。`Print::process` 节省的时间约有 98% 可由
支撑阶段耗时下降解释，因此本轮整体收益主要来自支撑优化。

## 优化后的热点分布

优化版同一组 7 次采样显示，两个案例的热点顺序并不相同：

| 指标 | support-hybrid | support-hybrid-ePolygon |
| --- | ---: | ---: |
| 支撑总耗时 | 355.816 ms | 343.997 ms |
| `generate_toolpaths` | 119.414 ms（支撑的 33.6%） | 81.324 ms（支撑的 23.6%） |
| `draw_circles` | 65.323 ms（支撑的 18.4%） | 102.756 ms（支撑的 29.9%） |
| `detect_overhangs` | 102.189 ms（支撑的 28.7%） | 22.068 ms（支撑的 6.4%） |

补齐 `TreeSupport::generate` 的粗粒度观察点后，使用两个案例各采样 5 次：

| 阶段 | support-hybrid | 占支撑 | support-hybrid-ePolygon | 占支撑 |
| --- | ---: | ---: | ---: | ---: |
| `detect_overhangs` | 104.356 ms | 27.5% | 21.790 ms | 6.2% |
| `generate_contact_points` | 1.123 ms | 0.3% | 1.564 ms | 0.4% |
| `drop_nodes` | 33.375 ms | 8.8% | 104.464 ms | 29.8% |
| `smooth_nodes` | 1.421 ms | 0.4% | 2.001 ms | 0.6% |
| `draw_circles` | 65.695 ms | 17.3% | 109.582 ms | 31.3% |
| `generate_toolpaths` | 125.825 ms | 33.2% | 91.011 ms | 26.0% |

`support-hybrid` 的 `plan_contour_support_paths` 为 109.375 ms，占 `generate_toolpaths`
的 86.9%，也是支撑总耗时的 28.8%。该案例后续应继续研究 contour plan 的串行逐层传播
和重复几何运算。此前的实验已经排除 `resolve_contour_support_edge_graph` 是主要热点，
不再重复调查它。

`support-hybrid-ePolygon` 的 `plan_contour_support_paths` 只有 6.879 ms，占
`generate_toolpaths` 的 7.6%。该案例此前未解释的耗时主要来自 `drop_nodes`；其主要热点
依次是 `draw_circles`、`drop_nodes`，以及 contour plan 以外的 `generate_toolpaths` 逻辑。

## 未优化版本的阶段耗时

为了给各阶段建立可比较的优化前数据，临时恢复未优化算法但保留相同观察点，每个案例
采样 5 次。`support-hybrid` 的 `Print::process + Print::export_gcode` 为 1465.927 ms，
`support-hybrid-ePolygon` 为 1210.991 ms。

| 阶段 | support-hybrid | 占支撑 | 占 process + export | support-hybrid-ePolygon | 占支撑 | 占 process + export |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `detect_overhangs` | 98.526 ms | 19.2% | 6.7% | 22.994 ms | 3.3% | 1.9% |
| `generate_contact_points` | 1.056 ms | 0.2% | 0.1% | 1.502 ms | 0.2% | 0.1% |
| `drop_nodes` | 28.488 ms | 5.6% | 1.9% | 104.244 ms | 14.8% | 8.6% |
| `smooth_nodes` | 1.338 ms | 0.3% | 0.1% | 1.886 ms | 0.3% | 0.2% |
| `draw_circles` | 143.495 ms | 28.0% | 9.8% | 156.330 ms | 22.3% | 12.9% |
| `generate_toolpaths` | 206.038 ms | 40.2% | 14.1% | 395.821 ms | 56.4% | 32.7% |
| 支撑总耗时 | 513.077 ms | 100% | 35.0% | 702.087 ms | 100% | 58.0% |

下表中的优化后数据来自上一节同口径的 5 次采样。

| 案例与阶段 | 未优化 | 优化后 | 变化 |
| --- | ---: | ---: | ---: |
| `support-hybrid` `detect_overhangs` | 98.526 ms | 104.356 ms | 无确认收益 |
| `support-hybrid` `drop_nodes` | 28.488 ms | 33.375 ms | 无算法改动，差异按波动处理 |
| `support-hybrid` `draw_circles` | 143.488 ms | 65.695 ms | 提升 54.2% |
| `support-hybrid` `plan_contour_support_paths` | 188.631 ms | 109.375 ms | 提升 42.0% |
| `support-hybrid` `generate_toolpaths` | 206.044 ms | 125.825 ms | 提升 38.9% |
| `support-hybrid` 支撑总耗时 | 513.083 ms | 379.226 ms | 提升 26.1% |
| `support-hybrid-ePolygon` `detect_overhangs` | 22.994 ms | 21.790 ms | 无确认收益 |
| `support-hybrid-ePolygon` `drop_nodes` | 104.239 ms | 104.464 ms | 基本不变 |
| `support-hybrid-ePolygon` `draw_circles` | 156.329 ms | 109.582 ms | 提升 29.9% |
| `support-hybrid-ePolygon` `plan_contour_support_paths` | 322.375 ms | 6.879 ms | 提升 97.9% |
| `support-hybrid-ePolygon` `generate_toolpaths` | 395.824 ms | 91.011 ms | 提升 77.0% |
| `support-hybrid-ePolygon` 支撑总耗时 | 702.086 ms | 350.586 ms | 提升 50.1% |

`support-hybrid` 中，contour plan 与 `draw_circles` 分别节省约 79 ms 和 78 ms。
`support-hybrid-ePolygon` 中，空 contour plan 消除约 315 ms 无效工作，是总收益的主要来源；
`draw_circles` 另外节省约 47 ms。

继续在 `generate_toolpaths` 中测量常规支撑路径并行循环后：

| 案例 | 常规路径循环 | 占 generate_toolpaths | 占支撑 | 占 process + export |
| --- | ---: | ---: | ---: | ---: |
| `support-hybrid` | 7.613 ms | 6.0% | 2.1% | 0.6% |
| `support-hybrid-ePolygon` | 68.281 ms | 76.1% | 19.3% | 7.7% |

因此 `support-hybrid` 的 `generate_toolpaths` 仍由 contour plan 主导；
`support-hybrid-ePolygon` 的 `generate_toolpaths` 则由常规支撑路径循环主导。两个案例虽然
函数总耗时接近，但内部热点完全不同。

### 常规路径按层调度

逐层观察显示，`support-hybrid-ePolygon` 的 193、194 等连续重层在默认分区下会由同一工作
线程依次处理，形成明显的并行末尾拖尾。将常规路径循环改为粒度为 1 的
`tbb::simple_partitioner` 后，每一层均可独立调度；两个案例修改前后的支撑模块输入与输出
指纹完全一致。

以下结果为修改前后各 5 次采样的中位数：

| 案例与指标 | 默认分区 | 每层独立调度 | 变化 |
| --- | ---: | ---: | ---: |
| `support-hybrid` 常规路径循环 | 7.733 ms | 7.276 ms | -5.9% |
| `support-hybrid` `generate_toolpaths` | 118.738 ms | 118.484 ms | 基本不变 |
| `support-hybrid-ePolygon` 常规路径循环 | 65.601 ms | 50.916 ms | -22.4% |
| `support-hybrid-ePolygon` `generate_toolpaths` | 86.722 ms | 74.892 ms | -13.6% |
| `support-hybrid-ePolygon` 支撑总耗时 | 350.069 ms | 336.801 ms | -3.8% |
| `support-hybrid-ePolygon` `Print::process` | 487.031 ms | 466.026 ms | -4.3% |
| `support-hybrid-ePolygon` `Print::process + Print::export_gcode` | 870.174 ms | 849.571 ms | -2.4% |

`support-hybrid-ePolygon` 的逐层有效并行度从 15.2 提升到 21.1，单线程末尾拖尾从
14.116 ms 降到 1.991 ms。`support-hybrid` 的层任务较少且负载较均匀，因此只有很小变化，
没有观察到细粒度调度造成的明显退化。

### 跳过无效的最小墙数 offset

常规路径原来会先用一次完整的向内 offset 判断区域是否至少需要一圈墙，再对非
`ePolygon` 区域强制至少一圈墙。由于判断结果只可能是 0 或 1，当配置墙数已经大于零，
或者非 `ePolygon` 区域必定强制一圈墙时，这次 offset 不会影响最终墙数。调整后只在
最终最低墙数仍为零时执行几何判断。

三个案例修改前后的模块输入、模块输出和支撑工具路径指纹完全一致。各 5 次性能采样中：

| 案例与指标 | 修改前 | 修改后 | 变化 |
| --- | ---: | ---: | ---: |
| `support-hybrid` 常规路径循环 | 8.027 ms | 7.999 ms | 基本不变 |
| `support-hybrid-ePolygon` 常规路径循环 | 51.445 ms | 37.137 ms | -27.8% |
| `support-hybrid-ePolygon` `generate_toolpaths` | 73.616 ms | 58.386 ms | -20.7% |
| `support-hybrid-ePolygon` 支撑总耗时 | 349.965 ms | 331.136 ms | -5.4% |
| `support-hybrid-ePolygon` `Print::process + Print::export_gcode` | 866.776 ms | 844.471 ms | -2.6% |

能够直接归因于修改的局部墙钟收益约为 14～15 ms。`support-organic` 不经过这段常规树支撑
路径；其采样变化作为运行环境波动处理。

### 常规路径内部热点

对 `support-hybrid-ePolygon` 的常规路径循环临时加入细粒度观察点后，累计 CPU 时间的
主要组成如下：

| 操作 | 累计 CPU 时间 | 常规路径内部占比 |
| --- | ---: | ---: |
| 判断最小墙数的向内 offset | 约 415.8 ms | 41.1% |
| 生成填充路径 | 约 208.9 ms | 20.7% |
| 挤出实体起点排序 | 约 166.7 ms | 16.5% |
| 支撑区域 offset | 约 104.6 ms | 10.3% |
| 填充区域 offset | 约 91.3 ms | 9.0% |

最小墙数判断共执行 3002 次。它不是固定次数循环，而是对所有支撑层中每个符合条件的
`BaseType` 独立区域分别执行。该判断只使用 offset 结果是否为空：区域向内缩
`1.5 * support_spacing` 后为空时至少生成一圈墙，否则允许仅生成填充。

曾在不改变业务输出的影子实验中，对相同输入同时执行 Clipper1 与 Clipper2：三轮共
比较 9006 次，没有出现“是否为空”的判断差异；Clipper2 的累计耗时中位数约低 7%～10%。
收益明显小于减少完整 offset 次数的潜在收益，因此实验代码已删除，后续优先研究批量判断、
重复输入复用或只计算“内缩后是否为空”的专用判定。

### 保留的性能观察点

- `path.support.draw_circles.total`
- `path.support.detect_overhangs.total`
- `path.support.create_layers`
- `path.support.generate_contact_points`
- `path.support.drop_nodes`
- `path.support.smooth_nodes`
- `path.support.generate_toolpaths.total`
- `path.support.generate_toolpaths.regular_paths`
- `path.support.generate_toolpaths.plan_contour_support_paths`
- `path.support.total`
- `path.slice.process`
- `path.gcode.export`

算法内部的细粒度观察点只在定位热点期间临时加入，实验结束后删除，避免长期增加观察开销和报告噪声。

## 支撑 offset2_ex 批量迁移实验

曾将 `support_new` 有效链路中剩余的 6 处 Clipper1 `offset2_ex` 一次性替换为
`offset2_ex_2_preserve_holes`，并使用相同输入比较支撑模块、G-code 与性能：

- `support-hybrid`、`support-hybrid-ePolygon` 和 `support-organic` 的支撑模块输出及 G-code 均发生变化；
  `support-normal` 保持一致。
- 三个性能案例的支撑总耗时变化为 `+1.6%`、`-1.7%` 和 `-1.3%`，`Print::process`
  变化均在 `±0.5%` 内，没有确认到整体收益。
- 因此撤销这 6 处替换，只保留 `draw_circles` 中经过单独几何与性能验证的 2 处 Clipper2 调用。

结论是 Clipper2 迁移必须按具体业务位置分别验证，不能将兼容实现作为旧版 `offset2_ex` 的全局透明替代。

## drop_nodes 优化记录（2026-09-16）

本轮以 `support-hybrid` 和 `support-hybrid-ePolygon` 为主要案例。保持此前节点合并的确定性修复、
`draw_circles` 和 `generate_toolpaths` 改进不变。性能实验期间不更新正式模块基线；完成干净 A/B、
案例修复和稳定性验证后，再以确认过的当前输出更新模块基线。

### 保留的改动

1. 第二遍节点移动直接只读访问碰撞、避让缓存，避免复制整份 `ExPolygons`。
2. Polygon 收缩分支的重叠检查增加局部包围盒预筛选。每个活动层只准备一次模型轮廓包围盒，
   相交、接触或包围盒未定义时仍调用原方向的精确检查；收缩数量和面积检查仍在前面。
3. 平滑 Polygon 时将原始轮廓转为 `ExPolygons` 一次，逐点判断复用，不改变检查使用的原始几何。
4. Polygon 合并候选按节点惰性复用 `shrink_ex` 结果。空结果也缓存，候选计算期间节点几何不变。
5. 空分组保留默认空 MST 占位，维持组索引对应，跳过候选计算和移动循环。
6. 避让预计算按缓存取整后的半径分组；不同半径并行，同半径从对象第 0 层向上计算。
   保存原始半径请求，沿用原有取整规则；保留零半径碰撞请求，其他碰撞需求继续准备。

### 已验证的现象与局部测量

各项修改后，两个案例单次模块检查的输入、输出及内部诊断指纹均与对照一致。
这不替代扩大案例覆盖或多轮稳定性验证。

| 单项实验（support-hybrid-ePolygon，各 3 次中位数） | 修改前 | 修改后 |
| --- | ---: | ---: |
| 包围盒预筛选：重叠检查累计耗时 | 29.158 ms | 12.705 ms |
| 包围盒预筛选：drop_nodes 墙钟耗时 | 112.740 ms | 98.511 ms |
| 按半径调度：几何预计算墙钟耗时 | 24.879 ms | 15.907 ms |
| 按半径调度：drop_nodes 墙钟耗时 | 90.296 ms | 83.330 ms |
| 按半径调度：process + export_gcode 墙钟耗时 | 785.743 ms | 779.720 ms |

按半径调度的预计算三轮均为 15.765～16.497 ms，低于该项修改前三轮的 20.264～25.126 ms。
轮廓复用、候选收缩复用、空组跳过和缓存引用的单独整体收益尚未准确隔离，不能把各轮总耗时变化
全部归因于对应修改，也不能将这些分散实验的中位数差相加作为累计收益。
并行内部观察点的 `sum_median_ms` 是各调用累计时间，不等于整个阶段的墙钟时间。

临时统计只覆盖避让预计算，按 `TreeSupportData` 实例隔离，记录真实计算完成而非缓存查询：

| 轮次 | 调度前计算次数 | 不同键数 | 调度前多余计算 | 调度后计算次数 | 调度后多余计算 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 4792 | 1948 | 2844 | 1948 | 0 |
| 2 | 6092 | 1948 | 4144 | 1948 | 0 |
| 3 | 7621 | 1948 | 5673 | 1948 | 0 |

旧调度同一个键最多计算 17 次；新调度三轮每键只计算一次，缓存插入竞争为零。
计数锁会改变调度，重复计算次数不等于耗时比例；临时 `AvoidanceCalculationStatistics` 已移除，
上述按半径调度的性能结果不含该计数代码。

当前优化版本 `support-hybrid` 三轮中位数为：预计算 4.354 ms、`drop_nodes` 29.329 ms、
`process + export_gcode` 1199.913 ms。此前缺少只差本轮改动的匹配对照，不能严格断言该案例没有回退。

### 干净的累计 A/B 对比

临时文件 `tests/engine_test/drop_nodes_compare.patch` 正向应用时关闭以上六项优化，反向应用时恢复。
它不修改确定性合并规则、其他支撑阶段、测试案例、Python 工具或性能观察点。
补丁已做应用/反向恢复的往返验证，恢复后的源文件 SHA-256 与应用前一致。
对比结束后删除该临时补丁，不作为正式代码提交。

源文件使用原有编码和 CRLF；切换时先用 `dos2unix` 转换行尾，再执行
`git apply --unidiff-zero`（恢复用 `git apply --reverse --unidiff-zero`），最后用 `unix2dos` 恢复 CRLF。
切换仅限该补丁，不能用 `git checkout` 或 `git reset` 覆盖工作区其他改动。
每次切换后由用户在 VS 中编译 RelWithDebInfo；不运行 CMake，也不由测试工具编译。

两版本都运行以下测试，`<variant>` 分别为 `before` 和 `after`：

```powershell
python .\tests\engine_test\main.py module-test `
  --module support `
  --case support-hybrid `
  --case support-hybrid-ePolygon `
  --baseline-dir F:\dev\drop-nodes-no-copy\module-baseline `
  --work-dir F:\dev\drop-nodes-clean-compare\<variant>\correctness

python .\tests\engine_test\main.py performance-record `
  --module support `
  --case support-hybrid `
  --case support-hybrid-ePolygon `
  --count 3 `
  --baseline-dir F:\dev\drop-nodes-clean-compare\<variant>-temporary-baseline `
  --work-dir F:\dev\drop-nodes-clean-compare\<variant>\performance
```

`<variant>` 是文档占位符，运行时必须替换。性能基线仅用于实验，不覆盖正式基线。
核对报告中的输入 SHA-256、模块输入指纹和 DLL SHA-256，确认同输入、不同二进制。
累计收益以两版本的 `path.engine.total`（`Print::process + Print::export_gcode`）为主要口径，
再用支撑总耗时、`drop_nodes` 和预计算解释变化。保持电源模式和后台负载尽量一致。
三次采样只能用于初步判断；小于运行波动的差异不得宣称为确定收益。

### 干净 A/B 结果

优化前后使用相同 3MF、相同可执行文件及同一组观察点，各采样 3 次；两个案例的输入 SHA-256
一致，优化前 DLL SHA-256 为 `4eb13755...`，优化后为 `84640ad2...`。两个案例的模块输入、
模块输出及全部内部诊断指纹均一致。

| 案例与指标 | 优化前 | 优化后 | 变化 |
| --- | ---: | ---: | ---: |
| `support-hybrid` 几何预计算 | 4.609 ms | 4.948 ms | +0.339 ms / +7.4% |
| `support-hybrid` `drop_nodes` | 29.911 ms | 31.368 ms | +1.456 ms / +4.9% |
| `support-hybrid` 支撑总耗时 | 325.369 ms | 331.754 ms | +6.386 ms / +2.0% |
| `support-hybrid` process + export | 1273.938 ms | 1275.275 ms | +1.337 ms / +0.1% |
| `support-hybrid-ePolygon` 几何预计算 | 32.149 ms | 16.934 ms | **-15.215 ms / -47.3%** |
| `support-hybrid-ePolygon` 传播 | 78.875 ms | 66.176 ms | **-12.699 ms / -16.1%** |
| `support-hybrid-ePolygon` `drop_nodes` | 111.215 ms | 84.248 ms | **-26.967 ms / -24.2%** |
| `support-hybrid-ePolygon` 支撑总耗时 | 306.311 ms | 282.829 ms | **-23.482 ms / -7.7%** |
| `support-hybrid-ePolygon` process + export | 810.209 ms | 782.378 ms | -27.832 ms / -3.4% |

`support-hybrid` 的三个优化后总耗时样本为 1231.988、1323.024、1275.275 ms，跨度明显大于
中位数差；不能据此认定回退。该案例的 Polygon 负载很小，预期收益也小。
`support-hybrid-ePolygon` 的 `drop_nodes` 优化后三轮为 79.503～86.169 ms，全部低于优化前中位数
111.215 ms；几何预计算优化后三轮为 16.225～17.961 ms，其中两轮明显低于优化前 32 ms 左右，
另有一轮优化前样本为 18.841 ms，反映旧并行调度受线程竞争影响较大。

G-code 导出不受本轮代码直接影响，因此其变化作为运行噪声处理。能够直接归因的主要结果是
ePolygon 工作负载下 `drop_nodes` 墙钟时间约减少 27 ms；总流程约减少 28 ms 与局部变化方向一致，
但只采样 3 次，整体百分比仍作为初步结果。

空组优化会把 `move_nodes` 性能观察点调用数从 `support-hybrid` 的 1283 降为 56、从
`support-hybrid-ePolygon` 的 6328 降为 199。连接 Tracy 时，这也减少了观察点开销；因此移动阶段
累计时间的下降不能全部视为正常运行时算法收益。正式结论以外层 `drop_nodes` 墙钟时间为准，
并结合未连接 Tracy 时的后续性能回归继续验证。

干净 A/B 已完成，临时 `drop_nodes_compare.patch` 删除，不进入正式提交。

最终使用 `support-normal`、`support-hybrid`、`support-hybrid-ePolygon` 和 `support-organic`
执行支撑模块回归，四个案例的模块输入与模块输出均与更新后的基线一致。`support-organic`
另行完成三轮无基线稳定性分析，G-code、模块指纹及五条有机支撑诊断指纹全部稳定。

## 当前服务器代码上的累计最终 A/B（2026-09-16）

本次对比用于重新建立一个统一、可复现的累计结果。两组版本都以提交 `b8b2dfbef` 为服务器代码
基础；优化前版本只反向撤销 `f2707c55b`（`drop_nodes`）与 `de81bb5e4`
（`draw_circles`、`generate_toolpaths`），并补回三个相同的顶层计时点，不回退其他服务器修改。
优化后版本使用当前 `feature/perf_improve`。两者均由 VS2019 编译为 RelWithDebInfo，在同一台机器、
同一个构建目录中运行；每个案例自动预热 1 次，再正式采样 5 次，以下均为中位数。

原始报告保存在：

- 优化前：`F:\dev\support-perf-ab\before-runs`
- 优化后：`F:\dev\support-perf-ab\after-runs`

### support-hybrid

| 指标 | 优化前 | 优化后 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| `drop_nodes` | 34.936 ms | 31.701 ms | 3.236 ms | 9.3% |
| `draw_circles` | 172.771 ms | 65.024 ms | 107.747 ms | 62.4% |
| `generate_toolpaths` | 251.412 ms | 99.926 ms | 151.485 ms | 60.3% |
| 支撑总耗时 | 627.976 ms | 361.822 ms | 266.153 ms | 42.4% |
| `Print::process` | 1023.559 ms | 740.811 ms | 282.747 ms | 27.6% |
| `Print::export_gcode` | 666.353 ms | 641.359 ms | 24.995 ms | 3.8% |
| process + export | 1689.912 ms | 1383.177 ms | 306.735 ms | 18.2% |

三个目标阶段合计减少约 262.5 ms，能够解释支撑阶段约 98.6% 的下降；支撑阶段下降又能解释
`Print::process` 约 94.1% 的下降。因此该案例的整体收益主要来自本轮支撑优化，而不是其他切片阶段。

各阶段节省时间分别折算到优化前的 `process + export` 总时间 1689.912 ms：

| 阶段 | 节省时间 | 对 process + export 的提升贡献 |
| --- | ---: | ---: |
| `drop_nodes` | 3.236 ms | 0.2% |
| `draw_circles` | 107.747 ms | 6.4% |
| `generate_toolpaths` | 151.485 ms | 9.0% |

### support-hybrid-ePolygon

| 指标 | 优化前 | 优化后 | 减少 | 提升 |
| --- | ---: | ---: | ---: | ---: |
| `drop_nodes` | 107.398 ms | 85.055 ms | 22.343 ms | 20.8% |
| `draw_circles` | 159.248 ms | 100.215 ms | 59.034 ms | 37.1% |
| `generate_toolpaths` | 403.059 ms | 56.093 ms | 346.966 ms | 86.1% |
| 支撑总耗时 | 711.309 ms | 298.348 ms | 412.960 ms | 58.1% |
| `Print::process` | 838.337 ms | 414.814 ms | 423.523 ms | 50.5% |
| `Print::export_gcode` | 473.305 ms | 380.516 ms | 92.789 ms | 19.6% |
| process + export | 1310.610 ms | 797.911 ms | 512.700 ms | 39.1% |

三个目标阶段合计减少约 428.3 ms；其他支撑步骤合计回升约 15.4 ms，因此最终支撑阶段净减少
约 413.0 ms。支撑阶段下降能够解释 `Print::process` 约 97.5% 的下降。

各阶段节省时间分别折算到优化前的 `process + export` 总时间 1310.610 ms：

| 阶段 | 节省时间 | 对 process + export 的提升贡献 |
| --- | ---: | ---: |
| `drop_nodes` | 22.343 ms | 1.7% |
| `draw_circles` | 59.034 ms | 4.5% |
| `generate_toolpaths` | 346.966 ms | 26.5% |

### 正确性与归因边界

- 两个版本的输入文件 SHA-256、模块输入指纹及运行环境一致。
- `drop_nodes` 的输出指纹前后完全一致，因此其 9.3% / 20.8% 可视为保持结果不变的性能收益。
- 优化后版本使用正式基线执行 `support-hybrid` 与 `support-hybrid-ePolygon` 模块回归，两个案例均通过。
- 优化前与优化后的 `draw_circles` 面积、`generate_toolpaths` 和最终支撑输出指纹不同。这是此前已完成
  几何审查并接受的 Clipper1/Clipper2 边界变化，而不是本次 A/B 新发现的回归。
- 因为 `draw_circles` 改变了传给 `generate_toolpaths` 的几何输入，`generate_toolpaths` 的阶段下降
  同时包含自身实现优化和输入工作量变化，不能把 60.3% / 86.1% 全部归因于该函数内部代码。
- `Print::export_gcode` 并未被这两次性能提交直接优化，尤其 ePolygon 案例的导出下降可能来自最终路径
  工作量变化；不应记作导出器本身的性能提升。

### 优化后的热点分布与研究方向

| 阶段 | support-hybrid | 支撑占比 | support-hybrid-ePolygon | 支撑占比 |
| --- | ---: | ---: | ---: | ---: |
| `detect_overhangs` | 118.440 ms | 32.7% | 32.600 ms | 10.9% |
| `generate_toolpaths` | 99.926 ms | 27.6% | 56.093 ms | 18.8% |
| `draw_circles` | 65.024 ms | 18.0% | 100.215 ms | 33.6% |
| `drop_nodes` | 31.701 ms | 8.8% | 85.055 ms | 28.5% |

累计优化已经使支撑总耗时下降 42.4%～58.1%，并使 process + export 下降 18.2%～39.1%。
继续消除单个小函数中的复制或空算，通常只能贡献亚毫秒到数毫秒，难以再次获得同等级收益。
下一阶段应转向并行结构与数据流重构：针对不同案例的关键路径，研究跨层任务划分、串行依赖拆分、
线程私有工作状态以及可形成任务图的阶段边界。重构仍以支撑模块输入、输出指纹和性能 A/B 作为约束，
目标应直接设为支撑阶段或 process + export 的两位数百分比提升，而不是单个几何调用的局部下降。

## 后续候选方向

- `support-hybrid`：`detect_overhangs` 与 `generate_toolpaths` 的任务结构和并行关键路径。
- `support-hybrid-ePolygon`：`draw_circles` 与 `drop_nodes` 的跨层依赖和负载均衡。
- 多对象案例：确认对象级支撑生成是否能够并行，以及现有共享状态是否阻止扩展到更多 CPU 核心。

## 有机树分支结果按层直接组装（2026-09-24）

`organic_draw_branches` 原来先把每条分支切片发布到 `Tree::slices`，按树执行 union，随后再把
树切片搬运到全局逐层容器。现在只为非空分支切片建立轻量的逐层引用索引，并在逐层并行任务中
保持原树顺序、分支顺序和树内 union 语义，直接组装最终层数据，去掉中间几何容器及一次发布搬运。

以 `support-organic2` 做相邻 5×5 A/B（均自动预热一次，中位数）：

| 指标 | 优化前 | 优化后 | 变化 |
| --- | ---: | ---: | ---: |
| `draw_branches` | 609.59 ms | 509.18 ms | **-100.41 ms / -16.5%** |
| `merge_branch_slices` | 51.71 ms | 70.84 ms | +19.14 ms / +37.0% |
| `finalize_layers` | 247.12 ms | 146.57 ms | **-100.55 ms / -40.7%** |
| 支撑总耗时 | 2336.12 ms | 2240.85 ms | -95.28 ms / -4.1% |

工作被从最终层整理前移到按层组装，所以应以 `draw_branches` 的净下降评价该改动，不能把
`finalize_layers` 的下降单独记作收益。5 个支撑模块案例全部通过；`support-organic` 与
`support-organic2` 的 7 条内部指纹连续 3 轮稳定。`support-organic2` 的 G-code 仍存在既有波动，
但 `module.support.output` 稳定，变化源不在本次支撑模块改动。

## 有机树路径生成与合并候选宽度（2026-09-24）

对 `support-organic2` 的通用支撑路径生成进一步拆分后，`generate_support_toolpaths` 的墙钟时间几乎
全部位于逐层准备阶段。累计 CPU 工作以有机树基底路径为主，其中 `closing_ex` 和锚点候选内缩是
主要几何操作。统计到 277 个活动层、29,223 个区域；29,127 个区域实际生成锚点，且代表案例中这些
区域均无孔洞，因此按“锚点很少使用”跳过内缩不可行。

以下实验未保留：

- 将 `closing_ex(epsilon, epsilon + half_width)` 合并为单次向内 offset：两个有机树案例的支撑模块
  输出均变化，说明前置微小外扩承担了真实的几何修复语义。
- 按相对轮廓哈希复用锚点 offset：同层 29,223 个轮廓没有精确重复形状，缓存命中率为零。
- 对单层区域做嵌套 TBB 并行：限制到 256 个以上区域并以 16 个区域为任务粒度后，
  `generate_toolpaths` 从 200.26 ms 降至 187.45 ms，但对约 6.5 s 的 `process + export` 没有形成
  可辨认收益，不值得引入局部结果缓存和嵌套调度。
- 将同层无孔轮廓放入一次 `ClipperOffset::Execute` 再映射回来源：两个有机树案例的模块输出均变化，
  批量执行的规范化结果不等价于逐轮廓执行。

随后统计 `create_layer_pathing` 合并阶段的空间索引查询宽度：151,430 次查询共实际执行 84,606 次
合并判断；只有 2,487 次查询（1.64%）执行至少 8 次判断，但它们承担 27,363 次判断，占全部判断
32.34%，单次查询最大 26 次。由此确定后续结构实验不应并行所有查询，而应保留窄查询串行快路径，
只对宽查询尝试“并行计算候选结果、按原候选顺序选择第一个成功项、串行统一应用”的确定性仲裁。

该宽查询实验随后也被否决并撤销。虽然两个有机树案例的支撑模块回归均通过，但为了保持原候选
顺序，需要为每个候选复制完整几何并计算所有候选，而原串行逻辑遇到首个成功项即可停止。
`support-organic2` 三轮中位数显示：`merge.rounds` 的累计时间从 159.29 ms 增至 186.98 ms，
`create_layer_pathing` 从 656.66 ms 增至 708.25 ms，支撑总耗时从 2344.31 ms 增至 2507.48 ms。
因此候选宽度本身不足以构成有效并行任务；后续不再通过候选级推测执行扩大工作量。

同时尝试把 `increase_areas_one_layer` 中逐节点构造的 `AreaIncreaseSettings` 临时数组由
`std::vector` 改为栈内 `small_vector`。模块输出保持一致，但 5×5 A/B 没有得到稳定收益：
`increase` 累计时间中位数由 330.23 ms 变为 341.94 ms，且整体运行波动较大。该实验同样撤销，
不再继续针对这一阶段做缺少明确工作量削减的微型容器优化。

## 有机树影响区重复规范化（2026-09-24）

`create_layer_pathing` 在发布每层影响区前已经用 `safe_union` 完成规范化，下一层以该结果为输入执行
`safe_offset_inc` 时原来会再次无条件执行相同的输入规范化。现在为 `safe_offset_inc` 增加显式的
`input_is_normalized` 约束，只在输入直接来自上一层已发布影响区的两条扩张路径跳过这次重复工作；
其他调用仍保留原有防御性 `safe_union`。

以 `support-organic2` 做相邻 5×5 A/B（均自动预热一次，中位数）：

| 指标 | 优化前 | 优化后 | 变化 |
| --- | ---: | ---: | ---: |
| `create_layer_pathing.increase` 累计耗时 | 317.34 ms | 304.55 ms | **-12.79 ms / -4.0%** |
| 支撑总耗时 | 2250.21 ms | 2192.86 ms | -57.35 ms / -2.5% |
| `process + export` | 6076.78 ms | 6071.65 ms | -5.14 ms / -0.1% |

整机时间仍被 G-code 导出波动覆盖，因此只把 `increase` 的局部下降视为可归因收益，不把支撑总耗时
的全部变化归因于本次修改。完整的 5 个支撑模块案例全部通过，两个有机树案例的模块输出与内部指纹
均保持一致。

本轮同时否决并撤销了以下实验：

- 复用 buildplate / to-model 共同前缀的避让结果：模块输出一致，但 `create_layer_pathing` 仅约 1.2%
  波动，支撑总耗时没有收益，额外状态不值得保留。
- 用 to-model 可达区域直接替代 buildplate / to-model 的确定性并集：`support-organic2` 的影响区、节点和
  最终支撑输出均变化，说明 Clipper 舍入下不能把数学包含关系当作位级等价关系。
- 删除 `finalize_layers` 中连续的第二次 `union`：`support-organic` 工具路径发生变化，第二次规范化仍在
  修复薄小轮廓。
- 在最后一个分支完成时立即合并该树切片：合并阶段从 73.56 ms 降至 7.63 ms，但与仍在运行的分支切片
  争抢 CPU，使分支切片阶段从 168.78 ms 增至 280.43 ms，`draw_branches` 总耗时反而增加 10.6%。

## 有机树避让预计算工作量（2026-09-24）

对 `support-organic2` 临时记录预计算缓存与后续实际请求：共生成 5058 个 `(类型, 目标, 半径, 层)`
避让条目，后续直接请求 1695 个唯一条目、118655 次调用。由于避让按层递推，不能只计算直接请求的
离散层；按 18 条实际请求链各自的最高请求层补齐前缀后，至少需要 3815 个条目。因此真正可避免的是
1243 个条目，约占当前预计算量的 24.6%。

这说明按需范围具有优化价值，但不能在并行路径传播中直接用无保护的懒计算替换现有预计算，否则会
重新引入同一链的重复计算与缓存竞争。后续高收益方向是把 collision、hole-free/placeable、avoidance
和 wall-restriction 表达成按半径链的依赖任务：上游链就绪后立即启动下游，并允许未被路径传播消费的
高层尾部停止。按当前 avoidance 约 280 ms 的墙钟时间估算，单纯减少 24.6% 条目的理论上限约 69 ms；
实际收益还需要任务图原型验证。临时统计探针不保留在产品代码中。

随后实现了一个严格等价的有界原型：初始阶段只预计算尖端半径；路径传播每层进入并行循环前，
根据真实分支状态统一扩展新出现的离散半径，并用半径高水位保证每条链只调度一次。日志确认最终没有
任何缓存缺失或并发懒计算，`support-organic2` 模块回归也通过。但相邻 5×5 A/B 显示：

| 指标 | 原全量并行预计算 | 按真实半径分批扩展 | 变化 |
| --- | ---: | ---: | ---: |
| `precalculate` | 503.58 ms | 449.44 ms | -54.14 ms / -10.8% |
| `create_layer_pathing` | 594.81 ms | 1038.42 ms | +443.61 ms / +74.6% |
| 支撑总耗时 | 2222.62 ms | 2608.01 ms | +385.39 ms / +17.3% |

原因不是重复计算，而是原实现会把所有半径链同时交给 TBB；分批扩展虽然减少了高层尾部，却把较大
半径的长链推迟到逐层串行传播的关键路径上，失去跨半径并行宽度。该原型已完整撤销。后续若再减少
避让尾部，必须使用能保持跨半径并行的依赖任务图或有限前瞻，不能简单按当前层同步补算。

对避让传播内部做过一次临时累计计时：`support-organic2` 的 `offset + union` 约 2958 ms，逐层
`polygons_simplify` 约 944 ms，可放置区域 `diff` 仅约 30 ms。由此确认下一轮的主要矛盾是收缩后与
当层碰撞区合并，差集不值得继续拆分。

还验证了一个严格快速路径：Douglas–Peucker 后仍为凸多边形时，跳过 Clipper 的自交修复。模块指纹
一致，A/B/A 的 avoidance 中位数为 329.68 / 302.65 / 321.47 ms，局部约有 7% 收益；但只减少约
23 ms，支撑总耗时没有可归因改善，而且需要维护一份专用简化实现，因此撤销。后续应直接减少或加速
`offset + union` 的工作量。

## 有机树避让负偏移与碰撞区单次求解（2026-09-24）

避让逐层传播原来先用 Clipper 完成负偏移的清理，再把结果与当前层碰撞区交给第二次 Clipper union。
两次求解使用的是同一组绕向和填充语义。现在由 `shrink_and_union` 把负偏移产生的原始轮廓和碰撞区
一起加入负填充求解，外包矩形同时覆盖两类输入，最后仍按原逻辑移除最外层轮廓。这样保留原几何语义，
同时每个传播步只执行一次布尔求解。

`support-organic2` 做了合并版 / 原版 / 合并版的相邻 5 次采样（每组自动预热一次）：

| 指标 | 原版 | 合并版两轮 | 可复现变化 |
| --- | ---: | ---: | ---: |
| `precalculate.avoidance` | 311.82 ms | 248.48 / 264.84 ms | **-46.98～-63.35 ms / -15.1%～-20.3%** |
| `precalculate` | 488.74 ms | 412.81 / 428.00 ms | **-60.74～-75.94 ms / -12.4%～-15.5%** |

`support-organic` 的 avoidance 从 11.71 ms 降到 9.02 ms，比例相近但绝对只减少 2.69 ms，因此整段
支撑耗时的变化落在噪声内。这项优化的主要收益对象是避让几何复杂的有机树案例。完整 5 个支撑模块
案例全部通过，说明当前覆盖范围内支撑模块输出保持一致。

## 有机树碰撞层轮廓共享归一化（2026-09-24）

`calculateCollision` 会针对多个树枝半径计算碰撞区。原实现对每个“半径 × 层”重复执行
`union_ex(machine_border + layer_outline)`，但这份归一化几何只取决于层轮廓，与半径无关。现在在
一批半径计算开始前并行归一化一次，并将结果只读共享给各半径；随半径变化的 offset、层间 Z 距离
合并、anti-overhang 和最终简化均保持原逻辑。单半径的缓存缺失补算仍走原路径，避免引入持久缓存。

`support-organic2` 做了缓存版 / 原版 / 缓存版的相邻 5 次采样（每组自动预热一次）：

| 指标 | 原版 | 缓存版两轮 | 可复现变化 |
| --- | ---: | ---: | ---: |
| `precalculate.collision` | 158.37 ms | 132.78 / 127.02 ms | **-25.59～-31.35 ms / -16.2%～-19.8%** |
| `precalculate` | 463.78 ms | 444.49 / 411.39 ms | **-19.29～-52.39 ms / -4.2%～-11.3%** |

整体 `process + export` 仍有较大系统波动，因此只把 collision 与 precalculate 的局部下降视为可归因
收益，不把整机变化归因于本次修改。完整 5 个支撑模块案例全部通过，覆盖了混合树、普通支撑和
两个有机树案例。

随后尝试利用分支路径节点逐层连续的约束，把切片中心点查找从“自根节点线性扫描”改为按绝对层号
O(1) 定位。模块输出一致，但相邻 5 次采样的 `generate_branch_slices` 为 183.15 ms 对 184.67 ms，
没有形成收益，因此已撤销。该阶段剩余成本仍主要来自网格切片和逐层几何后处理，而不是中心线查找。

## 有机树避让轮廓并行简化与传播去复制（2026-09-24）

服务器修复调整了多网格碰撞区的组合语义，旧实现中只在所谓“最后一个网格”执行的最终 union 与简化
不再成立。直接恢复旧简化、增加较小容差简化或改用共线点清理都会改变支撑模块指纹，因此不能把语义
变化当作性能回退直接撤销。

在保持当前语义的前提下，本轮保留两项严格等价调整：

- 避让传播不再为每一层先深拷贝完整的上一层轮廓；新层结果直接移动进本地批次缓存，下一层只读引用
  已落位的数据。该调整主要减少内存带宽和峰值临时对象，单独计时基本中性。
- `polygons_simplify` 本身按轮廓彼此独立。轮廓数达到 64 时，按原输入顺序并行执行完全相同的
  Douglas–Peucker 与 Clipper 自交修复，再按原顺序汇总；小集合仍使用原串行函数，避免嵌套任务开销。

相邻 5 次采样中，多对象案例 `precalculate.avoidance` 墙钟中位数从 733.03 ms 降至 692.30 ms，
约 **-5.6%**；三对象累计耗时从 531.36 ms 降至 510.48 ms，约 **-3.9%**。单对象复杂案例从
350.25 ms 降至 345.13 ms，约 **-1.5%**。整体支撑和整机时间仍受同时运行的几何任务及 G-code 导出
波动覆盖，因此只把 avoidance 局部下降作为可归因收益。最终 6 个支撑模块案例全部通过。

还验证过在预计算结束后绕过缓存互斥锁的只读查询快路径。两个有机树案例模块输出虽一致，但多对象
连续性能采样出现异常长时间停顿，说明现有缓存生命周期与并发访问契约不足以支持无锁读取；实验已完整
撤销，缓存同步语义保持不变。

## 大型支撑案例严格等效性恢复与基线收尾（2026-10-28）

`support-gojira` 扩大了有机树几何复杂度的覆盖范围，发现两组此前在小案例中输出一致的优化，
并不严格保持历史计算结果：避让链共享前缀并跳过空 `diff`，以及传播时跳过输入的 `safe_union`。
仅恢复这两组旧语义、保留服务器修复和其他优化，就能完整复现该案例的历史支撑模块输出。
这不是只改变容器顺序：最终挤出线段集合也有变化，不能仅凭总长度、体积差异较小认定严格等效。

当前实现恢复热床与模型避让链的独立求解，空可放置区域也执行原有 `diff`，并在两处
`safe_offset_inc` 调用中恢复输入归一化。不保留诊断用开关或临时计时代码。
本节结论优先于此前根据较小案例得出的等效性判断，不撤销其他已经验证保留的性能改进。

此前保留的混合树优化在本次收尾中一并整理：MST 候选状态改用连续数组并保留距离/坐标决胜规则，
同层相同半径的移出碰撞区膨胀结果按需复用，线段碰撞与承托锚点求交先按包围盒筛选完整轮廓，
复用逐点一致的 RoofFirst 过渡路径，以及跳过无补充路径时的无效承托查询。
这些调整不改变原有几何求解顺序和业务判定条件。

恢复前后自动执行 3 组 ABBA / BAAB / ABBA 交替测试：7 个案例、每版每案例 6 个样本，
共 84 个正式样本；两版分别预热、轮换案例顺序，并采用相同的阶段计时方式。

| 案例 | 支撑耗时变化 | `process + export_gcode` 耗时变化 |
| --- | ---: | ---: |
| `support-hybrid` | -3.99% | +2.41% |
| `support-hybrid-ePolygon` | +0.59% | +0.84% |
| `support-organic` | +2.47% | +1.07% |
| `support-organic2` | +1.63% | +0.95% |
| `support-organic-multiobject` | +0.40% | -0.81% |
| `support-gojira` | +4.46% | +1.61% |
| `support-gojira-hybrid` | +0.51% | +0.66% |

正值表示恢复后耗时增加。`support-gojira` 支撑中位数由 18.335 秒变为 19.153 秒，
`process + export_gcode` 由 43.910 秒变为 44.617 秒；三组支撑与整段差值均为增加，
主要成本出现在预计算。其他案例的变化不能仅凭汇总中位数认定存在同等幅度的因果收益或回退。
本表衡量恢复旧语义的成本，不是相对全部优化开始之前的累计收益。

恢复后 `support-gojira` 匹配历史完整模块输出，其余 7 个案例保持恢复前输出，模块输入均一致；
干净构建对临时模块基线的 8 案例重复回归通过。随后使用同一份已核对源码的干净构建，更新
`support-gojira` 的支撑模块基线，并为 `support-gojira-hybrid` 建立支撑模块基线；诊断快照随之更新。
性能基线、性能阈值和 G-code 基线不作更新。历史累计反向版本中的 `support-gojira-hybrid`
曾不稳定，因此不以它作为该新混合树案例的严格等效参考。

更新后的正式支撑模块基线已执行全部 8 个案例回归，结果为 8 个通过、0 个失败。

## 混合树碰撞任务平面与避让链分离（2026-10-30）

`TreeSupportData::calculate_collision(radius, layer)` 只依赖模型层与半径，没有前后层依赖；
`calculate_avoidance` 才依赖同半径的下层避让结果。此前碰撞缓存未命中时，碰撞求解会在避让链中
同步执行，使独立工作也进入逐层长链。本轮先将原有碰撞需求按“半径 × 层”展开并行求解，完成后
继续执行原来的避让链。零半径碰撞准备、需求范围、几何函数、参数和拼接顺序、节点合并与传播均不变。

这项调整不减少几何求解次数，而是解除执行布局造成的依赖；不同于此前没有净收益的有机树
`TreeModelVolumes` 提前调度，也不重复已经保留的同半径单 owner 或节点移动只读缓存优化。
保留原始半径请求；若缓存半径不满足既有取整规则的幂等性，则保持原先的交错执行，不猜测替代键。
没有新增持久缓存、公共接口、通用任务图框架或运行时实验参数。

同一份隔离 RelWithDebInfo DLL 通过临时开关进行 ABBA / BAAB / ABBA，每个案例每版 6 个正式
样本，共 48 个样本；每版独立预热。任务数组准备与释放、额外查询、调度及屏障均计入原有
`precalculate_geometry` 观察点。对照保留服务器修复、此前全部优化和 FillBase 参数相关 static 修复，
以下是本轮单项收益，不是优化开始以来的累计收益。正值表示耗时下降，负值表示观测到变慢。

| 案例 | 预计算耗时下降 | 支撑总耗时下降 | process + export 观测下降 |
| --- | ---: | ---: | ---: |
| `support-ePolygon` | 24.67% | 5.15% | 1.33% |
| `support-gojira-hybrid` | 12.04% | 1.59% | 1.54% |
| `support-hybrid` | 20.34% | -1.07% | -3.15% |
| `support-hybrid-ePolygon` | 19.17% | 0.87% | -0.06% |

新案例预计算从 195.562 ms 降至 147.325 ms，三组配对均值分别节省 55.314、42.112、46.195 ms；
支撑从 721.883 ms 降至 684.697 ms，三组方向也一致。大型混合树预计算从 1650.113 ms 降至
1451.510 ms，三组均改善；支撑从 12832.703 ms 降至 12628.809 ms，三组中两组改善。

两个旧小案例的绝对预计算节省仅约 0.75 ms 和 2.86 ms，支撑及整段不能据此宣称显著提速。
`support-hybrid` 的支撑中位数增加约 2.07 ms，三组配对方向不一致；这项负向观测完整保留，
不将其当作已经证明的算法回退，也不声称所有案例都变快。未修改的 export 存在波动，
不能将整段观测差异全部归因于此次调整。

按支撑节省除以原 `process + export` 计算阶段贡献，新案例约为 **1.02%**，大型混合树约为
**0.52%**；这与表中的整段实测降幅不是同一个指标。未对所有 CPU 规格、GUI 缓存完全命中场景
或内存峰值作普遍收益保证。

运行时候选、移除运行时开关后的构建以及最终清理构建均通过全部 9 个正式支撑模块回归。
另外三个混合树案例的各轮 A/B 规范化 G-code 指纹一致；新案例正式性能采样未保留 G-code，
不将其计入上述三案例的逐轮 G-code 核对。碰撞影子测量逐项比较轮廓、孔洞和点序，没有发现差异；
正式性能 A/B 不含这些重复求解与比较探针。

实验中磁盘不足造成的导出失败不纳入有效样本；无损压缩实验工作 PDB 后，将后续输出定向至
空间充足的独立目录。工作 PDB 链接崩溃后，仅实验隔离 DLL 禁用链接 PDB 输出，仍使用原
RelWithDebInfo 编译选项和诊断宏；正式构建配置及运行中的 GUI DLL 未覆盖。GUI 和后台程序
一直保留运行，未调整优先级或亲和性。正式基线和阈值不变。

本地详细报告位于 `build_Release/perf-experiments/20261030/collision-plane-budget/report.txt`，
原始每轮 CSV、JSON 和汇总保留；本轮临时 Tracy 与 G-code 在成功导出或核对后清理，旧实验未删除。

### support-hybrid 后续阶段复测

使用同一份 DLL 切换原实现与候选，交替 ABBA / BAAB 共 8 组、32 次正式采样。
预计算中位数从 3.668 ms 降至 2.568 ms（下降 29.99%，8/8 组更快），`drop_nodes`
从 20.287 ms 降至 18.928 ms（下降 6.70%，7/8 组更快）。支撑总耗时从 191.742 ms
降至 188.667 ms（观测下降 1.60%，6/8 组更快），未复现此前支撑中位数增加 1.07%。

从 `drop_nodes` 结束至支撑结束的后续阶段，7/8 组更慢，配对平均增加 0.594 ms，
不能直接当成纯波动；`drop_nodes` 配对平均节省 1.252 ms，计入后续开销后仍节省约
0.658 ms。此前阶段也存在变化，不能把支撑总耗时的全部观测差异归因于此次优化。

`process + export_gcode` 独立中位数增加 2.95%，但按组配对为 4 组快、4 组慢，
配对平均反而节省 4.524 ms。其配对均值差的描述性重采样区间约为 [-31.18, +23.38] ms
（候选减原实现），不足以确认稳定的整体收益或回退。支撑总耗时的对应区间也跨过零。
因此保留目标阶段可重复的改善，不宣称该小案例的整体耗时稳定提升。

两种模式的模块输入、输出与正式基线一致，完整诊断报告一致；32 次采样的规范化 G-code
指纹一致。复测未改算法、基线、运行中的 GUI DLL 或后台程序。
详细复测记录见 `build_Release/perf-experiments/20261030/hybrid-collision-plane-recheck/REPORT.md`。

提交前再次使用移除实验开关的最终 DLL 执行全部 9 个正式支撑模块回归，9 个通过、0 个失败。
复测及最终回归未更新任何基线或阈值；回归生成的临时 G-code 在比较后清理，诊断报告保留。

## 混合树模型落点几何按层惰性复用（2026-10-30，未保留）

`drop_nodes` 中模型落点检查会反复调用 `get_placeable_areas(0, obj_layer_nr_next)`，
其内部仍执行原零偏移清理。测量未改变求解；大型混合树 572 个活动层调用 2291 次，
累计 518.145 ms；新 ePolygon 案例 359 层调用 1318 次，累计 52.936 ms。
旧 `support-hybrid` / `support-hybrid-ePolygon` 分别只有 40 / 6 次，累计不足 1 ms。
这些是并行调用的累计墙钟，不是支撑关键路径时间或可实现的节省。

候选在每层使用 `std::call_once` 惰性保存完整原求解结果，分组与节点移动共享 const 引用；
没有绕过零偏移清理、修改落点条件、改变轮廓顺序或增加跨层持久缓存。准备、同步、读取和
释放成本均计入原支撑阶段。没有重做模型层几何归一化或通用 Clipper 内核优化。

同一 DLL 切换原实现与候选，两案例各按 ABBA / BAAB / ABBA 采样，每版每例 6 次，
共 24 次正式采样；每版每例独立预热。正值表示耗时下降，负值表示观测变慢。

| 案例 | drop_nodes 中位数下降 | 支撑总耗时中位数下降 | process + export 中位数观测下降 |
| --- | ---: | ---: | ---: |
| support-gojira-hybrid | 1.44% | -0.70% | 0.68% |
| support-ePolygon | 1.74% | -0.01% | 1.40% |

大型案例 drop_nodes 三组配对平均节省为 -144.160、41.873、-24.554 ms，只有一组改善；
支撑总耗时三组为 -511.059、158.136、-112.131 ms，也只有一组改善。不能根据独立
中位数或导出的变化声称该复用有明确支撑收益，也不能据此证明候选必然导致回退。
新 ePolygon 的支撑中位数基本不变，不能用两次测量的累计调用时间代替整体收益。

因此撤销候选，不保留新的 call_once 或层内缓存。运行时候选通过全部 9 个模块回归，
24 次正式采样在各案例内的规范化 G-code 指纹一致。源码与隔离构建恢复后再次执行正式
模块回归；结果保存在下述实验目录的 final-quality.json。
基线、阈值和正常 GUI DLL 不变，后台程序未停止；无本轮代码提交。

证据位于 `build_Release/perf-experiments/20261030/model-landing-budget`：
`measurements.json`、`ab-samples.json`、`ab-summary.json`、`decision.json`。
初次恢复构建遇到 C2471；对编译 PDB 作无损 NTFS 压缩释放磁盘空间后重试成功，
没有删除或禁用正式配置的调试符号。后续性能样本来自同一份成功构建的运行时 DLL。

## 混合树只读包含查询的包围盒准备（2026-10-30，预算停止）

架构审查发现，Circle 节点移动的 `is_inside_ex` 每次都会调用 `get_extents(ExPolygon)`，
重新扫描外轮廓。旁路方案按本层所需的缓存半径准备避让几何包围盒，并为下一层零半径
碰撞几何准备包围盒；后续仍按原多边形顺序调用相同的包围盒包含和 `ExPolygon::contains`。
没有改变孔洞、边界语义、分支顺序、几何求解、节点拓扑或发布顺序；原查询结果始终驱动切片。
这不是此前投影距离下界筛选、线段裁剪轮廓筛选或有机树局部差集 ROI 缓存的重复实验。

同一隔离 DLL 对 `support-gojira-hybrid` 执行 off/on/on/on/off 测量，任务奇偶交替
原查询与旁路查询的先后次序。三轮每轮覆盖 238959 次避让包含和 238959 次下一层碰撞包含，
合计核对 1433754 组布尔结果，差异为零；五轮规范化 G-code 指纹一致。

| 轮次 | 查询原/旁路累计 ms | 末完成线程查询节省 ms | 层准备与释放 ms | 净预算 ms |
| --- | ---: | ---: | ---: | ---: |
| 2 | 963.930 / 308.924 | 24.972 | 38.184 | -13.212 |
| 3 | 935.709 / 297.410 | 22.840 | 37.682 | -14.842 |
| 4 | 805.023 / 259.902 | 19.072 | 37.030 | -17.959 |

准备计时包含节点需求扫描、半径分组、几何缓存读取、辅助包围盒分配和构建；释放计时包含
分组几何和包围盒释放。预算未进一步扣除按任务指针数组的构造与容量归还，因此仍是偏向
候选的估算；在此估算下已不满足门槛，不再为额外开销进行实验。诊断记录、逐查询读钟与
事后 CSV 归并属于探针开销，不能作为正式候选成本或性能回退来解释。

累计查询墙钟含抢占和旁路预热影响，不能视为独占 CPU 或直接节省；按层末完成线程归因
也不是完整 TBB 关键路径。on 轮传播耗时约 3454 / 3394 / 3104 ms，前后 off 轮约
3141 / 2683 ms，存在可见测量扰动，不把这些数当作优化 A/B 的实测收益或回退。

预先门槛要求三轮末完成线程净预算均至少 30 ms 且达到传播的 1%，本轮均未通过，
因此没有进入无探针候选实现或正式性能 A/B，也没有将节点回调拆为更多并行阶段。
结论只否定这项按层准备方案的净收益依据，不证明其他查询组织方式不可能有效。
若以后重新考虑，必须提出不同的计算量或关键路径依据，而不能只重做包围盒缓存。

临时插桩已撤销并重新构建，全部 9 个正式支撑模块回归通过。已有文档修改保留；
算法源码、FillBase、基线、阈值及正常 GUI DLL 均保持实验前内容，后台程序未停止，无提交。
证据位于 `build_Release/perf-experiments/20261030/inside-bounds-budget`：
`plan.json`、`captures.json`、`decision.json`、`restored-quality.json`、`final.json`。

## 下一阶段架构优化立项与验收门槛（2026-10-30）

用户确认目标：在不改变当前输出的前提下，大型案例的支撑总耗时至少下降 10%。
这是新一轮工作的验收目标，不是已经取得的收益，也不是保证现有约束下必然能够实现。

- 主攻当前大型混合树 `support-gojira-hybrid`；`support-gojira` 等有机树案例用于回归与
  性能保护，不把不同算法的观测变化混为一项收益。若另行主攻有机树，应独立满足同样门槛。
- 对照为包含服务器修复及全部已保留优化的当前版本，不回退确定性修复，不以历史未优化版
  的累计收益抵扣本轮目标。原型、算法、参数、模型与线程数之外的环境应保持可比。
- 核心指标为 `path.support.total`。验收需相对匹配对照下降至少 10%，并经重复、交替 A/B
  证明可重复；不能用单个局部阶段的百分比、最快一次或 export 波动代替。
- 同时报告支撑各阶段、`Print::process + Print::export_gcode` 以及配对方向和波动。
  局部贡献用原整段时间作分母单列，不能与整段实测改善混淆。
- 输出不变：全部 9 个正式支撑模块输入和输出指纹一致；主攻与受影响混合树案例的规范化
  G-code 与本轮匹配对照一致。不能通过放宽容差、改参数、更新基线或接受微小几何变化过关。
- 实现前先做架构可行性评审：说明具体删除的计算或缩短的依赖，以及准备、索引、存储、
  同步、额外请求和回退成本；预算不足时不编码，不重复已结束的局部缓存/查询实验。
- 最近现有记录的支撑总耗时约 12.6～13.4 秒，仅作立项量级参考，10% 对应约 1.3 秒。
  不是本轮新测量或固定阈值；正式验收必须使用届时同构建条件、同输入的匹配 A/B 分母。
- 暂不改算法、正式基线和阈值，不提交。若找不到达到目标的可信方案，应明确暂停此轮
  等效架构优化，不用多个不确定小收益拼成 10%，也不宣称支撑算法已经最优。

## 混合树 MST 线段碰撞的批量排除（2026-10-30，预算停止）

研究的是减少完整裁剪次数，而非重复查询缓存或单次投影微调。每层合并完成后，根据有效、
非 fading 的 Circle 节点及既有 MST 枚举邻接线段；不读取稍后实际发生的请求作为免费输入。
按首次出现顺序对无向线段去重，以 4 / 8 / 16 条为一批。批次包围盒仅排除明确无关的
完整模型轮廓，保留轮廓顺序；批量求交为空则旁路标记整批无碰撞，否则沿用原逐条求解。
旁路结果不写入原缓存，也不参与节点决策、几何、拓扑或 G-code 生成。

同一隔离 DLL 在 `support-gojira-hybrid` 上执行 off/on/on/on/off。三轮旁路均覆盖全部
实际 MST 缓存未命中，实际缓存命中和未命中请求与三种批量结果均未发现布尔差异；
原来的双向查询缓存完整保留，不把缓存命中计入可删除的完整裁剪成本。
每轮枚举 478116 个请求，去重后 261762 条；实际原 MST 缓存未命中约 22.3 万次。
这项预先调度会计算原分支后来不需要的请求，其成本完整计入；不存在事后筛选请求的优势。

| 批量大小 | 批次数 | 空批次比例 | 非空回退线段数 | 三轮末完成线程净预算 ms |
| --- | ---: | ---: | ---: | ---: |
| 4 | 65712 | 92.75% | 18818 | -114.436 / -127.389 / -122.286 |
| 8 | 33044 | 86.66% | 34600 | -122.998 / -138.250 / -133.741 |
| 16 | 16695 | 76.63% | 60731 | -228.191 / -249.421 / -248.904 |

收集、去重和索引构造三轮为 64.426 / 68.302 / 68.808 ms；释放约 9.7～10.2 ms。
4 条一批的实际并行求解墙钟为 279.230 / 288.272 / 280.919 ms，已经包含请求向量、
批次轮廓筛选与复制、调度、完整裁剪、非空逐条回退、计数归并及临时对象销毁。
各层末完成工作线程的原实际 MST 裁剪累计约 237～239 ms。整批排除率高，不等于
关键路径净收益：本方案引入了额外请求、分组成本和独立批量阶段屏障。

原裁剪的累计墙钟含调度、抢占和旁路预热影响；按末完成线程归因不是完整 TBB 关键路径。
本预算只作筛选，不证明候选必然导致同等毫秒数的真实回退。on 轮同时执行三种旁路、
原查询与核对记录，传播约 3961 / 4132 / 4122 ms；前后 off 轮约 3255 / 2686 ms，
存在可见探针和环境扰动，不能当作正式候选性能 A/B。

预先要求至少一个批量大小在三轮均无差异、覆盖至少 80% 的实际未命中请求，并有至少
50 ms 且达到传播 2% 的正向净预算。本轮三种大小全部未通过，停止，不实现正式候选，
不继续围绕批量大小调参。若以后重启，必须证明能减少实际必要请求或避免新增关键路径，
而不是仅凭批次为空比例高重新尝试。该结论不覆盖其他算法或其他形式的共享裁剪器。

五轮规范化 G-code 指纹一致。临时插桩已撤销并恢复编译，全部 9 个正式支撑模块回归通过。
算法源码、FillBase、基线、阈值、正常 GUI DLL 和此前文档改动均在实验前后核对一致；
后台程序未停止，无提交。本节在保护核对完成后追加，不替换已有实验记录。
证据位于 `build_Release/perf-experiments/20261030/line-batch-budget`：
`plan.json`、`captures.json`、`decision.json`、`restored-quality.json`、`final.json`。

## 支撑架构 10% 门槛可行性评审（2026-10-30，未进入算法改造）

结论：当前审查过的候选，没有达到“输出不变、支撑总耗时至少下降 10%”的可信净预算，
不进入架构实现，不再用小缓存或任务重排实验代替该目标。目标尚未达成；这不是算法已最优
或所有等效优化均不可能的证明，也不排除未来有证据支持的组合方案。

先重新分析最近同 DLL 原实现模式的 6 个大型混合树样本，而非重新挑选快样本。
支撑总耗时中位数 13448.502 ms，10% 对应 1344.850 ms。逐个样本核对顶层作用域无重叠，
入口、阶段间隙、尾部与各顶层阶段完整覆盖支撑根区间；父子阶段不重复累计。

| 区域 | 现有样本中位数 ms | 单靠该区域达到目标需削减约 |
| --- | ---: | ---: |
| 悬垂检测 | 2828.309 | 48% |
| drop_nodes 全部 | 4638.589 | 29% |
| 其中：几何预计算 | 1515.285 | 89% |
| 其中：节点传播 | 3062.153 | 44% |
| draw_circles | 878.255 | 超过其全部耗时 |
| generate_toolpaths 全部 | 3135.077 | 43% |
| 其中：轮廓承托规划 | 2430.026 | 55% |
| 首阶段前入口区间 | 1606.938 | 84%，且不能把整个区间当作独占计算 |

表中比率仅按中位数作量级判断，不是可实现收益；各行不可相加。阶段时间为经过时间，
可能包含 TBB 竞争、其他任务运行或分配，不等于算法独占 CPU 成本。

架构与数据依赖审查：

- 节点传播已有整层任务化、并行候选、确定性拓扑应用及有序发布；下一层的节点、半径和
  合并关系由本层实际结果决定。重做按层/连通分量 wavefront、节点 draft、创建锁或延后
  清理，均与历史已结束方案重复。Circle 查询批处理已另行测量，不具备净收益依据。
- 轮廓承托规划向下追加 printed_paths 和 paths_to_support，因此动态补偿并非各层独立。
  下层静态覆盖已按已知需求并行准备。不能通过分组 union、任意重排、跨层跳算或更换
  几何语义取得等效性；旧并行与流水线评估没有给出本轮 1.3 秒级净预算。
- TreeSupportAreas 已完成中间几何与 SupportLayer 的解耦。继续改名、增加 DTO、SoA 或
  通用任务框架本身不删除主导几何求解，现有数据不足以支持 10% 收益承诺。
- TreeSupportData 初始化把各层独立轮廓准备与前缀累计混在一个串行循环，这是未被前述
  结构直接覆盖的准备边界；因此仅补一次分段诊断，未实施并行或持久化前缀替代方案。

初始化补证据保持原循环、原求解及原先每 10 层的 union 输入与顺序，仅加入临时计时。
同 DLL off/on/on/on/off，每轮 994 层；三轮有明细，记录调用线程与整个进程 CPU，
日志只用于判断填充窗口先后，不据无时间戳的行号计算精确重叠毫秒数。

| 轮次 | 初始化 wall ms | 独立层准备 ms | 累计复制/追加 ms | 有序累计 union ms |
| --- | ---: | ---: | ---: | ---: |
| 2 | 1520.246 | 727.615 | 19.728 | 772.759 |
| 3 | 1685.245 | 801.437 | 25.647 | 857.705 |
| 4 | 1477.137 | 694.323 | 19.418 | 763.246 |

即便理想地将独立层准备全部视作免费，在测量条件下也只对应支撑总耗时 5.78%～6.44%；
仍需把有真实前层依赖的累计 union 再削掉约 52%～66% 才到 10%，尚无保持完整输出不变的
方案支撑该幅度。改成共享前缀视图最多针对本轮约 20～26 ms 的复制预算，不能误称能省掉
整个 1.5 秒初始化；若 regroup/reduce 改变 union 输入及舍入，不符合当前验收约束。

三轮日志均在初始化结束后才记录模型填充结束，说明两者有重叠。初始化线程 CPU 约
1406～1422 ms，同区间整个进程 CPU 约 39688～43422 ms，不能把入口 wall 全部解释为
独占支撑关键路径。此前有机树旧缓存删除与任务优先级实验也存在已证实的资源竞争和成本
迁移；这些旧数据仅作机制警告，不直接定量推广到当前混合树。

有机/混合 gojira 项目的 project_settings 仅发现 support_style 和不同设置列表差异，但
3dmodel.model 的原始内容哈希不同，尚未证明有效对象配置、变换及填充输入完全相同，
不宣称两者可互为严格因果对照。

补证据五轮规范化 G-code 指纹一致；诊断代码已逐字节恢复并重新编译，全部 9 个正式
支撑模块回归通过。原型未实施，基线和阈值不变，正常 GUI DLL、后台程序及此前文档
改动保留，未提交。不会把本次评审标记为已经完成 10% 性能目标。
证据位于 `build_Release/perf-experiments/20261030/architecture-10pct`：
`review.json`、`initialization-plan.json`、`initialization-captures.json`、`initialization-final.json`。

## 本轮收尾状态（2026-10-30）

- 保留已提交并验证的等效优化；本轮未通过预算或 A/B 的候选均未进入最终算法源码，临时插桩已恢复。
- 最终恢复版本已经重新编译，全部 9 个正式支撑模块回归通过；本次文档收尾不重复编译和测试。
- 正式模块基线、性能基线和阈值不变；正常 GUI DLL 及运行中的后台程序不动。
- 本次收尾提交仅整理性能记录，不包含算法、构建配置或基线变更。前文“未提交”描述各实验结束时的状态。
- “输出不变，大型案例支撑总耗时至少下降 10%”的本轮目标尚未达成。暂停无新收益依据的实验，
  不将历史累计改善、小阶段收益或导出波动用于抵扣该目标。
- 后续重新启动需有新的计算量或关键路径证据，并对照本记录排除重复方案；如调整优先级，
  与导出优化结果一起按 `Print::process + Print::export_gcode` 评估，不据此宣称支撑已无优化空间。

实验原始证据保留在上述本地实验目录，未纳入版本库；未批量删除构建产物或测量数据。

## release-261030 合并核实与有机树末端确定性修复（2026-10-31）

合并来源为 `9bf4bd19e`，本地合并前版本为 `bc6f0e601`。保留服务器业务修复和此前已保留的
性能优化，不回退新的末端密度、窄长区域补点、根部规则、过渡层及悬空支撑处理。

### 旧基线差异的归因

- 项目保存的 `support_interface_min_area=0.25` 未列在相对系统预设修改项中，加载项目时被
  系统预设刷新为服务器的新默认值 `1`。仅在诊断命令中显式指定 `0.25` 后，9 个案例的模块
  输入指纹全部恢复为旧基线；没有修改案例或把该覆盖永久加入 manifest。
- 混合树的悬垂过滤、近热床移动阈值及 RoofFirst 的承托检查/外墙输出均有服务器业务改动。
  有机树的末端密度和补点规则、部分承托裁剪规则也发生了业务变化。分项恢复对照已定位
  `support-hybrid` 与 `support-organic2` 的差异来源。
- 为完成全部案例的归因，临时恢复合并前的支撑实现及 `remove_bridges_from_contacts`，保留
  其他服务器代码，并对齐上述参数。全部 9 个案例的模块输入、输出均与旧基线一致，包含
  普通支撑 `support-normal`。随后已逐字节恢复正式合并源码并重新构建。
- 这些检查解释了旧基线失配，不代表已完成实物打印质量验收。正式模块/G-code/诊断/性能
  基线和阈值均未更新；直接对旧模块基线运行 `module-test` 仍会报告已确认的业务差异，
  不能把本轮稳定性通过写成“旧基线回归全部通过”。

### support-gojira 的不稳定根因及修复

全量正式版本复测发现 `support-gojira` 的输入、悬垂和区域指纹稳定，但影响区域、节点及
最终模块输出不稳定。同 DLL 交替采样，新密度与补点规则下 3 次产生 3 种最终模块输出；
临时恢复旧采样规则后 3 次最终输出一致，部分内部诊断仍有差异。该对照说明触发条件，
不能据此声称新规则引入了新的数据竞争。

根因位于 `RichInterfacePlacer::add_point_as_influence_area` 的共享发布过程：多个源层任务
可向同一插入层发布末端，锁内按网格执行 first-wins 去重。锁保证容器安全，却让同一网格
候选的坐标/属性选择，以及 `move_bounds` 的排列，依赖工作线程先后顺序。后续传播合并
消费这些初始元素，因此线程调度可传递为不同的树结构和挤出路径。

正式修复仍并行执行原采样和几何计算，每个源层任务写自己的候选槽；并行结束后按源层
升序和任务内部原始生成顺序统一去重、发布。去重网格、所有候选的采样坐标和属性计算、
原 first-wins 业务条件不变，只固定冲突仲裁与发布顺序。没有按内存地址排序，没有关闭
新采样规则，也没有将正式几何算法串行化。每个已占用网格仍发布一个有效原始候选。

### 最终验证

- VS2019 RelWithDebInfo 隔离构建编译及链接通过；正常 GUI DLL 未覆盖，后台程序未停止。
- 全部 9 个支撑案例各运行 3 次，共 27 次切片。各案例的完整指纹报告在三轮内一致，
  模块输入均与修复前正式合并版本一致。
- 除原本不稳定的 `support-gojira` 外，其他 8 个案例的模块输出均与修复前一致。
- 额外以未修复的原实现作参考，只让初始末端生成按源层顺序串行执行，保持新采样规则。
  `support-gojira` 的完整指纹报告与修复后的并行版本一致。参考实验已移除，最终并行版本
  重新编译后再次切片，仍与已验证结果一致。
- 未修改任何正式基线或阈值。上述运行不是性能 A/B，不据此声明新的性能提升或已达成
  10% 支撑耗时目标。

本地证据目录为 `build_Release/perf-experiments/20261030/merge-verification`：
`all-support-final.json`（修复前 8 稳定/1 不稳定）、`gojira-stability-summary.json`、
`tip-fix-final.json`（修复后 9 案例三轮验证）、`tip-serial-final.json`（固定顺序参考及最终恢复）。
实验源码、开关和串行设置未进入正式实现；本地证据不纳入版本库。

## 悬空支撑裁剪的承托区域并行预计算（2026-10-31）

本轮从合并后的 `2ffab5502` 出发，不回退服务器业务规则。新热点为混合树
`draw_circles` 中的 `prune_floating_supports`，不是此前有机树避让传播的缓存或流水线实验。
`support-gojira-hybrid` 的串行裁剪约耗时 6.7 秒，其中承托区域的 union 和 offset
合计约 5.2 秒；候选筛选约 90 毫秒，主要预算不是容器管理。

### 实现与等效性边界

- 先依据未裁剪的原始下层区域，按层并行构造承托区域。每个任务拥有独立的输入快照和结果。
- 正式裁剪仍然自下向上串行执行。只有实际下层输入与快照的轮廓、孔洞及点序全部精确一致，
  才复用预计算结果；任何不一致均用实际保留下来的下层区域重新求解。
- 保留原来的候选拼接顺序、先 union 后 offset、承托比例阈值、接地判断和区域发布顺序。
  不用哈希碰撞概率替代完整比较，不近似几何，不忽略下层裁剪依赖。
- 跳过零高度层、空区域清空下层输入及取消切片的处理保持原语义。未增加文件或修改 CMake。

### 同 DLL 交替 A/B

VS2019 RelWithDebInfo 隔离构建；每种实现预热一次，三组交替采样，顺序为 A/B、B/A、A/B。
服务器修复、输入配置、后台程序、优先级和线程亲和性均保留。下表为各实现的耗时中位数；
整体列先对每轮 `process + export_gcode` 求和，再取中位数，不是两个中位数相加。

| 案例 | 原支撑耗时 | 新支撑耗时 | 支撑下降 | 原 process + export | 新 process + export | 整体下降 |
|---|---:|---:|---:|---:|---:|---:|
| support-gojira-hybrid | 18315.426 ms | 13836.340 ms | 24.45% | 43976.927 ms | 39184.364 ms | 10.90% |
| support-hybrid | 241.454 ms | 215.363 ms | 10.81% | 1107.816 ms | 1081.857 ms | 2.34% |
| support-hybrid-ePolygon | 272.787 ms | 196.600 ms | 27.93% | 746.944 ms | 679.224 ms | 9.07% |
| support-ePolygon | 932.485 ms | 713.325 ms | 23.50% | 3560.354 ms | 3326.395 ms | 6.57% |

大型案例的裁剪阶段由 6687.346 ms 降至 2094.492 ms，`draw_circles` 由 7802.227 ms
降至 3215.379 ms。711 次原始串行承托求解中，候选只有 36 次需要回退重算；并行预计算
约 318 ms。所有快照构造、精确比较、回退、调度与析构成本均计入支撑和 process 的外层计时。
这不是累计历史收益，也不将其推广为有机树性能改善。导出代码未改动，仍单列采样中的导出波动。

实验开关及逐层回退计时已从正式实现移除，保留裁剪总阶段和预计算阶段计时。
最终源码已重新编译，全部 9 个正式支撑模块的输入、输出回归通过；上述 4 个受影响案例
还进行了同 DLL 新旧实现的规范化 G-code 指纹直接比较，结果全部一致。清除开关重新编译后，
再次验证 9 个模块及这 4 个案例的 G-code，仍然一致；没有用旧 G-code 基线掩盖服务器业务差异。
正式基线、阈值和正常 GUI DLL 不变；本次提交仅包含算法优化和本节性能记录。
证据目录：`build_Release/perf-experiments/20261031/prune-parallel`，
包括 `summary.json`、`measurements.json`、`quality.json`、`gcode-checks.json` 和最终验证记录。

## 有机树屋顶发布共享锁修复与承托判定预计算验收（2026-11-02，未提交）

在验收混合树候选时，`support-organic-multiobject` 曾出现对象 0 输出变化和访问异常。
仅凭上游节点/区域指纹一致不能排除问题：原始快照插桩的 12 轮虽然一致，正常堆配置下的
原实现调试运行仍捕获到真实访问异常，调用链为 `vector<Polygon>::_Tidy -> append ->
InterfacePlacer::add_roof_unguarded -> add_roofs -> sample_overhang_area`。

根因是 `InterfacePlacer` 副本共享屋顶输出引用，却各自默认构造了独立 `std::mutex`。
源层任务的锁不能互斥，可能并发修改同一目标层、多边形 vector 与层存储。修复为复制时
共享的 `shared_ptr<mutex>`；不改变采样规则、几何求解和单个调用内的拼接顺序，不串行化
重几何计算。共享锁消除这处数据竞争，但不等于给所有合法跨线程发布额外定义全局顺序。

仅锁修复后，有机树多对象连续 15 轮匹配原模块输入/输出，再通过全部 9 个正式案例，
共 24 次模块检查，未出现访问异常。随后恢复混合树候选，在相同锁修复基础上重新对照。
前一轮减法精度恢复保留；`support-gojira` 仍以已恢复的历史兼容输出 `6ca9c0bf19c9dbecc779b8d53038c7d9`
验收，不更新其现有正式基线，其他 8 例对照正式模块基线。

保留的性能候选在原逐层承托区域准备任务中并行计算区域保留标记。实际下层几何与快照
完整按序相同且标记完整时才复用，否则沿用原 carrier/ratio 求解。同层重复引用同一
`(type,index)` 时禁用标记复用，保留原串行移动几何可能影响后续引用的行为。最终仍自下
向上按原区域顺序发布，不更换 Clipper 求解或阈值；这主要缩短串行关键路径，不声称减少
总几何求解次数。

同 DLL 每模式预热，按案例相邻 AB/BA/AB，6 场景共 36 份性能样本。两侧均包含共享锁和
减法精度修复，不把稳定性修复归入候选收益。大型混合树的中位数如下：

| 指标 | 原实现 | 候选 | 观测下降 |
|---|---:|---:|---:|
| 悬空支撑裁剪 | 约 2.2 秒 | 约 1.0 秒 | 53.10% |
| 支撑总耗时 | 15570.575 ms | 14470.375 ms | 7.07% |
| process + export | 43313.101 ms | 42864.364 ms | 1.04% |

整体配对方向不一致，不能把整体中位数改善称作稳定的端到端收益；保留依据是三对均
更快的局部裁剪和支撑耗时。小型 hybrid 支撑中位数下降 3.86%，hybrid-ePolygon 下降
11.81%；临时三对象混合树下降 5.94%。临时场景仅通过 CLI `--support-style tree_hybrid`
覆盖已有 organic 多对象项目，未修改 3MF 或 manifest，已确认进入混合树路径。有机树
多对象作为不执行新分支的环境对照，其观测耗时变化不计作本次优化收益。

`support-ePolygon` 追加三对后共六对：支撑中位数下降 4.25%，但 process+export 中位数
增加 2.19%，export 中位数增加 6.23%。没有证明这是噪声，也没有证明一定是分配/缓存
间接影响；作为明确待查的整体回退风险保留，不据此修改性能基线或阈值。

候选开启后全部正式案例通过模块对照；四个既有共享此树支撑实现的案例和临时三对象
混合树，各完成两轮模块与规范化 G-code 直接比较，均与原实现一致。移除实验开关、
重新编译后，全部 9 例和临时场景再次通过，受影响五场景 G-code 仍相同。此前失败记录
未删除，未放宽比较条件。当前保留代码，但不宣称所有案例整体性能均改善，尚未提交。

另验证了 VS2019 下 `vector<map>` 扩容会搬迁几何缓存值，但尚未确认本案例的活跃引用
窗口，未将其当作本次根因，也未混入容器改造。调试器默认堆检查造成的超时轮不计作
稳定性样本；实际异常栈来自正常堆配置的调试运行。

本地证据：`build_Release/perf-experiments/20261102/organic-stability`（异常栈、共享锁验证、
报告），`prune-decisions-accepted`（质量对照、A/B、追加 export 复测、最终检查）。
全部临时插桩和实验开关已移除，基线、阈值和正常 GUI DLL 不变，后台程序未停止。

### support-ePolygon 导出回退复核（同日，未提交）

上述回退记录保留。追加两批独立的同 DLL 六对交替对照，每批每模式预热：一批在已有
日志边界外部采集 Windows CPU/内存/I/O 计数，另一批恢复标准性能采集流程以排除观察
干扰。未改算法、基线、阈值或后台程序。全部 24 份正式样本规范化 G-code 指纹一致。

| 指标 | 标准流程原实现 | 候选 | 观测下降 |
|---|---:|---:|---:|
| 支撑 | 779.255 ms | 711.229 ms | 8.73% |
| export | 2019.750 ms | 2013.572 ms | 0.31% |
| process + export | 3556.790 ms | 3461.045 ms | 2.69% |

支撑和整体均六对改善，export 配对方向各半，不宣称导出收益。外部计数批次 export
中位数仅增加 0.25%，未复现此前约 6% 回退；导出线程/进程 CPU 没有增加，G-code
读写量一致，没有支持持续新增计算或 I/O 的证据。页错误和内存增量不是分配耗时，
不能据此彻底排除内存/缓存效应；也未通过调度栈证明早先慢样本的具体原因。

保留支撑优化，不修改 export。结论是本轮没有复现持续导出回退，而不是证明早先必为
噪声；此前大型案例整体配对方向不一致的限制仍有效。本轮算法未改，沿用前述最终
构建的完整正确性验收，不冒称重跑全部模块。隔离正式二进制已恢复，未提交。
详细方法、边界与原始数据见 `build_Release/perf-experiments/20261102/export-regression/REPORT.md`。

## 按删除标记跳过 drop_nodes 的无效全层清理（2026-11-03）

每个非空传播层原来都会扫描所有层的节点，删除 `is_processed` 节点。新增局部
`cleanup_needed`：入口为 true，以保留入口标记的处理；两个串行置位点请求清理；
仍在原位置按原顺序删除，之后复位。只有没有新标记时才跳过扫描，不是将必要删除
延迟到传播结束。新节点默认未处理；没有新增节点字段、索引、原子变量或几何求解。
后续新增 `is_processed=true` 写入时必须同步请求清理，源码已注明此约束。

先以原流程旁路核查两轮：大型混合树 712 次清理中只有 201 次需要执行，删除节点
引用 310 个；可省 55,614,905 / 85,624,170 次节点访问。无新标记轮次实际删除均为零，
对应串行扫描预算约 212～245 ms。该候选此前仅列为待验证项，与已否定的延迟清理不同。

同 DLL 每模式预热，四个受影响案例各三对 AB/BA/AB，共 24 份正式样本，所有规范化
G-code 均与当前原实现参考一致。大型 `support-gojira-hybrid` 的中位数如下：

| 指标 | 原实现 | 候选 | 观测下降 |
|---|---:|---:|---:|
| drop_nodes 传播 | 4110.427 ms | 3751.738 ms | 8.73% |
| drop_nodes 总阶段 | 5598.246 ms | 5325.969 ms | 4.86% |
| 支撑总耗时 | 14687.026 ms | 14211.608 ms | 3.24% |
| process + export_gcode | 42629.640 ms | 42349.381 ms | 0.66% |

传播、drop_nodes 与支撑总耗时均三对改善。整体配对方向不一致，0.66% 只是观测
中位数变化，不宣称稳定端到端收益；没有修改 export。非目标阶段仍有波动，不能将
支撑全部耗时差逐毫秒归因于本次扫描优化。小案例可省扫描仅约 0.2～4.4 ms，
不把其其他阶段的变化全部归入此优化；未见其他案例持续超过 2% 的支撑回退。

实验开关与临时记录已移除并重新编译，四个受影响案例再次通过模块与规范化 G-code
直接核对。最终九个案例的模块核对记录保存在实验目录：八个使用正式基线，
`support-gojira` 沿用既有历史兼容参考，不修改其已知不同的正式基线。
基线、阈值、正常 GUI DLL 和后台程序均未改动；没有 CMake configure。
证据目录：`build_Release/perf-experiments/20261103/drop-cleanup-demand`，详见其中 `REPORT.md`。

## 实际下层变化后的承托比例层内并行（2026-11-03）

本项在已经保留的 `cleanup_needed` 优化之上单独比较，不是累计历史收益。
既有标记预计算无法复用的回退层，仍按原层序重建实际 carrier；当当前层区域至少
16 个、已有完整标记数组证明有效区域引用不重复时，只将该层的比例判定并行化。
复用现有 unsigned char 数组，各任务只读实际几何、写独立标记，等待完成后再按
原序移动区域。重复引用、不完整缓存、接地与小工作集仍走原路径；不改几何求解、
参数或质量阈值。并行临时几何的内存峰值没有单独测量，不承诺峰值内存不变。

大型混合树两轮旁路核查均为 36 层、6084 次判定，差异为零。串行约 105～108 ms，
旁路并行及准备约 22 ms，说明值得进入实际 A/B，但不是正式净收益证明。
同 DLL 每模式预热，四个受影响案例各三对 AB/BA/AB，共 24 份正式样本：

| support-gojira-hybrid 指标 | 原实现 | 候选 | 观测下降 |
|---|---:|---:|---:|
| 悬空支撑裁剪 | 985.791 ms | 893.473 ms | 9.36% |
| draw_circles | 2129.465 ms | 2027.236 ms | 4.80% |
| 支撑总耗时 | 12807.972 ms | 12671.006 ms | 1.07% |
| process + export_gcode | 38674.874 ms | 38867.304 ms | -0.50% |

裁剪和支撑三对均改善，但 export 三对均慢，不能直接当作噪声忽略。因此追加独立
BA/AB 两对：裁剪仍均更快，中位数下降 7.73%；支撑中位数下降 0.86%、整体下降
0.64%，但两对方向各半。保留依据是五对同向的裁剪改善和首批三对同向的支撑改善，
不宣称导出风险已排除或稳定端到端净收益。首批候选在支撑执行前已有约 90～148 ms
耗时差，说明运行状态影响归因，但不彻底排除后续分配/缓存间接影响。两批数据分报，
不混合取中位数或挑选快轮次；小案例没有实际运行新并行分支，不把其波动算作收益。

28 份正式性能样本规范化 G-code 全部与当前原始参考一致。清除实验开关、重新编译后，
四个受影响案例再次通过模块和 G-code 核对；九个模块最终核对另见实验记录，
`support-gojira` 沿用既有历史兼容参考，其他八个使用正式基线。基线、阈值、正常
GUI DLL、后台程序与既有优化均保留；没有 CMake configure。
证据目录：`build_Release/perf-experiments/20261103/prune-fallback-ratios`，详见其中 `REPORT.md`。

## 塔规划查询短路与作用域缓存（2026-12-08，双案例 A/B 完成）

基于编译适配提交 `8202fb0b4`，在 `_make_wipe_tower()` 的同步调用栈中建立
`ScopedToolQueries::PlanningScope`。仅无 Texture zone、非受保护 Texture 文档且
mixed 定义为空时启用；其他场景以及作用域外/owner 不匹配调用保留原查询顺序。
先判断 `skeleton_only && !global_skeleton_wipe`，必要时再懒查询塔状态；同一次
规划内懒缓存塔状态和 `extruders().size() > 1` 两个布尔值。首次查询异常继续抛出，
不将默认 false 当作有效结果；嵌套/异常退出恢复上一帧，不跨重新规划或模型复用。
作用域内只拆分/标记擦拭路径，不改变被缓存的物理工具配置；复杂虚拟路由不启用。

当前合并版本导出已有 `m_export_extruders`：每次导出初始化，逐层塔判断直接读其
大小。旧 a5f 候选的导出缓存不再重复移植，也不将旧组合收益算作本次收益。
TLS 只供同步规划调用使用，不用于 TBB 导出工作线程。

临时独立 C++17 检查覆盖短路真值/调用次数、false 结果缓存、未使用时零查询、owner
隔离、嵌套、异常、线程隔离、复杂场景回退和重新规划后重新计算，MSVC14.51 下运行通过。
按用户要求不保留该测试源码或 CTest 目标。两个生产 cpp 复用隔离构建参数、
关闭旧 PCH 的 `/Zs` 检查均通过，产物仅在 `D:/tool-query-optimization-20261207`。

候选已在 D 盘使用同一 MSVC14.51/SDK26100、RelWithDebInfo 完整构建链接通过。
以 `8202fb0b4` 未优化版为 A，当前两项规划优化为 B，老虎与土拨鼠第一盘每态各正式
运行三次，共十二次新运行，全部成功，独立证据审计通过。按用户要求无预热，首次运行
计入，串行交替，不剔慢样本，不复用旧计时；输入、profile、资源与依赖一致。

每次先将 process、export 提交及 export 外实际发布等待相加，再取三次中位数：

| 案例 | A 总耗时（秒） | B 总耗时（秒） | 耗时减少 |
|---|---:|---:|---:|
| 老虎 | 45.560125 | 20.955599 | 54.00% |
| 土拨鼠第一盘 | 892.369523 | 712.876715 | 20.11% |

process 中位数分别减少 83.81%、35.77%；土拨鼠完整导出阶段略慢 0.58%，已经计入
上表总耗时，不将其剔除或直接相加阶段百分比。CLI 墙钟中位数分别减少 45.48%、19.62%。
两例三对均更快。两例全部正式输出的完整 EOF 命令哈希相同（保留 M73/F/E/fan/arc），
有效 CFG 相同；不将此结果外推为 Texture/mixed 等未激活场景全业务验收通过。
数字为两项规划优化的组合效果，不宣称各单项独立收益。

证据：`D:/tool-query-ab-20261207/REPORT.txt`、`RESULTS.json`、`INDEPENDENT-AUDIT.json`
及各 run 的原始 G-code、边界纳秒记录。采样过程中主工作区及主程序保护通过；没有改
几何、排序、RNG、默认参数、案例基线或性能验收阈值，未执行主构建、未修改依赖。
本批测量磁盘空间保留策略经用户要求改为 20GiB 硬安全底线，不是产品或性能验收阈值。
