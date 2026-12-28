# K3 多口径擦拭塔基线

样件取自 `立方体k3.3mf`，四个 26 mm 立方体使用四路 PLA，耗材到物理喷嘴的映射为 `1,2,3,2`。文件 SHA-256 为 `b5b6387bbe70eefe1deb316dc7f076c96058ab83920f810f7244ab3f566fb03c`。[原始样件](four_cubes.3mf)

| 用例 | 与原工程的差异 | 覆盖行为 |
|---|---|---|
| `rear` | 原工程，塔 Y = 223.351 mm | 预览塔越过后边界，切片前报错 |
| `interior` | 塔 Y = 30 mm | 从换料计划确定一次塔宽，生成执行路径前完成稀疏填充 |
| `fixed_width` | 关闭肋墙，增强类型改为倒角 | 使用配置塔宽，按层排定换料顺序 |
| `two_materials` | 四个对象依次使用耗材 1、2、1、2 | 两种口径，按已使用喷嘴及喷嘴内耗材顺序建塔 |
| `single_material` | 四个对象均使用耗材 1 | 原生单口径分支 |
| `outside_bed` | 塔 Y = 255 mm | 在切片前拦截越界塔 |
| `overlap` | 塔 X = 88 mm、Y = 140 mm | 首次检测到实际路径重叠即报错，提示用户移塔 |

## 复测

在仓库根目录运行以下 PowerShell 命令。脚本为每次切片启动独立的 CLI 进程，逐组串行运行，将派生的 3MF、日志、G-code 和 `results.json` 写入新的输出目录。

```powershell
$slicer = 'out/weiyusuo-release/build/src/CrealityPrint.exe'
$resultDir = Join-Path $env:TEMP ("k3-tower-" + [guid]::NewGuid())
python benchmarks/k3_tower/run.py $slicer $resultDir --runs 3
```

对齐同一尺寸规则的历史输出时，可追加 `--baseline <上次的 results.json>`。脚本逐次比较退出码、选中顺序、换料与冲刷统计、有效指令哈希、整份 G-code 哈希及越界错误全文的哈希。整份 G-code 校验仅归一化文件头的生成时间和 UUID，保留生成器版本、路径标记和预估打印时间。同一构建的三次切片也必须相互一致。

## 测量口径

2026-12-08，Windows x64，AMD Ryzen 9 9950X，Creality Print 7.3.0.0 Alpha Release。基线来自提交 `e662cb739` 对应的本地构建。塔规划时间取日志 `tower_coordination` 的完成或失败记录，端到端时间从启动 CLI 到进程退出。每项取三次中位数。单口径用例走独立分支，只记录端到端时间。[基线逐次记录](baseline.json)

## 历史优化结果（采用候选塔宽比较的版本）

| 用例 | 塔规划基线（秒） | 优化后（秒） | 塔规划耗时降幅 | 端到端基线 → 优化后（秒） |
|---|---:|---:|---:|---:|
| `rear` | 7.73 | 3.75 | 51.5% | 13.83 → 9.64 |
| `interior` | 7.78 | 4.13 | 47.0% | 14.09 → 10.12 |
| `fixed_width` | 5.63 | 2.79 | 50.4% | 12.05 → 8.67 |
| `two_materials` | 7.60 | 3.92 | 48.5% | 15.34 → 11.05 |
| `single_material` | — | — | — | 2.45 → 2.58 |
| `outside_bed` | 17.28 | 4.27 | 75.3% | 19.59 → 6.59 |

五个成功用例的 G-code 均通过整文件校验。两耗材用例在两版中均选中 `loaded_nozzle`。越界用例每次均返回同一条完整的失败诊断。两组构建的候选顺序代价和布局失败记录也逐条相同，比较时去除了搜索耗时字段。40 个塔规划和换料顺序 C++ 测试通过，共 6,780 个断言。[优化后逐次记录](optimized.json)
