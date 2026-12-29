> 2026-11-05 integration: the converter now lives in `src/libslic3r/SurfacePaint/SurfacePaintLegacyApprox.*`; these tests call that production implementation. The historical results below do not certify the new GUI entry/history integration. `production_entry_gui.py` exercises the actual confirmation and Undo/Redo path.

> Historical experiment results, not acceptance of the current automatic production entry. See [README.md](README.md) for the current route and driver.

# 菜狗旧涂色转换实验结果（2026-11-04）

当前结论：测试目录内的“精确转换优先，无法精确表达的区域再受控近似”已经实现。最新转换副本通过了生产代码的数据导入与入口格式检查，尚未证明修正版能在真实界面完成 GPU 笔画。本轮按用户要求保留已有应用窗口，先交付已有结果。

## 实现和范围

- `LegacyApprox.hpp/.cpp`：读取旧 CPU 一边、两边、三边细分树，重建各颜色的三角形区域；能精确表示的区域优先转换为四分树，否则自适应细分。
- 无法精确表示的混合单元细化到设定尺寸后，按实际覆盖面积选择一个离散颜色；不进行颜色混合。面积相同按状态编号确定选择，结果可重复。
- 试验阈值为 **0.05 mm**，表示近似终止单元的最大物理边长，包含模型变换。它不是已经批准的产品精度，也不保证小色块、细线或连通性都能保留。
- 输出总错色面积、各原状态被覆盖的面积、细分深度、节点数和内存等指标。面积使用浮点计算，不作为原数据颜色分区完全等价的证明。
- 深度、节点、临时内存、时间或取消条件不满足时，整次转换拒绝，不返回半份结果，不放宽精度。
- 输出使用正式 selector 的规范格式：全默认状态根省略，保留根的 `used_states` 与实际叶状态一致。转换后同时检查严格导入器和真实 `TriangleSelector::defer_deserialize()`；全默认空值走明确的默认值检查。

功能仅在 `tests/gpu_surface_paint/legacy_approx` 和父目录的可选 CMake 测试目标内。没有把转换接入正式导入/涂抹流程，没有修改正式着色器、默认行为或验收基线。直接打开原始 3MF 仍会遇到原来的旧拓扑限制。

## 已通过的检查

| 检查 | 结果和证据 |
| --- | --- |
| 转换回归 | 43 次转换检查、6 组用例通过；包含一/二/三边及特殊边、扩展状态、可精确正规化区域、近似面积独立核对、小色块损失、变换与资源限制、规范默认根。`out/legacy-approx-20261104/unit-canonical-zero-green.log` |
| GUI 驱动离线检查 | 17 项通过。`out/legacy-approx-20261104/gui-driver-final-offline.log` |
| 原文件严格导入 | 四个对象均复现 `inexact_legacy_topology / unsupported_topology`，完成 141 个根、读取 162 个节点后拒绝。 |
| 最新转换副本严格导入 | 四个对象均 `imported_complete`，各 287,496 个规范显式节点。 |
| 最新副本入口格式 | 四个对象均通过真实 deferred selector admission；转换 ZIP 中显式 `paint_color="0"` 根为 0。 |
| 3MF 保存和重读 | 四个对象的几何顶点/面索引、转换后的多色数据及另外三种绘制通道均与导出前一致。 |
| 原始文件保护 | 原始文件 SHA256 前后相同；独立副本输出，没有覆盖原项目。 |

最新的正式加载、转换、导出、重读报告为 `out/legacy-approx-20261104/cpu-03/conversion.json`，其输入/测试 EXE/源码摘要绑定见同目录 `binding.json`。报告状态为 `passed_component_scope`，`acceptance_complete=false`。

## 同一个 3MF 的转换数据

原项目包含四个对象，网格各 301,702 面、150,849 顶点，旧涂色数据内容相同。下表为**每个对象**的数据，不是全项目总数：

| 指标 | 数值 |
| --- | --- |
| 原涂色树节点 | 1,110,660 |
| 精确处理的原始根 | 51,663（98.02%） |
| 涉及近似的原始根 | 1,043（1.98%） |
| 最大近似终止单元边长 | 0.0499372143 mm |
| 估算总错色面积 | 0.4213104318 mm² |
| 单对象转换耗时 | 1.476–1.574 秒（本次 CPU 观测） |
| 转换器计入的峰值临时内存 | 1,118,976 字节 |

节点指标按转换工作量计数，包括最后省略的默认根；最终保留 52,668 个映射根。临时内存统计包含向量容量、重分配重叠及递归预留，不包含分配器管理开销、原网格或应用其他内存，因此不能作为整个应用的内存峰值。

这份老项目缺少完整的 `filament_map`。为让生产导出器生成实验副本，仅在副本配置内用生产规范化函数补齐单喷嘴映射 `[1,1,1,1]`，已记入报告；原文件未改。保存重读核对不代表未加载的缩略图等附加内容完全保真。

## 尚未通过的实际 GPU / GUI 验证

此前 `native-02.json` 实际创建了 OpenGL 上下文（AMD Radeon(TM) Graphics），转换数据严格导入成功，但在生产 Store-to-Page 初始化处失败，原因 `publish_program_unavailable`，没有完成笔画/撤销/重做。诊断截获的 WORK shader 源码与文件一致，而发布 shader 的 `glShaderSource` 输入只有 10 字节且与资源文件不符。该失败属于那次测试二进制和 cpu-02 副本的观测；尚未确定底层原因，不能据此归咎显卡，也不能算最终版本通过。

此前 `gui-03/report.json` 未通过：原始项目没有选中预期对象；旧转换副本还含显式默认根，触发入口 `preparation_rejected`。后者已通过真实入口 RED/GREEN 回归修正，最新 cpu-03 的四对象预检全部通过；GUI 驱动也已支持指定当前可见对象 `--object-index 3`。**修正版的实际 GUI 笔画、Undo/Redo、退出重入、保存和冷重开仍待复测。** 早期运行还发现并保留了并发源码变化，不能充当冻结源码的验收证据。

`full-gate-01/gate-report.json` 为 `status=incomplete`、`acceptance_complete=false`：检测到已有用户 CrealityPrint 窗口，入口按规则未运行测试、未结束任何外部进程。用户随后明确要求保留窗口，先提供现有结果。当前没有完整验收通过记录。

## 产物与下次复测

- 原文件：`D:/tmp2/test-gpu-paint-3mf/菜狗.3mf`
- 原文件 SHA256：`8c5a7641da94b44440629136fecc77c1723ad5280538cc4f156bac5adea9a451`
- 最新副本：`out/legacy-approx-20261104/cpu-03/converted.3mf`
- 最新副本 SHA256：`8f7a155fc4b6d9d828b8238bca1bf4c5591c4c22f58d92ad49d2d7aa70ca3318`

保存并自行关闭已有应用、等待其他 GPU 测试结束后，按 `README.md` 用新的输出目录运行 GUI 对照，选择对象 3，并最终执行当前 `full` gate。不能从“转换器通过”和“入口接受”推导出“已经能正常 GPU 涂抹”。
