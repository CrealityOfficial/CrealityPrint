# 切片引擎测试框架

测试框架与测试案例包分离：框架负责执行、采集和比较；案例包保存模型、测试条件与审核基线。框架不绑定某组模型，同一套工具可以使用仓库默认包或独立外部包。

## 能力划分

| 定位 | 能力 | 入口 |
| --- | --- | --- |
| 核心 | 性能回归 | `main.py performance-record / performance-test` |
| 核心 | 模块回归（支撑、墙、填充） | `main.py module-record / module-test --module support / wall / infill` |
| 辅助 | G-code 对比 | `main.py gcode-compare`；外部诊断包可按需记录快照 |
| 辅助 | 稳定性分析 | `stability.py` |
| 辅助 | 多核分析 | `scalability.py` |
| 辅助 | GUI 资源统计与可选资源基线比较 | `main.py resource-record / resource-test` |

辅助能力用于解释差异、定位波动或观察资源，不默认替代性能回归和模块回归，也不是每次提交都必须运行的项目。

## 框架与案例包

```text
tests/engine_test/                  框架入口、采集器、比较器和离线测试
独立案例包/
├── manifest.json                   案例、盘号、参数、模块与性能阈值
├── inputs/
│   └── model.3mf
└── baselines/
    ├── case-id.module-baseline.json
    ├── case-id.performance-baseline.json
    └── baseline-provenance.json     基线生成所基于的代码提交号
```

仓库默认包为 `tests/engine_test/develop-case-packs`。默认包只是案例数据，不是框架实现的一部分；增减案例不应要求修改通用执行器。

显式传入一个或多个 `--case-pack <目录>` 时，仅运行指定包，替代默认包。若要同时运行默认包，也将其显式列入。重复指定同一包报错；不同包可有同名案例。

核心回归和稳定性、多核入口采用案例包接口，不再接受旧的 `--manifest`、`--baseline-dir` 参数。资源统计辅助入口仍保留自己的这些参数，见后文。

输入相对包目录解析，必须位于包内，不接受绝对路径或越界路径。正式基线位于包内 `baselines/`；日志、G-code、Tracy、CSV 和运行报告必须写到包外。

manifest 示例：

```json
{
  "cases": [
    {
      "name": "support-example",
      "input": "inputs/model.3mf",
      "plate": 1,
      "args": [],
      "modules": ["support", "wall", "infill"],
      "performance": {
        "metrics": {
          "path.slice.process": {"relative": 0.05, "absolute_ms": 50},
          "path.gcode.export": {"relative": 0.05, "absolute_ms": 50}
        }
      }
    }
  ]
}
```

- `name`：包内唯一的安全案例 ID，用于选择案例和命名基线。
- `plate`：沿用 CLI 盘号语义，`0` 为全部盘，`1` 为第一盘。
- `args`：显式附加参数；框架不会自动添加配置覆盖或版本兼容开关。
- `modules`：适用模块，支持 `support`、`wall`、`infill`。
- `performance.metrics`：参与性能判定的指标及阈值，不自动扩展到其他指标。
- `input_sha256`：可选的输入校验值；提供时在运行前校验。基线仍记录实际模型 SHA、盘号与参数。

当前默认包保留 15 个案例。`dragon-i8-multicolor` 使用 `inputs/dragon-i8.3mf`；`no-wipe-tower` 使用 `inputs/no-wipe-tower.3mf`，二者均只测第一盘。`no-wipe-tower` 已移除 17 项配置覆盖参数，仅保留 `--allow-newer-file`，直接读取 3MF 保存的配置。

## 核心能力：模块回归

```powershell
python tests/engine_test/main.py module-test --module support --work-dir E:\CodexTemp\2026-12-10\engine-test\support
python tests/engine_test/main.py module-test --module wall --work-dir E:\CodexTemp\2026-12-10\engine-test\wall
python tests/engine_test/main.py module-test --module infill --work-dir E:\CodexTemp\2026-12-10\engine-test\infill
```

下文所有临时目录日期均应替换为运行当天的 Asia/Shanghai 日期；每次任务使用独立子目录。默认切片程序为 `build_Release/src/RelWithDebInfo/CrealityPrint.exe`，可通过 `--slicer` 指定已构建程序。实验应使用隔离构建，不修改主构建缓存、链接路径或正式依赖；环境变量调整仅限实验子进程。

模块基线使用 `<案例名>.module-baseline.json`（`schema_version: 2`）：顶层保存 `case/input/input_sha256/plate/args`，`modules.support/wall/infill` 分别保存输入、输出指纹。以后新增模块沿用同一文件，不新增每模块基线文件。

先检查模型、盘号、参数和模块输入。输入不同为 `INCOMPARABLE`，不能直接归因于模块输出回退；只有输入相同才比较输出，输出不同为 `FAIL`、相同为 `PASS`。更新单个模块保留其他模块；共同条件变化且存在其他模块时拒绝局部更新，避免混入旧条件。

指纹覆盖已审阅的有效配置、几何、纹理和路径属性，不只比较坐标；内部诊断细项不单独建立基线。墙、填充和支撑契约不等于最终 G-code 或 GUI 的完整正确性保证。

墙从实际墙生成前采输入，完成后采输出；填充从准备阶段前到熨烫完成。准备缓存复用而填充重执行时补采准备后输入，已有未闭合输入时不重复计算。无塔 LockedZag 重建单独记录成对调用。未知路径类型、不完整边界、无法可靠捕捉隐藏随机状态的 Fuzzy Skin/Lightning 等情况明确报错，不伪造有效基线。

## 核心能力：性能回归

```powershell
python tests/engine_test/main.py performance-test --count 5 --work-dir E:\CodexTemp\2026-12-10\engine-test\performance
```

默认一次预热、五次正式采样；`--count` 指定正式次数。性能与指纹采集分开执行，不将指纹计算成本计入算法性能。支撑案例默认先单独检查支撑模块输入；无支撑案例不要求不存在的支撑指纹。显式 `--module` 可限定模块上下文及适用案例。

统一使用 `<案例名>.performance-baseline.json`，支持五个主要阶段：

| 指标 | 含义 |
| --- | --- |
| `path.slice.process` | 切片过程，包含墙、填充、支撑等处理 |
| `path.gcode.export` | G-code 导出 |
| `path.support.total` | 支撑总耗时 |
| `path.wall.total` | 墙总耗时 |
| `path.infill.total` | 填充总耗时 |

后三项属于切片过程内部，不能再与 process 相加。填充总耗时由准备、生成、熨烫和重建的真实区间按盘取并集，不计阶段间空闲，不重复累计重叠区间；底层分段仅保留在采集证据中。

`path.engine.total` 不写入基线，由框架按同轮 process + export 求和后统计，不是完整 CLI 墙钟，也不是两个独立中位数相加。报告包含中位数、MAD、最小值、最大值及逐轮数据；实际判定只使用 manifest 声明的指标和容差。

Tracy 采集使用独立本机端口，要求 CLI 确认真实连接后才执行正式采样，返回前排空并关闭。连接、关闭等待不进入算法计时。采样子进程关闭系统级 CPU/上下文切换采样，不修改全局环境。协议、输入或环境不兼容时明确报告，不能将不可比较的差异解释为性能回退；不要并行运行重 CPU/IO 调查或连接另一个 Profiler。

## 基线建立与测试结果

普通 `module-test/performance-test` 只读基线，不自动生成或覆盖。缺基线记为 `SKIP`；全部跳过为“未执行测试”，不是通过。只有缺基线导致的跳过可能返回 0，CI 仍需检查 `case-pack-summary.json` 的 `status/skipped_cases`，不能仅凭退出码认定覆盖完整。

框架离线测试中的基线覆盖检查在无模块基线时明确跳过；已有任意模块基线时，缺失案例、格式损坏或条件不匹配仍失败。

建议按以下顺序建立新一批基线：

1. 提交并确认用于切片的代码，在隔离环境构建该提交。
2. 将案例包复制为候选包，运行显式 record 命令并审核结果。
3. 在 `baselines/baseline-provenance.json` 仅记录生成程序所基于的代码提交号；不同来源应分别记录，不能统一标成当前提交。
4. 审核后纳入案例包，再单独提交基线文件。不要把候选结果或实验日志当成发布验收。

```powershell
python tests/engine_test/main.py module-record --module support --case-pack E:\CodexTemp\2026-12-10\record-baselines\candidate-pack --work-dir E:\CodexTemp\2026-12-10\record-baselines\support
python tests/engine_test/main.py performance-record --case-pack E:\CodexTemp\2026-12-10\record-baselines\candidate-pack --work-dir E:\CodexTemp\2026-12-10\record-baselines\performance
```

墙、填充需分别执行 `module-record --module wall/infill`；record 不是质量通过，也不应在 CI 自动调用。输入或测量条件发生变化时应审核并重采，不直接修改旧基线中的条件来使比较通过。

## 选择外部案例包与输出隔离

```powershell
python tests/engine_test/main.py module-test --module support `
  --case-pack E:\TestAssets\pack-a --case-pack E:\TestAssets\pack-b `
  --work-dir E:\CodexTemp\2026-12-10\engine-test\external
```

`--case` 可重复指定，名称必须在每个所选包中存在且适用于指定模块。所选输入在启动首个模型前统一预检。不同包串行执行，产物写入 `<work-dir>/<包目录名>-<绝对路径摘要>/`；同名案例不会覆盖。恢复运行时保持包路径不变。

包通过共享盘或制品库分发整个目录，保证模型可共享；不在 manifest 中提交个人机器的绝对输入路径。默认超时 900 秒，可用 `--timeout` 调整。正式留证显式指定 `--work-dir`；省略时工具使用系统临时目录，本项目实验仍应显式使用 E 盘当天任务目录。

## 辅助能力

### G-code 对比

```powershell
python tests/engine_test/main.py gcode-compare `
  --reference E:\CodexTemp\2026-12-10\gcode-check\before.gcode `
  --candidate E:\CodexTemp\2026-12-10\gcode-check\after.gcode `
  --result-json E:\CodexTemp\2026-12-10\gcode-check\comparison.json
```

不切片、不读写项目固定基线；仅归一化已列出的易变生成信息，不忽略运动、挤出、速度、风扇、圆弧、M73 或配置注释，比较至 EOF。差异不自动等于缺陷。项目不维护 `.gcode-baseline.json`；如需快照，只能按需使用外部诊断包的 `gcode-record/gcode-test`，不是核心回归门禁。

### 稳定性分析

```powershell
python tests/engine_test/stability.py --count 3 --work-dir E:\CodexTemp\2026-12-10\engine-test\stability
```

默认 10 轮，各轮互比，不依赖固定 G-code 基线。`--compare-baseline` 仅按需用于外部诊断包快照；`--resume` 继续相同实验，`--analyze-only` 只分析已有结果。首个成功轮次是展示参考，不是正确答案。

### 多核分析

```powershell
python tests/engine_test/scalability.py --module support --threads 1 2 4 8 --count 3 --work-dir E:\CodexTemp\2026-12-10\engine-test\scalability
```

比较不同 TBB 并行度的加速比和并行效率，支持支撑、墙、填充。默认 1/2/4/8/16，每档三次正式采样，要求单线程参考；不等于设置整个进程所有库的线程数或 CPU 亲和性。

### GUI 资源统计

`resource-test --collect-only` 只统计 CPU、内存、GPU 并生成 Excel；`resource-record/resource-test` 还可使用独立的 `.resource-baseline.json` 比较资源均值，不替代核心性能基线。

该辅助入口保留 `--input`、`--manifest`、`--baseline-dir` 等资源专用参数，与核心回归的 `--case-pack` 接口分开。详见[资源测试使用说明.txt](资源测试使用说明.txt)。

## 离线验证与设计说明

```powershell
python -B -m unittest discover -s tests/engine_test -p 'test_*.py'
git diff --check
```

离线测试不启动真实模型，也不生成正式基线。运行时将 TEMP/TMP 限定为 E 盘当天任务目录，避免临时夹具散落。跳过基线覆盖检查不代表真实模块或性能回归通过。

核心回归失败返回非零；参数/环境错误、跳过、不可比较和真实差异应分开处理，不能被后续案例成功掩盖。G-code 两文件对比返回 0/1/2 分别表示相同/有差异/执行错误。

内部协议、模块边界及扩展约定见 [DESIGN.md](DESIGN.md)。[PERFORMANCE_NOTES.md](PERFORMANCE_NOTES.md) 是历史调查记录，不是当前接口或案例清单。
