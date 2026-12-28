#include "cr_km_recipe.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {
using CatalogOwner = std::unique_ptr<CRMaterialCatalog, decltype(&cr_close_free_material_catalog)>;
std::string hex(C3dkmSrgb rgb) {
    char output[8]{};
    c3dkm_rgb_to_hex(rgb, output);
    return output;
}
const CRCatalogMaterialInfo* material_info(const std::vector<CRCatalogMaterialInfo>& infos,uint64_t id) {
    const auto found=std::find_if(infos.begin(),infos.end(),[id](const auto& item){return item.id==id;});
    return found==infos.end()?nullptr:&*found;
}
void print_match(const char* label,const CRMatchResult& result,const std::vector<CRCatalogMaterialInfo>& infos) {
    std::printf("\n%s: mean Delta E2000=%.6f, maximum=%.6f\n",label,result.weighted_mean_delta_e2000,result.max_delta_e2000);
    std::printf("Selected materials:");
    for(unsigned i=0;i<result.selected_material_count;++i){
        const auto* info=material_info(infos,result.selected_material_ids[i]);
        std::printf(" %s[%llu]",info?info->color_name:"?",static_cast<unsigned long long>(result.selected_material_ids[i]));
    }
    std::puts("");
    for(unsigned i=0;i<result.color_count;++i){
        const auto& color=result.colors[i];
        std::printf("  target %llu -> %s, Delta E2000=%.6f, %s; recipe:",
            static_cast<unsigned long long>(color.target_id),hex(color.predicted_rgb).c_str(),color.delta_e2000,
            color.mix_model==CR_MATCH_MODEL_SPECTRUM?"spectrum":"polynomial");
        for(unsigned j=0;j<color.component_count;++j){const auto& component=color.components[j];
            const auto* info=material_info(infos,component.material_id);
            std::printf(" %s=%d%%",info?info->color_name:"?",component.weight);
        }
        std::puts("");
    }
}
int run(const std::vector<std::string>& arguments) {
    if(arguments.size()<2){
        std::fprintf(stderr,"Usage: catalog_color_match <resources-root> [library-id]\n"
            "  Reads <resources-root>/filament_mixing/base_color_spectra.json\n"
            "  library-id defaults to hyper_pla (for example: polymaker).\n");
        return 1;
    }
    const std::string library_id=arguments.size()>2?arguments[2]:"hyper_pla";
    cr_close_set_resources_dir(arguments[1].c_str());
    CRMaterialCatalog* loaded=nullptr;
    int status=cr_close_open_material_catalog(nullptr,&loaded);
    if(status!=CR_MATCH_OK){std::fprintf(stderr,"Cannot load shared material catalog (status=%d).\n",status);return 1;}
    CatalogOwner catalog(loaded,&cr_close_free_material_catalog);
    unsigned count=0;
    status=cr_close_get_catalog_libraries(catalog.get(),nullptr,0,&count);
    if(status!=CR_MATCH_BUFFER_TOO_SMALL || count==0){std::fprintf(stderr,"Cannot query library count (status=%d).\n",status);return 1;}
    std::vector<CRCatalogLibraryInfo> libraries(count);
    status=cr_close_get_catalog_libraries(catalog.get(),libraries.data(),count,&count);
    if(status!=CR_MATCH_OK){std::fprintf(stderr,"Cannot enumerate material libraries (status=%d).\n",status);return 1;}
    std::puts("Available material libraries:");
    for(const auto& library:libraries)std::printf("  %s (%u materials)\n",library.library_id,library.material_count);

    // A library identifies one independent material collection. It is not the
    // material name or material_family: both libraries may contain PLA.
    status=cr_close_get_library_materials(catalog.get(),library_id.c_str(),nullptr,0,&count);
    if(status!=CR_MATCH_BUFFER_TOO_SMALL || count==0){
        std::fprintf(stderr,"Cannot select library '%s' (status=%d).\n",library_id.c_str(),status);return 1;
    }
    std::vector<CRCatalogMaterialInfo> infos(count);
    status=cr_close_get_library_materials(catalog.get(),library_id.c_str(),infos.data(),count,&count);
    if(status!=CR_MATCH_OK){std::fprintf(stderr,"Cannot enumerate selected library (status=%d).\n",status);return 1;}
    // Metadata is queried only for listing and sample targets. SMART can use
    // the selected library directly; the host does not assemble its candidates.
    std::printf("Selected library '%s': %zu materials.\n",library_id.c_str(),infos.size());
    for(const auto& info:infos){
        std::printf("  %llu %s / %s: %s, %s, sku=%s\n",static_cast<unsigned long long>(info.id),
            info.material,info.color_name,hex(info.rgb).c_str(),info.has_spectrum?"measured spectrum":"RGB only",info.sku);
    }

    // Sample targets come from the loaded catalog, not hard-coded RGB/spectrum
    // fixtures. Replace this target array with 3MF color/area data in the host.
    std::vector<CRMatchTarget> targets;
    for(unsigned i=0;i<std::min<size_t>(infos.size(),3);++i)
        targets.push_back({1000+i,infos[i].rgb,static_cast<double>(i+1)});
    CRLibraryMatchRequest request{};
    request.struct_size=sizeof(request);request.catalog=catalog.get();
    request.library_id=library_id.c_str(); // null material_ids + zero count: automatic candidates
    request.targets=targets.data();request.target_count=static_cast<unsigned>(targets.size());
    request.mode=CR_MATCH_MODE_SMART;
    request.max_materials=std::min<unsigned>(CR_MATCH_MAX_PALETTE,static_cast<unsigned>(infos.size()));
    std::vector<CRMatchColorResult> colors(targets.size());CRMatchResult match{};
    match.colors=colors.data();match.colors_capacity=static_cast<unsigned>(colors.size());
    status=cr_close_match_library_palette(&request,&match);
    if(status!=CR_MATCH_OK){
        std::fprintf(stderr,"SMART matching failed (status=%d).\n",status);
        if(status==CR_MATCH_LIMIT_EXCEEDED)std::fprintf(stderr,"For libraries with more than %d materials, supply a candidate subset in the host.\n",CR_MATCH_MAX_MATERIALS);
        return 1;
    }
    print_match("SMART",match,infos);

    // Reuse SMART's selected IDs as a fixed palette. FIXED may use a subset of
    // those IDs in any individual recipe, but returns the full allowed set.
    std::vector<uint64_t> fixed(match.selected_material_ids,
        match.selected_material_ids+match.selected_material_count);
    request.mode=CR_MATCH_MODE_FIXED;request.material_ids=fixed.data();
    request.material_count=static_cast<unsigned>(fixed.size());
    status=cr_close_match_library_palette(&request,&match);
    if(status!=CR_MATCH_OK){std::fprintf(stderr,"FIXED matching failed (status=%d).\n",status);return 1;}
    print_match("FIXED",match,infos);

    std::vector<CRMatchRecipe> recipes(targets.size());
    for(unsigned i=0;i<recipes.size();++i){
        auto& recipe=recipes[i];recipe.id=colors[i].target_id;recipe.has_target=1;recipe.target_rgb=targets[i].rgb;
        recipe.component_count=colors[i].component_count;
        std::copy(colors[i].components,colors[i].components+colors[i].component_count,recipe.components);
    }
    // The host may edit recipes[i].components[j].weight before this call to
    // refresh its preview without running material selection again.
    CRLibraryPredictRequest prediction_request{};
    prediction_request.struct_size=sizeof(prediction_request);prediction_request.catalog=catalog.get();
    prediction_request.library_id=library_id.c_str(); // no separate prediction working set
    prediction_request.recipes=recipes.data();prediction_request.recipe_count=static_cast<unsigned>(recipes.size());
    std::vector<CRRecipePrediction> predictions(recipes.size());CRPredictResult result{};
    result.predictions=predictions.data();result.predictions_capacity=static_cast<unsigned>(predictions.size());
    status=cr_close_evaluate_library_recipes(&prediction_request,&result);
    if(status!=CR_MATCH_OK){std::fprintf(stderr,"Prediction batch failed (status=%d).\n",status);return 1;}
    std::puts("\nRecipe preview:");
    bool failed=false;
    for(const auto& item:predictions){
        if(item.status!=CR_MATCH_OK){failed=true;std::printf("  recipe %llu failed (status=%d)\n",static_cast<unsigned long long>(item.recipe_id),item.status);continue;}
        std::printf("  recipe %llu -> %s, Delta E2000=%.6f\n",static_cast<unsigned long long>(item.recipe_id),hex(item.predicted_rgb).c_str(),item.delta_e2000);
    }
    // All strings in libraries and infos are borrowed from catalog. Do not free them.
    // CatalogOwner releases the snapshot only after the calls and readers end.
    return failed?1:0;
}
} // namespace

#ifdef _WIN32
int wmain(int argc,wchar_t** argv) {
    std::vector<std::string> arguments;
    for(int i=0;i<argc;++i)arguments.push_back(std::filesystem::path(argv[i]).u8string());
    return run(arguments);
}
#else
int main(int argc,char** argv) {
    return run(std::vector<std::string>(argv,argv+argc));
}
#endif
