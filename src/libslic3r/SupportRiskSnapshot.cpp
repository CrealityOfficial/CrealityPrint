#include "SupportRiskAnalysis.hpp"
#include "Print.hpp"
#include "Layer.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include <cmath>
#include <set>

namespace Slic3r::SupportRisk {
namespace {
void collect(const ExtrusionEntity& entity, LayerInput& layer)
{
    if (const auto* c = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        for (const auto* child : c->entities)
            if (child)
                collect(*child, layer);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        for (const auto& p : loop->paths)
            collect(p, layer);
    } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        for (const auto& p : multi->paths)
            collect(p, layer);
    } else if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        if (dynamic_cast<const ExtrusionPathSloped*>(path)) {
            layer.unsupported = true;
            return;
        }
        if (path->mm3_per_mm <= 0. || path->polyline.points.size() < 2)
            return;
        if (!std::isfinite(path->mm3_per_mm) || path->width <= 0. || path->height <= 0.) {
            layer.unsupported = true;
            return;
        }
        layer.paths.push_back({path->polyline, path->mm3_per_mm, path->width, path->height});
    } else
        layer.unsupported = true;
}
} // namespace
Input snapshot(const PrintObject& object, const std::function<void()>& cancel)
{
    Input input;
    // Match the gaps used to generate support, including layer-height rounding.
    const auto& slicing     = object.slicing_parameters();
    input.top_gap_mm        = slicing.gap_support_object;
    input.bottom_gap_mm     = slicing.gap_object_support;
    input.base_influence_mm = object.config().tree_support_brim_width.value;
    input.support_on_build_plate_only = object.config().support_on_build_plate_only.value;
    if (object.has_raft())
        input.unsupported_reason = "RaftUnsupported";
    else if (input.base_influence_mm < 0.)
        input.unsupported_reason = "InvalidBaseInfluence";
    const auto& density = object.print()->config().filament_density.values;
    // Unused palette entries must not make a single-material object unsupported.
    std::set<int> used;
    for (const Layer* layer : object.layers())
        for (const auto* r : layer->regions()) {
            if (!r->perimeters.empty())
                used.insert(r->region().config().wall_filament.value);
            if (!r->fills.empty()) {
                used.insert(r->region().config().sparse_infill_filament.value);
                used.insert(r->region().config().solid_infill_filament.value);
            }
        }
    if (object.config().support_filament.value > 0)
        used.insert(object.config().support_filament.value);
    if (object.config().support_interface_filament.value > 0)
        used.insert(object.config().support_interface_filament.value);
    std::optional<double> reference_density;
    for (int id : used) {
        if (id <= 0 || size_t(id) > density.size()) {
            input.unsupported_reason = "UnsupportedMaterialMix";
            break;
        }
        double d = density[size_t(id) - 1];
        if (!reference_density)
            reference_density = d;
        else if (std::abs(d - *reference_density) > 1e-6) {
            input.unsupported_reason = "UnsupportedMaterialMix";
            break;
        }
    }
    if (!input.unsupported_reason.empty())
        return input;
    for (const Layer* layer : object.layers()) {
        cancel();
        LayerInput l;
        l.print_z = layer->print_z;
        l.height  = layer->height;
        for (const auto* region : layer->regions()) {
            collect(region->perimeters, l);
            collect(region->fills, l);
        }
        input.model.push_back(std::move(l));
    }
    for (const SupportLayer* layer : object.support_layers()) {
        cancel();
        LayerInput l;
        l.print_z = layer->print_z;
        l.height  = layer->height;
        collect(layer->support_fills, l);
        input.support.push_back(std::move(l));
    }
    return input;
}
} // namespace Slic3r::SupportRisk

namespace Slic3r {
void PrintObject::analyze_support_risk()
{
    if (!m_config.enable_island_detection.value) {
        m_support_risk_analysis.reset();
        m_independent_island_analysis.reset();
        return;
    }
    this->throw_if_canceled();
    if (m_shared_object && m_shared_object->m_support_risk_analysis) {
        m_support_risk_analysis = m_shared_object->m_support_risk_analysis;
        return;
    }
    // Always rebuild at this common dependency barrier. This intentionally avoids
    // stale results when only infill/material changed while support stayed done.
    m_support_risk_analysis.reset();
    if (!m_independent_island_analysis)
        return;
    auto cancel = [this] { this->throw_if_canceled(); };
    auto input  = SupportRisk::snapshot(*this, cancel);
    auto result = std::make_shared<SupportRisk::Analysis>(SupportRisk::analyze(*m_independent_island_analysis, input, {}, cancel));
    cancel();
    m_support_risk_analysis = std::move(result);
}
} // namespace Slic3r
