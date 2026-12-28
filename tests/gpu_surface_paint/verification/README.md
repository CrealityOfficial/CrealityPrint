# GPU 涂抹质量门槛

本目录把组件回归、真实应用操作和大资产性能证据接到同一个运行入口。它核对当前源码、实际执行的 Release 二进制、shader 和测试产物；历史通过记录、旧日志、缺失产物和跳过的步骤不能代替本次验证。

## 运行入口

从仓库根目录执行。PowerShell 包装器和 Python CLI 调用同一实现：

```powershell
./tests/gpu_surface_paint/run_gate.ps1 `
  -BuildDirectory out/vscode-win-release/build -Profile full

python tests/gpu_surface_paint/verification/run_gate.py `
  --build-dir out/vscode-win-release/build --profile full
```

需要已经配置依赖的 Windows/MSVC 构建目录、Python、CMake，以及真实 OpenGL 设备。入口会重新配置并构建生产程序和测试，再执行验证；不修改系统或进程的 PowerShell ExecutionPolicy。每次使用新的输出目录，可通过 `-OutputDirectory` / `--output` 指定。运行前自行保存并关闭已有 CrealityPrint GUI；入口不会结束其他应用进程。

| Profile | 范围 | 成功状态 | `acceptance_complete` |
| --- | --- | --- | --- |
| `fast` | catalog 选定的快速组件反馈 | `passed_feedback_only` | `false` |
| `functional` | 完整组件回归、产物和来源审计 | `passed_functional_scope` | `false` |
| `full` | 组件、真实 GUI 生命周期、大资产性能及已批准基线 | `passed` | 仅全部必要环节通过时为 `true` |
| `nightly` | 当前与 `full` 完全相同 | 同 `full` | 同 `full` |

`nightly` 目前没有额外循环次数、设备矩阵或场景覆盖。脚本返回 0 的快速/组件反馈不能冒充完整验收；完整验收必须同时检查 `status=passed` 和 `acceptance_complete=true`。失败或不完整时保留原因和证据，不自动降低要求。

## 每个新问题的验证流程

1. 先固化复现条件、真实状态、预期行为及修复边界；尽量用修复前可失败的用例证明问题。使用实际生产 API 和所有权关系，避免测试另一套业务实现。
2. 保留颜色、拓扑、历史、失败原子性和资源释放的断言。新增组件用例时同步审查 [regression_catalog.json](../regression_catalog.json) 的稳定 test/suite/case ID、标签和精确数量；不依据本次产物自动改写预期。
3. 运行相应快速反馈，再运行完整质量门槛并保留报告。源码或运行时在构建与执行之间变化会使本次验收失效。
4. 只有当前改动的对应复现、原有组件和所需应用/性能环节均通过，才能报告完整验收通过。外部资产、硬件或匹配基线缺失时报告 `incomplete`，不能把缺口计为通过。

目录中的离线自测也属于入口的一部分：

```powershell
python tests/gpu_surface_paint/verification/self_tests.py
```

自测覆盖证据缺失/损坏、错误身份、协议分片与合包、旧 fixture、空语义见证、预算/账本不一致以及性能退化等拒绝路径。它不启动 GPU 或 GUI，不能代替实际验收。

## 实际执行与来源证据

全局 GPU mutex 串行化本机质量门槛任务，各 native GPU 进程也按顺序运行。组件执行复用 [RegressionProcessRunner.ps1](../RegressionProcessRunner.ps1) 的 Windows Job 测量和超时逻辑；超时只结束本次创建的任务。

GUI 场景使用本次构建的生产应用、独立数据目录和仓库预设，通过真实 wx 事件循环、画布与工具栏调用操作，不复制用户配置或向其他窗口注入输入。PID/request ID、应用状态、绘制语义和通知均需核对。正常路径要求先完成发布、保存并自然退出；异常清理只处理本次拥有的进程，不把强制清理记为自然通过。

当前 GUI 场景覆盖绘制、擦除所有绘制、退出后重入、Plater Undo/Redo、工具选择、Paint/Cut 直接切换、保存以及强制 CPU 路径。工具选择验证不等于每个工具算法的完整 GUI 验证；算法细节仍依赖对应组件用例。实际执行切割、文件对话框和未列出的硬件行为不能据此声称已覆盖。

原有 55 项组件保持独立核对，另新增一项真实文件/切片测试，共 56 项、177 个指标场景。新增测试保存完整 ZIP3MF，在独立进程重新加载并调用实际 `Print::process`、导出 G-code，检查逐层材料面积和两种耗材的实际挤出。为避免默认并行分区的执行次序使严格面积对比不稳定，仅该测试中的 `Print::process` 使用单槽 `task_arena`；导入和导出仍使用正常 worker。这项测试不认证生产默认并行切片的确定性。

GUI 的七项必跑流程分别记录结果：GPU 擦除/重入/历史、独立 GPU 历史/工具/Cut 切换/保存、新应用进程重载及实际切片、强制 CPU 生命周期，以及 Z 缝、支撑、绒毛绘制各自的 GPU 笔画/退出发布/重入/再次退出。后三项同时检查目标注解非空且其他三种注解的内容和时间戳均不变。一项失败后继续独立流程；依赖失败导致未执行的流程必须明确标为不完整。顶层 `passed` 字段不能替代精确场景清单、自然退出、原始通知及对应进程的资源账本检查。

场景 ID 保持稳定，磁盘子目录采用 `g0/g1/r0/c0/s0/u0/f0` 短名，并在各场景报告中记录实际目录。复制预设前检查最终文件路径，超过 Windows 路径限制时明确拒绝，避免深层输出目录导致部分预设复制失败。

定向诊断可向 `gui_gate.py` 重复传入 `--scenario gpu_seam_exit_reentry`、`--scenario gpu_support_exit_reentry`、`--scenario gpu_fuzzy_exit_reentry`。未执行的必跑场景明确记为 `incomplete`；定向结果不能替代七项完整 GUI 验收。对应 Page 发布组件新增五个场景，验证三种二值绘制通道的精确投影、两个历史基线入口、实际 owner Undo/Redo、CPU 解码往返，以及跨分区和非法目标的原子拒绝；这不等于已覆盖三类工具所有导入起点的 Plater 历史边界。

每次记录源码清单、构建日志、实际二进制 SHA、shader 清单和运行参数，并核对执行结束后的输入仍与构建时一致。PowerShell 在每次 native 运行目录导出可读 shader、逐文件核对 SHA，保持导出进程存活到 native 读取结束；原 shader 和原资源树不被修改。没有实际 shader/route/像素见证的 `metrics.passed=true` 不足以使门槛通过。

## 外部大资产

大 STL 不复制进 git。[assets_manifest.json](assets_manifest.json) 固定其大小、SHA 和场景版本。设置路径后运行完整门槛：

```powershell
$env:GPU_PAINT_VERIFY_ASSET_8M_STL = 'D:\stls\test-orient-3.stl'
python tests/gpu_surface_paint/verification/run_gate.py `
  --build-dir out/vscode-win-release/build --profile full
```

也可使用本地 JSON 映射，参数为 `-AssetMap` / `--asset-map`：

```json
{
  "test_orient_3_stl_8461756_v1": "D:/stls/test-orient-3.stl"
}
```

`source_camera_8m_gui_three_pose_v1` 使用完整修复后的 8,461,756 面 STL，无简化，运行生产入口、真实 chunk producer 和 `GpuPaintRenderer`。三个视角的完整 model/view/projection 矩阵固定在版本化 fixture 中，并按 double 位模式校验。正式条件是 1478×977、4×MSAA、对应 GUI 的 blend 配置、正常着色、无 debugger、camera trace 关闭。

正式采样为三个独立进程，每进程 4 帧预热和 120 帧测量，每视角 40 帧。每帧使用 GPU begin/end timestamp；帧末等待在计时段外，结果延迟读取。原始颜色/深度验证在测量完成后附加绘制，不能把这些 readback 或 CPU 提交时间算成 GPU 执行时间。CSV 按 native PID 和 production `render_count` 对应真实 indexed/full-source route，不能只检查 profile 总行数。

每个视角先计算各进程 P50/P95，再取进程 quantile 的中位数。初始版本化阈值为 P50 同时超过 +15% 和 +2ms，或 P95 同时超过 +20% 和 +2ms 时失败。阈值应依据稳定采样独立审查，不能为使某次修改通过而自动抬高。32 帧 smoke 可用于诊断，不能冒充正式三进程采样。

这些 GPU 时间和隐藏 FBO 证据不等于应用 FPS。完整原始 STL 的相机场景也不等于此前约八千万叶面的已绘制 3MF 展开、保存/重载和所有工具全链路均已覆盖；需要对应资产和单独场景证据。

## 大模型高度涂抹退出

`full/nightly` 在原七项 GUI 后必跑 `large_height`：对同一原始 8,461,756 面 STL，在四个独立应用进程中分别执行 1、2、3、4 笔互不重叠的 8.0 mm 高度涂抹，再实际退出、重入、撤销/重做、再次退出并保存 3MF。每笔使用真实同点按下/抬起生成一个高度带，工具设置通过实际界面操作。只读观察 active session 已接受的输入、输入 hash 和冻结变换矩阵，结合原始协议及生产 GPU 提交/高度批次日志核对范围与笔数；仅选择工具不算执行。范围以冻结矩阵第三行乘实际局部命中点计算 affine Z，世界平移不影响带间重叠判断。横跨多个不同深度面的长拖曳会生成多条输入，不属于这里的单带场景。

每例保存退出前后同相机的三个视角原始 RGBA/深度、完整场景呈现记录、逐阶段进程私有内存/工作集、host/GL 账本和通知。审核重新读取原始帧与采样，要求未涂表面仍完整、已有绘制保留、自然退出与资源归零。生产退出至完整准备界面且当前 Model 发布完成须不超过 30 秒，退出阶段私有内存峰值增量须不超过 4 GiB；这是独立版本化的工程要求，不从本次结果自动生成或放宽。采样峰值不等于 Windows Job 的瞬时提交峰值，requested GL bytes 也不等于物理 VRAM。

30 秒计时使用同一 native PID、对象和实际退出序号的生产日志：从本次准确 handoff accepted 与 conversion started 两者较早者，到 conversion ready；同时单列 handoff 前缀与 conversion 耗时。审计重新绑定原始协议中的退出前基线、实际工具栏退出和最终观察，核对项目/对象/体积/提交版本、源 annotation token、旧 timestamp 和 snapshot，必须有真实完整 Scene ACK 及其后的 Model 发布，不能只凭私有 finalReady 判成功。普通新任务须在首个完整 Scene 前实际启动私有 Page 准备；若复用已完成的准备，必须由本次 handoff 的 prepared_reused、当前基线 ready candidate 和准确历史 producer 证据共同证明。只有明确的 `retirement_barrier_queued` 分支允许新 worker 在首帧之后启动：本次准确 handoff 必须记录 `prepared_reused=0/preparation_retiring=1`，Scene 前已记录同基线的零 worker/零 candidate/零 Model 修改/零 Page action 准备推进，并有旧 worker 取消、GUI owner 退休及保留权限的 weak retirement barrier 完整链。实际新任务必须是 barrier 与准备推进之后的 fresh PageFinal materialization，provider 和 producer ready 均先于 Model 发布；Model 发布仍须晚于原首个完整 Scene。此分支不把排队记作 worker 已启动，不挪动首次 Scene 时间，30 秒包含全部退休等待。测试命令墙钟耗时保留为 external_observed_elapsed_ms；退出后只读 annotation 内容 hash 会遍历大 bitstream，因此它不替代生产日志计时，也不从墙钟任意扣除一个估计常数。内存峰值仍覆盖包含命令和观察的完整较长窗口。

密度匹配场景的三笔界面 y 比例依次为 `.742/.704/.81`，四笔再追加 `.611`；一笔、两笔使用前三笔的相应前缀。它们用于在固定原始模型上匹配密集高度区域，不声称复现用户原始相机和精确落笔坐标。接受样本仍须证明独立 8 mm 带，三笔、四笔还须由实际 compiler/profile 证明跨过旧的 67,108,864 physical groups 触发规模；未达到规模不能认证这一回归。

定向诊断可运行以下命令（输出目录必须为新目录）：

```powershell
python tests/gpu_surface_paint/verification/large_height_gate.py `
  --application out/vscode-win-release/build/src/Release/CrealityPrint.exe `
  --stl D:\stls\test-orient-3.stl --source-digest <本轮源码清单SHA256> `
  --strokes 3 --output out/height-focused
```

省略 `--strokes` 才执行四例；定向结果及该阶段自身都不能声明完整验收。统一入口还要求当前源码、应用、外部 STL 的 SHA 一致，全部四例及原始证据审核通过，随后执行性能阶段。实际 GUI 测试按拥有的 PID 采样，24 GiB 看门狗仅保护本次创建的测试进程；触发后报告失败，不计为自然退出或通过。大模型保存测试不等于已覆盖所有绘制 3MF 的重载和切片组合。

紧凑显示组件额外覆盖物理 Page 重复访问、最终去重容量、增长时旧/新分配重叠、取消、私有/全局额度，以及紧凑显示缺失时严格 Page 租约搬运的真实 GL 颜色/深度和未涂表面。它们扩展现有测试内部断言，56 项组件和 177 个带指标场景的清单数量保持不变。

分页寻址回归还使用少量真实页面与高位虚拟地址，分别经过实际 Archive prepare、PageCache、生产 fragment/compute shader，比对低位地址的语义、颜色与深度。分页运行时先查询 block directory，再计算有界驻留槽内的 texel，避免把整份虚拟 Archive 展开为 signed word offset。只有已接入分页缓存的 checkpoint 路径显式选择 `BlockPaged`；默认 `FlatFragment` 仍保留旧 signed 上限。虚拟地址本身仍有独立协议上限，实际 GL/host/私有任务预算、取消、Undo 旧值保护均独立生效。准备失败日志记录寻址模式、具体阶段、虚拟页面/word 数与对应限制。

大模型的同进程 Page 重入和保存不能证明新进程从大型 3MF 重建 GPU source 的能力；该入口仍保留原有平铺 source 限制，超限时须保留绘制并执行原 CPU 回退。当前大模型阶段不把这一组合记为已覆盖。

历史验收分别检查两种行为：首次退出前，在当前会话执行逐笔 Undo/Redo 并恢复准确的最终 Page；退出、重新进入后，全局 Undo 撤销整个已合并的涂抹会话，Redo 恢复该会话的最终值。原始协议中的快照目标和工具边界也须一致。原问题的连续三笔、四笔直接退出另用隔离诊断保留原输入顺序，其报告不计作完整验收。

快照的 active cursor 不是下一次存储所用的分配时钟：实际 Undo 捕获顶端状态后，Redo 可以恢复较早游标，但分配时钟保留前进。因此退出后的游标不能按基线简单加一或加二推测。测试模式只读 MainStack 的栈身份、实际游标和最多八条尾部快照元数据，并读取各注解的真实对象 ID；审核要求同一栈上唯一的 `LeavingGizmoWithAction` 快照 N 与未捕获 topmost N+1，以及同一注解对象、timestamp、bitstream/mapping/used-state 计数准确匹配的唯一 post-ready packed Undo 写入。原始观察链必须仅含 state/render，发布内容与 token 保持一致；发布当刻 source/current snapshot 仍严格等于退出前基线。缺少这些类型化证据的旧报告不能替新版本完成验收。

最终编码的必需输出与可选根节点缓存仍共用原来的 512 MiB process 额度。若追加当前已编码根节点时预算不足，生产者只能在前缀未改变的条件下释放可选缓存，并原地重试该次追加一次；后续停止回填可选缓存。回归用真实额度预约复现竞争，要求一次 materialize 完成、每根只处理一次、字节/身份与无压力参考一致，并检查取消及旧值保留。诊断同时记录各次尝试和总耗时，不能用最后一次尝试掩盖重做成本。

编码热点的 `child_path` 哈希只折叠原 8 字节 LE 中确定为零的高位字节，字段宽度、顺序、版本和输出均不变。独立逐字节参考覆盖所有 16 位路径及合法 32 位边界；实际 fused encoder 和 IdentityBuilder 均与参考比较。`gpu_paint_page_encoded_artifacts_tests --encoder-benchmark` 提供固定输入、15 组样本的编码/身份计算对照，并记录输出指纹、临时内存与短路径比例；此原生 CPU 基准不能替代实际大模型退出或 GUI FPS 验收。

Page 根投影保持原来的深度遍历和即时同色折叠；大根在原有私有向量内按 `(level, child_path)` 排序。路径首层存于低位，因此不能用普通广度遍历替代数值顺序。分桶排序只使用共享的 6 KiB 栈空间，包含在原有 128 KiB 栈预留中；不增加整根副本或提高配额。独立输入参考使用原来的比较排序，逐节点核对原始页、冷存储页和混合页，并核对最终位流、身份及取消后重试。`gpu_paint_page_final_artifacts_tests --page-projection-benchmark` 对三种存储分别采集 15 组真实投影结果；基准同时校验输出指纹和临时内存，不能替代真实大模型验收。

大型保存回归还必须覆盖实际 3MF 缩略图入口。主场景使用 GPU 并不能证明缩略图也使用同一路径：旧 `simple_render/get_facets` 会再次展开绘制叶面。保存窗口按真实请求 ID 的原生日志界定，要求完整 GPU 缩略图、无旧几何重建，且逐次离屏绘制不改变主场景或 Page 的完整呈现标记；两个测试请求之间允许正常屏幕呈现，不能把跨请求的帧计数变化误判为离屏 ACK。存档中的普通、无光照、顶视和拾取 PNG 均须完整。实际 GL 回归使用旧缩略图 shader 作为小模型参考，分别检查光照、无光照颜色/材质编号 alpha、深度和未涂表面。

小模型仍在涂抹时保存的原 CPU 行为另行回归。其 CPU 工作量资格估算包含源面、全部源顶点、序列化节点和映射，遇到溢出或越限即拒绝；资格估算不是旧分配已接入 Host 账本的声明。巨大 GPU 绘制若没有当前可验证的完整场景租约，或还带有该 GPU 缩略图入口未支持的自定义层颜色覆盖，则不得为缩略图启动全量 CPU 展开；保存明确失败并保留绘制，不能写入伪完整预览。该限制不代表所有旧 CPU 回退路径都已全面限流。

退出后的测试必须等待真实工具管理器完成关闭：`gizmo_name=none`、`gizmo_on=false`，且项目 Page 状态为 `NotRequired`。绘制工具先变为 Off、Page 暂时 Ready，并不代表 LeavingGizmo 已完成；此时只读等待，不重复点击工具栏。直接切换到 Cut 的场景仍按 Cut 的真实状态检查。

从涂抹界面触发保存的回归使用生产 `defer_gizmo_action` 入口，等待正常退出后由 continuation 真正执行保存，再核对存档及重入的 Page/注解。低层导出的拒绝不算异步保存成功。保存证据写入 JSON 后重新读取仍须与原始协议、日志严格一致。

编码器仅在完整节点合法性扫描后，直接比较四个子节点的 facet、level 和 child path，避免重复验证同一父节点。独立 grammar 负测要求错误父子关系仍被拒绝，旧输出及身份前缀不变；前后基准还须逐项比较位流、身份、证明、容量和 scratch，不能把编码阶段的提升当作整条 GUI 流程的提升。

## 基线 bootstrap 与批准

[performance_baselines.json](performance_baselines.json) 默认没有已批准记录。没有匹配硬件/驱动基线时，性能环节为 `incomplete`。首次捕获候选：

```powershell
./tests/gpu_surface_paint/run_gate.ps1 `
  -BuildDirectory out/vscode-win-release/build -Profile full `
  -CapturePerformanceBaseline
```

Python 对应参数为 `--capture-performance-baseline`。此模式只产生候选，不会自动把本次性能接受为基线，也不会因此报告完整验收通过。

组件和 GUI 功能通过后，独立审查三个进程的 route、像素、环境、来源和有效样本。已授权的本地审查者可以显式批准，包括当前建设任务中的 Codex；不需要另加一轮用户许可。将候选保留的统计值、SHA、计数及 run 证据一并版本化，在 registry 的 `baselines` 中设置 `status=approved` 和以下元数据：

```json
"approval": {
  "approved_by": "Codex",
  "approved_utc": "2026-10-21T00:00:00Z",
  "review_note": "首次 bootstrap 理由、功能与 route/像素/环境审查范围及证据位置",
  "functional_evidence_sha256": "<64 位 SHA256>"
}
```

这是显式接受一组已审查结果，不是自动 bless。后续回归不能自动更新基线；硬件、驱动或固定 GL 环境变化应使用独立基线。多个记录有歧义时，可向独立性能 CLI 传 `--baseline-id`，或向主入口提供只含选定已批准记录的基线文件。

独立审计已有三个进程的证据：

```powershell
python tests/gpu_surface_paint/verification/performance_gate.py verify `
  --manifest tests/gpu_surface_paint/verification/assets_manifest.json `
  --baseline tests/gpu_surface_paint/verification/performance_baselines.json `
  --run <process-01>/run.json --run <process-02>/run.json --run <process-03>/run.json `
  --output <performance-audit.json>
```

`--run` 可重复，每项是一个独立 native 进程；性能 CLI 返回码为 `passed`/成功生成 `candidate` 时 0，`failed` 时 1，`incomplete` 时 2。只有显式批准后的基线才可用于 `verify`。

## 内存与覆盖边界

进程内存采用 `owned_process_memory_ordered_stream_v2`：同一原始 JSONL 同时记录样本及每个业务阶段的开始、结束 fence。实际进程查询、时间戳、连续 record/sample ordinal、文件提交和 fence 共用一把锁；开始 fence 与必需的初始查询、必需的结束查询与结束 fence 分别连续提交。审核从原始流重建双端样本区间、水位和完整阶段清单，再精确比较样本数、私有内存/工作集峰值及增长量，不依据可能同 tick 的时间戳猜测样本归属，也不接受摘要自行裁剪前缀。查询或后台采样异常、缺失错误清单、缺失/重复 fence、跳号和跨 PID 证据均不能通过；后台最后一次查询与子进程正常退出的竞争只允许发生在没有活动阶段时。采样异常单独归档，并保留更早的产品失败。旧版无 fence 采样不能用于认证新源码，须重新完整运行；原有 50 ms 采样间隔、30 秒/4 GiB 工程门槛和 24 GiB 自有子进程保护不变。

Windows Job 提交内存峰值、进程工作集采样、paint host 账本和 instrumented requested GL buffer bytes 分别报告。GL 日志按实际 buffer lifetime 重建分配/删除并要求最终归零；不能只取日志最后一个 0 当作没有泄漏。工作集采样可能遗漏瞬时峰值，CPU/GL 请求字节都不等于驱动物理 VRAM residency。注入预算 telemetry 的确定性测试也不能代替低内存机器的换页与设备行为验证。

本目录的实际执行结果以相应运行目录中的 `gate-report.json`、catalog 和逐场景证据为准。单一机器/驱动通过不表示已完成全部硬件、低内存或复杂大项目矩阵。

## CI 接入

仓库提供 [gpu-paint-regression.yml](../../../.github/workflows/gpu-paint-regression.yml) 的手动/受信任复用入口，使用预配置的专用 Windows GPU worker、外部资产和已审查基线。它不自动启用分支保护，不自动成为 required check，也不接收不受信任 fork 的 PR 执行。

管理员需要在仓库外部配置受信任 runner、依赖/资产、调用关系和 required job，并要求检查 `acceptance_complete=true`。不能把快速反馈、组件通过或跳过的 job 配成完整验收替代物。当前 `nightly` 仍与 `full` 等同，没有额外硬件覆盖。

CI 保留报告、原始计时、图像/深度、协议、项目和日志；归档时排除指回仓库资源的 `shader-resources` 目录及隔离数据目录中的预设副本。来源清单、逐文件 SHA 和 seed manifest 仍保留，避免重复上传资源树。

## Shared compatibility publication

`Compatibility/CompatibilityPublication.hpp` is the synchronous CPU-only publication
interface used by the Painter and project coordinator. It owns receipt qualification,
private Registry preparation, exact annotation publication and the final Registry swap.
The adapters retain application observations, retry policy, token cache refresh and
GUI/Scene scheduling. Keep the move-only attempt alive until the adapter function exits:
it retains the old Registry through post-publication notifications.

Focused characterization (after building the two named test targets):

```powershell
ctest --test-dir out/vscode-win-release/build -C Release `
  -R '^gpu_paint_(cpu_data_chain|page_final_publication)$' --output-on-failure
```

These existing native suites exercise the real shared interface, Registry and Bridge;
they cover Store/PageFinal/PageProjection publication, same-value publication, ordinary
Project Store replay and rejection retaining old values. No receipt is fabricated for
the joint-publication assertions. The visible GUI history scenario also performs a real
GPU stroke and Plater Undo after public Save, to catch post-publication cache regressions.
Native characterization and verification self-tests do not certify GUI scheduling or GL
completeness. Completion still requires the current `full` gate and its source/runtime
hashes; allocation-pressure and performance claims require their own actual evidence.

The owned GUI test process explicitly arms mouse input isolation before replay.
Only its marked wx events reach the canvas mouse/wheel handlers; normal runs and
legacy test sessions that have not armed isolation retain their original behavior.
The clear/history scenario injects an unmarked motion between an actual UI Down
and Up and checks that position and held-button state survive, then still verifies
the real ClearAll result. This protects replay from native mouse-event interference;
it does not replace the business, rendering or performance assertions.

Owned replay prepares native canvas focus on its move, before sending the UI Down.
The driver checks focus before pressing and ClearAll's actual ImGui active state
before releasing. Real focus/capture-loss handlers remain enabled; a lost gesture
fails immediately rather than retrying ClearAll or accepting its previous result.

## Large-model MMU to Fuzzy lifecycle

`full` and `nightly` also require `cross_target`. The original four Height cases,
seven GUI cases and approved performance baseline remain required. The new stage
uses the same pinned STL and AssetMap entry; fast/functional are still partial.

One owned process performs three real Height 8 mm strokes, two Sphere 8 mm MMU
drags, a complete toolbar exit, two Sphere 8 mm Fuzzy drags and another complete
exit. No Undo, save or intermediate reentry changes that reproduction sequence.
Only then does it check Fuzzy reentry and actual 3MF/thumbnail save.

The stage preserves raw wx requests, accepted Height samples, fresh drag stroke
IDs, independent annotation-channel hashes/timestamps, three distinct ordinary
Scene RGBA/depth views, complete native exit receipts, ordered CPU memory fences
and the raw GL lifetime ledger. The first empty Fuzzy stroke is witnessed by its
actual gray-to-green display change; no synthetic initial Page identity is used.
MMU colors after Fuzzy are compared with the frozen ordinary Scene before Fuzzy.

Both exits retain the 30 s and 4 GiB growth limits. Additional retained private
memory is measured against the first completed MMU Scene and limited to the same
4 GiB budget. The existing 24 GiB guard only protects the owned process; it is not
a successful memory acceptance threshold. Requested GL bytes do not measure
physical VRAM residency. Large cross-target 3MF cold reopen remains uncertified;
the existing separate GUI reopen/slicing cases do not certify that large input.

A focused diagnostic can run the stage directly (it never certifies full):

```powershell
python tests/gpu_surface_paint/verification/cross_target_gate.py `
  --application out/vscode-win-release/build/src/Release/CrealityPrint.exe `
  --asset D:\stls\test-orient-3.stl --source-digest <current-source-manifest-SHA256> `
  --output out/cross-target-focused
```
