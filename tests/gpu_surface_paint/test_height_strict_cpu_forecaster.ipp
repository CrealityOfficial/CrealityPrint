// Future CPU controls. OUT-only: not compiled, run, or hooked into main.
// The caller must supply one fresh owned directory and the separately frozen
// rectangular-bed/clip premise. There is no default temporary directory.
#include "height_strict_cpu_forecaster.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Preset.hpp"
#include <filesystem>
#include <set>

namespace strict_height_forecaster_test_detail {
using namespace Slic3r;
using namespace Slic3r::GUI;

inline Model seed_model(StrictHeightTemplate kind)
{
    Model model;
    auto* object = model.add_object();
    object->name = kind == StrictHeightTemplate::A ? "strict-A-K4" : "strict-B-K4";
    auto* volume = object->add_volume(make_strict_height_k4_mesh(kind),ModelVolumeType::MODEL_PART,true,false);
    volume->name = object->name;
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    object->add_instance(); // identity instance; actual volume-centering translation remains
    if (kind == StrictHeightTemplate::A) {
        for (int facet = 0; facet < 16; ++facet)
            volume->mmu_segmentation_facets.set_triangle_from_string(facet, "4");
        volume->mmu_segmentation_facets.shrink_to_fit();
    }
    return model;
}

struct Loaded {
    Model model;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    ~Loaded() { for (auto* p : plates) delete p; for (auto* p : presets) delete p; }
};

inline void writer_then_loader(const std::filesystem::path& file,
    StrictHeightTemplate kind, const DynamicPrintConfig& frozen_seed_config, Loaded& loaded)
{
    require(!std::filesystem::exists(file), "forecaster seed output must be fresh");
    auto model = seed_model(kind);
    auto config = frozen_seed_config;
    std::set<std::pair<int,int>> objects{{0,0}};
    PlateData plate(0, objects, false);
    const std::string filename = file.string();
    StoreParams save;
    save.path = filename.c_str(); save.model = &model; save.config = &config;
    save.plate_data_list = {&plate}; save.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    require(store_bbs_3mf(save), "forecaster K4 must use the real ZIP3MF writer");
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    bool native = false; Semver version;
    require(load_bbs_3mf(filename.c_str(), &loaded.config, &substitutions, &loaded.model,
        &loaded.plates, &loaded.presets, &native, &version, nullptr,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence),
        "forecaster K4 must use the real complete ZIP3MF loader");
    auto expected_keys=frozen_seed_config.keys(), actual_keys=loaded.config.keys();
    std::sort(expected_keys.begin(),expected_keys.end()); std::sort(actual_keys.begin(),actual_keys.end());
    require(expected_keys==actual_keys,"real K4 reload changed the complete configuration inventory");
    for(const auto& key:expected_keys) {
        const auto* expected=frozen_seed_config.option(key); const auto* actual=loaded.config.option(key);
        require(expected && actual && expected->type()==actual->type() && expected->serialize()==actual->serialize(),
            "real K4 reload changed a frozen typed configuration option");
    }
}

inline bool cancelled(void*) noexcept { return true; }
} // namespace strict_height_forecaster_test_detail

// Future explicit CPU entry: this creates only K4 seeds, never final strict
// assets or K. A failure at this fixed pixel stops; the test must not tune it.
static void check_strict_height_cpu_forecaster(
    const std::filesystem::path& fresh_owned_directory,
    const Slic3r::GUI::StrictHeightFrozenContext& context,
    const Slic3r::DynamicPrintConfig& frozen_seed_config,
    void (*observe)(const Slic3r::GUI::StrictHeightForecastPair&,void*) = nullptr,
    void* observe_context = nullptr)
{
    using namespace Slic3r;
    using namespace Slic3r::GUI;
    using namespace strict_height_forecaster_test_detail;
    require(!std::filesystem::exists(fresh_owned_directory), "fresh owned K4 test directory required");
    require(std::filesystem::create_directory(fresh_owned_directory), "create owned K4 directory");
    Loaded a, b;
    writer_then_loader(fresh_owned_directory / "A-K4.3mf", StrictHeightTemplate::A, frozen_seed_config, a);
    writer_then_loader(fresh_owned_directory / "B-K4.3mf", StrictHeightTemplate::B, frozen_seed_config, b);
    const auto precision = surface_paint_default_precision_contract(); // actual function result
    {
        // Result/tokens must retire within this same active allocator scope.
        SurfacePaintHostMemoryScope scope(kGpuPaintEntryTaskCap);
        {
        const auto result = forecast_strict_height_k4_pair(a.model, b.model, context, precision);
        require(result.status == StrictHeightForecastStatus::ConditionalComplete,
            result.reason); // may legitimately RED if the one fixed pixel misses
        require(result.signature_cell_visits <= 2'000'000u && result.cases[0].project_calls == 1u &&
            result.cases[1].project_calls == 1u && result.cases[0].signature_count == 2u &&
            result.cases[1].signature_count == 2u, "one project per template, four unique signature visits");
        require(result.cases[0].baseline.snapshot().default_state == SurfacePaintState::Unpainted &&
            result.cases[0].baseline.snapshot().nodes.size() == 16u &&
            result.cases[1].baseline.snapshot().default_state == SurfacePaintState::Unpainted &&
            result.cases[1].baseline.snapshot().nodes.empty(), "A explicit1/default0 and B empty0");
        require(!result.accepted_input_verified && !result.production_work_soundness_verified &&
            !result.strict_scale_qualified && !result.I1_verified && !result.N1_verified,
            "forecaster cannot mint future GPU authority or acceptance");
        if (observe) observe(result,observe_context);
        }
        require(scope.valid && scope.used_bytes == 0u, "forecaster outputs retire in their acquiring scope");
    }
    {
        SurfacePaintHostMemoryScope scope(kGpuPaintEntryTaskCap);
        auto absent = context; absent.rectangular_bed_world.reset();
        const auto bad = forecast_strict_height_k4_pair(a.model, b.model, absent, precision);
        require(bad.status == StrictHeightForecastStatus::Unknown && bad.signature_cell_visits == 0u,
            "missing frozen context must stop before project and oracle");
        const auto stopped = forecast_strict_height_k4_pair(a.model, b.model, context, precision, cancelled);
        require(stopped.status == StrictHeightForecastStatus::Unknown && stopped.signature_cell_visits == 0u,
            "cancellation must not yield qualification credit");
        Model foreign(a.model);
        foreign.objects[0]->instances[0]->set_offset(Vec3d(.5,0.,0.));
        const auto moved = forecast_strict_height_k4_pair(foreign, b.model, context, precision);
        require(moved.status == StrictHeightForecastStatus::Unknown && moved.signature_cell_visits == 0u,
            "foreign source LT must be rejected before project or oracle");
    }
}
