# 锥体横向拖曳抬笔的 scratch 恢复回归

用户输入是 720 个三角形、362 个唯一顶点的细长锥体，约 41.43 × 41.43 × 291.59 mm；同一画笔横向拖曳抬笔比纵向明显慢。最新日志中一笔抬笔等待超过 158 秒，并反复发布 5,754 次没有推进输入前缀的 archive checkpoint。

日志中的 `frontier_capacity=2560000` 单是两个 64 字节 frontier 队列就需要 327,680,000 字节；完整 scratch 为 329,336,240 字节，超出保持不变的 256 MiB 限制。该阶段 READY 的本地 root/page 游标均为零，只剩一个已 materialized 的 overlap 段；parent 与空 child 的合并容量差被再次当作 checkpoint 进展。真正缩小 pending slice 后仍沿用先前 frontier 偏好，也无法恢复准入。

以上是旧日志的 64B 事实。当前 Working ABI 14 的 frontier 显式为 96B，两个队列每容量单位占 192B；CPU 用例先从旧日志减出固定开销 `329336240−2560000×128=1656240`，再按当前结构重建 `2560000×192+1656240=493176240` 字节的要求，仍在原 256 MiB 预算下验证更小 slice 的恢复。`ConeScratchAbi` 同时打印旧值、当前 ABI/字节数和未变的预算，不能把旧 64B 日志当作当前定价。

具体页形状为 parent cursor/capacity 均 651,264，加上空 child 的 capacity 1 后，combined cursor/capacity 为 651,264/651,265；CPU 场景向 checkpoint planner 传入的是 combined 数字。它额外将 no-progress latch 设为 true，证明这个一页的容量差即使在更严格条件下仍会绕过旧保护；原日志该 latch 是 false。

## CPU 策略与真实输入所有权

`gpu_paint_cone_penup_scratch_recovery` 直接调用生产恢复策略，包含 42 个场景：

1. 日志的一个已归档 overlap 段不能反复触发空 checkpoint；同时证明旧 physical capacity 规则仍会误判进展。
2. 尚未归档的 READY 或能够退休 wire 前缀的 archive 保留 checkpoint 恢复。
3. Brush 没有 coverage seal 时不能退休历史；HeightRange/RegionCells 保留原契约，未知 operation 不能宣称可退休。
4. 已 materialized 的 Brush 即使有很长的 applied 前缀，也不能把丢弃未来细分所需的旧 geometry 当作 checkpoint 进展。
5. 从旧 329,336,240 scratch 提取固定成本，并按当前 96B frontier 重建 493,176,240 字节要求；真正缩小 slice 后落入原 256 MiB 预算。
6. scratch 与总 residency 两个预算独立取交集。
7. 更小的 frontier 仍能容纳所有 initial roots。
8. 同一 slice 或更大的 slice 不撤销其 overflow 已证明的 frontier 需求。
9. 无效 slice/capacity 不产生恢复额度。
10. 固定开销或 initial root 下界真正超预算时继续拒绝。
11. `UINT32_MAX` 容量、`UINT64_MAX` 字节及不一致 exact bytes 不溢出或下溢。
12. 重试保留真实 queue 的 65 个冻结样本，取消后释放输入 owner，队列及 paint-host 账本不累积。
13. 同 facet 冲突保留原 descriptor 顺序的最长前缀，选择最早冲突 descriptor，而非排序后先发现的 facet。
14. 不同 facet 的多 root descriptors 保留并行，不能退化成全局逐 descriptor 执行。
15. 只比较新增 descriptor 范围，已 applied 的 facet 允许接收下一笔有序 footprint；冲突项保留到下一批。
16. 同一 descriptor 重复持有同 facet 非法，失败时释放临时 workspace。
17. 无新增、反向、越界范围、缺失输入或 source roots 均不派发。
18. root offset/count 的零值、缺失、超 quota 和 `UINT32_MAX` 边界均检查后再索引。
19. 无效 facet ID、混合 operation 和未知 operation 失败；即使较早 descriptor 已触发截断，也不能漏验 proposed 范围后部。
20. HeightRange/RegionCells 保持原量子，零 private workspace quota 下仍不分配 Brush 工作区。
21. Brush 排序 workspace 按 Scratch 账本记录私有分配峰值及 overhead；scope 0 和全局零 headroom 拒绝后均恢复原 used/by-kind 账本。
22. 显式 OrderedPredicates32 允许同 facet 的原序谓词，但最多 32 项；absolute applied 70 的目标精确为 102，包含 bit31；默认 IndependentFacets 仍仅选择到 71。
23. ordered packet 仍拒绝同 descriptor 重复 root、非法 ID/span/operation 和未知 semantics，失败时恢复工作区账本。
24. 最后单项 packet 与 HeightRange/RegionCells 保持原契约；非 Brush 不使用 ordered classifier/workspace，ordered Brush 也不能绕过 scope 0 配额。
25. 完整 archive 能同时满足 checkpoint 旧新 owner 重叠峰值和下一 dispatch 保留峰值时，优先全驻留，并逐字节验证两个峰值。
26. 缺少增长资格、device telemetry、device budget、buffer limit 或下一 dispatch 证明时，保留历史默认容量；小 archive 不超过实际块数。
27. 默认 192 块在 mandatory checkpoint 峰值精确 fit 时保留，一字节不足或已知 buffer 上限不足必须拒绝；没有增长 headroom 不能扩容。
28. 实际需求 928 块、设备容量 409 块时允许合法部分增长至 409；需求仅 220+16 块时选 236，不填满剩余 headroom。
29. 旧 owner 与新 cache 的重叠峰值、下一 COW/scratch shape、有效 device budget 分别约束增长；任一约束都不能被另一项充足空间掩盖。
30. mandatory 字节乘法/加法溢出与非法形状拒绝；仅下一 shape 证明溢出时保留默认并标记 peak unavailable；packet+draw 使用宽算术。
31. borrowed cache 已在 source owner 内，不能重复计费；checkpoint-owned cache 必须另计一次。构造旧漏计可准入、完整计费应拒绝的预算夹缝，并验证 checked owner 求和溢出清空输出。
32. Page-native COW 已到真实硬上限 2,097,152 页且 READY 含有 verified 非空推进时，在重新计算 32→16→8→4→2→1 段之前先归档；legacy 路径和 generic reducer 保持。
33. COW 尚可增长、页池尚未耗尽、零硬上限或缺少有效容量时，不能套用满窗口提前归档。
34. checkpoint candidate 失败或 no-progress latch 表示同一前缀未推进时，不能递归申请新 checkpoint。
35. READY 未 verified、applied 为零、空本地 page delta、GPU 仍在执行或存在暂停 WORK 时，都不能假装拥有可归档推进。
36. hard shader error、WORK/frontier 等非纯 COW 页溢出、零 root 目录或 root 溢出不得转成满页窗口 checkpoint；有效 root count 等于 capacity 仍合法。
37. incremental factory 的 patch SSBO 固定为 `65536×6×4=1572864` 字节；任意非空 changed-root 集都支付完整费用，空集为零。
38. incremental 建造峰值含旧 owner、新 cache 和临时 patch；精确 fit 允许、差一字节或 patch 超 driver limit 拒绝，求和溢出清空峰值。
39. 零 changed-root 不要求 patch buffer limit；临时 patch 只属于 construction overlap，不转成 cache 常驻费用或下一 dispatch reserve。
40. 构造实际持有 1,200,000 个历史 root 的 wire 容器，并追加 1,200 个新 root。两个 descriptor 内的 facet ID 各自唯一且合法；本 CPU 场景验证 span 计费，未运行几何契约构建或 GPU 分类。组合生产新 slice 计数与 unchanged 256 MiB scratch 策略，证明累计旧 floor 会误拒，而新 slice floor 可准入；同一 wire 的 cold applied 0 仍计全部 1,201,200 个 root。完整历史向量、旧 root 和 offset 仍保留并记录内存。
41. cold/FULL 从 applied 0 计完整 prefix；只有实际 READY lineage 才得到新 slice 上界，同 slice 的真实 overflow floor 不能撤销。
42. 无效 descriptor 范围、越界/溢出 root span 必须清空计数；合法零 root span 的结果也不能授权零 floor frontier 重试。

每场景通过 `RegressionMetrics.hpp` 记录操作耗时、CPU 进程 checkpoint 内存、独立的 queue 和 paint-host 账本。这组 CPU 场景不执行 wx 事件、GL、实际锥体射线命中或绘制。

## 真实 GL：精确归档前缀与原始几何

原有 `gpu_paint_working_page_cache_gl` 的 `test_checkpoint_resume_preference` 增加一个确定性的压力场景：真实 shader 写入第一段、真实 fence/receipt 路径发布 archive 后，注入超预算 frontier 偏好。第一轮必须降低 2→1 段的 slice 和 frontier，保留 READY/parent/原历史，不能再申请空 checkpoint；后缀在至多 32 次实际提交的 GPU batch 内完成，并与高预算完整 Page 投影逐节点相同。fence 的 Pending/Busy 轮询不计作 batch，另有 30 秒真实超时。

该 GL 用例另有相同 facet 的三个 descriptor 对照，验证依赖策略已经将 proposed 2 段截成实际 1 段时，未知来源的大 frontier 偏好仍可在原 256 KiB scratch 下恢复，且不把依赖约束写成永久 adaptive 上限。另一变体从容量 1 真正派发 shader，捕获 singleton 的 `OVERFLOW_FRONTIER` 和增长后容量，再降低预算；相同 singleton 不能撤销该实测需求，释放旧 scratch 后必须有界拒绝，不能反复 Paused。恢复原预算后仍须完成并与相同输入的参考精确相等。两条路径都验证 READY header、不可变 parent buffer/cache、accepted wire hash、applied/wire-base 前缀和 canonical owner 不变。

owned-cache 预算变体先真实绘制/归档复杂第一段，产生独立于 source 的物理 parent cache。后续两 root 完全在画笔内部，合法最小 COW window 只需一页，frontier 容量为 3，确保由其定价的 local root override 目录能容纳完整已接受的三个 facet；OVERFLOW_COW_OVERRIDE 旗标 4 同时包含 root 记录不足和 child page 不足，不能凭该旗标直接认定 page 需增长。通过真实 scratch backpressure 释放旧高水缓冲后，将 residency 预算置于 `complete_peak−owned_cache_bytes <= budget < complete_peak` 的可辨别夹缝；必须以 ResidencyBudget 拒绝、无 GPU 提交、无重复空 archive，READY/owner/wire/parent 仍完整。恢复原预算后完整 Page 必须与无压力参考逐节点相同，Undo 恢复原始，Redo 恢复同一 receipt，预算拒绝期间旧 parent 保留，最终 verified 替换后新当前 cache buffer 仍存活。`OwnedCacheAdmission` 输出真实 omitted/complete 峰值和预算，避免用低于所有 COW 固定成本的预算产生假回归保护。

cacheGL 的实际多 packet incremental factory 对照另验证 patch 建造峰值：精确 old+new+patch fit 后运行真实 incremental factory，随后在仅少一字节的 patch-only 夹缝选择真实 fresh factory。fresh 保持同一 cache 容量，全部 source-facet directory、changed/unchanged root GPU 记录必须精确匹配 archive，旧 GPU cache 的 root 数据仍有效且未修改。`CachePatchPeak` 输出费用、峰值、预算和实际容量。这里验证的是共享准入 helper 与两个真实 factory 的组合，不声称该小夹具自动触发了 WorkingCheckpoint/PagedStore 两个 caller；两 caller 的生产自动选择另由 profile `gpu_paint_cache_incremental_admission` 提供证据。

真实 owned-cache Reference pair 的 terminal receipt 后另调用公开 `PagedStoreResidency::stage/poll` 自动路径。目标来自真实 Page receipt 与 checkpoint ancestry，独立共享 predecessor 使用公开 cache factory；仅保留 immutable CPU archive 来保证 ancestry 可观察，不把 runtime 的裸 cache view 当 shared owner。预算逐项计入仍活着的完整 runtime、其 Phase-0 source 一次、独立 Fixture 原四 buffer、独立 predecessor、私有 factory header，以及新 local/base/cache；完整 fresh 峰值可准入，而另加 patch 恰好差一字节。predecessor 先真实上传 payload，incremental 会继承其非零 uploaded 计数，而 actual caller 的新 cache 必须为 fresh 的零 uploaded 计数，以验证自动选择。随后要求 Ready、保持合法容量、GPU directory/全部 root 与目标精确一致；丢弃外部 request/predecessor 后 `weak_ptr` 必须 expired，抓住 fresh success 的内部 request lease 泄漏。原 receipt 和之后的精确 Page/Undo/Redo 继续验证；`PagedStorePatchFallback` 输出真实分项 owner 口径和预算。

上述 singleton 组合守护显式使用 `use_incremental_history_index=false` 的既有 Independent oracle。qualified mode 2 现在允许有序融合同 facet 的两项，不能再假定默认 mode 2 必然把 2 截成 1；保留显式 oracle 才能继续验证真实 singleton 溢出下界与预算恢复。

关闭 history index 的旧模式从完整 wire 重算，不能套用需要累计 applied 前缀的 facet 截断策略；生产 guard 将新策略限定到 indexed 模式。当前公开入口仅支持 Page factory，其共享 committed seed 在 unindexed 模式下按原契约返回 `SourceStale`，没有公开 raw-source factory，因此本轮不声称覆盖完整 unindexed 重放。`test_unindexed_page_reject_preserves_input` 验证该拒绝没有 GPU 提交，保留 READY/source/header、canonical owner 和完整 accepted wire；随后恢复支持的 indexed 配置，以相同 wire 完成两个同 facet、不同中心的 footprint，并查询两个有理 barycentric 内部点，分别确认第一、第二 footprint 的颜色仍在。该兼容及拒绝恢复守护与实际 cone 的 indexed 精确对照独立。

旧 paged Brush 回归还保留强制 `max_segment_cell_tests=128`、60 秒截止及全部精确断言。Windows 的 `sleep_for(1ms)` 可能实际等待约 15 ms；已确认 fence 完成并返回 WORK continuation 后，再睡一次会把数千个合法小量子拖到测试截止。因此只在 `work_continuation_pending && !dispatch_pending` 时 yield 后继续派发；GPU 尚在执行时仍按原 sleep 轮询。输出 `PagedBrushWait` 的量子、cursor receipt 和 confirmed-work yield 计数，区分等待夹具成本与 GPU 计算时间。该轮询修正不调整生产 cursor/shader 或减少工作。

`test_brush_suffix_cursor` 另用 129 个真实 descriptor，每项持有 facets 1/7/15 三个 root，在模式 1（既有线性增量扫描）与模式 2（按 facet 的新历史起点）下比较完整 Page，两个模式均固定 128 次 segment-cell 量子。前 64 项重复同一 footprint，验证 Mixed 祖先/边界仍产生非零测试数；模式 2 的这一稳定阶段测试数不得超过模式 1 的两倍，给原子预算预约留出余量，但禁止每个 cell 重新付费扫描几十个已 READY 的旧节点。归档后第 65 项移动中心，后续重复新中心，强制真实子细分/FULL_REPLAY；两个内部颜色点和 untouched facet 都要保持准确。

该用例还将 CPU frontier 偏好设为三个 root 的初始容量，等待真实 GPU frontier overflow，使 history upload 领先 READY；重试必须依据实际 applied 范围找到已上传的新历史，而非依赖 upload 旧计数。只在 GPU fence 已确认 WORK 暂停后读取保存的 frontier，验证子节点继承 qualified hint、WORK cursor 保留，以及 FULL_REPLAY 的 cursor 确实进入 hint 之前的旧历史。没有伪造 GPU buffer 或关闭新 shader 逻辑来制造参考。`BrushSuffixProbe` 输出稳定/总 segment-cell 计数、实际提交和 WORK 数、upload-ahead/child/FULL 证据、paint-host 账本与耗时；每次重放有 60 秒截止及 5,000 次真实提交/调度转移上限。

`test_ordered_brush_packet` 先用严格单段完成/归档 70 项，再追加 32 个同 facet 的不同中心 footprint。oracle 保持单段旧 classifier，normal 实际提交 absolute 70→102 的完整 ordered packet。最后 bit31 的中心独立移至 X500/Y350，有理点 `(1,13,4)/18` 只能被这一项覆盖。真实 128-量子 WORK 保存队列必须观察到 96B 的 BirthReplay 和 OrderedNew 两阶段、bit31、packet end 之前的固定 birth cutoff，以及 Mixed 虚拟 coverage 为零。最终要求完整 canonical snapshot 精确相等，并以 tail 的实际 GPU 提交数、visited-cell 数都低于 oracle 作结构性性能断言；segment-cell 数完整记录，几何谓词次数本身不要求因等价融合必然下降。

独立的 `gpu_paint_cone_penup_gl` 使用同一个 hidden GL exe 的 `--cone-penup-only` 模式。夹具来自用户提供的 `锥体-单色.stl`，保留原始 STL 与 SHA256：

`C66F72CFECF995A68EFED68925FB70391F8B5DC7BED131DC1B5506EE7BBBF1C0`

`fixtures/cone_single_color.hpp` 将原 STL 的 binary32 顶点和 facet 顺序编译进测试，避免测试 exe 在部分 Windows 工作区读取到额外文件保护头。`fixtures/generate_cone_fixture.py` 可从原 STL 精确重新生成该头。

两个方向均使用 Sphere、半径 4.66 mm、24 mm 的正交屏幕路径、101 个等间距样本。真实生产 AABB raycaster、topology、SegmentBuilder、GPU wire、shader/runtime、archive、Page receipt/projection 和 Undo/Redo 全部参与。输入直接调用 Bridge 共用的 archive-aware `gpu_paint_partition_paged_brush_segment`，按当前 archive 的 8-root/24-block 上限分组，无 archive 才走单 root；最终验证冻结的 descriptor 总数，不能把 101 个鼠标样本误当 descriptor 数量。普通量子沿用生产 512/1024，单 root 量子沿用 4096/8192；完整第一样本的归档 setup 在两个预算下都使用 1 段量子，抬笔后才恢复差异。

每个方向在应用原 256 MiB scratch / 1 GiB residency、注入初始 32 段上限下必须完成，并与同一路径的 1 GiB scratch / 2 GiB residency、1 段上限参考逐节点比较；精度和 LOD 契约相同。正常 COW 页增长的低层 `PublicationRejected` 只在生产 capacity classifier 明确给出 `retryable_after_capacity_growth`，且容量 hint 确实增长时重试；UnknownCow、CowRoot 或 hard error 均不能绕过失败。诊断输出保留完整 root/page count/capacity 和增长证据。三个未推进同一前缀的空 checkpoint、超过 `max(2048,16×descriptor总数+256)` 次真实 GPU batch 提交/Paused 调度转移或单阶段 180 秒都会失败；准备阶段的 Pending/Busy 只受真实 deadline 约束。不以“没有崩溃”或“及时拒绝”代替完成。

setup 的请求序列为 1；追加其余 100 个样本后，冻结请求序列为 101。dispatch、wire rebase 和 terminal receipt 使用同一当前序列；重试相同输入不改变序列。这样遵守生产的“同序列必须同完整 wire hash”约束，不把 caller 错误误当作需要修复的生产失败。

Brush 的 categorical parent mask 不能重新分配到未来细分的子三角形，因此 archive 只退休物理 window，全部已接受 geometry 保留到笔画完成；第一样本归档后保持全部 descriptor 和 wire base 0。测试使用生产的 typed history policy 决定是否 rebase，不能人为把 Brush 历史压成一个 anchor。对照中发现过 facet491/551 的真实状态差异，精确有理 barycentric 查询已证明它不是冗余 split。比较始终要求完整 canonical snapshot 相等；若失败，输出前 32 个节点差异、全部变更 facet 和第一个精确颜色见证，不以 epsilon 或折叠掩盖。

完整 history 也不能把被压到 1 的 adaptive 量子永久留下。实际重放在每次 publication-verified checkpoint 后比较前后绝对输入前缀：有真实推进必须将 adaptive limit 重置为 0，由下一次完整准入重新选择原配置；同前缀则必须保留 poll 前的 limit。setup 额外显式归档一次相同前缀作为负控。输出 `max_published_segment_delta`、多 descriptor publication 次数、进展 rearm 和不进展保持次数；normal 必须至少有一次真实 READY publication 推进超过一个 descriptor，参考仍严格为一个。这些是确定性的调度断言，避免两边都退成单段却仅靠颜色相同掩盖性能回退，不使用机器相关的墙钟达标阈值。

恢复多 descriptor 后，回归再次抓到 facet 491/551 的真实颜色差异：同一 facet 的 Brush coverage 累计、categorical 决策与细分并非可任意合并的线性操作。`BrushFacetBatchPolicy.hpp` 的默认 IndependentFacets 保留这一 oracle：首个重复 facet 前截断。qualified mode 2 Brush 则使用最多 32 项的 OrderedPredicates32，在同一遍历中按原序模拟 Uniform/Mixed 转换；首次子出生冻结自己的 FULL_REPLAY 截止，Mixed 精确低覆盖谓词既不累计父 mask 也不传播到 child，WORK 完整保留显式 96B 状态。HeightRange/RegionCells、mode 1、单段与 cold source 保持原 classifier；没有重排输入、放宽预算或改变精度。真实模型继续以严格单 descriptor oracle 逐节点比较，并要求 normal 确实发布多 descriptor 批次。

只定位单个方向时可设置 `GPU_PAINT_CONE_REPLAY_DIRECTION=vertical` 或 `horizontal`，会明确打印诊断模式并执行两个场景；非法值拒绝。完整回归必须清除该环境变量并确认全部四个场景通过，不能将单方向诊断当作完整验收。

第一样本的真实 archive 和日志中的 2,560,000 frontier 偏好是显式注入的调度状态；原日志没有完整 GUI 鼠标世界坐标轨迹，因此两条路径是对原几何的近似重放。屏幕路径长度相同，曲面实际路径长度可能不同并打印到输出。每个方向单独归档 metrics，标准输出同时记录抬笔到 terminal receipt 的耗时、dispatch/checkpoint 数、精确投影节点数、runtime GPU 分配账本采样及 CPU 内存。

初始 cache 仍采用原默认 192 块。后续 checkpoint 只允许生产策略在配置预算、有效设备 headroom、SSBO/TBO 上限、旧新 owner 重叠峰值和下一 dispatch reserve 都满足时自动增长；测试不手工扩大初始 cache 或预算。输出 `maximum_cache_blocks`、`cache_growth_publications` 与 cache resident 有限采样最大值，并验证 checkpoint 尚未 verified 发布时旧 runtime owner 的 buffer 仍存活、verified 替换后新当前 owner 的 buffer 有效。view 是裸借用指针，不声称测试取得了额外 shared owner 或禁止合法退休旧 owner。normal 在非 terminal verified checkpoint 的 archive 超过 192 块、仍有 future 且无 WORK 时，读取实际 GL 能力和一致有效的设备遥测；若 device budget 至少为原 1 GiB、SSBO/TBO 均可容纳 128 MiB，则本固定小源 fixture 具备增长验证资格，最终硬要求至少一次发布扩容且最大容量超过 192。`ConeCacheGrowth` 明确输出资格、实际设备字节及未知/紧张设备的 fallback 原因；不假定显卡厂商。自动扩容后仍须完成相同的完整 Page 精确对照与 Undo/Redo，不能仅以容量增大判断修复完成。缺少有效设备遥测的历史默认 fallback 另由 CPU 策略用例覆盖。

runtime owned-bytes API 在 ownership transition 不完整时返回 `UINT64_MAX`，测试只将其计入 `gpu_owned_resident_accounted_unavailable_sample_count`，不能当作字节数；`gpu_owned_resident_accounted_valid_sample_max_bytes` 仅为有限边界采样的最大值，会漏过两次采样之间及不可用阶段的峰值。profile 的 buffer lifetime `tracked_live_bytes` 是另一份独立的 GL 分配账本。两者均不等同于驱动实测 VRAM，headless 耗时不等同于实际界面交互延迟。

相机射线方向为 `normalize(0.173,1,0)`，水平向量为 `normalize(1,-0.173,0)`，垂直向量为 Z。初始完全轴向的夹具在 x=150 的 facet seam/AABB 零宽边界上漏 hit，已作为夹具失败归档；没有把它计作生产问题的红测。用略斜的正交相机避开这个恰好边界，全部 101 个样本仍必须真实命中。标准输出保留旧轴向控制射线和新相机方向的诊断；不扩展修改生产 raycaster。

## 执行

完整入口会构建、发现并执行新 CPU 场景和真实 GL 场景，统一保存 metrics、stdout/stderr/profile 和进程资源报告：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tests/gpu_surface_paint/run_regression.ps1 -StageShaderResources
```

单独运行时先配置 `GPU_PAINT_ARCHIVE_GL_TESTS=ON` 并构建相应 targets，再用 CTest 的 `-R 'gpu_paint_(cone_penup_scratch_recovery|cone_penup_gl|working_page_cache_gl)$'`。低层资源加载失败、超时、缺失 metrics、真实预算不足或 exact Page 不同均不能作为通过。

参考路径保持单段量子和完整 Brush 历史；曾在 120 秒到达 882/904 个 descriptor 时仍持续推进，该超时 attempt 保留。单阶段执行安全 deadline 因此调整为 180 秒，CTest 总限制仍为 600 秒。这是容纳合法慢参考路径的执行容时，没有改变量子、样本、预算、精度或精确比较，也不是界面交互性能达标阈值。
