# 多部件模型跨 CPU 与 GPU 绘制会话撤销

从仓库根目录运行。需要 Windows、支持 GPU 涂抹的显卡、开启测试命令和绘制日志的应用构建，以及安装了 Pillow 的 Python。请先关闭已有的 Creality Print 实例，输出目录必须尚未创建。

```powershell
python -B tests/gpu_surface_paint/page_hover/production_mixed_backend_history_gui.py --exe build_Release/src/Release/CrealityPrint.exe --output out/mixed-backend-history
```

默认依次测试 `paint`、`support`、`seam`、`fuzzy`。可加 `--targets paint` 单独检查涂色。程序只操作自建测试进程，每次启动使用独立配置。双部件立方体的两个底面预先写入四个通道的标记，正面用于实际笔画。测试期间通过偏好设置切换加速。

1. 在 GPU 模式绘制左侧部件，关闭工具，检查四个通道中仅目标部件的目标通道发生变化。
2. 切到 CPU，画三笔后连续撤销两次，保留右侧第一笔，退出并切回 GPU。加 `--cpu-strokes 2` 可检查 CPU 会话完全撤空的分支。
3. 在新 GPU 会话中分别画左右部件，连续撤销三次。前两次分别恢复每笔之前的可见值，第三次应回到旧会话修改前的状态。用实际撤销源和目标时间核对应用日志中的进入和退出边界。
4. 保存分支在第二个 GPU 会话下笔前先另存为测试项目，确保普通保存写入本进程创建的文件。第三次撤销后保持工具打开，直接执行普通保存、另存为和通用 3MF 导出。三个存档都应包含撤销后的结果。比较每个部件的四通道三角面属性，并在独立进程中分别打开，核对原始注解与同一编码下的可见值。
5. 重做分支启动独立进程，重新执行前 3 步，全程不保存。接着连续重做三次，依次恢复第二个 GPU 会话的初始状态、第一笔和第二笔。逐次核对应用快照时间和两个部件的可见值。仅当保存和重做分支都通过时，该通道才标为通过。

实时笔画和同会话撤销、重做必须取得可直接比较的可见哈希。Page 和结构化 Store 采用不同的哈希算法，跨会话恢复及重开时逐部件核对所有已发布的原始注解。同一哈希算法和版本下额外比较可见值，不同编码时在报告中标明 `published_annotation`。

输出目录包含 `report.json`、存档、各进程日志与命令响应。若只想检查夹具和断言，可运行下列离线测试。它不会启动应用，不能替代上述真实 GUI 回归。

```powershell
python -B tests/gpu_surface_paint/page_hover/test_production_mixed_backend_history_gui.py
```
