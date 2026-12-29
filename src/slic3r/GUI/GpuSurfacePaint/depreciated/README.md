# 不参加构建的 GPU 涂抹历史实现

此目录只保存退役实现及参考测试，不加入生产或测试 CMake。旧 include、类声明及上下文仅供查阅，不保证可以直接编译。

## 2026-09-28 Journal 后端退役

| 文件 | 原职责 |
| --- | --- |
| `PersistentHierarchyJournal.cpp/.hpp` | GPU 原始 Journal 的 CPU 规范化、校验与层级快照应用 |
| `PersistentHierarchyJournalBlockStore.cpp/.hpp` | Journal 事务、块载荷、引用计数与封存/退休 |
| `PainterCommit.cpp` | 旧 Journal / PrivateNext 结果提交 CPU Store |
| `LegacyJournalMemory.ipp` | 旧显式 GPU Journal 按需分配 |
| `WorkingJournalRuntime.ipp` | 从 WorkingRuntime 退出的旧后台回放、读回、事务及 flat checkpoint 实现片段 |
| `PreviewJournalCommit.ipp` | 旧 Gizmo Journal 提交与失败回放入口 |
| `StoreJournalFinalization.ipp` | 旧 Store 提交和前驱快照等待分支 |
| `PainterJournalHistory.ipp` | 已无生产写入者的 Journal coordinator 历史恢复分支 |
| `StrokeJournalResources.ipp` | 旧预览 Journal 类型、资源字段和内存统计 |
| `ReadbackValidation.hpp` | 旧 Journal 读回校验器；活动 include 已移除 |
| `StrokeJournalReadback.cpp` | 更早已无调用者的 `readback_validated_journal()` 入口 |
| `tests/` | Journal 专用测试及原组合 fixture 的完整参考副本 |

生产 GPU 提交统一走 Page receipt。Page 初始化与检查点不再创建 Journal 事务或保存记录块。自动 CPU 选择只允许首次 GPU 样本前的安全初始/导入基线；任一 live/pending canonical owner 有 Page 历史、当前权威值或 `baseline.page_authority` 时，必须先拒绝 CPU 准入并保留 owner/输入，不能释放历史来实现回退。跨后端历史迁移未实现。

Page undo/redo 导航、身份核验、CPU 重载、后台任务取消，以及原有 CPU 绘制、精确兼容输出和 CPU 核心的逻辑历史仍正常参与构建。`PainterJournalHistory.ipp` 的归档不表示这些功能已删除。

后续 Working ABI 已升至 13，work shader 的 Journal 记录、控制头及 C++ 占位资源也已移除。绑定 9/10、模式 8 保留空位，Page 脏位图和笔画输入历史仍在使用。要恢复任何历史实现，必须重新审查调用契约和前驱完整性，不能只恢复 CMake 条目。

## 2026-09-29 CPU 核心 Journal 及关联死代码

| 文件 | 归档前来源与作用 |
| --- | --- |
| `SurfacePaintJournal.cpp/.hpp` | libslic3r/SurfacePaint：旧 first-touch Label/Override/ChildLink 记录、回滚和值校验 |
| `SurfacePaintHierarchyJournalV2.cpp/.hpp` | libslic3r/SurfacePaint：旧结构 Journal 规范化、物理槽证明及 SHJ2 编解码；已无活动消费者 |
| `SurfacePaintStoreJournal.cpp` | libslic3r/SurfacePaint：旧 Store `apply_journal` 实现；唯一业务消费者为旧 CommitCoordinator |
| `CommitCoordinator.cpp/.hpp` | 原 Authority：旧投影 Store 提交/Journal 撤销；没有活动生产者，仅剩空实例清理 |
| `RootOverlay.cpp/.hpp` | 原 Authority：仅由旧 CommitCoordinator 使用的源面片根 COW 投影 |
| `CoreJournalIntegration.ipp` | 从活动头文件/实现取出的旧声明、结果值、Gizmo 成员/失效辅助函数和 Store snapshot publisher 片段 |

这 9 个完整文件保留移动前原始字节；旧相对 include 和片段上下文仅供查阅，不保证独立编译。生产、测试 CMake 及活动 include 均不引用它们。现行 Page 历史在 `CanonicalStoreValue`/`PainterHistory` 等模块；核心 `SurfacePaintHierarchyTransaction` 和 `SurfacePaintSparseStructuralStore` 仍负责精确逻辑值及相关历史，不在此次退役范围内。
