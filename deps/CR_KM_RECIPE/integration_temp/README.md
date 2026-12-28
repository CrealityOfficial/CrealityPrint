# 智能配色库临时接入说明

颜色距离使用 **ΔE2000（CIEDE2000，kL=kC=kH=1）**，选优策略与显示误差分开计算。
新代码请读取 `delta_e2000`、`weighted_mean_delta_e2000`、`max_delta_e2000`。旧 `*_e76` 结果字段作为同一存储位置的兼容别名保留，返回值也已经是 ΔE2000；结构体大小和原调用入口保持兼容。
独立函数 `c3dkm_delta_e76()` 仍计算 ΔE76；新增 `c3dkm_delta_e2000()` 用于统一的平台评分。更新头文件和静态库后必须重新链接应用，历史误差及 ΔE76 阈值不能直接与新值比较。

当前策略对齐 ColorRecommendation：保留面积分档、肤色/杏色优先、浅色保护与半透明防灰。纯色候选取耗材标称色与直接光谱 Lab 的较小误差作为选优分数，平局保留标称参考；浅色和防灰约束也使用选中的参考。纯色最终仍输出耗材标称色，公开色差与汇总按实际输出颜色重新计算；混色的实测配方、光谱和多项式预测顺序不变。

双墙退化成同一种纯色时，宿主通过 `cr_close_pure_color_match_error()` 使用同一评分；不同材料的双墙仍按光学复合结果评分。Jenkins #18 的五个平台静态库均提供此接口。

本目录供切片端接入人员查看调用方法。相邻的 `catalog_color_match.cpp` 演示“加载资源 → 指定耗材库 → SMART → FIXED → 配方预览”的完整流程。本目录不加入切片工程的正式构建；接入完成后可整体删除 `integration_temp`，不影响其上级目录中的头文件和库。

本次提供 Windows x64、Linux x86_64 和 ARM64、macOS x86_64 和 ARM64 静态库。Windows ARM64 和 WASM 等其他目标需要单独编译并使用配套头文件。

## 交付文件与材料库

以下路径相对于切片工程根目录 `F:/C3DProject_ImageMap/C3DSlicer`：

| 文件 | 用途 |
| --- | --- |
| `deps/CR_KM_RECIPE/cr_km_recipe/include/cr_km_recipe.h` | 唯一公有头文件，新增接入优先使用 Layer 5 的 library_id 接口 |
| `deps/CR_KM_RECIPE/cr_km_recipe/lib/win64/cr_km_recipe.lib` | Windows x64 静态库 |
| `resources/filament_mixing/base_color_spectra.json` | 由库加载的共享材料数据 |
| `deps/CR_KM_RECIPE/integration_temp/catalog_color_match.cpp` | 可单独编译、可删除的调用示例 |

当前工程通过 `cmake/SyncClosedDeps.cmake` 将本分支依赖同步到以下构建位置：

- `build_Release/closed-deps/win64/include/cr_km_recipe.h`
- `build_Release/closed-deps/win64/lib/cr_km_recipe.lib`

`deps/CR_KM_RECIPE/cr_km_recipe` 是工程依赖的标准来源；更新这里的头文件和静态库后重新配置、链接，CMake 会校验同步内容。不要仅替换共享 `dep_Release` 中的旧副本。

本次 Windows x64 Release 库使用 MSVC 19.44.35222、`/MD` 重新构建，4 个 CTest 目标通过。相邻示例仅使用已部署的头文件和静态库独立编译，并分别对 `hyper_pla`、`polymaker` 运行通过。两处部署的头文件、静态库已分别校验 SHA256 一致。

此前版本完成过本机 VS 2022 x64 Release 的 `ALL_BUILD` 和 `data_directory_migrate` 构建验证。该记录不代表本次 SKU 更新后已全量重建切片程序；替换静态库后仍需重新链接。构建日志保存在临时目录，不属于工程交付内容。

当前 JSON 包含两个独立耗材库：

| library_id | 当前去重后材料数 | 说明 |
| --- | ---: | --- |
| `hyper_pla` | 10 | Hyper PLA；旧 CMYW/RYBW 的重复物理材料合并为一个 ID |
| `polymaker` | 4 | Polymaker |

两个库共用一个 JSON 文件，但不能跨库选材或混配。库的身份由 `library_id` 决定，与 `material` 显示名称、`material_family` 材料家族不同；两个库都属于 PLA 也不会合并。运行时应枚举实际数量，避免把上表数量写成程序常量。

## 1. 初始化资源路径并加载快照

程序启动或资源初始化时，传入资源根目录，不能传入 `filament_mixing` 子目录：

```cpp
cr_close_set_resources_dir(
    "F:/C3DProject_ImageMap/C3DSlicer/resources");

CRMaterialCatalog* catalog = nullptr;
int rc = cr_close_open_material_catalog(nullptr, &catalog);
if (rc != CR_MATCH_OK) {
    // 由调用者展示错误；此时不能继续使用 catalog。
}
```

`nullptr` 表示加载 `<resources>/filament_mixing/base_color_spectra.json`。也可以把完整 JSON 路径直接传给 `cr_close_open_material_catalog`；路径为 UTF-8。未设置资源根目录时可通过 `CR_CLOSE_RESOURCES_DIR` 环境变量提供。

成功返回的 `catalog` 是不可变快照。JSON 或资源路径改变后，已有快照不会自动变化；需要加载新快照，待旧快照的调用者都结束后再释放旧快照。重新加载时建议使用独立的 `replacement` 指针，成功后再交换，避免覆盖旧句柄而遗漏释放。加载失败不会覆盖 `*out_catalog`。

资源根目录设置是全局配置，建议在初始化时完成。每次匹配所选的库由请求中的 `library_id` 指定，不依赖全局“当前库”。

## 2. 枚举库和材料：先查数量，再填数组

枚举不是 SMART 的前置要求，主要用于下拉框、材料展示、固定选材和槽位映射。推荐流程如下，省略的错误处理参考相邻示例：

```cpp
unsigned count = 0;
int rc = cr_close_get_catalog_libraries(catalog, nullptr, 0, &count);
// 此处返回 CR_MATCH_BUFFER_TOO_SMALL 是正常的数量查询结果。
if (rc != CR_MATCH_BUFFER_TOO_SMALL) { /* 处理错误 */ }

std::vector<CRCatalogLibraryInfo> libraries(count);
rc = cr_close_get_catalog_libraries(
    catalog, libraries.data(), count, &count);

const char* library_id = "hyper_pla"; // 或 "polymaker"
unsigned material_count = 0;
rc = cr_close_get_library_materials(
    catalog, library_id, nullptr, 0, &material_count);
if (rc != CR_MATCH_BUFFER_TOO_SMALL) { /* 处理错误 */ }

std::vector<CRCatalogMaterialInfo> materials(material_count);
rc = cr_close_get_library_materials(
    catalog, library_id, materials.data(), material_count, &material_count);
```

每次正式填充数组仍需检查返回值。`cr_close_get_catalog_materials` 可以查看快照中的全部材料，但它不是允许跨库混配的入口。

几种 ID 的用途必须区分：

| 字段 | 用途 |
| --- | --- |
| `library_id` | 字符串，选择本次使用的独立耗材库，如 `hyper_pla` |
| `CRCatalogMaterialInfo::id` | `uint64_t` 材料 ID；用于 `material_ids` 和 `components[].material_id` |
| `source_id` | 规范化材料身份字符串；新目录直接取 `sku`，供诊断或外部映射 |
| `sku` | 供应商耗材 SKU，直接读取 `CRCatalogMaterialInfo::sku` |
| `CRMatchTarget::id` / `CRMatchRecipe::id` | 调用者生成的目标色/配方 ID，在各自请求内唯一，用于把结果映射回模型和 UI |

材料 ID 必须从查询结果读取，不要把数组下标、槽位号或 SKU 转成接口 ID。库内部将 SKU 转为稳定的 64 位材料 ID（十进制 SKU 保留数值，其他 SKU 使用稳定哈希）；调用者统一读取查询结果，无需自行计算。

## 2.1 读取耗材 SKU

共享 JSON 只用 `sku` 标识耗材，不再保存 `id`、`filament_id` 或 `legacy_reference_id`。公开查询结构通过 `.sku` 返回这个编号。现有 Hyper PLA 10 种、Polymaker 4 种材料的 SKU 来自 `ColorSetting/base_colors.json` 和 `polymaker_cmyk.json`。

```cpp
for (const auto& material : materials) {
    const uint64_t material_id = material.id; // 匹配请求和配方继续使用这个 ID
    const std::string sku = material.sku;    // 与共享 JSON 中的 sku 相同
    // material.sku 由 catalog 持有；跨快照保存时复制字符串。
}
```

无需额外调用 SKU 查询函数。公开结构体中原 `filament_id` 字段已更名为 `sku`，读取该字段的接入代码改为 `.sku`，并更新配套头文件和静态库。SMART、FIXED、标准色组、配方和预览的调用参数不变。

材料 JSON 的唯一耗材标识是 `sku`；`CRCatalogMaterialInfo::id` 仍为现有匹配/预览接口需要的数字材料 ID，由库从 SKU 自动生成，不需要在 JSON 另存一份。新数据中的 `source_id` 与 `sku` 相同。

**旧 JSON 中的 `id` 与当前 SKU 不同，因此数字材料 ID 会变化。** 升级后重新枚举材料，并按 SKU 建立材料 ID 和槽位的映射；不要复用之前硬编码或持久化的旧材料编号。接口调用参数及返回的配方结构不变。

闭源库继续兼容读取旧格式；存在非空 `sku` 时，以 SKU 为身份来源。切片端会从相同耗材库、材料名和颜色角色唯一对应的随包记录中补齐旧缓存缺少的 SKU，然后删除旧身份字段。已有非空 SKU 保留，随包材料按库和 SKU 去重；无法确定有效 SKU 时保留原缓存，不猜测编号。新建 catalog 快照后再使用更新的数据。

来源中 Blue 对应旧 Cyan/Blue 两角色，Peach Fuzz 对应旧 Peach Pink；Polymaker 黄色 SKU 原文为 `PAO2095`（字母 O）。来源额外的 Skin、Gold 在现有目录中没有对应材料，本次不扩充候选库。

## 3. SMART：只传库 ID，即可使用库内全部候选

切片端先整理 `CRMatchTarget` 数组。每个目标包含唯一 ID、8 位 sRGB，以及有限且大于 0 的权重。权重不需要预先归一化，也不需要总和为 100。

```cpp
// targets 由接入端根据 3MF 颜色及面积等权重生成。
CRLibraryMatchRequest request{};
request.struct_size = sizeof(request);
request.catalog = catalog;
request.library_id = "hyper_pla";
request.mode = CR_MATCH_MODE_SMART;
request.max_materials = 4;
request.material_ids = nullptr;
request.material_count = 0; // 自动使用选定库的全部材料
request.targets = targets.data();
request.target_count = static_cast<unsigned>(targets.size());

std::vector<CRMatchColorResult> colors(targets.size());
CRMatchResult result{};
result.colors = colors.data();
result.colors_capacity = static_cast<unsigned>(colors.size());

int rc = cr_close_match_library_palette(&request, &result);
```

成功后：

- `selected_material_ids` 给出所有目标共享的一组材料，数量不超过 `max_materials`。
- `colors` 与输入目标顺序一致；每项提供目标 ID、配方组分、预测 RGB、ΔE2000 和实际混色模型。
- 每种目标色可以只使用共享材料集合中的一部分。

如果需要按当前装载耗材、设备能力或工艺兼容性筛选，调用者可以提供 1～16 个同库 ID 作为候选子集。自动使用整库时超过 16 种材料会返回 `CR_MATCH_LIMIT_EXCEEDED`；库不会静默截断候选，也不会切换到另一耗材库。

## 4. FIXED：给定 1～4 个同库材料 ID

用户已经选好耗材或槽位映射后，把这些材料的接口 ID 作为固定集合：

```cpp
std::vector<uint64_t> fixed_ids(
    result.selected_material_ids,
    result.selected_material_ids + result.selected_material_count);
// 也可替换为用户从所选库中指定的 1～4 个 ID。

request.mode = CR_MATCH_MODE_FIXED;
request.material_ids = fixed_ids.data();
request.material_count = static_cast<unsigned>(fixed_ids.size());
int rc = cr_close_match_library_palette(&request, &result);
```

FIXED 必须传固定 ID 集合；`max_materials` 在此模式下忽略。每条配方可使用集合的子集，返回的 `selected_material_ids` 仍包含完整固定集合，即使其中某种材料没有被任何配方使用。SMART/FIXED 都要求所有显式 ID 属于请求指定的库。

## 4.1 Hyper PLA 标准分组：CMYW / RYBW / CMYK / RYBK

新增 CMYK（青、品红、黄、黑）与 RYBK（红、黄、蓝、黑），复用已有实测材料；Hyper PLA 仍为去重后 10 种材料，Polymaker 仍为 4 种。标准组标记不是 request.mode，四种标准组均通过 FIXED 调用。

| UI 模式 | 筛选 standard_modes 的标记 | 值 |
| --- | --- | ---: |
| CMYW | CR_CATALOG_STANDARD_CMYW | 1 |
| RYBW | CR_CATALOG_STANDARD_RYBW | 2 |
| CMYK | CR_CATALOG_STANDARD_CMYK | 4 |
| RYBK | CR_CATALOG_STANDARD_RYBK | 8 |

以下示例用于完整标准分组：先用 cr_close_get_library_materials 枚举用户所选库的 materials，再按标记筛选。FIXED 接口仍接受 1～4 个库内不重复的材料 ID，已有调用无需改为四种。不要使用数组下标或槽位号冒充材料 ID：

~~~cpp
const unsigned standard_flag = CR_CATALOG_STANDARD_CMYK; // RYBK 时换对应宏
std::vector<uint64_t> ids;
for (const auto& material : materials) {
    if ((material.standard_modes & standard_flag) != 0)
        ids.push_back(material.id);
}
// 本示例要求完整标准组；不足四种时提示不支持，不跨库补齐。
if (ids.size() == 4) {
    request.mode = CR_MATCH_MODE_FIXED;
    request.material_ids = ids.data();
    request.material_count = static_cast<unsigned>(ids.size());
    int rc = cr_close_match_library_palette(&request, &result);
    // rc == CR_MATCH_OK 后使用结果。
}
~~~

公开结构体和旧宏值均未改变。更新配套头文件、静态库和共享 JSON 后，需重新加载 catalog；旧快照不会自动获得新标记。新增字段 standard_modes 是字符串数组，与旧 mode 按位合并。资源仍保留原来的八条 entries 和九条 additional_materials；不会复制材料或光谱。现有缓存缺少字段时按材料身份从资源补齐，已有字段（包括空数组）保留。

Black 使用 SKU `3301010406`；其接口材料 ID 从枚举结果读取，实际槽位由接入端按 SKU 对应。RYBK 的 Blue 沿用原 RYBW 数据，与 Cyan 共用同一物理材料 ID。Polymaker 没有这些标准分组，不自动使用 Hyper PLA 的基材。

共享 JSON 中的四个标准组各包含四种基材，每条配方仍只使用 1～3 种；混色比例步长 5%，混合组分至少 10%。本次没有增加四组分同时混合，也没有给旧 cr_close_lookup_standard_recipe 增加新模式编号。含黑配方的预览继续用 cr_close_evaluate_library_recipes，避免经过旧的按 HEX 查找光谱路径而改变模型。

可运行示例 standard_palette_match.cpp 支持四种模式，采用本次反馈的绿色目标 (86,223,61)。按下方独立编译命令，将源文件/输出文件名改为 standard_palette_match，运行时追加模式参数：

~~~bat
standard_palette_match.exe "F:/C3DProject_ImageMap/C3DSlicer/resources" hyper_pla CMYK
standard_palette_match.exe "F:/C3DProject_ImageMap/C3DSlicer/resources" hyper_pla RYBK
~~~

本次迁移基于切片端提交 efc9ee00af18676ae54633250b847722c8241e74。CMYK、RYBK 沿用 CMYW、RYBW 的既有接入方式：按 standard_modes 将对应四种基材排在候选列表前面并默认选中，下拉框仍保留整库材料供用户调整；匹配仍把当前选择的材料 ID 传给 FIXED。没有新增强制完整分组校验，也未改变原有重复材料处理。

原有 SMART、CMYW、RYBW 的参数传递、选择方式、按钮行为、确认和预览流程保持不变。原调用者无需改参数；需要新增模式的调用者可按上面的示例筛选 CMYK 或 RYBK 标记。OneClickMixDialog 与 Plater 原有的材料 ID、槽位、比例和预测颜色传递方式保持不变。

## 5. 调整比例后的预览：库 ID + 配方

把匹配结果的 `components` 复制为 `CRMatchRecipe`，或按用户编辑后的比例构造配方。每条配方包含 1～3 个不重复的材料 ID；权重为非负整数，总和必须大于 0。推荐结果是总和为 100 的百分比；重算接口可以接受其他正总和并归一化。

```cpp
CRLibraryPredictRequest preview{};
preview.struct_size = sizeof(preview);
preview.catalog = catalog;
preview.library_id = request.library_id;
preview.recipes = recipes.data();
preview.recipe_count = static_cast<unsigned>(recipes.size());

std::vector<CRRecipePrediction> predictions(recipes.size());
CRPredictResult output{};
output.predictions = predictions.data();
output.predictions_capacity = static_cast<unsigned>(predictions.size());

int rc = cr_close_evaluate_library_recipes(&preview, &output);
if (rc == CR_MATCH_OK) {
    for (const auto& item : predictions) {
        if (item.status == CR_MATCH_OK) {
            // 用 item.predicted_rgb 刷新相应模型颜色/预览。
        } else {
            // 只标记该 recipe_id 的错误，其余配方仍可用。
        }
    }
}
```

预测无需另外传候选或工作集。函数返回 0 只表示批次已执行，必须继续检查每项 `status`。需要 ΔE2000 时，为配方设置 `has_target = 1` 和原目标 RGB；否则 ΔE2000 为 0。

保持同一快照、同一 `library_id` 和同一配方即可复现匹配预测。所有有贡献材料都提供真实光谱时使用 K-M；否则使用 RGB 二次模型，有谱材料的回退 RGB 也由光谱推导。预览应调用同一接口，不要在 UI 侧另写一套 RGB 加权平均。光谱输入为 43 个 0～100 的反射率百分数，全 0 光谱合法，不代表“无光谱”。

## 错误、容量与限制

| 情况 | 返回或处理方式 |
| --- | --- |
| 成功 | `CR_MATCH_OK`，0 |
| 空库 ID、非法参数/权重等 | `CR_MATCH_INVALID_ARGUMENT`，1 |
| 输出容量不足或正常的首次数量查询 | `CR_MATCH_BUFFER_TOO_SMALL`，2 |
| 超出数量限制 | `CR_MATCH_LIMIT_EXCEEDED`，3 |
| 重复材料/目标/配方 ID，按具体接口检查 | `CR_MATCH_DUPLICATE_ID`，4 |
| 不存在的材料 ID | `CR_MATCH_UNKNOWN_MATERIAL`，5 |
| 非法光谱 | `CR_MATCH_INVALID_SPECTRUM`，6 |
| 内存不足 / 内部错误 | `CR_MATCH_OUT_OF_MEMORY`，7 / `CR_MATCH_INTERNAL_ERROR`，8 |
| 文件读取失败 / JSON 不合法 / 材料身份或数据冲突 | `CR_MATCH_IO_ERROR`，9 / `CR_MATCH_INVALID_JSON`，10 / `CR_MATCH_CATALOG_CONFLICT`，11 |
| SMART/FIXED 显式材料 ID 属于另一库 | `CR_MATCH_LIBRARY_MISMATCH`，12，整个请求失败 |
| 指定库不存在 | `CR_MATCH_UNKNOWN_LIBRARY`，13，整个请求失败 |

预测接口中，配方引用其他库或不存在的材料会使该条配方的 `status` 为 `CR_MATCH_UNKNOWN_MATERIAL`；不会把其他配方一起判为失败，也不会取用另一库材料。

| 限制 | 当前值 |
| --- | --- |
| SMART 候选数，包括自动整库或显式子集 | 1～16 |
| SMART 共享调色板 / FIXED 固定集合 | 1～4 |
| 每条配方组分数 | 1～3 |
| 单次目标色数 / 单次预测配方数 | 各 1～4096 |
| 快照内全部材料数 | 最多 1024 |
| JSON 文件大小 | 最多 4 MiB |

直接按库预测不受“库中最多 16 种材料”的搜索限制，仍遵守快照、每配方组分数和批次配方数限制。搜索当前枚举 100% 单色，以及 5% 步长的二色/三色配方，每个混合组分至少 10%；搜索网格没有对外配置字段。

输出数组由调用者分配。匹配的 `colors_capacity` 通常直接设为目标数，预测的 `predictions_capacity` 设为配方数。容量不足时读取返回的 required count（`color_count` / `prediction_count`），扩容后重试。批次失败不写输出数组条目；容量错误可更新结果结构的计数等元数据。不要在函数失败后读取旧数组内容作为本次结果。

## 生命周期与线程

- 所有请求先零初始化，并设置正确的 `struct_size`。
- 输入目标、ID、配方数组及字符串在调用期间保持有效；输出数组由调用者持有和释放，不需要库的释放函数。
- 枚举得到的库 ID、材料名称等 `const char*` 字符串借用自快照，有效期到该快照释放为止；不要单独 `free`，跨快照保存时自行复制字符串。
- 不再使用快照时调用 `cr_close_free_material_catalog(catalog)`，仅释放一次；相邻示例使用 RAII 管理。
- 同一不可变快照允许并发查询、匹配和预测，各线程使用各自的输出数组。释放快照前，必须等该快照所有调用和借用数据的使用者结束。
- 保存配方时同时保存所用 `library_id` 和材料 ID 映射；切换库后重新匹配，不沿用另一库的材料集合。

## 切片端接入人员负责的工作

1. 解析 3MF 及其材质、颜色和模型对应关系，整理为 8 位 sRGB 目标色；引擎不解析 3MF，也不生成模型网格。
2. 确定目标权重规则，例如面积占比，并完成相同颜色合并、必要的色数归并及目标 ID 到模型区域的映射；零权重目标需在调用前移除。
3. 提供 Hyper PLA / Polymaker 选库交互。根据打印机、喷头、耗材和工艺条件进一步筛选兼容材料；同库并不自动保证所有打印工艺兼容。
4. 将返回的材料 ID 映射到切片端实际耗材条目及 slot。槽位数、空槽、重复槽位、用户替换耗材等逻辑由切片端管理。
5. 使用目标/配方 ID 将配方、预测 RGB 和 ΔE2000 绑定回 UI 与模型区域；用户修改比例时调用预测接口，并逐条处理状态。
6. 决定配方结果如何写入现有切片任务、撤销/重做与项目保存流程，以及资源刷新、快照切换和后台任务的生命周期。

相邻示例的目标色取自所选库的前几个材料，用于演示调用；正式接入时需替换为 3MF 的颜色及权重。

## Windows x64 单独编译和运行示例

在 VS 2022 的 **x64 Native Tools Command Prompt / Developer Command Prompt** 中执行。以下命令直接使用工程内已部署的头文件和静态库，不需要把示例加入 CMake：

```bat
cd /d F:\C3DProject_ImageMap\C3DSlicer

cl.exe /nologo /std:c++17 /EHsc /O2 /MD /DCR_CLOSE_STATIC_DEFINE ^
  /I"deps\CR_KM_RECIPE\cr_km_recipe\include" ^
  "deps\CR_KM_RECIPE\integration_temp\catalog_color_match.cpp" ^
  "deps\CR_KM_RECIPE\cr_km_recipe\lib\win64\cr_km_recipe.lib" ^
  /Fo"deps\CR_KM_RECIPE\integration_temp\catalog_color_match.obj" ^
  /Fe"deps\CR_KM_RECIPE\integration_temp\catalog_color_match.exe"

"deps\CR_KM_RECIPE\integration_temp\catalog_color_match.exe" ^
  "F:\C3DProject_ImageMap\C3DSlicer\resources" hyper_pla

"deps\CR_KM_RECIPE\integration_temp\catalog_color_match.exe" ^
  "F:\C3DProject_ImageMap\C3DSlicer\resources" polymaker
```

链接静态 `.lib` 时必须定义 `CR_CLOSE_STATIC_DEFINE`，避免把声明按 DLL 导入处理。这里使用 x64、Release 和 `/MD` 与本次包匹配；其他体系结构、运行库配置或平台需配套构建。生成的示例 EXE/OBJ 也保存在临时目录内，可随目录一起删除。

## 整工程 PDF 功能的依赖排查（不属于配色库接入要求）

接入人员需要使用匹配的 VS 2022 x64 构建环境，并准备完整的工程依赖，才能编译整个切片程序。新增智能接口没有增加第三方二进制依赖；独立示例用于验证该静态库的消费方式；整工程另已完成本机 Release x64 构建验证。本次包仍仅适用于 Windows x64，其他平台需重新编译配套库。

`libharu` 是切片工程既有的装配指南 PDF 功能依赖，来自提交 `9368476e21`（2026-11-04）。新增配色库没有引用或链接它；独立配色示例也不需要它。以下步骤仅适用于启用了 PDF 功能、且缺少其依赖的整工程构建，不是接入智能配色的前置步骤。

`MSB8066` 是自定义构建步骤失败的汇总信息，应向上查看最早的 CMake 错误。本次 `ZERO_CHECK` 的首错是缺少 `libharu`：当前开启 `ENABLE_ASSEMBLY_GUIDE_PDF=ON`，`src/slic3r/CMakeLists.txt` 第 1085 行会在缺少 PDF 依赖时终止配置。旧的依赖构建缓存还没有 `dep_libharu` 目标，需要先重新配置依赖工程。

在工程根目录执行以下标准依赖目标命令。这里复用现有 `deps/build_Release`、`build_Release` 中的 VS 2022 x64 缓存及已有选项，不更换生成器：

```bat
cd /d F:\C3DProject_ImageMap\C3DSlicer

cmake -S deps -B deps/build_Release ^
  "-DDESTDIR=F:/C3DProject_ImageMap/C3DSlicer/dep_Release"
cmake --build deps/build_Release --config Release --target dep_libharu

cmake -S . -B build_Release -DSLIC3R_MSVC_COMPILE_JOBS=4
cmake --build build_Release --config Release --target CrealityPrint_app_gui --parallel 2
```

换到其他工程路径时替换 `DESTDIR` 的绝对路径。`deps/CMakeLists.txt` 会在普通 Windows 构建中给 `DESTDIR` 追加 `/usr/local`，因此这里应传 `<工程根>/dep_Release`，不要再次传入其 `usr/local` 子目录。`dep_libharu` 从仓库 `deps/libharu/libharu` 源码构建并安装，主工程需要找到：

- `dep_Release/usr/local/include/hpdf/hpdf.h` 及同目录头文件。
- `dep_Release/usr/local/lib/hpdf.lib`。
- 主工程缓存的 `CMAKE_PREFIX_PATH` 指向 `<工程根>/dep_Release/usr/local`。

首次准备开发机时，仍需按工程原有构建流程准备其余全部依赖，不能只构建 `dep_libharu` 就视为环境已齐全。当前已安装缺失的 libharu，主工程 CMake 配置与生成成功；本机 Release x64 的 `ALL_BUILD` 已构建通过。

## 整工程其他编译问题

`RGB2HSV` 链接缺失来自既有 `FlushVolCalc` 核心代码调用 GUI 中的函数实现，导致 `data_directory_migrate` 无法解析该符号。现将原函数体移到 `ColorSpaceConvert.hpp` 中作为 `inline` 实现，保留原算法，并删除 assembly 测试中的替身实现；没有为核心目标新增 GUI 链接依赖。

admesh 的 `normals` / `util` 源文件与 Git HEAD 内容一致，差异仅为 CRLF 换行；OpenSSL 的 `engineerr.h` 与 deps 构建源码的 SHA256 一致。原样 admesh Rebuild 及包含该 OpenSSL 头文件的语法编译检查均已通过。相关读取错误目前未复现，具体环境根因仍未确定，不能据此认定已永久解决。

此前（2026-11-10）本机 VS 2022 x64 Release 验证：`ALL_BUILD` 通过，随后独立 `data_directory_migrate` 目标也通过，退出码均为 0；该次构建没有出现上述读取错误或 `RGB2HSV` 未解析符号。构建仍有既有警告，未进行 GUI 运行及业务流程验证。迁移工具不包含在默认 `ALL_BUILD` 中，可分别执行：

```bat
cmake --build build_Release --config Release --target ALL_BUILD --parallel 2
cmake --build build_Release --config Release --target data_directory_migrate --parallel 2
```

本轮进一步核对：OSS 的 `AbortBucketWormRequest.h` 与 deps 构建源码字节一致；`VideoOssUploader` 已使用与 VS 一致的 `HostX64/x64` 工具链完成单文件编译，0 errors、0 warnings。该验证未重现 `C1084`，其具体根因仍未证实。命令行和 VS 应统一使用 x64 宿主编译器及 x64 目标工具链，PCH 不应跨不同宿主工具链的缓存混用。

CMake 新增 `SLIC3R_MSVC_COMPILE_JOBS`，默认值为 4；已生成的 VS 项目包含 `ProcessorNumber=4`。 已通过 VS 的 VCProjectEngine 读取当前加载的 `libslic3r_gui / Release|x64`，确认 `ProcessorNumber=4`、`MultiProcessorCompilation=true`，无需为此重新打开解决方案。此值限制每个项目内的 MSVC 编译并行数，保留现有 MSVC 开关行为。项目级并行会与每项目的 `/MP` 并行叠加，建议同时把整工程构建限制为 `--parallel 2`：

```bat
cmake -S . -B build_Release -DSLIC3R_MSVC_COMPILE_JOBS=4
cmake --build build_Release --config Release --target ALL_BUILD --parallel 2
cmake --build build_Release --config Release --target data_directory_migrate --parallel 2
```

本轮还精确针对切片解决方案执行了一次 `Project.RescanSolution`；35 秒后读取到 VS 状态“就绪”、DTE 错误列表 0 条。这是当时的 IntelliSense 状态，不是 E2998 或 PCH 问题永久消失的保证。

最新验证结果（2026-11-10）：使用 `HostX64/x64`、每项目 `/MP4`、项目级 `--parallel 2` 完成 `ALL_BUILD` 和独立 `data_directory_migrate` 构建，退出码均为 0；本轮未出现 `C1084`、`C1853` 或其他编译错误。主程序 EXE、切片 DLL 和迁移工具已重新生成，仍有既有警告，未进行 GUI 业务联调。该结果验证本轮构建通过，不构成随机文件读取错误的根因已经证实或永久消失的保证。

排查依据：[微软 C1084 说明](https://learn.microsoft.com/en-us/cpp/error-messages/compiler-errors-1/fatal-error-c1084?view=msvc-170) 将此错误归于编译器文件读取系统调用失败；[微软 /MP 说明](https://learn.microsoft.com/en-us/cpp/build/reference/mp-build-with-multiple-processes?view=msvc-170) 解释了项目级并发与编译器并发的叠加关系。并发限制用于降低编译压力，不等同于认定原始故障由资源不足造成。
