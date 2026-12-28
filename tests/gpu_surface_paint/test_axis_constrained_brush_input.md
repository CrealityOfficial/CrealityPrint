# 圆形/球形画笔的垂直、水平约束回归

## 问题和预期

在圆形或球形画笔中勾选“垂直”后，整笔的画布 X 坐标应固定为首个有效命中的 X；勾选“水平”后应固定画布 Y。方向是屏幕方向，与模型的 X/Y/Z 轴及“视图：保持水平”相互独立。Shift 擦除使用相同输入约束，目标状态为 0。

旧流程有两个缺口：GPU scope 排除了垂直、水平画笔；延迟队列在锁轴前使用原始鼠标坐标插值、投影，之后的 CPU 重放也无法恢复已丢失的方向约束。修复在首个接受的有效命中建立显式锚点，整笔冻结方向，先约束屏幕位置再做插值和投影。表面未命中时只断开世界坐标 capsule，保留屏幕锚点；释放、取消或重置后清除锚点。

## 自动验证

`test_axis_constrained_brush_input.cpp` 包含 16 个场景，调用生产 `BrushInputPolicy.hpp`、真实 `GpuPaintStrokeQueue` 和生产 SegmentBuilder/Wire 接口，不使用替代队列或源码文本搜索作为行为断言。

- 圆形/球形 × 涂抹/Shift 擦除 × 垂直/水平，共 8 个场景。每笔保留首样本和 64 个同时改变两轴的原始鼠标位置；检查锁轴和自由轴，再经过旋转的屏幕平面、另一组旋转和非均匀缩放的模型变换，验证世界采样重投影仍落在屏幕约束线上。真实 GPU 预处理生成 Brush 根记录和 65 个 wire descriptor，检查圆形/球形分别保留 2D/3D footprint，擦除目标 0 不丢失，完成后队列 owner 释放。
- 自由画笔保留原始两轴坐标。
- `(0,0)`、负坐标及窗口外坐标均能作为有效锚点，不能被哨兵值误判为空。
- 初始未命中不建立锚点；中间表面缺口不移动锚点，重入从 point primitive 开始。
- UI 方向切换不改变已捕获的一笔，下一笔使用新方向。
- 512 轮释放/取消/重新锚定不继承上一笔锚点。
- 窗口外释放及通过无按键移动恢复丢失 Up：实际封笔 helper 清理队列，约束的显式 reset 清理锚点；处理期间被拒绝的按住手势不能在完成后补执行，新笔使用新锚点。
- GPU scope 正例：垂直和水平 Circle/Sphere 保持可用，高度工具既有准入不变。
- GPU scope 反例：GPU 不可用、非授权 painter、非画笔、无受支持 cursor、仅悬垂涂抹仍被拒绝。

修前验证先把原 scope 条件原样抽取到生产 helper，再运行本例；`axis_modes_keep_gpu_authority_scope` 应因旧条件排除锁轴而失败。红测试报告和逐场景 metrics 保存在本次修复的 `before-fix` 输出目录。随后移除该排除并接入实际输入链路，运行新例及此前完整套件。结果以归档报告为准，测试缺失、未执行或失败不能当作通过。

## 耗时、内存及范围

本例通过 `RegressionMetrics.hpp` 输出逐场景 `steady_clock` 耗时、操作前后及采样/wire/释放阶段的进程工作集和私有提交内存，以及独立的队列账本与 pending 数量。OS 高水位是进程生命周期峰值，检查点采样可能遗漏瞬时峰值；没有同机、同模型性能基线时只记录数据，不设置武断耗时或内存阈值。队列 owner 释放、单笔数量和目标状态是确定性断言。

这里的屏幕投影是独立的正交平面夹具，未发出真实 wx 鼠标事件，未调用实际 mesh raycast，也未执行 GL dispatch；scope 正例验证输入模式不会主动禁用 GPU，不能证明所有硬件和资源条件均可准入。实际窗口事件、透视 raycast、圆柱曲面交互和光标仍需软件验收。完整套件中既有两个真实 GL 用例继续验证 GPU 链路，不能把 CPU 进程内存当作显存。

## 运行

```powershell
cmake --preset vscode-win-release -DSLIC3R_BUILD_TESTS=OFF -DSLIC3R_BUILD_GPU_PAINT_TESTS=ON -DGPU_PAINT_ARCHIVE_GL_TESTS=ON
powershell -NoProfile -ExecutionPolicy Bypass -File tests/gpu_surface_paint/run_regression.ps1 -StageShaderResources
```

完整 runner 自动构建并发现新注册的 `gpu_paint_axis_constrained_brush_input`，归档 JSON/CSV、标准输出、profiling 和 `<测试名>.metrics.json`。单例诊断可追加 `-TestRegex '^gpu_paint_axis_constrained_brush_input$'`；修复完成的验收仍要求完整套件通过。
