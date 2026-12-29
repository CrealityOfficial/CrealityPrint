// [FORMATTED BY CLANG-FORMAT 2026-05-19 19:45:11]
///|/ Copyright (c) Prusa Research 2023 Vojtěch Bubník @bubnikv, Pavel Mikuš @Godrak
///|/
///|/ PrusaSlicer is released under the terms of the AGPLv3 or higher
///|/
#include "../AABBTreeLines.hpp"
#include "../KDTreeIndirect.hpp"
#include "../ClipperUtils.hpp"
// #include "../ClipperZUtils.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Layer.hpp"
#include "../FDM/FlushReceiver/Program.hpp"
#include "../Print.hpp"
#include "../Fill/FillBase.hpp"
#include "../MutablePolygon.hpp"
#include "../Geometry.hpp"
#include "../Point.hpp"
#include "clipper/clipper_z.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <deque>
#include <limits>
#include <mutex>
#include <numeric>
#include <boost/container/static_vector.hpp>
#include <boost/log/trivial.hpp>

#include <tbb/parallel_for.h>

#include <fstream>
#include <iomanip>
#include <sstream>
#include <boost/filesystem.hpp>
#include "../Utils.hpp"

#include "SupportCommon.hpp"
#include "SupportLayer.hpp"
#include "SupportParameters.hpp"

// #define SLIC3R_DEBUG

// Make assert active if SLIC3R_DEBUG
#ifdef SLIC3R_DEBUG
#define DEBUG
#define _DEBUG
#undef NDEBUG
#include "../SVG.hpp"
#endif

#include <cassert>

namespace Slic3r {

// how much we extend support around the actual contact area
// FIXME this should be dependent on the nozzle diameter!
#define SUPPORT_MATERIAL_MARGIN 1.5

// #define SUPPORT_SURFACES_OFFSET_PARAMETERS ClipperLib::jtMiter, 3.
// #define SUPPORT_SURFACES_OFFSET_PARAMETERS ClipperLib::jtMiter, 1.5
#define SUPPORT_SURFACES_OFFSET_PARAMETERS ClipperLib::jtSquare, 0.
static const double area_ironing_interface_supported = scale_(10); // min: 10x10=100mm^2

// Convert some of the intermediate layers into top/bottom interface layers as well as base interface layers.
std::pair<SupportGeneratorLayersPtr, SupportGeneratorLayersPtr> generate_interface_layers(
    const PrintObjectConfig&         config,
    const SupportParameters&         support_params,
    const SupportGeneratorLayersPtr& bottom_contacts,
    const SupportGeneratorLayersPtr& top_contacts,
    // Input / output, will be merged with output. Only provided for Organic supports.
    SupportGeneratorLayersPtr& top_interface_layers,
    SupportGeneratorLayersPtr& top_base_interface_layers,
    // Input, will be trimmed with the newly created interface layers.
    SupportGeneratorLayersPtr&    intermediate_layers,
    SupportGeneratorLayerStorage& layer_storage)
{
    std::pair<SupportGeneratorLayersPtr, SupportGeneratorLayersPtr> base_and_interface_layers;

    if (!intermediate_layers.empty() && support_params.has_interfaces()) {
        // For all intermediate layers, collect top contact surfaces, which are not further than support_material_interface_layers.
        BOOST_LOG_TRIVIAL(debug) << "PrintObjectSupportMaterial::generate_interface_layers() in parallel - start";
        const bool                 snug_supports         = support_params.support_style == smsSnug;
        const bool                 smooth_supports       = support_params.support_style != smsGrid;
        SupportGeneratorLayersPtr& interface_layers      = base_and_interface_layers.first;
        SupportGeneratorLayersPtr& base_interface_layers = base_and_interface_layers.second;

        interface_layers.assign(intermediate_layers.size(), nullptr);
        if (support_params.has_base_interfaces())
            base_interface_layers.assign(intermediate_layers.size(), nullptr);
        const auto smoothing_distance    = support_params.support_material_interface_flow.scaled_spacing() * 1.5;
        const auto minimum_island_radius = support_params.support_material_interface_flow.scaled_spacing() /
                                           support_params.interface_density;
        const auto closing_distance = smoothing_distance; // scaled<float>(config.support_material_closing_radius.value);
        // Insert a new layer into base_interface_layers, if intersection with base exists.
        const bool separate_floor_spacing = config.support_bottom_interface_spacing.value != config.support_interface_spacing.value;
        auto insert_layer = [&layer_storage, smooth_supports, closing_distance, smoothing_distance, separate_floor_spacing,
                             minimum_island_radius](SupportGeneratorLayer& intermediate_layer, Polygons& bottom, Polygons&& top,
                                                    SupportGeneratorLayer* top_interface_layer, const Polygons* subtract,
                                                    SupporLayerType type) -> SupportGeneratorLayer* {
            bool has_top_interface = top_interface_layer && !top_interface_layer->polygons.empty();
            assert(!bottom.empty() || !top.empty() || has_top_interface);
            const bool has_floor = separate_floor_spacing && !bottom.empty() &&
                                   (type == sltTopInterface || type == sltBottomInterface);
            const bool mixed_interface = has_floor && (!top.empty() || has_top_interface);
            Polygons floor_only;
            if (mixed_interface) {
                Polygons roof = top;
                if (has_top_interface)
                    polygons_append(roof, top_interface_layer->polygons);
                floor_only = diff(bottom, roof);
            }
            // Merge top into bottom, unite them with a safety offset.
            append(bottom, std::move(top));
            // Merge top / bottom interfaces. For snug supports, merge using closing distance and regularize (close concave corners).
            bottom = intersection(smooth_supports ? smooth_outward(closing(std::move(bottom), closing_distance + minimum_island_radius,
                                                                           closing_distance, SUPPORT_SURFACES_OFFSET_PARAMETERS),
                                                                   smoothing_distance) :
                                                    union_safety_offset(std::move(bottom)),
                                  intermediate_layer.polygons);
            if (has_top_interface) {
                // Don't trim the precomputed Organic supports top interface with base layer
                // as the precomputed top interface likely expands over multiple tree tips.
                bottom = union_(std::move(top_interface_layer->polygons), bottom);
                top_interface_layer->polygons.clear();
            }
            if (!bottom.empty()) {
                // FIXME Remove non-printable tiny islands, let them be printed using the base support.
                // bottom = opening(std::move(bottom), minimum_island_radius);
                if (!bottom.empty()) {
                    SupportGeneratorLayer& layer_new = top_interface_layer ? *top_interface_layer : layer_storage.allocate(type);
                    layer_new.polygons               = std::move(bottom);
                    layer_new.print_z                = intermediate_layer.print_z;
                    layer_new.bottom_z               = intermediate_layer.bottom_z;
                    layer_new.height                 = intermediate_layer.height;
                    layer_new.bridging               = intermediate_layer.bridging;
                    // Subtract the interface from the base regions.
                    intermediate_layer.polygons = diff(intermediate_layer.polygons, layer_new.polygons);
                    if (subtract)
                        // Trim the base interface layer with the interface layer.
                        layer_new.polygons = diff(std::move(layer_new.polygons), *subtract);
                    if (has_floor)
                        layer_new.bottom_interface_polygons = std::make_unique<Polygons>(
                            mixed_interface ? intersection(layer_new.polygons, floor_only) : layer_new.polygons);
                    // FIXME filter layer_new.polygons islands by a minimum area?
                    //                  $interface_area = [ grep abs($_->area) >= $area_threshold, @$interface_area ];
                    return &layer_new;
                }
            }
            return nullptr;
        };
        const bool istree = is_tree(config.support_type);
        tbb::parallel_for(tbb::blocked_range<int>(0, int(intermediate_layers.size())), [&bottom_contacts, &top_contacts,
                                                                                        &top_interface_layers, &top_base_interface_layers,
                                                                                        &intermediate_layers, &insert_layer,
                                                                                        &support_params, snug_supports, &interface_layers,
                                                                                        &base_interface_layers, istree](
                                                                                           const tbb::blocked_range<int>& range) {
            // Gather the top / bottom contact layers intersecting with num_interface_layers resp. num_interface_layers_only intermediate layers
            // above / below this intermediate layer. Index of the first top contact layer intersecting the current intermediate layer.
            auto idx_top_contact_first = -1;
            // Index of the first bottom contact layer intersecting the current intermediate layer.
            auto idx_bottom_contact_first = -1;
            // Index of the first top interface layer intersecting the current intermediate layer.
            auto idx_top_interface_first = -1;
            // Index of the first top contact interface layer intersecting the current intermediate layer.
            auto idx_top_base_interface_first = -1;
            auto num_intermediate             = int(intermediate_layers.size());
            for (int idx_intermediate_layer = range.begin(); idx_intermediate_layer < range.end(); ++idx_intermediate_layer) {
                SupportGeneratorLayer& intermediate_layer = *intermediate_layers[idx_intermediate_layer];
                Polygons               polygons_top_contact_projected_interface;
                Polygons               polygons_top_contact_projected_base;
                Polygons               polygons_bottom_contact_projected_interface;
                Polygons               polygons_bottom_contact_projected_base;
                if (support_params.num_top_interface_layers > 0) {
                    if (istree) {
                        // Top Z coordinate of a slab, over which we are collecting the top / bottom contact surfaces.
                        coordf_t top_z = intermediate_layers[std::min(num_intermediate - 1,
                                                                      idx_intermediate_layer + int(support_params.num_top_interface_layers) - 1)]
                                             ->print_z;
                        coordf_t top_interface_z = std::numeric_limits<coordf_t>::max();
                        if (support_params.num_top_base_interface_layers > 0)
                            top_interface_z = support_params.num_top_interface_layers_only() == 0 ?
                                                  -std::numeric_limits<coordf_t>::max() :
                                                  intermediate_layers[std::min(num_intermediate - 1,
                                                                               idx_intermediate_layer +
                                                                                   int(support_params.num_top_interface_layers_only()) - 1)]
                                                      ->print_z;
                        idx_top_contact_first = idx_higher_or_equal(top_contacts, idx_top_contact_first,
                                                                    [&intermediate_layer](const SupportGeneratorLayer* layer) {
                                                                        return layer->print_z >= intermediate_layer.print_z;
                                                                    });
                        for (int idx_top_contact = idx_top_contact_first; idx_top_contact < int(top_contacts.size()); ++idx_top_contact) {
                            const SupportGeneratorLayer& top_contact_layer = *top_contacts[idx_top_contact];
                            if (top_contact_layer.bottom_z - EPSILON > top_z)
                                break;
                            polygons_append(top_contact_layer.bottom_z - EPSILON > top_interface_z ?
                                                polygons_top_contact_projected_base :
                                                polygons_top_contact_projected_interface,
                                            snug_supports ? *top_contact_layer.overhang_polygons : top_contact_layer.polygons);
                        }
                    } else {
                        // Normal support counts interface and transition layers by their intermediate-layer slots.
                        idx_top_contact_first = idx_higher_or_equal(top_contacts, idx_top_contact_first,
                                                                    [&intermediate_layer](const SupportGeneratorLayer* layer) {
                                                                        return layer->print_z >= intermediate_layer.print_z;
                                                                    });
                        for (int idx_top_contact = idx_top_contact_first; idx_top_contact < int(top_contacts.size()); ++idx_top_contact) {
                            const SupportGeneratorLayer& top_contact_layer = *top_contacts[idx_top_contact];
                            const bool is_top_contact = is_approx(top_contact_layer.bottom_z,
                                                                  intermediate_layers[num_intermediate - 1]->print_z);
                            if (is_top_contact) {
                                if (idx_intermediate_layer > num_intermediate - int(support_params.num_top_interface_layers))
                                    polygons_append(polygons_top_contact_projected_interface,
                                                    snug_supports ? *top_contact_layer.overhang_polygons : top_contact_layer.polygons);
                                else if (idx_intermediate_layer > num_intermediate - int(support_params.num_top_interface_layers) -
                                                                            int(support_params.num_top_base_interface_layers))
                                    polygons_append(polygons_top_contact_projected_base,
                                                    snug_supports ? *top_contact_layer.overhang_polygons : top_contact_layer.polygons);
                            } else {
                                const int interface_limit = std::min(idx_intermediate_layer +
                                                                         int(support_params.num_top_interface_layers) - 1,
                                                                     num_intermediate - 1);
                                if (top_contact_layer.print_z - EPSILON < intermediate_layers[interface_limit]->print_z)
                                    polygons_append(polygons_top_contact_projected_interface,
                                                    snug_supports ? *top_contact_layer.overhang_polygons : top_contact_layer.polygons);
                                else {
                                    const int transition_limit = std::min(idx_intermediate_layer +
                                                                              int(support_params.num_top_interface_layers) - 1 +
                                                                              int(support_params.num_top_base_interface_layers),
                                                                          num_intermediate - 1);
                                    if (top_contact_layer.print_z - EPSILON < intermediate_layers[transition_limit]->print_z)
                                        polygons_append(polygons_top_contact_projected_base,
                                                        snug_supports ? *top_contact_layer.overhang_polygons : top_contact_layer.polygons);
                                }
                            }
                        }
                    }
                }
                if (support_params.num_bottom_interface_layers > 0) {
                    // Bottom Z coordinate of a slab, over which we are collecting the top / bottom contact surfaces
                    // Organic contacts count as the first layer and may have no intermediate layer at the same Z.
                    const int additional_layers = int(support_params.num_bottom_interface_layers) - 1;
                    const coordf_t bottom_z = istree ? intermediate_layer.print_z - additional_layers * intermediate_layer.height :
                        intermediate_layers[std::max(0, idx_intermediate_layer - additional_layers)]->bottom_z;
                    coordf_t bottom_interface_z = -std::numeric_limits<coordf_t>::max();
                    if (support_params.num_bottom_base_interface_layers > 0)
                        // Some bottom base interface layers will be generated.
                        bottom_interface_z = support_params.num_bottom_interface_layers_only() == 0 ?
                                                 // Only base interface layers to generate.
                                                 std::numeric_limits<coordf_t>::max() :
                                                 intermediate_layers[std::max(0, idx_intermediate_layer -
                                                                                     int(support_params.num_bottom_interface_layers_only()))]
                                                     ->bottom_z;
                    // Move idx_bottom_contact_first up until touching bottom_z.
                    idx_bottom_contact_first = idx_higher_or_equal(bottom_contacts, idx_bottom_contact_first,
                                                                   [bottom_z](const SupportGeneratorLayer* layer) {
                                                                       return layer->print_z >= bottom_z - EPSILON;
                                                                   });
                    // Collect the top contact areas above this intermediate layer, below top_z.
                    for (int idx_bottom_contact = idx_bottom_contact_first; idx_bottom_contact < int(bottom_contacts.size());
                         ++idx_bottom_contact) {
                        const SupportGeneratorLayer& bottom_contact_layer = *bottom_contacts[idx_bottom_contact];
                        if (bottom_contact_layer.print_z - EPSILON > intermediate_layer.bottom_z)
                            break;
                        polygons_append(bottom_contact_layer.print_z - EPSILON > bottom_interface_z ?
                                            polygons_bottom_contact_projected_interface :
                                            polygons_bottom_contact_projected_base,
                                        bottom_contact_layer.polygons);
                    }
                }
                auto resolve_same_layer = [](SupportGeneratorLayersPtr& layers, int& idx, coordf_t print_z) -> SupportGeneratorLayer* {
                    if (!layers.empty()) {
                        idx = idx_higher_or_equal(layers, idx, [print_z](const SupportGeneratorLayer* layer) {
                            return layer->print_z > print_z - EPSILON;
                        });
                        if (idx < int(layers.size()) && layers[idx]->print_z < print_z + EPSILON)
                            return layers[idx];
                    }
                    return nullptr;
                };
                SupportGeneratorLayer* top_interface_layer      = resolve_same_layer(top_interface_layers, idx_top_interface_first,
                                                                                     intermediate_layer.print_z);
                SupportGeneratorLayer* top_base_interface_layer = resolve_same_layer(top_base_interface_layers,
                                                                                     idx_top_base_interface_first,
                                                                                     intermediate_layer.print_z);
                SupportGeneratorLayer* interface_layer          = nullptr;
                if (!polygons_bottom_contact_projected_interface.empty() || !polygons_top_contact_projected_interface.empty() ||
                    (top_interface_layer && !top_interface_layer->polygons.empty())) {
                    interface_layer                          = insert_layer(intermediate_layer, polygons_bottom_contact_projected_interface,
                                                                            std::move(polygons_top_contact_projected_interface), top_interface_layer, nullptr,
                                                   polygons_top_contact_projected_interface.empty() ? sltBottomInterface : sltTopInterface);
                    interface_layers[idx_intermediate_layer] = interface_layer;
                }
                if (!polygons_bottom_contact_projected_base.empty() || !polygons_top_contact_projected_base.empty() ||
                    (top_base_interface_layer && !top_base_interface_layer->polygons.empty()))
                    base_interface_layers[idx_intermediate_layer] = insert_layer(intermediate_layer, polygons_bottom_contact_projected_base,
                                                                                 std::move(polygons_top_contact_projected_base),
                                                                                 top_base_interface_layer,
                                                                                 interface_layer ? &interface_layer->polygons : nullptr,
                                                                                 sltBase);
            }
        });

        if (support_params.num_top_base_interface_layers > 1 && !istree) {
            tbb::parallel_for(tbb::blocked_range<int>(1, int(base_interface_layers.size())),
                              [&base_interface_layers, &top_contacts, &support_params,
                               &intermediate_layers](const tbb::blocked_range<int>& range) {
                for (int layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                    SupportGeneratorLayer* base_interface_layer = base_interface_layers[layer_id];
                    if (base_interface_layer == nullptr)
                        continue;

                    const size_t reference_layer_id = std::min<size_t>(
                        size_t(layer_id - 1) + support_params.num_top_interface_layers,
                        intermediate_layers.size() - 1);
                    for (const SupportGeneratorLayer* contact : top_contacts) {
                        if (is_approx(contact->bottom_z, intermediate_layers[reference_layer_id]->print_z, 0.01) &&
                            overlaps(base_interface_layer->polygons, contact->polygons)) {
                            base_interface_layer->up = true;
                            break;
                        }
                    }
                }
            });
        }

        // Compress contact_out, remove the nullptr items.
        // The parallel_for above may not have merged all the interface and base_interface layers
        // generated by the Organic supports code, do it here.
        auto merge_remove_empty = [](SupportGeneratorLayersPtr& in1, SupportGeneratorLayersPtr& in2) {
            auto remove_empty = [](SupportGeneratorLayersPtr& vec) {
                vec.erase(std::remove_if(vec.begin(), vec.end(),
                                         [](const SupportGeneratorLayer* ptr) { return ptr == nullptr || ptr->polygons.empty(); }),
                          vec.end());
            };
            remove_empty(in1);
            remove_empty(in2);
            if (in2.empty())
                return std::move(in1);
            else if (in1.empty())
                return std::move(in2);
            else {
                SupportGeneratorLayersPtr out(in1.size() + in2.size(), nullptr);
                std::merge(in1.begin(), in1.end(), in2.begin(), in2.end(), out.begin(),
                           [](auto* l, auto* r) { return l->print_z < r->print_z; });
                return out;
            }
        };
        interface_layers      = merge_remove_empty(interface_layers, top_interface_layers);
        base_interface_layers = merge_remove_empty(base_interface_layers, top_base_interface_layers);
        BOOST_LOG_TRIVIAL(debug) << "PrintObjectSupportMaterial::generate_interface_layers() in parallel - end";
    }

    return base_and_interface_layers;
}

SupportGeneratorLayersPtr generate_raft_base(const PrintObject&               object,
                                             const SupportParameters&         support_params,
                                             const SlicingParameters&         slicing_params,
                                             const SupportGeneratorLayersPtr& top_contacts,
                                             const SupportGeneratorLayersPtr& interface_layers,
                                             const SupportGeneratorLayersPtr& base_interface_layers,
                                             const SupportGeneratorLayersPtr& base_layers,
                                             SupportGeneratorLayerStorage&    layer_storage,
                                             std::vector<Polygons>&           buildplate_covered)
{
    // If there is brim to be generated, calculate the trimming regions.
    Polygons brim;
    if (object.has_brim()) {
        // The object does not have a raft.
        // Calculate the area covered by the brim.
        const BrimType brim_type  = object.config().brim_type;
        const bool     brim_outer = brim_type == btOuterOnly || brim_type == btOuterAndInner;
        const bool     brim_inner = brim_type == btInnerOnly || brim_type == btOuterAndInner;
        // BBS: the pattern of raft and brim are the same, thus the brim can be serpated by support raft.
        const auto brim_object_gap = scaled<float>(object.config().brim_object_gap.value);
        // const auto     brim_object_gap = scaled<float>(object.config().brim_object_gap.value + object.config().brim_width.value);
        for (const ExPolygon& ex : object.layers().front()->lslices) {
            if (brim_outer && brim_inner)
                polygons_append(brim, offset(ex, brim_object_gap));
            else {
                if (brim_outer)
                    polygons_append(brim, offset(ex.contour, brim_object_gap, ClipperLib::jtRound, float(scale_(0.1))));
                else
                    brim.emplace_back(ex.contour);
                if (brim_inner) {
                    Polygons holes = ex.holes;
                    polygons_reverse(holes);
                    holes = shrink(holes, brim_object_gap, ClipperLib::jtRound, float(scale_(0.1)));
                    polygons_reverse(holes);
                    polygons_append(brim, std::move(holes));
                } else
                    polygons_append(brim, ex.holes);
            }
        }
        brim = union_(brim);
    }

    // How much to inflate the support columns to be stable. This also applies to the 1st layer, if no raft layers are to be printed.
    const float            inflate_factor_fine       = float(scale_((slicing_params.raft_layers() > 1) ? 0.5 : EPSILON));
    const float            inflate_factor_1st_layer  = std::max(0.f,
                                                                float(scale_(object.config().raft_first_layer_expansion)) - inflate_factor_fine);
    SupportGeneratorLayer* contacts                  = top_contacts.empty() ? nullptr : top_contacts.front();
    SupportGeneratorLayer* interfaces                = interface_layers.empty() ? nullptr : interface_layers.front();
    SupportGeneratorLayer* base_interfaces           = base_interface_layers.empty() ? nullptr : base_interface_layers.front();
    SupportGeneratorLayer* columns_base              = base_layers.empty() ? nullptr : base_layers.front();
    if (contacts != nullptr &&
        contacts->print_z > std::max(slicing_params.first_print_layer_height, slicing_params.raft_contact_top_z) + EPSILON)
        // This is not the raft contact layer.
        contacts = nullptr;
    if (interfaces != nullptr && interfaces->bottom_print_z() > slicing_params.raft_interface_top_z + EPSILON)
        // This is not the raft column base layer.
        interfaces = nullptr;
    if (base_interfaces != nullptr && base_interfaces->bottom_print_z() > slicing_params.raft_interface_top_z + EPSILON)
        // This is not the raft column base layer.
        base_interfaces = nullptr;
    if (columns_base != nullptr && columns_base->bottom_print_z() > slicing_params.raft_interface_top_z + EPSILON)
        // This is not the raft interface layer.
        columns_base = nullptr;

    Polygons interface_polygons;
    if (contacts != nullptr && !contacts->polygons.empty())
        polygons_append(interface_polygons, expand(contacts->polygons, inflate_factor_fine, SUPPORT_SURFACES_OFFSET_PARAMETERS));
    if (interfaces != nullptr && !interfaces->polygons.empty())
        polygons_append(interface_polygons, expand(interfaces->polygons, inflate_factor_fine, SUPPORT_SURFACES_OFFSET_PARAMETERS));
    if (base_interfaces != nullptr && !base_interfaces->polygons.empty())
        polygons_append(interface_polygons, expand(base_interfaces->polygons, inflate_factor_fine, SUPPORT_SURFACES_OFFSET_PARAMETERS));

    // Output vector.
    SupportGeneratorLayersPtr raft_layers;

    if (slicing_params.raft_layers() > 1) {
        Polygons base;
        Polygons columns;
        Polygons first_layer;
        if (columns_base != nullptr) {
            if (columns_base->bottom_print_z() > slicing_params.raft_interface_top_z - EPSILON) {
                // Classic supports with colums above the raft interface.
                base    = columns_base->polygons;
                columns = base;
                if (!interface_polygons.empty())
                    // Trim the 1st layer columns with the inflated interface polygons.
                    columns = diff(columns, interface_polygons);
            } else {
                // Organic supports with raft on print bed.
                assert(is_approx(columns_base->print_z, slicing_params.first_print_layer_height));
                first_layer = columns_base->polygons;
            }
        }
        if (!interface_polygons.empty()) {
            // Merge the untrimmed columns base with the expanded raft interface, to be used for the support base and interface.
            base = union_(base, interface_polygons);
        }
        // Do not add the raft contact layer, only add the raft layers below the contact layer.
        // Insert the 1st layer.
        {
            SupportGeneratorLayer& new_layer = layer_storage.allocate((slicing_params.base_raft_layers > 0) ? sltRaftBase :
                                                                                                              sltRaftInterface);
            raft_layers.push_back(&new_layer);
            new_layer.print_z  = slicing_params.first_print_layer_height;
            new_layer.height   = slicing_params.first_print_layer_height;
            new_layer.bottom_z = 0.;
            first_layer        = union_(std::move(first_layer), base);
            new_layer.polygons = inflate_factor_1st_layer > 0 ? expand(first_layer, inflate_factor_1st_layer) : first_layer;
        }
        // Insert the base layers.
        for (size_t i = 1; i < slicing_params.base_raft_layers; ++i) {
            coordf_t               print_z   = raft_layers.back()->print_z;
            SupportGeneratorLayer& new_layer = layer_storage.allocate_unguarded(SupporLayerType::sltRaftBase);
            raft_layers.push_back(&new_layer);
            new_layer.print_z  = print_z + slicing_params.base_raft_layer_height;
            new_layer.height   = slicing_params.base_raft_layer_height;
            new_layer.bottom_z = print_z;
            new_layer.polygons = base;
        }
        // Insert the interface layers.
        for (size_t i = 1; i < slicing_params.interface_raft_layers; ++i) {
            coordf_t               print_z   = raft_layers.back()->print_z;
            SupportGeneratorLayer& new_layer = layer_storage.allocate_unguarded(SupporLayerType::sltRaftInterface);
            raft_layers.push_back(&new_layer);
            new_layer.print_z  = print_z + slicing_params.interface_raft_layer_height;
            new_layer.height   = slicing_params.interface_raft_layer_height;
            new_layer.bottom_z = print_z;
            new_layer.polygons = interface_polygons;
            // FIXME misusing contact_polygons for support columns.
            new_layer.contact_polygons = std::make_unique<Polygons>(columns);
        }
    } else {
        if (columns_base != nullptr) {
            // Expand the bases of the support columns in the 1st layer.
            Polygons& raft = columns_base->polygons;
            Polygons  trimming;
            // BBS: if first layer of support is intersected with object island, it must have the same function as brim unless in nobrim
            // mode. brim_object_gap is changed to 0 by default, it's no longer appropriate to use it to determine the gap of first layer
            // support. if (object.has_brim())
            //    trimming = offset(object.layers().front()->lslices, (float)scale_(object.config().brim_object_gap.value),
            //    SUPPORT_SURFACES_OFFSET_PARAMETERS);
            // else
            trimming = offset(object.layers().front()->lslices, (float) scale_(support_params.gap_xy_first_layer),
                              SUPPORT_SURFACES_OFFSET_PARAMETERS);
            // todo : The support is out of the platform issue
            // if (!buildplate_covered.empty())
            //{
            //     append(trimming, buildplate_covered[0]);
            //     buildplate_covered.clear();
            // }
            if (inflate_factor_1st_layer > SCALED_EPSILON) {
                // Inflate in multiple steps to avoid leaking of the support 1st layer through object walls.
                auto  nsteps = std::max(5, int(ceil(inflate_factor_1st_layer / support_params.first_layer_flow.scaled_width())));
                float step   = inflate_factor_1st_layer / nsteps;
                for (int i = 0; i < nsteps; ++i)
                    raft = diff(expand(raft, step), trimming);
            } else
                raft = diff(raft, trimming);
            if (!interface_polygons.empty())
                columns_base->polygons = diff(columns_base->polygons, interface_polygons);
        }
        if (!brim.empty()) {
            if (columns_base)
                columns_base->polygons = diff(columns_base->polygons, brim);
            if (contacts)
                contacts->polygons = diff(contacts->polygons, brim);
            if (interfaces)
                interfaces->polygons = diff(interfaces->polygons, brim);
            if (base_interfaces)
                base_interfaces->polygons = diff(base_interfaces->polygons, brim);
        }
    }

    /* if (object.print()) {
         Polygons bed_shape_polygons;
         const auto& pa = object.print()->config().printable_area.values;
         if (!pa.empty()) {
             BoundingBoxf bboxf(pa);
             Polygon bed_poly;
             bed_poly.points.emplace_back(scale_(bboxf.min.x()), scale_(bboxf.min.y()));
             bed_poly.points.emplace_back(scale_(bboxf.max.x()), scale_(bboxf.min.y()));
             bed_poly.points.emplace_back(scale_(bboxf.max.x()), scale_(bboxf.max.y()));
             bed_poly.points.emplace_back(scale_(bboxf.min.x()), scale_(bboxf.max.y()));

             if (!object.instances().empty()) {
                 Point shift = object.instances().front().shift;
                 bed_poly.translate(-shift.x(), -shift.y());
             }
             bed_shape_polygons.push_back(std::move(bed_poly));

             if (slicing_params.raft_layers() > 1) {
                 if (!raft_layers.empty()) {
                     SupportGeneratorLayer* first_raft_layer = raft_layers.front();
                     if (first_raft_layer && !first_raft_layer->polygons.empty()) {
                         first_raft_layer->polygons = intersection(first_raft_layer->polygons, bed_shape_polygons);
                     }
                 }
             }
             else {
                 if (columns_base != nullptr && !columns_base->polygons.empty()) {
                     columns_base->polygons = intersection(columns_base->polygons, bed_shape_polygons);
                 }
             }
         }
     }*/

    return raft_layers;
}

static inline void fill_expolygon_generate_paths(ExtrusionEntitiesPtr& dst,
                                                 ExPolygon&&           expolygon,
                                                 Fill*                 filler,
                                                 const FillParams&     fill_params,
                                                 float                 density,
                                                 ExtrusionRole         role,
                                                 const Flow&           flow)
{
    Surface   surface(stInternal, std::move(expolygon));
    Polylines polylines;
    try {
        assert(!fill_params.use_arachne);
        polylines = filler->fill_surface(&surface, fill_params);
    } catch (InfillFailedException&) {}
    extrusion_entities_append_paths(dst, std::move(polylines), role, flow.mm3_per_mm(), flow.width(), flow.height());
}

static inline void fill_expolygons_generate_paths(ExtrusionEntitiesPtr& dst,
                                                  ExPolygons&&          expolygons,
                                                  Fill*                 filler,
                                                  const FillParams&     fill_params,
                                                  float                 density,
                                                  ExtrusionRole         role,
                                                  const Flow&           flow)
{
    for (ExPolygon& expoly : expolygons)
        fill_expolygon_generate_paths(dst, std::move(expoly), filler, fill_params, density, role, flow);
}

static inline void fill_expolygons_generate_paths(ExtrusionEntitiesPtr&                  dst,
                                                  ExPolygons&&                           expolygons,
                                                  Fill*                                  filler,
                                                  float                                  density,
                                                  ExtrusionRole                          role,
                                                  const Flow&                            flow,
                                                  const SupportMaterialInterfacePattern& interface_pattern = smipAuto)
{
    FillParams fill_params;
    fill_params.density     = density;
    fill_params.dont_adjust = true;
    fill_params.extrusion_role = role;
    if (role == ExtrusionRole ::erSupportMaterialInterface && interface_pattern == smipMonotonicLine) {
        fill_params.monotonic = true;
        fill_params.dont_sort = false;
    }
    fill_expolygons_generate_paths(dst, std::move(expolygons), filler, fill_params, density, role, flow);
}

static inline void fill_expolygon_generate_paths_ironing(
    ExtrusionEntitiesPtr& dst, ExPolygons&& expolygons, Fill* filler, const FillParams& fill_params, ExtrusionRole role, const Flow& flow)
{
    for (ExPolygon& expolygon : expolygons) {
        Surface   surface(stInternal, std::move(expolygon));
        Polylines polylines;
        try {
            polylines = filler->fill_surface(&surface, fill_params);
        } catch (InfillFailedException&) {}

        if (!polylines.empty()) {
            ExtrusionEntityCollection* eec = nullptr;
            dst.push_back(eec = new ExtrusionEntityCollection());
            double flow_mm3_per_mm  = flow.width() * flow.height();
            float  extrusion_width  = flow.width();
            double extrusion_height = flow.height();
            eec->no_sort            = true;
            extrusion_entities_append_paths(eec->entities, std::move(polylines), erIroning, flow_mm3_per_mm, extrusion_width,
                                            float(extrusion_height));
        }
    }
}

static Polylines draw_perimeters(const ExPolygon& expoly, double clip_length, bool include_holes = true)
{
    // Draw the perimeters.
    Polylines polylines;
    const size_t num_contours = include_holes ? expoly.holes.size() + 1 : 1;
    polylines.reserve(num_contours);
    for (size_t i = 0; i < num_contours; ++i) {
        Polyline pl(i == 0 ? expoly.contour.points : expoly.holes[i - 1].points);
        pl.points.emplace_back(pl.points.front());
        if (i > 0)
            // It is a hole, reverse it.
            pl.reverse();
        // so that all contours are CCW oriented.
        pl.clip_end(clip_length);
        polylines.emplace_back(std::move(pl));
    }
    return polylines;
}

struct GeneratedOrganicIsland {
    ExPolygon section;
    OrganicSupportIsland evidence;
    bool repair_protected = false;
    // Generation-local geometry, consumed by dependency registration after bearing checks.
    ExPolygons nominal_region;
    bool nominal_region_ready = false;

    const ExPolygons& ensure_nominal_region(double line_width_mm)
    {
        if (!nominal_region_ready) {
            nominal_region = offset_ex(ExPolygons{section}, float(scale_(0.5 * line_width_mm)));
            nominal_region_ready = true;
        }
        return nominal_region;
    }
};

static void tree_supports_generate_paths_impl(ExtrusionEntitiesPtr&    dst,
                                             const Polygons&          polygons,
                                             const Flow&              flow,
                                             const SupportParameters& support_params,
                                             const ExPolygons*        anchor_bearing,
                                             double                   seam_spacing,
                                             double*                  minimum_section_area_mm2 = nullptr,
                                             std::vector<GeneratedOrganicIsland>* generated_islands = nullptr)
{
    // Offset expolygon inside, returns number of expolygons collected (0 or 1).
    // Vertices of output paths are marked with Z = source contour index of the expoly.
    // Vertices at the intersection of source contours are marked with Z = -1.
    auto shrink_expolygon_with_contour_idx = [](const Slic3r::ExPolygon& expoly, const float delta, ClipperLib::JoinType joinType,
                                                double miterLimit, ClipperLib_Z::Paths& out) -> int {
        assert(delta > 0);
        auto append_paths_with_z = [](ClipperLib::Paths& src, coord_t contour_idx, ClipperLib_Z::Paths& dst) {
            dst.reserve(next_highest_power_of_2(dst.size() + src.size()));
            for (const ClipperLib::Path& contour : src) {
                ClipperLib_Z::Path tmp;
                tmp.reserve(contour.size());
                for (const Point& p : contour)
                    tmp.emplace_back(p.x(), p.y(), contour_idx);
                dst.emplace_back(std::move(tmp));
            }
        };

        // 1) Offset the outer contour.
        ClipperLib_Z::Paths contours;
        {
            ClipperLib::ClipperOffset co;
            if (joinType == jtRound)
                co.ArcTolerance = miterLimit;
            else
                co.MiterLimit = miterLimit;
            co.ShortestEdgeLength = double(delta * 0.005);
            co.AddPath(expoly.contour.points, joinType, ClipperLib::etClosedPolygon);
            ClipperLib::Paths contours_raw;
            co.Execute(contours_raw, -delta);
            if (contours_raw.empty())
                // No need to try to offset the holes.
                return 0;
            append_paths_with_z(contours_raw, 0, contours);
        }

        if (expoly.holes.empty()) {
            // No need to subtract holes from the offsetted expolygon, we are done.
            append(out, std::move(contours));
        } else {
            // 2) Offset the holes one by one, collect the offsetted holes.
            ClipperLib_Z::Paths holes;
            {
                for (const Polygon& hole : expoly.holes) {
                    ClipperLib::ClipperOffset co;
                    if (joinType == jtRound)
                        co.ArcTolerance = miterLimit;
                    else
                        co.MiterLimit = miterLimit;
                    co.ShortestEdgeLength = double(delta * 0.005);
                    co.AddPath(hole.points, joinType, ClipperLib::etClosedPolygon);
                    ClipperLib::Paths out2;
                    // Execute reorients the contours so that the outer most contour has a positive area. Thus the output
                    // contours will be CCW oriented even though the input paths are CW oriented.
                    // Offset is applied after contour reorientation, thus the signum of the offset value is reversed.
                    co.Execute(out2, delta);
                    append_paths_with_z(out2, 1 + (&hole - expoly.holes.data()), holes);
                }
            }

            // 3) Subtract holes from the contours.
            if (holes.empty()) {
                // No hole remaining after an offset. Just copy the outer contour.
                append(out, std::move(contours));
            } else {
                // Negative offset. There is a chance, that the offsetted hole intersects the outer contour.
                // Subtract the offsetted holes from the offsetted contours.
                ClipperLib_Z::Clipper clipper;
                clipper.ZFillFunction([](const ClipperLib_Z::IntPoint& e1bot, const ClipperLib_Z::IntPoint& e1top,
                                         const ClipperLib_Z::IntPoint& e2bot, const ClipperLib_Z::IntPoint& e2top,
                                         ClipperLib_Z::IntPoint& pt) {
                    // pt.z() = std::max(std::max(e1bot.z(), e1top.z()), std::max(e2bot.z(), e2top.z()));
                    //  Just mark the intersection.
                    pt.z() = -1;
                });
                clipper.AddPaths(contours, ClipperLib_Z::ptSubject, true);
                clipper.AddPaths(holes, ClipperLib_Z::ptClip, true);
                ClipperLib_Z::Paths output;
                clipper.Execute(ClipperLib_Z::ctDifference, output, ClipperLib_Z::pftNonZero, ClipperLib_Z::pftNonZero);
                if (!output.empty()) {
                    append(out, std::move(output));
                } else {
                    // The offsetted holes have eaten up the offsetted outer contour.
                    return 0;
                }
            }
        }

        return 1;
    };

    const double spacing = flow.scaled_spacing();
    // Clip the sheath path to avoid the extruder to get exactly on the first point of the loop.
    const double        clip_length   = seam_spacing * 0.15;
    // A thicker tree section may keep its original seam phase while its
    // perimeter spacing and volume still come from the thicker Flow.
    const double        anchor_length = seam_spacing * 6.;
    constexpr bool      emit_inner_tree_walls = true;
    ClipperLib_Z::Paths anchor_candidates;
    double minimum_area = std::numeric_limits<double>::infinity();
    ExPolygons closed_regions = closing_ex(polygons, float(SCALED_EPSILON), float(SCALED_EPSILON + 0.5 * flow.scaled_width()));
    for (ExPolygon& expoly : closed_regions) {
        const auto first_root = dst.size();
        ExPolygon generated_section;
        if (generated_islands)
            generated_section = expoly;
        // Measure each generating island once, before inner walls modify expoly.
        const double section_area = minimum_section_area_mm2 ? FlushReceiver::tree_receiver_section_area_mm2(expoly) : 0.;
        std::unique_ptr<ExtrusionEntityCollection> eec;
        ExPolygons                                 regions_to_draw{expoly};
        if (emit_inner_tree_walls && support_params.tree_branch_diameter_double_wall_area_scaled > 0)
            if (double area = expoly.area(); area > support_params.tree_branch_diameter_double_wall_area_scaled) {
                BOOST_LOG_TRIVIAL(debug) << "TreeSupports: double wall area: " << area << " > "
                                         << support_params.tree_branch_diameter_double_wall_area_scaled;
                eec = std::make_unique<ExtrusionEntityCollection>();
                // Don't reorder internal / external loops of the same island, always start with the internal loop.
                eec->no_sort = true;
                // Make the tree branch stable by adding another perimeter.
                ExPolygons level2 = offset2_ex({expoly}, -1.5 * flow.scaled_width(), 0.5 * flow.scaled_width());
                if (level2.size() > 0) {
                    regions_to_draw = level2;
                    extrusion_entities_append_paths(eec->entities, draw_perimeters(expoly, clip_length, false),
                                                    ExtrusionRole::erSupportMaterial,
                                                    flow.mm3_per_mm(), flow.width(), flow.height(),
                                                    // Disable reversal of the path, always start with the anchor, always print CCW.
                                                    false);
                    expoly = level2.front();
                }
            }
        for (ExPolygon& expoly : regions_to_draw) {
            // Try to produce one more perimeter to place the seam anchor.
            // First genrate a 2nd perimeter loop as a source for anchor candidates.
            // The anchor candidate points are annotated with an index of the source contour or with -1 if on intersection.
            anchor_candidates.clear();
            shrink_expolygon_with_contour_idx(expoly, flow.scaled_width(), DefaultJoinType, 1.2, anchor_candidates);
            // Orient all contours CW.
            for (auto& path : anchor_candidates)
                if (ClipperLib_Z::Area(path) > 0)
                    std::reverse(path.begin(), path.end());

            // Draw the perimeters.
            Polylines polylines;
            polylines.reserve(1);
            for (int idx_loop = 0; idx_loop < std::min<int>(1, int(expoly.num_contours())); ++idx_loop) {
                // Open the loop with a seam.
                const Polygon& loop = expoly.contour_or_hole(idx_loop);
                Polyline       pl(loop.points);
                // Orient all contours CW, because the anchor will be added to the end of polyline while we want to start a loop with the anchor.
                if (idx_loop == 0)
                    // It is an outer contour.
                    pl.reverse();
                pl.points.emplace_back(pl.points.front());
                pl.clip_end(clip_length);
                if (pl.size() < 2)
                    continue;
                const size_t wall_size = pl.points.size();
                // Find the foot of the seam point on anchor_candidates. Only pick an anchor point that was created by offsetting the source contour.
                ClipperLib_Z::Path* closest_contour = nullptr;
                Vec2d               closest_point;
                int                 closest_point_idx = -1;
                double              closest_point_t   = 0.;
                double              d2min             = std::numeric_limits<double>::max();
                Vec2d               seam_pt           = pl.back().cast<double>();
                for (ClipperLib_Z::Path& path : anchor_candidates)
                    for (int i = 0; i < int(path.size()); ++i) {
                        int j = next_idx_modulo(i, path);
                        if (path[i].z() == idx_loop || path[j].z() == idx_loop) {
                            Vec2d pi(path[i].x(), path[i].y());
                            Vec2d pj(path[j].x(), path[j].y());
                            Vec2d v  = pj - pi;
                            Vec2d w  = seam_pt - pi;
                            auto  l2 = v.squaredNorm();
                            auto  t  = std::clamp((l2 == 0) ? 0 : v.dot(w) / l2, 0., 1.);
                            if ((path[i].z() == idx_loop || t > EPSILON) && (path[j].z() == idx_loop || t < 1. - EPSILON)) {
                                // Closest point.
                                Vec2d  fp = pi + v * t;
                                double d2 = (fp - seam_pt).squaredNorm();
                                if (d2 < d2min) {
                                    d2min             = d2;
                                    closest_contour   = &path;
                                    closest_point     = fp;
                                    closest_point_idx = i;
                                    closest_point_t   = t;
                                }
                            }
                        }
                    }
                if (anchor_length > 0. && d2min < sqr(flow.scaled_width() * 3.)) {
                    // Try to cut an anchor from the closest_contour.
                    // Both closest_contour and pl are CW oriented.
                    pl.points.emplace_back(closest_point.cast<coord_t>());
                    const ClipperLib_Z::Path& path             = *closest_contour;
                    double                    remaining_length = anchor_length - (seam_pt - closest_point).norm();
                    int                       i                = closest_point_idx;
                    int                       j                = next_idx_modulo(i, *closest_contour);
                    Vec2d                     pi(path[i].x(), path[i].y());
                    Vec2d                     pj(path[j].x(), path[j].y());
                    Vec2d                     v = pj - pi;
                    double                    l = v.norm();
                    if (remaining_length < (1. - closest_point_t) * l) {
                        // Just trim the current line.
                        pl.points.emplace_back((closest_point + v * (remaining_length / l)).cast<coord_t>());
                    } else {
                        // Take the rest of the current line, continue with the other lines.
                        pl.points.emplace_back(path[j].x(), path[j].y());
                        pi = pj;
                        for (i = j; path[i].z() == idx_loop && remaining_length > 0; i = j, pi = pj) {
                            j  = next_idx_modulo(i, path);
                            pj = Vec2d(path[j].x(), path[j].y());
                            v  = pj - pi;
                            l  = v.norm();
                            if (i == closest_point_idx) {
                                // Back at the first segment. Most likely this should not happen and we may end the anchor.
                                break;
                            }
                            if (remaining_length <= l) {
                                pl.points.emplace_back((pi + v * (remaining_length / l)).cast<coord_t>());
                                break;
                            }
                            pl.points.emplace_back(path[j].x(), path[j].y());
                            remaining_length -= l;
                        }
                    }
                }
                if (anchor_bearing && pl.points.size() > wall_size) {
                    // Keep the complete sheath and just the contiguous supported
                    // prefix of its optional interior seam anchor. Disconnected
                    // fragments would start extruding in air after reversal.
                    const Polylines anchor{Polyline(Points(pl.points.begin() + wall_size - 1, pl.points.end()))};
                    if (!diff_pl(anchor, *anchor_bearing).empty()) {
                        pl.points.resize(wall_size);
                        for (Polyline& supported : intersection_pl(anchor, *anchor_bearing)) {
                            if (supported.back() == pl.back()) supported.reverse();
                            if (supported.front() == pl.back()) {
                                pl.points.insert(pl.points.end(), supported.points.begin() + 1, supported.points.end());
                                break;
                            }
                        }
                    }
                }
                // Keep path orientation stable; when enabled, the optional anchor stays at the start.
                pl.reverse();
                polylines.emplace_back(std::move(pl));
            }

            ExtrusionEntitiesPtr& out = eec ? eec->entities : dst;
            extrusion_entities_append_paths(out, std::move(polylines), ExtrusionRole::erSupportMaterial, flow.mm3_per_mm(), flow.width(),
                                            flow.height(),
                                            // Disable reversal of the path to keep tree support wall seams deterministic.
                                            false);
        }
        if (eec) {
            std::reverse(eec->entities.begin(), eec->entities.end());
            if (!eec->entities.empty())
                dst.emplace_back(eec.release());
        }
        if (minimum_section_area_mm2 && dst.size() > first_root)
            minimum_area = std::min(minimum_area, section_area);
        if (generated_islands && dst.size() > first_root) {
            GeneratedOrganicIsland island;
            island.section = std::move(generated_section);
            island.evidence.section_area_mm2 = section_area;
            island.evidence.roots.assign(dst.begin() + first_root, dst.end());
            generated_islands->push_back(std::move(island));
        }
    }
    if (minimum_section_area_mm2)
        *minimum_section_area_mm2 = std::isfinite(minimum_area) ? minimum_area : 0.;
}

void tree_supports_generate_paths(ExtrusionEntitiesPtr& dst, const Polygons& polygons,
                                 const Flow& flow, const SupportParameters& support_params)
{
    tree_supports_generate_paths_impl(dst, polygons, flow, support_params, nullptr, flow.scaled_spacing());
}

void tree_supports_generate_paths(ExtrusionEntitiesPtr& dst, const Polygons& polygons, const Flow& flow,
                                  const SupportParameters& support_params, const ExPolygons* anchor_bearing, double seam_spacing)
{
    tree_supports_generate_paths_impl(dst, polygons, flow, support_params, anchor_bearing, seam_spacing);
}

static void append_outer_contours_for_support_plan(Polylines& dst, const Polygons& polygons)
{
    for (const ExPolygon& expoly : union_ex(polygons)) {
        if (expoly.contour.empty())
            continue;
        Polyline pl(expoly.contour.points);
        pl.points.emplace_back(pl.points.front());
        dst.emplace_back(std::move(pl));
    }
}

static void append_centerline_contours_for_support_plan(Polylines& dst, const Polygons& polygons, coord_t line_width)
{
    if (polygons.empty())
        return;

    Polygons centerline_regions;
    if (line_width > 0)
        centerline_regions = offset(polygons, -0.5f * float(line_width));

    // If an island cannot survive the half-line-width inset, it cannot provide a
    // stable centerline for this contour support propagation pass.
    if (centerline_regions.empty())
        return;

    append_outer_contours_for_support_plan(dst, centerline_regions);
}

static void filter_short_contour_support_paths(Polylines& polylines, double min_length)
{
    polylines.erase(std::remove_if(polylines.begin(), polylines.end(),
                                   [min_length](const Polyline& pl) { return pl.size() < 2 || pl.length() < min_length; }),
                    polylines.end());
}

static void filter_small_flat_contour_support_paths(Polylines& polylines, coord_t line_width)
{
    if (line_width <= 0)
        return;

    const double max_flat_path_length    = 16.0 * double(line_width);
    const double min_slender_path_length = 8.0 * double(line_width);
    const double max_slender_path_length = 40.0 * double(line_width);
    const double max_slender_path_width  = 1.5 * double(line_width);
    size_t       dst                     = 0;
    for (size_t src = 0; src < polylines.size(); ++src) {
        Polyline& pl     = polylines[src];
        bool      remove = pl.size() < 2 || pl.length() <= max_flat_path_length;
        if (!remove) {
            const BoundingBox bbox       = get_extents(pl);
            const Point       size       = bbox.size();
            const coord_t     long_span  = std::max(size.x(), size.y());
            const coord_t     short_span = std::min(size.x(), size.y());
            remove = double(long_span) >= min_slender_path_length &&
                     double(long_span) <= max_slender_path_length &&
                     double(short_span) <= max_slender_path_width;
        }
        if (!remove) {
            if (dst != src)
                polylines[dst] = std::move(pl);
            ++dst;
        }
    }
    polylines.resize(dst);
}
static void remove_overlapping_contour_support_paths(Polylines& polylines, coord_t overlap_distance)
{
    if (polylines.size() < 2 || overlap_distance <= 0)
        return;

    std::sort(polylines.begin(), polylines.end(),
              [](const Polyline& a, const Polyline& b) { return a.length() > b.length(); });

    struct SegmentBox {
        Point   a;
        Point   b;
        coord_t min_x {0};
        coord_t min_y {0};
        coord_t max_x {0};
        coord_t max_y {0};
        size_t  source_segment_idx {size_t(-1)};
    };

    auto make_segment_box = [overlap_distance](const Point& a, const Point& b, size_t source_segment_idx = size_t(-1)) {
        SegmentBox box;
        box.a     = a;
        box.b     = b;
        box.min_x = std::min(a.x(), b.x()) - overlap_distance;
        box.min_y = std::min(a.y(), b.y()) - overlap_distance;
        box.max_x = std::max(a.x(), b.x()) + overlap_distance;
        box.max_y = std::max(a.y(), b.y()) + overlap_distance;
        box.source_segment_idx = source_segment_idx;
        return box;
    };

    auto boxes_overlap = [](coord_t min_x, coord_t min_y, coord_t max_x, coord_t max_y, const SegmentBox& box) {
        return !(max_x < box.min_x || min_x > box.max_x || max_y < box.min_y || min_y > box.max_y);
    };

    auto segment_distance2 = [](const Point& p1, const Point& q1, const Point& p2, const Point& q2, double& s, double& t) {
        const Vec2d d1 = q1.cast<double>() - p1.cast<double>();
        const Vec2d d2 = q2.cast<double>() - p2.cast<double>();
        const Vec2d r  = p1.cast<double>() - p2.cast<double>();
        const double a = d1.squaredNorm();
        const double e = d2.squaredNorm();
        const double f = d2.dot(r);
        constexpr double eps = 1e-12;

        if (a <= eps && e <= eps) {
            s = 0.;
            t = 0.;
            return r.squaredNorm();
        }
        if (a <= eps) {
            s = 0.;
            t = std::clamp(f / e, 0., 1.);
        } else {
            const double c = d1.dot(r);
            if (e <= eps) {
                t = 0.;
                s = std::clamp(-c / a, 0., 1.);
            } else {
                const double b = d1.dot(d2);
                const double denom = a * e - b * b;
                s = denom != 0. ? std::clamp((b * f - c * e) / denom, 0., 1.) : 0.;
                t = (b * s + f) / e;
                if (t < 0.) {
                    t = 0.;
                    s = std::clamp(-c / a, 0., 1.);
                } else if (t > 1.) {
                    t = 1.;
                    s = std::clamp((b - c) / a, 0., 1.);
                }
            }
        }

        const Vec2d c1 = p1.cast<double>() + d1 * s;
        const Vec2d c2 = p2.cast<double>() + d2 * t;
        return (c1 - c2).squaredNorm();
    };

    auto cut_interval_near_segment = [overlap_distance, &segment_distance2](const Point& a,
                                                                            const Point& b,
                                                                            const SegmentBox& box,
                                                                            double& cut_begin,
                                                                            double& cut_end) {
        double closest_on_candidate = 0.;
        double closest_on_kept      = 0.;
        if (segment_distance2(a, b, box.a, box.b, closest_on_candidate, closest_on_kept) >
            sqr(double(overlap_distance)))
            return false;

        const Vec2d ab   = b.cast<double>() - a.cast<double>();
        const double len2 = ab.squaredNorm();
        if (len2 <= 1e-12)
            return false;

        const double inv_len2 = 1. / len2;
        const double kept_a_t = (box.a.cast<double>() - a.cast<double>()).dot(ab) * inv_len2;
        const double kept_b_t = (box.b.cast<double>() - a.cast<double>()).dot(ab) * inv_len2;
        const double half_t   = double(overlap_distance) / std::sqrt(len2);

        cut_begin = std::min(kept_a_t, kept_b_t);
        cut_end   = std::max(kept_a_t, kept_b_t);

        if (cut_end < 0. || cut_begin > 1. || cut_end - cut_begin < half_t) {
            cut_begin = closest_on_candidate - half_t;
            cut_end   = closest_on_candidate + half_t;
        } else {
            cut_begin -= half_t;
            cut_end   += half_t;
        }

        cut_begin = std::clamp(cut_begin, 0., 1.);
        cut_end   = std::clamp(cut_end,   0., 1.);
        return cut_end > cut_begin;
    };

    auto point_at_t = [](const Point& a, const Point& b, double t) {
        const Vec2d p = a.cast<double>() + std::clamp(t, 0., 1.) * (b - a).cast<double>();
        return Point(coord_t(std::llround(p.x())), coord_t(std::llround(p.y())));
    };

    std::vector<SegmentBox> kept_segments;
    Polylines kept;
    for (Polyline& polyline : polylines) {
        if (polyline.points.size() < 2)
            continue;

        Polylines              clipped;
        std::vector<SegmentBox> clipped_segments;
        Polyline               current;
        auto flush_current = [&current, &clipped]() {
            if (current.points.size() >= 2)
                clipped.emplace_back(std::move(current));
            current = Polyline{};
        };

        for (size_t point_idx = 1; point_idx < polyline.points.size(); ++point_idx) {
            const Point& a = polyline.points[point_idx - 1];
            const Point& b = polyline.points[point_idx];
            if (a == b)
                continue;

            const coord_t seg_min_x = std::min(a.x(), b.x());
            const coord_t seg_min_y = std::min(a.y(), b.y());
            const coord_t seg_max_x = std::max(a.x(), b.x());
            const coord_t seg_max_y = std::max(a.y(), b.y());

            std::vector<std::pair<double, double>> remaining_intervals {{0., 1.}};
            for (const SegmentBox& box : kept_segments) {
                if (!boxes_overlap(seg_min_x, seg_min_y, seg_max_x, seg_max_y, box))
                    continue;

                double cut_begin = 0.;
                double cut_end   = 1.;
                if (!cut_interval_near_segment(a, b, box, cut_begin, cut_end))
                    continue;

                std::vector<std::pair<double, double>> next_intervals;
                next_intervals.reserve(remaining_intervals.size() + 1);
                for (const auto& interval : remaining_intervals) {
                    if (cut_end <= interval.first || cut_begin >= interval.second) {
                        next_intervals.emplace_back(interval);
                        continue;
                    }
                    if (cut_begin > interval.first)
                        next_intervals.emplace_back(interval.first, cut_begin);
                    if (cut_end < interval.second)
                        next_intervals.emplace_back(cut_end, interval.second);
                }
                remaining_intervals = std::move(next_intervals);
                if (remaining_intervals.empty())
                    break;
            }
            for (size_t box_idx = 0; box_idx < clipped_segments.size() && !remaining_intervals.empty(); ++box_idx) {
                const SegmentBox& box = clipped_segments[box_idx];
                const size_t current_segment_idx = point_idx;
                if (box_idx + 1 == clipped_segments.size() && box.b == a)
                    continue;
                if (box.a == a || box.a == b || box.b == a || box.b == b)
                    continue;
                if (box.source_segment_idx != size_t(-1) &&
                    std::max(box.source_segment_idx, current_segment_idx) -
                    std::min(box.source_segment_idx, current_segment_idx) <= 3)
                    continue;
                if (!boxes_overlap(seg_min_x, seg_min_y, seg_max_x, seg_max_y, box))
                    continue;

                double cut_begin = 0.;
                double cut_end   = 1.;
                if (!cut_interval_near_segment(a, b, box, cut_begin, cut_end))
                    continue;

                std::vector<std::pair<double, double>> next_intervals;
                next_intervals.reserve(remaining_intervals.size() + 1);
                for (const auto& interval : remaining_intervals) {
                    if (cut_end <= interval.first || cut_begin >= interval.second) {
                        next_intervals.emplace_back(interval);
                        continue;
                    }
                    if (cut_begin > interval.first)
                        next_intervals.emplace_back(interval.first, cut_begin);
                    if (cut_end < interval.second)
                        next_intervals.emplace_back(cut_end, interval.second);
                }
                remaining_intervals = std::move(next_intervals);
            }

            if (remaining_intervals.empty()) {
                flush_current();
                continue;
            }

            for (const auto& interval : remaining_intervals) {
                if (interval.second - interval.first <= 1e-6)
                    continue;

                const Point out_a = point_at_t(a, b, interval.first);
                const Point out_b = point_at_t(a, b, interval.second);
                if (out_a == out_b)
                    continue;

                clipped_segments.emplace_back(make_segment_box(out_a, out_b, point_idx));
                if (interval.first > 1e-6)
                    flush_current();
                if (current.points.empty()) {
                    current.points.emplace_back(out_a);
                    current.points.emplace_back(out_b);
                } else if (current.points.back() == out_a) {
                    current.points.emplace_back(out_b);
                } else {
                    flush_current();
                    current.points.emplace_back(out_a);
                    current.points.emplace_back(out_b);
                }
                if (interval.second < 1. - 1e-6)
                    flush_current();
            }
        }
        flush_current();

        if (clipped.empty())
            continue;

        kept_segments.insert(kept_segments.end(), clipped_segments.begin(), clipped_segments.end());
        append(kept, std::move(clipped));
    }
    polylines = std::move(kept);
}

static double contour_support_anchor_segment_distance2(const Point& p1,
                                                       const Point& q1,
                                                       const Point& p2,
                                                       const Point& q2)
{
    const Vec2d d1 = q1.cast<double>() - p1.cast<double>();
    const Vec2d d2 = q2.cast<double>() - p2.cast<double>();
    const Vec2d r  = p1.cast<double>() - p2.cast<double>();
    const double a = d1.squaredNorm();
    const double e = d2.squaredNorm();
    const double f = d2.dot(r);
    constexpr double eps = 1e-12;

    double s = 0.;
    double t = 0.;
    if (a <= eps && e <= eps) {
        return r.squaredNorm();
    } else if (a <= eps) {
        t = std::clamp(f / e, 0., 1.);
    } else {
        const double c = d1.dot(r);
        if (e <= eps) {
            s = std::clamp(-c / a, 0., 1.);
        } else {
            const double b = d1.dot(d2);
            const double denom = a * e - b * b;
            s = denom != 0. ? std::clamp((b * f - c * e) / denom, 0., 1.) : 0.;
            t = (b * s + f) / e;
            if (t < 0.) {
                t = 0.;
                s = std::clamp(-c / a, 0., 1.);
            } else if (t > 1.) {
                t = 1.;
                s = std::clamp((b - c) / a, 0., 1.);
            }
        }
    }

    const Vec2d c1 = p1.cast<double>() + d1 * s;
    const Vec2d c2 = p2.cast<double>() + d2 * t;
    return (c1 - c2).squaredNorm();
}

static bool contour_support_anchor_paths_connected(const Polyline& lhs,
                                                   const Polyline& rhs,
                                                   coord_t attach_radius,
                                                   double attach_radius2)
{
    if (lhs.points.size() < 2 || rhs.points.size() < 2)
        return false;

    for (size_t lhs_idx = 1; lhs_idx < lhs.points.size(); ++lhs_idx) {
        const Point& a = lhs.points[lhs_idx - 1];
        const Point& b = lhs.points[lhs_idx];
        const coord_t lhs_min_x = std::min(a.x(), b.x()) - attach_radius;
        const coord_t lhs_max_x = std::max(a.x(), b.x()) + attach_radius;
        const coord_t lhs_min_y = std::min(a.y(), b.y()) - attach_radius;
        const coord_t lhs_max_y = std::max(a.y(), b.y()) + attach_radius;

        for (size_t rhs_idx = 1; rhs_idx < rhs.points.size(); ++rhs_idx) {
            const Point& c = rhs.points[rhs_idx - 1];
            const Point& d = rhs.points[rhs_idx];
            if (lhs_max_x < std::min(c.x(), d.x()) || lhs_min_x > std::max(c.x(), d.x()) ||
                lhs_max_y < std::min(c.y(), d.y()) || lhs_min_y > std::max(c.y(), d.y()))
                continue;

            if (contour_support_anchor_segment_distance2(a, b, c, d) <= attach_radius2)
                return true;
        }
    }
    return false;
}

static void filter_contour_support_paths_connected_to_anchors(Polylines& polylines,
                                                              const Polylines& anchored_paths,
                                                              double attach_distance)
{
    if (polylines.empty() || anchored_paths.empty() || attach_distance <= 0.)
        return;

    const coord_t attach_radius = coord_t(std::ceil(attach_distance));
    const double  attach_radius2 = sqr(double(attach_radius));

    std::vector<size_t> parent(polylines.size());
    std::iota(parent.begin(), parent.end(), size_t(0));
    auto find_root = [&parent](size_t idx) {
        while (parent[idx] != idx) {
            parent[idx] = parent[parent[idx]];
            idx = parent[idx];
        }
        return idx;
    };
    auto unite = [&parent, &find_root](size_t a, size_t b) {
        a = find_root(a);
        b = find_root(b);
        if (a != b)
            parent[b] = a;
    };

    for (size_t i = 0; i < polylines.size(); ++i) {
        if (polylines[i].points.size() < 2)
            continue;
        for (size_t j = i + 1; j < polylines.size(); ++j)
            if (contour_support_anchor_paths_connected(polylines[i], polylines[j], attach_radius, attach_radius2))
                unite(i, j);
    }

    std::vector<char> anchor_connected(polylines.size(), false);
    for (size_t i = 0; i < polylines.size(); ++i) {
        if (polylines[i].points.size() < 2)
            continue;
        for (const Polyline& anchored : anchored_paths) {
            if (contour_support_anchor_paths_connected(polylines[i], anchored, attach_radius, attach_radius2)) {
                anchor_connected[find_root(i)] = true;
                break;
            }
        }
    }

    size_t dst = 0;
    for (size_t src = 0; src < polylines.size(); ++src)
        if (!anchor_connected[find_root(src)])
            polylines[dst++] = std::move(polylines[src]);
    polylines.resize(dst);
}

static void filter_short_independent_contour_support_paths(Polylines& polylines,
                                                           const Polylines& anchored_paths,
                                                           double max_independent_length,
                                                           double attach_distance)
{
    if (polylines.empty() || max_independent_length <= 0. || attach_distance <= 0.)
        return;

    const coord_t attach_radius = coord_t(std::ceil(attach_distance));
    const double  attach_radius2 = sqr(double(attach_radius));

    std::vector<size_t> parent(polylines.size());
    std::iota(parent.begin(), parent.end(), size_t(0));
    auto find_root = [&parent](size_t idx) {
        while (parent[idx] != idx) {
            parent[idx] = parent[parent[idx]];
            idx = parent[idx];
        }
        return idx;
    };
    auto unite = [&parent, &find_root](size_t a, size_t b) {
        a = find_root(a);
        b = find_root(b);
        if (a != b)
            parent[b] = a;
    };

    for (size_t i = 0; i < polylines.size(); ++i) {
        if (polylines[i].points.size() < 2)
            continue;
        for (size_t j = i + 1; j < polylines.size(); ++j)
            if (contour_support_anchor_paths_connected(polylines[i], polylines[j], attach_radius, attach_radius2))
                unite(i, j);
    }

    std::vector<double> component_length(polylines.size(), 0.);
    std::vector<char>   component_anchored(polylines.size(), false);
    for (size_t i = 0; i < polylines.size(); ++i) {
        if (polylines[i].points.size() < 2)
            continue;

        const size_t root = find_root(i);
        component_length[root] += polylines[i].length();
        for (const Polyline& anchored : anchored_paths) {
            if (contour_support_anchor_paths_connected(polylines[i], anchored, attach_radius, attach_radius2)) {
                component_anchored[root] = true;
                break;
            }
        }
    }

    size_t dst = 0;
    for (size_t src = 0; src < polylines.size(); ++src) {
        const size_t root = find_root(src);
        if (!component_anchored[root] && component_length[root] <= max_independent_length)
            continue;
        polylines[dst++] = std::move(polylines[src]);
    }
    polylines.resize(dst);
}

static void filter_short_free_contour_support_paths(Polylines& polylines,
                                                    double max_free_length,
                                                    double attach_distance)
{
    if (polylines.empty() || max_free_length <= 0. || attach_distance <= 0.)
        return;

    const coord_t attach_radius = coord_t(std::ceil(attach_distance > 0. ? attach_distance : 0.));
    const double  attach_radius2 = sqr(double(attach_radius));
    auto segment_distance2 = [](const Point& p1, const Point& q1, const Point& p2, const Point& q2, double& s, double& t) {
        const Vec2d d1 = q1.cast<double>() - p1.cast<double>();
        const Vec2d d2 = q2.cast<double>() - p2.cast<double>();
        const Vec2d r  = p1.cast<double>() - p2.cast<double>();
        const double a = d1.squaredNorm();
        const double e = d2.squaredNorm();
        const double f = d2.dot(r);
        constexpr double eps = 1e-12;

        if (a <= eps && e <= eps) {
            s = 0.;
            t = 0.;
            return r.squaredNorm();
        }
        if (a <= eps) {
            s = 0.;
            t = std::clamp(f / e, 0., 1.);
        } else {
            const double c = d1.dot(r);
            if (e <= eps) {
                t = 0.;
                s = std::clamp(-c / a, 0., 1.);
            } else {
                const double b = d1.dot(d2);
                const double denom = a * e - b * b;
                s = denom != 0. ? std::clamp((b * f - c * e) / denom, 0., 1.) : 0.;
                t = (b * s + f) / e;
                if (t < 0.) {
                    t = 0.;
                    s = std::clamp(-c / a, 0., 1.);
                } else if (t > 1.) {
                    t = 1.;
                    s = std::clamp((b - c) / a, 0., 1.);
                }
            }
        }

        const Vec2d c1 = p1.cast<double>() + d1 * s;
        const Vec2d c2 = p2.cast<double>() + d2 * t;
        return (c1 - c2).squaredNorm();
    };

    bool changed = true;
    while (changed) {
        changed = false;
        std::vector<char> remove(polylines.size(), false);

        auto endpoint_near_polyline = [attach_radius, attach_radius2](const Point& point, const Polyline& other) {
            if (other.points.size() < 2)
                return false;

            for (size_t point_idx = 1; point_idx < other.points.size(); ++point_idx) {
                const Point& a = other.points[point_idx - 1];
                const Point& b = other.points[point_idx];
                if (point.x() < std::min(a.x(), b.x()) - attach_radius ||
                    point.x() > std::max(a.x(), b.x()) + attach_radius ||
                    point.y() < std::min(a.y(), b.y()) - attach_radius ||
                    point.y() > std::max(a.y(), b.y()) + attach_radius)
                    continue;

                if (Line(a, b).distance_to_squared(point) <= attach_radius2)
                    return true;
            }
            return false;
        };
        auto segment_near_polyline = [attach_radius, attach_radius2, &segment_distance2](const Point& a,
                                                                                         const Point& b,
                                                                                         const Polyline& other) {
            if (other.points.size() < 2)
                return false;

            const coord_t seg_min_x = std::min(a.x(), b.x()) - attach_radius;
            const coord_t seg_max_x = std::max(a.x(), b.x()) + attach_radius;
            const coord_t seg_min_y = std::min(a.y(), b.y()) - attach_radius;
            const coord_t seg_max_y = std::max(a.y(), b.y()) + attach_radius;
            for (size_t point_idx = 1; point_idx < other.points.size(); ++point_idx) {
                const Point& c = other.points[point_idx - 1];
                const Point& d = other.points[point_idx];
                if (seg_max_x < std::min(c.x(), d.x()) || seg_min_x > std::max(c.x(), d.x()) ||
                    seg_max_y < std::min(c.y(), d.y()) || seg_min_y > std::max(c.y(), d.y()))
                    continue;

                double s = 0.;
                double t = 0.;
                if (segment_distance2(a, b, c, d, s, t) <= attach_radius2)
                    return true;
            }
            return false;
        };
        auto segment_hits_polyline_interior = [attach_radius, attach_radius2, &segment_distance2](const Point& a,
                                                                                                  const Point& b,
                                                                                                  const Polyline& other) {
            if (other.points.size() < 2)
                return false;

            const Vec2d ab = b.cast<double>() - a.cast<double>();
            const double len = std::sqrt(ab.squaredNorm());
            if (len <= 1e-6)
                return false;
            const double end_tolerance = std::min(0.45, double(attach_radius) / len);

            const coord_t seg_min_x = std::min(a.x(), b.x()) - attach_radius;
            const coord_t seg_max_x = std::max(a.x(), b.x()) + attach_radius;
            const coord_t seg_min_y = std::min(a.y(), b.y()) - attach_radius;
            const coord_t seg_max_y = std::max(a.y(), b.y()) + attach_radius;
            for (size_t point_idx = 1; point_idx < other.points.size(); ++point_idx) {
                const Point& c = other.points[point_idx - 1];
                const Point& d = other.points[point_idx];
                if (seg_max_x < std::min(c.x(), d.x()) || seg_min_x > std::max(c.x(), d.x()) ||
                    seg_max_y < std::min(c.y(), d.y()) || seg_min_y > std::max(c.y(), d.y()))
                    continue;

                double s = 0.;
                double t = 0.;
                if (segment_distance2(a, b, c, d, s, t) <= attach_radius2 && s > end_tolerance && s < 1. - end_tolerance)
                    return true;
            }
            return false;
        };
        auto endpoint_hits_polyline_interior = [attach_radius, attach_radius2](const Point& point, const Polyline& other) {
            if (other.points.size() < 2)
                return false;

            for (size_t point_idx = 1; point_idx < other.points.size(); ++point_idx) {
                const Point& a = other.points[point_idx - 1];
                const Point& b = other.points[point_idx];
                if (point.x() < std::min(a.x(), b.x()) - attach_radius ||
                    point.x() > std::max(a.x(), b.x()) + attach_radius ||
                    point.y() < std::min(a.y(), b.y()) - attach_radius ||
                    point.y() > std::max(a.y(), b.y()) + attach_radius)
                    continue;
                if (Line(a, b).distance_to_squared(point) > attach_radius2)
                    continue;

                const bool near_a = (point - a).cast<double>().squaredNorm() <= attach_radius2;
                const bool near_b = (point - b).cast<double>().squaredNorm() <= attach_radius2;
                if (!near_a && !near_b)
                    return true;
            }
            return false;
        };

        auto endpoint_is_connected = [&polylines, &endpoint_near_polyline](size_t current_idx, const Point& point) {
            for (size_t other_idx = 0; other_idx < polylines.size(); ++other_idx) {
                if (other_idx == current_idx)
                    continue;

                if (endpoint_near_polyline(point, polylines[other_idx]))
                    return true;
            }
            return false;
        };
        auto path_has_interior_attachment = [&polylines, &endpoint_hits_polyline_interior](size_t current_idx) {
            const Polyline& current = polylines[current_idx];
            if (current.points.size() < 2)
                return false;

            for (size_t other_idx = 0; other_idx < polylines.size(); ++other_idx) {
                if (other_idx == current_idx || polylines[other_idx].points.size() < 2)
                    continue;
                if (endpoint_hits_polyline_interior(polylines[other_idx].points.front(), current) ||
                    endpoint_hits_polyline_interior(polylines[other_idx].points.back(), current))
                    return true;
            }
            return false;
        };
        auto path_has_segment_interior_attachment = [&polylines, &segment_hits_polyline_interior](size_t current_idx) {
            const Polyline& current = polylines[current_idx];
            if (current.points.size() < 2)
                return false;

            for (size_t point_idx = 1; point_idx < current.points.size(); ++point_idx) {
                const Point& a = current.points[point_idx - 1];
                const Point& b = current.points[point_idx];
                if (a == b)
                    continue;
                for (size_t other_idx = 0; other_idx < polylines.size(); ++other_idx) {
                    if (other_idx == current_idx)
                        continue;
                    if (segment_hits_polyline_interior(a, b, polylines[other_idx]))
                        return true;
                }
            }
            return false;
        };

        for (size_t polyline_idx = 0; polyline_idx < polylines.size(); ++polyline_idx) {
            const Polyline& pl = polylines[polyline_idx];
            if (pl.size() < 2) {
                remove[polyline_idx] = true;
                changed = true;
                continue;
            }

            if (pl.length() > max_free_length)
                continue;
            if (path_has_interior_attachment(polyline_idx) || path_has_segment_interior_attachment(polyline_idx))
                continue;

            const bool front_connected = endpoint_is_connected(polyline_idx, pl.points.front());
            const bool back_connected  = endpoint_is_connected(polyline_idx, pl.points.back());
            if (front_connected != back_connected) {
                remove[polyline_idx] = true;
                changed = true;
            }
        }

        if (changed) {
            std::vector<size_t> parent(polylines.size());
            std::iota(parent.begin(), parent.end(), size_t(0));
            auto find_root = [&parent](size_t idx) {
                while (parent[idx] != idx) {
                    parent[idx] = parent[parent[idx]];
                    idx = parent[idx];
                }
                return idx;
            };
            auto unite = [&parent, &find_root](size_t a, size_t b) {
                a = find_root(a);
                b = find_root(b);
                if (a != b)
                    parent[b] = a;
            };
            for (size_t i = 0; i < polylines.size(); ++i) {
                if (polylines[i].points.size() < 2)
                    continue;
                for (size_t j = i + 1; j < polylines.size(); ++j) {
                    if (polylines[j].points.size() < 2)
                        continue;
                    bool connected = endpoint_near_polyline(polylines[i].points.front(), polylines[j]) ||
                        endpoint_near_polyline(polylines[i].points.back(), polylines[j]) ||
                        endpoint_near_polyline(polylines[j].points.front(), polylines[i]) ||
                        endpoint_near_polyline(polylines[j].points.back(), polylines[i]);
                    if (!connected) {
                        for (size_t pi = 1; pi < polylines[i].points.size() && !connected; ++pi)
                            if (segment_near_polyline(polylines[i].points[pi - 1], polylines[i].points[pi], polylines[j]))
                                connected = true;
                    }
                    if (connected)
                        unite(i, j);
                }
            }

            std::vector<size_t> component_path_count(polylines.size(), 0);
            std::vector<size_t> component_kept_count(polylines.size(), 0);
            std::vector<std::vector<size_t>> component_removed_candidates(polylines.size());
            auto better_survivor = [attach_radius2, &polylines, &path_has_interior_attachment, &path_has_segment_interior_attachment](size_t candidate_idx, size_t current_idx) {
                const Polyline& candidate = polylines[candidate_idx];
                const Polyline& current = polylines[current_idx];
                const bool candidate_through = path_has_interior_attachment(candidate_idx) || path_has_segment_interior_attachment(candidate_idx);
                const bool current_through = path_has_interior_attachment(current_idx) || path_has_segment_interior_attachment(current_idx);
                if (candidate_through != current_through)
                    return candidate_through;
                const bool candidate_closed = candidate.points.size() >= 2 &&
                    (candidate.points.front() - candidate.points.back()).cast<double>().squaredNorm() <= attach_radius2;
                const bool current_closed = current.points.size() >= 2 &&
                    (current.points.front() - current.points.back()).cast<double>().squaredNorm() <= attach_radius2;
                if (candidate_closed != current_closed)
                    return candidate_closed;
                const bool candidate_native = candidate.points.size() > 2;
                const bool current_native = current.points.size() > 2;
                if (candidate_native != current_native)
                    return candidate_native;
                return candidate.length() > current.length();
            };

            for (size_t i = 0; i < polylines.size(); ++i) {
                if (polylines[i].points.size() < 2)
                    continue;
                const size_t root = find_root(i);
                ++component_path_count[root];
                if (!remove[i])
                    ++component_kept_count[root];
                else
                    component_removed_candidates[root].push_back(i);
            }

            for (size_t root = 0; root < component_removed_candidates.size(); ++root) {
                if (component_removed_candidates[root].empty())
                    continue;
                const size_t min_kept = component_path_count[root] > 3 ? 2 : 1;
                if (component_kept_count[root] >= min_kept)
                    continue;

                std::vector<size_t>& candidates = component_removed_candidates[root];
                std::stable_sort(candidates.begin(), candidates.end(), better_survivor);
                for (size_t survivor : candidates) {
                    remove[survivor] = false;
                    if (++component_kept_count[root] >= min_kept)
                        break;
                }
            }
        }

        if (changed) {
            size_t dst = 0;
            for (size_t src = 0; src < polylines.size(); ++src)
                if (!remove[src])
                    polylines[dst++] = std::move(polylines[src]);
            polylines.resize(dst);
        }
    }
}

static void resolve_contour_support_edge_graph(Polylines& polylines,
                                               const Polylines& source_contours,
                                               double max_bridge_length,
                                               double merge_supported_gap,
                                               Polylines* bridged_paths = nullptr,
                                               std::vector<size_t>* bridge_round_counts = nullptr)
{
    if (max_bridge_length <= 0. || polylines.empty() || source_contours.empty())
        return;

    struct Projection {
        size_t contour_idx {0};
        double distance {0.};
        double dist2 {std::numeric_limits<double>::max()};
        bool   valid {false};
    };
    struct UnsupportedInterval {
        size_t patch_idx {0};
        double begin {0.};
        double end {0.};
    };
    struct MergedUnsupportedInterval {
        size_t begin_idx {0};
        size_t end_idx {0};
        double begin {0.};
        double end {0.};
    };
    struct BridgeNode {
        Polyline path;
        double   length {0.};
        bool     has_supported_seed {false};
    };

    std::vector<Line>                indexed_lines;
    std::vector<size_t>              line_to_contour;
    std::vector<double>              line_to_prefix;
    std::vector<std::vector<double>> contour_prefix(source_contours.size());
    std::vector<double>              contour_length_cache(source_contours.size(), 0.);
    std::vector<char>                contour_closed_cache(source_contours.size(), 0);
    {
        size_t total_segments = 0;
        for (const Polyline& contour : source_contours)
            if (contour.points.size() > 1)
                total_segments += contour.points.size() - 1;
        indexed_lines.reserve(total_segments);
        line_to_contour.reserve(total_segments);
        line_to_prefix.reserve(total_segments);
        for (size_t contour_idx = 0; contour_idx < source_contours.size(); ++contour_idx) {
            const Polyline& contour = source_contours[contour_idx];
            std::vector<double>& pref = contour_prefix[contour_idx];
            pref.reserve(contour.points.size());
            if (!contour.points.empty())
                pref.push_back(0.);
            double prefix = 0.;
            for (size_t i = 1; i < contour.points.size(); ++i) {
                const Point& a = contour.points[i - 1];
                const Point& b = contour.points[i];
                const double len = (b - a).cast<double>().norm();
                if (len > 1e-6) {
                    indexed_lines.emplace_back(a, b);
                    line_to_contour.push_back(contour_idx);
                    line_to_prefix.push_back(prefix);
                    prefix += len;
                }
                pref.push_back(prefix);
            }
            contour_length_cache[contour_idx] = prefix;
            contour_closed_cache[contour_idx] = contour.points.size() > 2 && contour.points.front() == contour.points.back();
        }
    }

    const bool have_index = !indexed_lines.empty();
    AABBTreeLines::LinesDistancer<Line> distancer = have_index ?
        AABBTreeLines::LinesDistancer<Line>(std::move(indexed_lines)) :
        AABBTreeLines::LinesDistancer<Line>();

    auto project_to_source_contours = [&distancer, &line_to_contour, &line_to_prefix, have_index](const Point& point) -> Projection {
        Projection best;
        if (!have_index)
            return best;
        auto [dist, line_idx, np] = distancer.distance_from_lines_extra<false>(point);
        if (line_idx == size_t(-1) || !std::isfinite(dist))
            return best;
        const Line& seg = distancer.get_line(line_idx);
        best.contour_idx = line_to_contour[line_idx];
        best.distance = line_to_prefix[line_idx] + (np - seg.a.cast<double>()).norm();
        best.dist2 = dist * dist;
        best.valid = true;
        return best;
    };

    auto point_at_distance = [&source_contours, &contour_prefix, &contour_length_cache](size_t ci, double distance) -> Point {
        const Polyline& contour = source_contours[ci];
        if (contour.points.empty())
            return Point(0, 0);
        if (distance <= 0.)
            return contour.points.front();
        const std::vector<double>& pref = contour_prefix[ci];
        const double total = contour_length_cache[ci];
        if (distance >= total)
            return contour.points.back();
        auto it = std::upper_bound(pref.begin(), pref.end(), distance);
        if (it == pref.begin())
            return contour.points.front();
        if (it == pref.end())
            return contour.points.back();
        const size_t i = size_t(it - pref.begin());
        const double prefix_before = pref[i - 1];
        const double seg_len = pref[i] - prefix_before;
        if (seg_len <= 1e-6)
            return contour.points[i];
        const Vec2d a = contour.points[i - 1].cast<double>();
        const Vec2d b = contour.points[i].cast<double>();
        const Vec2d p = a + std::clamp((distance - prefix_before) / seg_len, 0., 1.) * (b - a);
        return Point(coord_t(std::llround(p.x())), coord_t(std::llround(p.y())));
    };

    auto copy_contour_interval = [&source_contours, &contour_prefix, &contour_length_cache, &point_at_distance]
                                 (size_t ci, double begin, double end) -> Polyline {
        Polyline copied;
        const Polyline& contour = source_contours[ci];
        const double contour_length = contour_length_cache[ci];
        if (contour.points.size() < 2 || contour_length <= 1e-6 || end <= begin)
            return copied;

        auto add_point = [&copied](const Point& point) {
            if (copied.points.empty() || copied.points.back() != point)
                copied.points.emplace_back(point);
        };

        const std::vector<double>& pref = contour_prefix[ci];
        auto append_range = [&](double range_begin, double range_end) {
            range_begin = std::clamp(range_begin, 0., contour_length);
            range_end = std::clamp(range_end, 0., contour_length);
            if (range_end <= range_begin)
                return;
            add_point(point_at_distance(ci, range_begin));
            auto it = std::upper_bound(pref.begin(), pref.end(), range_begin);
            for (size_t i = size_t(it - pref.begin()); i < pref.size(); ++i) {
                if (pref[i] >= range_end)
                    break;
                if (pref[i] > range_begin)
                    add_point(contour.points[i]);
            }
            add_point(point_at_distance(ci, range_end));
        };
        append_range(begin, std::min(end, contour_length));
        if (end > contour_length)
            append_range(0., end - contour_length);
        return copied;
    };

    std::vector<std::vector<UnsupportedInterval>> intervals_by_contour(source_contours.size());
    std::vector<BridgeNode> bridge_nodes;
    auto add_bridge_node = [&bridge_nodes](Polyline path, bool has_supported_seed) {
        if (path.points.size() < 2)
            return;
        const double length = path.length();
        if (length <= 1e-6)
            return;
        bridge_nodes.push_back({std::move(path), length, has_supported_seed});
    };
    for (size_t patch_idx = 0; patch_idx < polylines.size(); ++patch_idx) {
        const Polyline& patch = polylines[patch_idx];
        if (patch.points.size() < 2)
            continue;

        bool any_projected_segment = false;
        for (size_t point_idx = 1; point_idx < patch.points.size(); ++point_idx) {
            if (patch.points[point_idx - 1] == patch.points[point_idx])
                continue;

            const Projection first = project_to_source_contours(patch.points[point_idx - 1]);
            const Projection last = project_to_source_contours(patch.points[point_idx]);
            if (!first.valid || !last.valid || first.contour_idx != last.contour_idx) {
                const double seg_len = (patch.points[point_idx] - patch.points[point_idx - 1]).cast<double>().norm();
                if (seg_len > max_bridge_length * 0.5) {
                    Polyline fallback;
                    fallback.points.emplace_back(patch.points[point_idx - 1]);
                    fallback.points.emplace_back(patch.points[point_idx]);
                    add_bridge_node(std::move(fallback), false);
                }
                continue;
            }

            double begin = std::min(first.distance, last.distance);
            double end = std::max(first.distance, last.distance);
            const double seg_source_length = contour_length_cache[first.contour_idx];
            const bool seg_source_closed = bool(contour_closed_cache[first.contour_idx]);
            if (seg_source_closed && seg_source_length > 1e-6 && end > begin) {
                const double forward_len = end - begin;
                const double wrap_len = seg_source_length - forward_len;
                if (wrap_len > 1e-6 && forward_len > 1e-6) {
                    const double forward_mid_d = 0.5 * (begin + end);
                    double wrap_mid_d = end + 0.5 * wrap_len;
                    if (wrap_mid_d >= seg_source_length)
                        wrap_mid_d -= seg_source_length;
                    const Point forward_mid = point_at_distance(first.contour_idx, forward_mid_d);
                    const Point wrap_mid = point_at_distance(first.contour_idx, wrap_mid_d);
                    const Vec2d patch_mid = 0.5 * (patch.points[point_idx - 1].cast<double>() + patch.points[point_idx].cast<double>());
                    if ((wrap_mid.cast<double>() - patch_mid).squaredNorm() < (forward_mid.cast<double>() - patch_mid).squaredNorm()) {
                        begin = std::max(first.distance, last.distance);
                        end = std::min(first.distance, last.distance) + seg_source_length;
                    }
                }
            }
            if (end - begin <= 1e-6)
                continue;
            intervals_by_contour[first.contour_idx].push_back({patch_idx, begin, end});
            any_projected_segment = true;
        }
        if (!any_projected_segment && patch.length() > max_bridge_length)
            add_bridge_node(patch, false);
    }

    for (size_t contour_idx = 0; contour_idx < intervals_by_contour.size(); ++contour_idx) {
        std::vector<UnsupportedInterval>& intervals = intervals_by_contour[contour_idx];
        if (intervals.empty())
            continue;
        std::sort(intervals.begin(), intervals.end(),
                  [](const UnsupportedInterval& a, const UnsupportedInterval& b) { return a.begin < b.begin; });

        std::vector<MergedUnsupportedInterval> merged_intervals;
        size_t merged_begin_idx = 0;
        double merged_begin = intervals.front().begin;
        double merged_end = intervals.front().end;
        auto flush_merged_interval = [&](size_t end_idx) { merged_intervals.push_back({merged_begin_idx, end_idx, merged_begin, merged_end}); };
        for (size_t i = 1; i < intervals.size(); ++i) {
            if (intervals[i].begin - merged_end <= merge_supported_gap) {
                merged_end = std::max(merged_end, intervals[i].end);
                continue;
            }
            flush_merged_interval(i);
            merged_begin_idx = i;
            merged_begin = intervals[i].begin;
            merged_end = intervals[i].end;
        }
        flush_merged_interval(intervals.size());

        const double source_length = contour_length_cache[contour_idx];
        const bool closed_contour = bool(contour_closed_cache[contour_idx]);
        if (closed_contour && merged_intervals.size() > 1) {
            const double wrap_gap = source_length - merged_intervals.back().end + merged_intervals.front().begin;
            if (wrap_gap <= merge_supported_gap) {
                MergedUnsupportedInterval wrapped = merged_intervals.back();
                wrapped.end_idx = merged_intervals.front().end_idx;
                wrapped.end = merged_intervals.front().end + source_length;
                merged_intervals.back() = wrapped;
                merged_intervals.erase(merged_intervals.begin());
            }
        }

        for (size_t merged_idx = 0; merged_idx < merged_intervals.size(); ++merged_idx) {
            const MergedUnsupportedInterval& merged = merged_intervals[merged_idx];
            const double unsupported_length = merged.end - merged.begin;
            const bool covers_whole_contour = source_length <= 1e-6 || unsupported_length >= source_length - merge_supported_gap;
            double prev_supported_gap = 0.;
            double next_supported_gap = 0.;
            if (!covers_whole_contour) {
                if (closed_contour) {
                    const MergedUnsupportedInterval& prev = merged_intervals[(merged_idx + merged_intervals.size() - 1) % merged_intervals.size()];
                    const MergedUnsupportedInterval& next = merged_intervals[(merged_idx + 1) % merged_intervals.size()];
                    prev_supported_gap = merged.begin - prev.end;
                    if (prev_supported_gap < 0.)
                        prev_supported_gap += source_length;
                    next_supported_gap = next.begin - merged.end;
                    if (next_supported_gap < 0.)
                        next_supported_gap += source_length;
                } else {
                    prev_supported_gap = merged.begin;
                    next_supported_gap = source_length - merged.end;
                }
            }

            const bool touches_supported_seed = !covers_whole_contour &&
                (prev_supported_gap > merge_supported_gap || next_supported_gap > merge_supported_gap);
            add_bridge_node(copy_contour_interval(contour_idx, merged.begin, merged.end), touches_supported_seed);
        }
    }

    if (bridge_nodes.empty()) {
        polylines.clear();
        return;
    }

    struct GraphEdge {
        Line line;
        size_t path_idx {size_t(-1)};
    };

    std::vector<GraphEdge> graph_edges;
    graph_edges.reserve(bridge_nodes.size());
    for (size_t path_idx = 0; path_idx < bridge_nodes.size(); ++path_idx) {
        const Polyline& path = bridge_nodes[path_idx].path;
        for (size_t point_idx = 1; point_idx < path.points.size(); ++point_idx) {
            if (path.points[point_idx - 1] == path.points[point_idx])
                continue;
            graph_edges.push_back({Line(path.points[point_idx - 1], path.points[point_idx]), path_idx});
        }
    }

    std::vector<Line> graph_lines;
    graph_lines.reserve(graph_edges.size());
    for (const GraphEdge& edge : graph_edges)
        graph_lines.emplace_back(edge.line);

    std::vector<std::vector<size_t>> path_adjacency(bridge_nodes.size());
    if (!graph_lines.empty()) {
        AABBTreeLines::LinesDistancer<Line> graph_distancer(std::move(graph_lines));
        const double connect_radius = merge_supported_gap;
        auto connect_paths = [&path_adjacency](size_t a, size_t b) {
            if (a == b)
                return;
            path_adjacency[a].push_back(b);
            path_adjacency[b].push_back(a);
        };

        for (size_t edge_idx = 0; edge_idx < graph_edges.size(); ++edge_idx) {
            const Line& line = graph_edges[edge_idx].line;
            for (const auto& hit : graph_distancer.intersections_with_line<false>(line))
                connect_paths(graph_edges[edge_idx].path_idx, graph_edges[hit.second].path_idx);
            for (size_t hit_idx : graph_distancer.all_lines_in_radius(line.a, connect_radius))
                connect_paths(graph_edges[edge_idx].path_idx, graph_edges[hit_idx].path_idx);
            for (size_t hit_idx : graph_distancer.all_lines_in_radius(line.midpoint(), connect_radius))
                connect_paths(graph_edges[edge_idx].path_idx, graph_edges[hit_idx].path_idx);
            for (size_t hit_idx : graph_distancer.all_lines_in_radius(line.b, connect_radius))
                connect_paths(graph_edges[edge_idx].path_idx, graph_edges[hit_idx].path_idx);
        }
    }

    std::vector<char> closed(bridge_nodes.size(), false);
    std::vector<char> bridged(bridge_nodes.size(), false);
    std::vector<int>  path_bridge_round(bridge_nodes.size(), -1);

    for (size_t seed_idx = 0; seed_idx < bridge_nodes.size(); ++seed_idx) {
        if (!bridge_nodes[seed_idx].has_supported_seed || closed[seed_idx] || bridged[seed_idx])
            continue;

        std::vector<char> local_seen(bridge_nodes.size(), false);
        std::vector<size_t> local_visited;
        std::vector<int> local_round(bridge_nodes.size(), -1);
        std::deque<size_t> queue;
        queue.push_back(seed_idx);
        local_round[seed_idx] = 0;

        double bridged_length = 0.;
        bool   exceeded_bridge_length = false;
        while (!queue.empty()) {
            const size_t path_idx = queue.front();
            queue.pop_front();
            if (closed[path_idx] || bridged[path_idx] || local_seen[path_idx])
                continue;

            local_seen[path_idx] = true;
            local_visited.push_back(path_idx);
            bridged_length += bridge_nodes[path_idx].length;
            if (bridged_length > max_bridge_length) {
                exceeded_bridge_length = true;
                break;
            }

            const int next_round = local_round[path_idx] + 1;
            for (size_t neighbor_idx : path_adjacency[path_idx]) {
                if (closed[neighbor_idx] || bridged[neighbor_idx] || local_seen[neighbor_idx])
                    continue;
                if (local_round[neighbor_idx] < 0)
                    local_round[neighbor_idx] = next_round;
                queue.push_back(neighbor_idx);
            }
        }

        // A bridge seed that grows past max_bridge_length is not a valid bridge.
        // Paths already reached by that seed are closed so a later seed cannot
        // reuse them as a stepping stone and accidentally bridge the same chain.
        if (exceeded_bridge_length) {
            for (size_t path_idx : local_visited)
                closed[path_idx] = true;
        } else {
            for (size_t path_idx : local_visited) {
                bridged[path_idx] = true;
                path_bridge_round[path_idx] = local_round[path_idx];
            }
        }
    }

    if (bridge_round_counts != nullptr) {
        bridge_round_counts->clear();
        for (int round : path_bridge_round) {
            if (round < 0)
                continue;
            if (bridge_round_counts->size() <= size_t(round))
                bridge_round_counts->resize(size_t(round) + 1, 0);
            ++(*bridge_round_counts)[size_t(round)];
        }
    }

    Polylines kept_unsupported;
    Polylines absorbed_unsupported;
    kept_unsupported.reserve(bridge_nodes.size());
    absorbed_unsupported.reserve(bridge_nodes.size());
    for (size_t path_idx = 0; path_idx < bridge_nodes.size(); ++path_idx) {
        if (bridged[path_idx])
            absorbed_unsupported.emplace_back(std::move(bridge_nodes[path_idx].path));
        else
            kept_unsupported.emplace_back(std::move(bridge_nodes[path_idx].path));
    }

    if (bridged_paths != nullptr)
        append(*bridged_paths, std::move(absorbed_unsupported));
    polylines = std::move(kept_unsupported);
}

static Polylines simplify_contour_support_patch_paths(Polylines patch_paths,
                                                      const Polylines& upper_contours,
                                                      double min_patch_length,
                                                      double max_bridge_length,
                                                      double merge_supported_gap,
                                                      coord_t overlap_merge_distance,
                                                      Polylines* bridged_paths = nullptr,
                                                      std::vector<size_t>* bridge_round_counts = nullptr)
{
    resolve_contour_support_edge_graph(patch_paths, upper_contours, max_bridge_length, merge_supported_gap,
                                       bridged_paths, bridge_round_counts);
    remove_overlapping_contour_support_paths(patch_paths, overlap_merge_distance);
    filter_short_contour_support_paths(patch_paths, min_patch_length);
    if (patch_paths.empty())
        return patch_paths;
    return patch_paths;
}

static void filter_long_contour_paths_near_supported_paths(Polylines& print_paths,
                                                           const Polylines& supported_paths,
                                                           coord_t line_width)
{
    if (print_paths.empty() || supported_paths.empty() || line_width <= 0)
        return;

    const double  line_width_d = double(line_width);
    const coord_t near_distance = std::max<coord_t>(1, coord_t(std::ceil(1.6 * line_width_d)));
    const coord_t removal_radius = std::max<coord_t>(1, line_width / 4);
    const double  min_near_length = 40.0 * line_width_d;

    const Polygons supported_envelope = offset(supported_paths, near_distance, ClipperLib::jtRound, scaled<float>(0.01));
    if (supported_envelope.empty())
        return;

    Polylines long_near_paths = intersection_pl(print_paths, supported_envelope);
    filter_short_contour_support_paths(long_near_paths, min_near_length);
    if (long_near_paths.empty())
        return;

    const Polygons removal_envelope = offset(long_near_paths, removal_radius, ClipperLib::jtRound, scaled<float>(0.01));
    if (removal_envelope.empty())
        return;

    print_paths = diff_pl(print_paths, removal_envelope);
    filter_short_contour_support_paths(print_paths, 2.0 * line_width_d);
}
static void clip_contour_support_paths_from_model_region(Polylines& polylines, const ExPolygons* model_region)
{
    if (polylines.empty() || model_region == nullptr || model_region->empty())
        return;

    polylines = diff_pl(polylines, *model_region);
}

static Polylines tree_contour_paths_requiring_support(const Polylines& source_paths,
                                                      const Polygons& lower_supported,
                                                      coord_t line_width,
                                                      double max_bridge_length)
{
    if (source_paths.empty() || line_width <= 0)
        return {};

    const double  min_patch_length       = 2.0 * double(line_width);
    const double  merge_supported_gap    = double(line_width);
    const coord_t demand_region_radius   = line_width / 2;
    const coord_t overlap_merge_distance = line_width / 2;

    const Polygons demand_region = offset(source_paths, demand_region_radius, ClipperLib::jtRound, scaled<float>(0.01));
    if (demand_region.empty())
        return {};

    Polygons unsupported_region = lower_supported.empty() ? demand_region : diff(demand_region, lower_supported);
    if (unsupported_region.empty())
        return {};

    if (area(unsupported_region) < sqr(double(line_width)))
        return {};

    Polylines raw_paths = intersection_pl(source_paths, unsupported_region);
    if (raw_paths.empty())
        return {};

    Polylines demand_paths = simplify_contour_support_patch_paths(
        std::move(raw_paths), source_paths, min_patch_length, max_bridge_length,
        merge_supported_gap, overlap_merge_distance, nullptr, nullptr);
    filter_short_contour_support_paths(demand_paths, min_patch_length);
    return demand_paths;
}

static void filter_tree_same_layer_bridgeable_paths(Polylines& paths_to_support,
                                                    const Polylines& anchors,
                                                    coord_t line_width,
                                                    double max_bridge_length)
{
    if (paths_to_support.empty() || anchors.empty() || line_width <= 0 || max_bridge_length <= 0.)
        return;

    // Treat existing same-layer paths as physical line-width coverage, split the repair
    // path at every contact, then reuse the contour bridge graph to keep only unsupported
    // connected intervals whose accumulated extrusion length exceeds the bridge limit.
    const Polygons same_layer_supported =
        offset(anchors, line_width / 2, ClipperLib::jtRound, scaled<float>(0.01));
    paths_to_support = tree_contour_paths_requiring_support(
        paths_to_support, same_layer_supported, line_width, max_bridge_length);
}

ContourSupportPlan plan_tree_contour_repair_paths(std::vector<ContourSupportLayerInput> layers,
                                                   size_t n_raft_layers,
                                                   double max_bridge_length,
                                                   bool write_debug,
                                                   bool capture_receiver_influence)
{
    struct LayerDebugEntry {
        coordf_t  z {0.};
        Polygons  legal_region;
        Polylines input_contours;
        Polylines generated_contours;
        Polylines support_surface_paths;
        Polygons  support_surface_region;
        Polygons  model_support_from_below;
        Polygons  original_supported;
    };
    struct PropagationStepDebugEntry {
        int       layer_idx {-1};
        coordf_t  z {0.};
        std::string stop_reason;
        Polylines requiring_support;
        Polylines after_model_clip;
        Polylines after_short_filter;
        Polylines patch_candidates;
        Polylines same_layer_anchors;
        Polygons  same_layer_surface_coverage;
        Polylines after_independent_filter;
        Polylines to_support_initial;
        Polylines after_surface_adhesion;
        Polylines after_same_layer_filter;
        Polylines after_free_filter;
        Polylines after_to_support_model_clip;
        Polylines to_support_final;
        Polygons  next_layer_supported;
        Polylines next_requiring_support;
    };
    struct PropagationDebugEntry {
        int       upper_idx {-1};
        int       first_lower_idx {-1};
        coordf_t  upper_z {0.};
        std::string status;
        bool      committed {false};
        Polylines upper_contours;
        Polygons  first_lower_supported;
        Polylines initial_requiring_support;
        std::vector<PropagationStepDebugEntry> steps;
    };
    struct CleanupDebugEntry {
        coordf_t  z {0.};
        Polylines patch_input;
        Polylines patch_after_model_clip;
        Polylines patch_after_surface_clip;
        Polylines patch_after_overlap_remove;
        Polylines patch_after_independent_filter;
        Polylines patch_final;
        Polylines to_support_input;
        Polylines to_support_after_model_clip;
        Polylines to_support_after_overlap_remove;
        Polylines to_support_after_independent_filter;
        Polylines to_support_final;
    };

    ContourSupportPlan plan;
    plan.patch_paths_by_layer.resize(layers.size());
    plan.paths_to_support_by_layer.resize(layers.size());
    if (capture_receiver_influence) plan.repair_influence_by_layer.resize(layers.size());
    if (layers.empty())
        return plan;

    std::vector<LayerDebugEntry>       layer_debug(write_debug ? layers.size() : 0);
    std::vector<PropagationDebugEntry> propagation_debug(write_debug ? layers.size() : 0);
    std::vector<CleanupDebugEntry>     cleanup_debug(write_debug ? layers.size() : 0);

    tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()),
                      [&layers, &layer_debug, write_debug](const tbb::blocked_range<size_t>& range) {
                          for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                              ContourSupportLayerInput& layer = layers[layer_idx];
                              if (write_debug) {
                                  layer_debug[layer_idx].z              = layer.print_z;
                                  layer_debug[layer_idx].legal_region   = layer.legal_region;
                                  layer_debug[layer_idx].input_contours = layer.layer_contours;
                                  layer_debug[layer_idx].support_surface_paths = layer.printed_paths;
                                  layer_debug[layer_idx].support_surface_region = layer.support_surface_region;
                              }
                              if (!layer.legal_region.empty()) {
                                  layer.layer_contours.clear();
                                  append_centerline_contours_for_support_plan(layer.layer_contours, layer.legal_region, layer.line_width);
                              }
                              if (write_debug)
                                  layer_debug[layer_idx].generated_contours = layer.layer_contours;
                          }
                      });

    std::vector<Polygons>  original_supported_by_layer(layers.size());
    std::vector<Polygons>  support_surface_coverage_by_layer(layers.size());
    std::vector<Polygons>  model_support_from_below_by_layer(layers.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()),
                      [&layers, &original_supported_by_layer, &support_surface_coverage_by_layer,
                       &model_support_from_below_by_layer, &layer_debug, write_debug](const tbb::blocked_range<size_t>& range) {
                          for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                              const ContourSupportLayerInput& layer = layers[layer_idx];
                              if (layer.valid && layer.line_width > 0) {
                                  Polygons& surface_coverage = support_surface_coverage_by_layer[layer_idx];
                                  if (!layer.support_surface_region.empty())
                                      append(surface_coverage, offset(layer.support_surface_region, layer.line_width / 2,
                                                                      ClipperLib::jtRound, scaled<float>(0.01)));
                                  if (!layer.printed_paths.empty())
                                      append(surface_coverage, offset(layer.printed_paths, layer.line_width / 2,
                                                                      ClipperLib::jtRound, scaled<float>(0.01)));
                                  if (!surface_coverage.empty())
                                      surface_coverage = union_safety_offset(surface_coverage);

                                  // For the transition upper=(layer_idx + 1) -> lower=layer_idx, the part of the
                                  // lower model not occupied by the upper model is a newly exposed ledge. It supports
                                  // the upper repair demand just like an already printed lower support surface.
                                  if (layer_idx + 1 < layers.size() && layer.model_region != nullptr &&
                                      !layer.model_region->empty()) {
                                      const ExPolygons* upper_model = layers[layer_idx + 1].model_region;
                                      Polygons model_ledge = upper_model == nullptr || upper_model->empty() ?
                                          to_polygons(*layer.model_region) : diff(*layer.model_region, *upper_model);
                                      if (!model_ledge.empty())
                                          model_support_from_below_by_layer[layer_idx] =
                                              offset(model_ledge, layer.line_width / 2,
                                                     ClipperLib::jtRound, scaled<float>(0.01));
                                  }

                                  Polygons supported;
                                  if (!layer.layer_contours.empty())
                                      append(supported, offset(layer.layer_contours, layer.line_width / 2,
                                                               ClipperLib::jtRound, scaled<float>(0.01)));
                                  append(supported, surface_coverage);
                                  append(supported, model_support_from_below_by_layer[layer_idx]);
                                  if (!supported.empty())
                                      original_supported_by_layer[layer_idx] = union_safety_offset(supported);
                              }
                              if (write_debug) {
                                  layer_debug[layer_idx].model_support_from_below =
                                      model_support_from_below_by_layer[layer_idx];
                                  layer_debug[layer_idx].original_supported = original_supported_by_layer[layer_idx];
                              }
                          }
                      });

    std::vector<std::mutex> layer_mutexes(layers.size());
    const int begin_upper = int(n_raft_layers) + 1;
    const int end_upper   = int(layers.size());
    tbb::parallel_for(tbb::blocked_range<int>(begin_upper, end_upper),
                      [&layers, &original_supported_by_layer, &support_surface_coverage_by_layer,
                       &plan, &layer_mutexes, &propagation_debug, n_raft_layers, max_bridge_length, write_debug, capture_receiver_influence](
                          const tbb::blocked_range<int>& range) {
                          for (int upper_idx = range.begin(); upper_idx < range.end(); ++upper_idx) {
                              const ContourSupportLayerInput& upper = layers[size_t(upper_idx)];
                              PropagationDebugEntry dbg;
                              if (write_debug) {
                                  dbg.upper_idx      = upper_idx;
                                  dbg.first_lower_idx = upper_idx - 1;
                                  dbg.upper_z        = upper.print_z;
                                  dbg.upper_contours = upper.layer_contours;
                              }
                              if (upper.layer_contours.empty()) {
                                  if (write_debug) {
                                      dbg.status = "skip_empty_upper";
                                      propagation_debug[size_t(upper_idx)] = std::move(dbg);
                                  }
                                  continue;
                              }

                              int current_layer = upper_idx - 1;
                              if (current_layer < int(n_raft_layers)) {
                                  if (write_debug) {
                                      dbg.status = "skip_raft";
                                      propagation_debug[size_t(upper_idx)] = std::move(dbg);
                                  }
                                  continue;
                              }

                              const ContourSupportLayerInput& first_print_layer = layers[size_t(current_layer)];
                              if (write_debug)
                                  dbg.first_lower_supported = original_supported_by_layer[size_t(current_layer)];
                              if (first_print_layer.line_width <= 0) {
                                  if (write_debug) {
                                      dbg.status = "skip_invalid_lower";
                                      propagation_debug[size_t(upper_idx)] = std::move(dbg);
                                  }
                                  continue;
                              }

                              Polylines current_paths = tree_contour_paths_requiring_support(
                                  upper.layer_contours, original_supported_by_layer[size_t(current_layer)],
                                  first_print_layer.line_width, max_bridge_length);
                              if (write_debug)
                                  dbg.initial_requiring_support = current_paths;

                              struct ContourPatchTrailEntry {
                                  int       layer_idx {-1};
                                  Polylines patch_paths;
                                  Polylines paths_to_support;
                              };
                              std::vector<ContourPatchTrailEntry> patch_trail;

                              while (!current_paths.empty() && current_layer >= int(n_raft_layers)) {
                                  const ContourSupportLayerInput& print_layer = layers[size_t(current_layer)];
                                  PropagationStepDebugEntry step_dbg;
                                  if (write_debug) {
                                      step_dbg.layer_idx          = current_layer;
                                      step_dbg.z                  = print_layer.print_z;
                                      step_dbg.requiring_support  = current_paths;
                                  }
                                  if (print_layer.line_width <= 0) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "invalid_layer";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }

                                  clip_contour_support_paths_from_model_region(current_paths, print_layer.model_region);
                                  if (write_debug)
                                      step_dbg.after_model_clip = current_paths;
                                  filter_short_contour_support_paths(current_paths, 2.0 * double(print_layer.line_width));
                                  if (write_debug)
                                      step_dbg.after_short_filter = current_paths;
                                  if (current_paths.empty()) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "empty_after_short_filter";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }

                                  Polylines patch_paths = current_paths;
                                  if (write_debug)
                                      step_dbg.patch_candidates = patch_paths;
                                  const Polygons& same_layer_surface_coverage =
                                      support_surface_coverage_by_layer[size_t(current_layer)];
                                  if (write_debug)
                                      step_dbg.same_layer_surface_coverage = same_layer_surface_coverage;
                                  Polylines independent_anchors = print_layer.layer_contours;
                                  if (!same_layer_surface_coverage.empty())
                                      append(independent_anchors, intersection_pl(patch_paths, same_layer_surface_coverage));
                                  if (write_debug)
                                      step_dbg.same_layer_anchors = independent_anchors;
                                  const double max_independent_short_length = 4.0 * double(print_layer.line_width);
                                  filter_short_independent_contour_support_paths(
                                      patch_paths, independent_anchors, max_independent_short_length,
                                      double(print_layer.line_width));
                                  if (write_debug)
                                      step_dbg.after_independent_filter = patch_paths;
                                  if (patch_paths.empty()) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "empty_after_independent_filter";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }

                                  Polylines paths_to_support = patch_paths;
                                  if (write_debug)
                                      step_dbg.to_support_initial = paths_to_support;

                                  // A support surface printed at this Z glues the overlapping part of the repair path.
                                  // Only the part outside its half-line-width-expanded footprint needs lower support.
                                  if (!same_layer_surface_coverage.empty())
                                      paths_to_support = diff_pl(paths_to_support, same_layer_surface_coverage);
                                  if (write_debug)
                                      step_dbg.after_surface_adhesion = paths_to_support;

                                  // Only short and direct same-layer attachments are allowed to stop propagation.
                                  // Long or winding glued paths still need lower support.
                                  filter_tree_same_layer_bridgeable_paths(
                                      paths_to_support, print_layer.layer_contours, print_layer.line_width, max_bridge_length);
                                  if (write_debug)
                                      step_dbg.after_same_layer_filter = paths_to_support;
                                  const double max_nonpropagating_free_length =
                                      std::max(3.0 * double(print_layer.line_width), 0.4 * max_bridge_length);
                                  filter_short_free_contour_support_paths(paths_to_support, max_nonpropagating_free_length,
                                                                          double(print_layer.line_width));
                                  if (write_debug)
                                      step_dbg.after_free_filter = paths_to_support;
                                  clip_contour_support_paths_from_model_region(paths_to_support, print_layer.model_region);
                                  if (write_debug)
                                      step_dbg.after_to_support_model_clip = paths_to_support;
                                  filter_short_contour_support_paths(paths_to_support, 2.0 * double(print_layer.line_width));
                                  if (write_debug)
                                      step_dbg.to_support_final = paths_to_support;

                                  patch_trail.push_back({current_layer, patch_paths, paths_to_support});

                                  if (paths_to_support.empty()) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "supported";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }
                                  if (current_layer == int(n_raft_layers)) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "reached_raft_boundary";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }

                                  const int next_layer = current_layer - 1;
                                  const ContourSupportLayerInput& lower = layers[size_t(next_layer)];
                                  if (lower.line_width <= 0) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "invalid_next_layer";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }

                                  if (write_debug)
                                      step_dbg.next_layer_supported = original_supported_by_layer[size_t(next_layer)];

                                  Polylines next_paths = tree_contour_paths_requiring_support(
                                      paths_to_support, original_supported_by_layer[size_t(next_layer)],
                                      lower.line_width, max_bridge_length);
                                  if (write_debug)
                                      step_dbg.next_requiring_support = next_paths;
                                  if (next_paths.empty()) {
                                      if (write_debug) {
                                          step_dbg.stop_reason = "supported_by_next_layer";
                                          dbg.steps.push_back(std::move(step_dbg));
                                      }
                                      break;
                                  }

                                  if (write_debug) {
                                      step_dbg.stop_reason = "propagate";
                                      dbg.steps.push_back(std::move(step_dbg));
                                  }

                                  current_paths = std::move(next_paths);
                                  current_layer = next_layer;
                              }

                              if (capture_receiver_influence) {
                                  // Protect only accepted repair trails, before cleanup can
                                  // remove overlapping pieces. Discarded remote candidates
                                  // must not acquire protection from another island's repair.
                                  // Two bead widths cover the one-width attachment search
                                  // plus both bead radii. Square CAPS also cover anchors
                                  // beyond an open endpoint; joins alone would miss them.
                                  const auto protect = [&](size_t index, const Polylines& paths, coord_t source_width) {
                                      if (paths.empty()) return;
                                      const float radius = float(2.0 * std::max(source_width, layers[index].line_width) + SCALED_EPSILON);
                                      Polygons influence = offset(paths, radius, ClipperLib::jtSquare,
                                          DefaultLineMiterLimit, ClipperLib::etOpenSquare);
                                      std::lock_guard<std::mutex> lock(layer_mutexes[index]);
                                      append(plan.repair_influence_by_layer[index], std::move(influence));
                                  };
                                  for (const auto& entry : patch_trail) {
                                      const auto index = size_t(entry.layer_idx);
                                      const auto width = layers[index].line_width;
                                      protect(index, entry.patch_paths, width);
                                      if (index > n_raft_layers) protect(index - 1, entry.patch_paths, width);
                                      if (index + 1 < layers.size()) protect(index + 1, entry.patch_paths, width);
                                  }
                              }
                              for (ContourPatchTrailEntry& entry : patch_trail) {
                                  std::lock_guard<std::mutex> lock(layer_mutexes[size_t(entry.layer_idx)]);
                                  append(plan.patch_paths_by_layer[size_t(entry.layer_idx)], std::move(entry.patch_paths));
                                  append(plan.paths_to_support_by_layer[size_t(entry.layer_idx)], std::move(entry.paths_to_support));
                              }
                              if (write_debug) {
                                  dbg.committed = !patch_trail.empty();
                                  dbg.status    = current_paths.empty() ? "no_repair_needed" :
                                                  patch_trail.empty()   ? "discarded" : "committed";
                                  propagation_debug[size_t(upper_idx)] = std::move(dbg);
                              }
                          }
                      });

    tbb::parallel_for(tbb::blocked_range<size_t>(n_raft_layers, layers.size()),
                      [&layers, &support_surface_coverage_by_layer, &plan, &cleanup_debug, write_debug, capture_receiver_influence](
                          const tbb::blocked_range<size_t>& range) {
                          for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                              const coord_t line_width = layers[layer_idx].line_width;
                              if (capture_receiver_influence) {
                                  auto& influence = plan.repair_influence_by_layer[layer_idx];
                                  if (!influence.empty()) influence = union_safety_offset(influence);
                              }
                              Polylines cleaned = std::move(plan.patch_paths_by_layer[layer_idx]);
                              if (write_debug) {
                                  cleanup_debug[layer_idx].z           = layers[layer_idx].print_z;
                                  cleanup_debug[layer_idx].patch_input = cleaned;
                              }
                              if (!cleaned.empty()) {
                                  clip_contour_support_paths_from_model_region(cleaned, layers[layer_idx].model_region);
                                  if (write_debug)
                                      cleanup_debug[layer_idx].patch_after_model_clip = cleaned;
                                  if (!support_surface_coverage_by_layer[layer_idx].empty())
                                      cleaned = diff_pl(cleaned, support_surface_coverage_by_layer[layer_idx]);
                                  if (write_debug)
                                      cleanup_debug[layer_idx].patch_after_surface_clip = cleaned;
                                  remove_overlapping_contour_support_paths(cleaned, line_width / 2);
                                  if (write_debug)
                                      cleanup_debug[layer_idx].patch_after_overlap_remove = cleaned;
                                  Polylines independent_anchors = layers[layer_idx].layer_contours;
                                  if (!support_surface_coverage_by_layer[layer_idx].empty())
                                      append(independent_anchors,
                                             to_polylines(support_surface_coverage_by_layer[layer_idx]));
                                  filter_short_independent_contour_support_paths(cleaned, independent_anchors,
                                                                                 4.0 * double(line_width), double(line_width));
                                  if (write_debug)
                                      cleanup_debug[layer_idx].patch_after_independent_filter = cleaned;
                                  filter_short_contour_support_paths(cleaned, 2.0 * double(line_width));
                              }
                              if (write_debug)
                                  cleanup_debug[layer_idx].patch_final = cleaned;
                              Polylines cleaned_to_support = std::move(plan.paths_to_support_by_layer[layer_idx]);
                              if (write_debug)
                                  cleanup_debug[layer_idx].to_support_input = cleaned_to_support;
                              if (!cleaned_to_support.empty()) {
                                  clip_contour_support_paths_from_model_region(cleaned_to_support, layers[layer_idx].model_region);
                                  if (write_debug)
                                      cleanup_debug[layer_idx].to_support_after_model_clip = cleaned_to_support;
                                  remove_overlapping_contour_support_paths(cleaned_to_support, line_width / 2);
                                  if (write_debug)
                                      cleanup_debug[layer_idx].to_support_after_overlap_remove = cleaned_to_support;
                                  filter_short_independent_contour_support_paths(
                                      cleaned_to_support, layers[layer_idx].layer_contours,
                                                                                 4.0 * double(line_width), double(line_width));
                                  if (write_debug)
                                      cleanup_debug[layer_idx].to_support_after_independent_filter = cleaned_to_support;
                                  filter_short_contour_support_paths(cleaned_to_support, 2.0 * double(line_width));
                              }
                              if (write_debug)
                                  cleanup_debug[layer_idx].to_support_final = cleaned_to_support;
                              plan.patch_paths_by_layer[layer_idx] = std::move(cleaned);
                              plan.paths_to_support_by_layer[layer_idx] = std::move(cleaned_to_support);
                          }
                      });

    if (write_debug) {
        boost::filesystem::create_directories("C:/temp");
        const std::string json_path = "C:/temp/tree_contour_repair_debug.json";
        std::ofstream f(json_path, std::ios::trunc);
        if (!f.is_open()) {
            fprintf(stderr, "[tree_contour_repair_debug] ERROR: cannot open %s\n", json_path.c_str());
        } else {
            fprintf(stderr, "[tree_contour_repair_debug] writing %s\n", json_path.c_str());
            auto write_pts = [&](const Points& pts, bool close) {
                f << "[";
                for (size_t i = 0; i < pts.size(); ++i) {
                    if (i)
                        f << ",";
                    f << "[" << std::fixed << std::setprecision(3) << unscale<double>(pts[i].x()) << ","
                      << unscale<double>(pts[i].y()) << "]";
                }
                if (close && !pts.empty())
                    f << ",[" << unscale<double>(pts.front().x()) << "," << unscale<double>(pts.front().y()) << "]";
                f << "]";
            };
            auto write_polylines = [&](const Polylines& polylines) {
                f << "[";
                for (size_t i = 0; i < polylines.size(); ++i) {
                    if (i)
                        f << ",";
                    write_pts(polylines[i].points, false);
                }
                f << "]";
            };
            auto write_polygons = [&](const Polygons& polygons) {
                f << "[";
                for (size_t i = 0; i < polygons.size(); ++i) {
                    if (i)
                        f << ",";
                    write_pts(polygons[i].points, true);
                }
                f << "]";
            };
            auto write_polyline_stage = [&](const char* name, const Polylines& polylines, bool& first) {
                if (!first)
                    f << ",";
                first = false;
                f << "\"" << name << "\":";
                write_polylines(polylines);
            };

            f << "{\"layer_preparation\":[\n";
            for (size_t layer_idx = 0; layer_idx < layer_debug.size(); ++layer_idx) {
                const LayerDebugEntry& e = layer_debug[layer_idx];
                if (layer_idx)
                    f << ",\n";
                f << "{\"layer_idx\":" << layer_idx << ",\"z\":" << std::fixed << std::setprecision(3) << e.z
                  << ",\"stages\":{\"legal_region\":";
                write_polygons(e.legal_region);
                f << ",\"input_contours\":";
                write_polylines(e.input_contours);
                f << ",\"generated_contours\":";
                write_polylines(e.generated_contours);
                f << ",\"support_surface_paths\":";
                write_polylines(e.support_surface_paths);
                f << ",\"support_surface_region\":";
                write_polygons(e.support_surface_region);
                f << ",\"model_support_from_below\":";
                write_polygons(e.model_support_from_below);
                f << ",\"original_supported\":";
                write_polygons(e.original_supported);
                f << "}}";
            }

            f << "\n],\"propagations\":[\n";
            bool first_propagation = true;
            for (size_t upper_idx = size_t(begin_upper); upper_idx < propagation_debug.size(); ++upper_idx) {
                const PropagationDebugEntry& e = propagation_debug[upper_idx];
                if (!first_propagation)
                    f << ",\n";
                first_propagation = false;
                f << "{\"upper_idx\":" << e.upper_idx << ",\"first_lower_idx\":" << e.first_lower_idx
                  << ",\"upper_z\":" << std::fixed << std::setprecision(3) << e.upper_z << ",\"status\":\""
                  << e.status << "\",\"committed\":" << (e.committed ? "true" : "false") << ",\"stages\":{";
                bool first_stage = true;
                write_polyline_stage("upper_contours", e.upper_contours, first_stage);
                if (!first_stage)
                    f << ",";
                first_stage = false;
                f << "\"first_lower_supported\":";
                write_polygons(e.first_lower_supported);
                write_polyline_stage("initial_requiring_support", e.initial_requiring_support, first_stage);
                f << "},\"steps\":[";
                for (size_t step_idx = 0; step_idx < e.steps.size(); ++step_idx) {
                    const PropagationStepDebugEntry& step = e.steps[step_idx];
                    if (step_idx)
                        f << ",";
                    f << "{\"layer_idx\":" << step.layer_idx << ",\"z\":" << std::fixed << std::setprecision(3) << step.z
                      << ",\"stop_reason\":\"" << step.stop_reason << "\",\"stages\":{";
                    bool first_step_stage = true;
                    write_polyline_stage("requiring_support", step.requiring_support, first_step_stage);
                    write_polyline_stage("after_model_clip", step.after_model_clip, first_step_stage);
                    write_polyline_stage("after_short_filter", step.after_short_filter, first_step_stage);
                    write_polyline_stage("patch_candidates", step.patch_candidates, first_step_stage);
                    write_polyline_stage("same_layer_anchors", step.same_layer_anchors, first_step_stage);
                    if (!first_step_stage)
                        f << ",";
                    f << "\"same_layer_surface_coverage\":";
                    write_polygons(step.same_layer_surface_coverage);
                    first_step_stage = false;
                    write_polyline_stage("after_independent_filter", step.after_independent_filter, first_step_stage);
                    write_polyline_stage("to_support_initial", step.to_support_initial, first_step_stage);
                    write_polyline_stage("after_surface_adhesion", step.after_surface_adhesion, first_step_stage);
                    write_polyline_stage("after_same_layer_filter", step.after_same_layer_filter, first_step_stage);
                    write_polyline_stage("after_free_filter", step.after_free_filter, first_step_stage);
                    write_polyline_stage("after_to_support_model_clip", step.after_to_support_model_clip, first_step_stage);
                    write_polyline_stage("to_support_final", step.to_support_final, first_step_stage);
                    if (!first_step_stage)
                        f << ",";
                    f << "\"next_layer_supported\":";
                    write_polygons(step.next_layer_supported);
                    first_step_stage = false;
                    write_polyline_stage("next_requiring_support", step.next_requiring_support, first_step_stage);
                    f << "}}";
                }
                f << "]}";
            }

            f << "\n],\"cleanup\":[\n";
            bool first_cleanup = true;
            for (size_t layer_idx = n_raft_layers; layer_idx < cleanup_debug.size(); ++layer_idx) {
                const CleanupDebugEntry& e = cleanup_debug[layer_idx];
                if (!first_cleanup)
                    f << ",\n";
                first_cleanup = false;
                f << "{\"layer_idx\":" << layer_idx << ",\"z\":" << std::fixed << std::setprecision(3) << e.z
                  << ",\"stages\":{";
                bool first_stage = true;
                write_polyline_stage("patch_input", e.patch_input, first_stage);
                write_polyline_stage("patch_after_model_clip", e.patch_after_model_clip, first_stage);
                write_polyline_stage("patch_after_surface_clip", e.patch_after_surface_clip, first_stage);
                write_polyline_stage("patch_after_overlap_remove", e.patch_after_overlap_remove, first_stage);
                write_polyline_stage("patch_after_independent_filter", e.patch_after_independent_filter, first_stage);
                write_polyline_stage("patch_final", e.patch_final, first_stage);
                write_polyline_stage("to_support_input", e.to_support_input, first_stage);
                write_polyline_stage("to_support_after_model_clip", e.to_support_after_model_clip, first_stage);
                write_polyline_stage("to_support_after_overlap_remove", e.to_support_after_overlap_remove, first_stage);
                write_polyline_stage("to_support_after_independent_filter", e.to_support_after_independent_filter, first_stage);
                write_polyline_stage("to_support_final", e.to_support_final, first_stage);
                f << "}}";
            }
            f << "\n]}\n";
            fprintf(stderr, "[tree_contour_repair_debug] done\n");
        }
    }

    return plan;
}

// Discard only whole mask polygons outside the actual anchor bounds. Preserve
// both the retained polygon order and the original open-path intersection.
static Polylines intersect_contour_support_anchors(const Polylines& anchors, const Polygons& supported)
{
    BoundingBox bounds;
    // Merge individual points: a horizontal/vertical Polyline box may be undefined.
    for (const Polyline& path : anchors)
        for (const Point& point : path.points)
            bounds.merge(point);
    if (!bounds.defined)
        return intersection_pl(anchors, supported);
    bounds = bounds.inflated(SCALED_EPSILON);

    Polygons candidates;
    candidates.reserve(supported.size());
    for (const Polygon& polygon : supported)
        if (bounds.overlap(get_extents(polygon)))
            candidates.push_back(polygon);
    return intersection_pl(anchors, candidates);
}

ContourSupportPlan plan_contour_support_paths(std::vector<ContourSupportLayerInput> layers,
                                               size_t n_raft_layers,
                                               double max_bridge_length,
                                               bool include_layer_contours_as_demand,
                                               bool write_debug)
{
    ContourSupportPlan plan;
    plan.patch_paths_by_layer.resize(layers.size());
    plan.paths_to_support_by_layer.resize(layers.size());
    if (layers.empty())
        return plan;

    for (ContourSupportLayerInput& layer : layers) {
        if (!layer.legal_region.empty()) {
            layer.layer_contours.clear();
            append_centerline_contours_for_support_plan(
                layer.layer_contours, layer.legal_region, layer.line_width);
        }
    }
    struct PreparedLowerSupport {
        bool      ready {false};
        Polylines contours;
        Polygons  supported;
    };

    const auto prepare_lower_support = [](const ContourSupportLayerInput& lower,
                                          Polylines& lower_contours,
                                          Polygons& lower_supported) {
        append(lower_contours, lower.layer_contours);
        append(lower_contours, lower.printed_paths);
        if (!lower_contours.empty()) {
            // lower_contours are centerlines of already printed support paths. Use half
            // a line width to model their physical coverage; bridge/free-length filters
            // below decide which longer unsupported contour spans may be left unpropagated.
            const coord_t reach = lower.line_width / 2;
            lower_supported = offset(
                lower_contours, reach, ClipperLib::jtRound, scaled<float>(0.01));
        }
    };

    const auto has_known_upper_demand =
        [include_layer_contours_as_demand](const ContourSupportLayerInput& upper) {
            return (include_layer_contours_as_demand && !upper.layer_contours.empty()) ||
                   !upper.paths_to_support.empty() || !upper.input_paths.empty();
        };

    std::vector<PreparedLowerSupport> prepared_lower_support(layers.size());
    if (n_raft_layers < layers.size() - 1) {
        const size_t first_upper_idx = n_raft_layers + 1;
        tbb::parallel_for(
            tbb::blocked_range<size_t>(first_upper_idx, layers.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t upper_idx = range.begin(); upper_idx < range.end(); ++upper_idx) {
                    const size_t lower_idx = upper_idx - 1;
                    const ContourSupportLayerInput& upper = layers[upper_idx];
                    const ContourSupportLayerInput& lower = layers[lower_idx];

                    if (!upper.valid || !lower.valid || lower.line_width <= 0 ||
                        !has_known_upper_demand(upper))
                        continue;

                    PreparedLowerSupport& result = prepared_lower_support[lower_idx];
                    prepare_lower_support(lower, result.contours, result.supported);
                    result.ready = true;
                }
            });
    }

    struct PatchDebugEntry {
        int      upper_idx {-1};
        int      lower_idx {-1};
        coordf_t z {0.};
        bool     skip_legal {false};
        bool     skip_upper {false};
        bool     skip_unsupported {false};
        bool     skip_simplified {false};
        bool     propagation_break {false};
        Polygons legal_lower;
        Polylines lower_contours_snap;
        Polygons  lower_supported_snap;
        Polylines upper_contours_snap;
        Polylines input_paths_snap;
        Polygons  unsupported_region_snap;
        Polylines raw_patches_snap;
        Polylines edge_graph_print_snap;
        Polylines edge_graph_bridged_snap;
        std::vector<size_t> edge_graph_round_counts;
        Polylines after_overlap_remove_snap;
        Polylines simplified_patches_snap;
        Polylines to_support_snap;
    };
    std::vector<PatchDebugEntry> dbg_entries;
    if (write_debug)
        dbg_entries.reserve(layers.size());

    for (int upper_idx = int(layers.size()) - 1; upper_idx > int(n_raft_layers); --upper_idx) {
        const size_t lower_idx = size_t(upper_idx - 1);
        ContourSupportLayerInput& upper = layers[size_t(upper_idx)];
        ContourSupportLayerInput& lower = layers[lower_idx];

        PatchDebugEntry dbg;
        if (write_debug) {
            dbg.upper_idx = upper_idx;
            dbg.lower_idx = int(lower_idx);
            dbg.z         = lower.print_z;
            dbg.legal_lower = lower.legal_region;
            append(dbg.lower_contours_snap, lower.layer_contours);
            append(dbg.lower_contours_snap, lower.printed_paths);
            if (include_layer_contours_as_demand)
                append(dbg.upper_contours_snap, upper.layer_contours);
            append(dbg.upper_contours_snap, upper.paths_to_support);
            append(dbg.upper_contours_snap, upper.input_paths);
            dbg.input_paths_snap = upper.input_paths;
        }

        if (!upper.valid || !lower.valid || lower.line_width <= 0) {
            if (write_debug) {
                dbg.skip_legal = true;
                dbg_entries.push_back(std::move(dbg));
            }
            continue;
        }

        Polylines upper_contours;
        if (include_layer_contours_as_demand)
            append(upper_contours, upper.layer_contours);
        append(upper_contours, upper.paths_to_support);
        append(upper_contours, upper.input_paths);
        if (upper_contours.empty()) {
            if (write_debug) {
                dbg.skip_upper = true;
                dbg_entries.push_back(std::move(dbg));
            }
            continue;
        }

        Polylines lower_contours;
        Polygons  lower_supported;
        PreparedLowerSupport& prepared = prepared_lower_support[lower_idx];
        if (prepared.ready) {
            lower_contours  = std::move(prepared.contours);
            lower_supported = std::move(prepared.supported);
        } else {
            prepare_lower_support(lower, lower_contours, lower_supported);
        }

        const coord_t demand_region_radius = lower.line_width / 2;
        const Polygons upper_demand_region =
            offset(upper_contours, demand_region_radius, ClipperLib::jtRound, scaled<float>(0.01));

        Polygons unsupported_region;
        if (lower_supported.empty()) {
            unsupported_region = upper_demand_region;
        } else {
            unsupported_region = diff_clipped(upper_demand_region, lower_supported);
        }

        const double min_unsupported_area = sqr(double(lower.line_width));
        if (!unsupported_region.empty() && area(unsupported_region) < min_unsupported_area) {
            if (write_debug) {
                dbg.skip_unsupported        = true;
                dbg.lower_supported_snap    = lower_supported;
                dbg.unsupported_region_snap = std::move(unsupported_region);
                dbg_entries.push_back(std::move(dbg));
            }
            continue;
        }

        Polylines raw_patches;
        if (!unsupported_region.empty()) {
            raw_patches = intersection_pl(upper_contours, unsupported_region);
        }
        Polylines dbg_edge_graph_print;
        Polylines dbg_edge_graph_bridged;
        std::vector<size_t> dbg_edge_graph_round_counts;
        Polylines dbg_after_overlap;
        if (write_debug) {
            dbg_edge_graph_print = Polylines(raw_patches);
            resolve_contour_support_edge_graph(dbg_edge_graph_print, upper_contours, max_bridge_length,
                                               double(lower.line_width), &dbg_edge_graph_bridged, &dbg_edge_graph_round_counts);
            dbg_after_overlap = dbg_edge_graph_print;
            remove_overlapping_contour_support_paths(dbg_after_overlap, lower.line_width / 2);
        }

        Polylines actual_edge_graph_bridged;
        Polylines patch_paths = simplify_contour_support_patch_paths(
            Polylines(raw_patches), upper_contours, 2.0 * double(lower.line_width), max_bridge_length,
            double(lower.line_width), lower.line_width / 2, &actual_edge_graph_bridged, nullptr);
        const double max_independent_short_length = 4.0 * double(lower.line_width);
        filter_short_independent_contour_support_paths(patch_paths, lower_contours, max_independent_short_length,
                                                       double(lower.line_width));
        Polylines supported_upper_paths;
        if (!lower_supported.empty() && !patch_paths.empty()) {
            const Polygons local_supported = ClipperUtils::clip_clipper_polygons_with_subject_bbox(
                lower_supported, get_extents(upper_contours).inflated(SCALED_EPSILON));
            supported_upper_paths = intersection_pl(upper_contours, local_supported);
        }
        append(supported_upper_paths, std::move(actual_edge_graph_bridged));
        filter_long_contour_paths_near_supported_paths(patch_paths, supported_upper_paths, lower.line_width);
        if (patch_paths.empty()) {
            if (write_debug) {
                dbg.skip_unsupported         = unsupported_region.empty();
                dbg.skip_simplified          = !unsupported_region.empty();
                dbg.lower_supported_snap     = lower_supported;
                dbg.unsupported_region_snap  = unsupported_region;
                dbg.raw_patches_snap         = std::move(raw_patches);
                dbg.edge_graph_print_snap    = std::move(dbg_edge_graph_print);
                dbg.edge_graph_bridged_snap  = std::move(dbg_edge_graph_bridged);
                dbg.edge_graph_round_counts  = std::move(dbg_edge_graph_round_counts);
                dbg.after_overlap_remove_snap = std::move(dbg_after_overlap);
                dbg_entries.push_back(std::move(dbg));
            }
            continue;
        }

        Polylines patch_paths_to_support = patch_paths;
        const double max_nonpropagating_free_length = std::max(3.0 * double(lower.line_width), 0.4 * max_bridge_length);
        if (!upper.supported_anchor_paths.empty() && !lower_supported.empty()) {
            Polylines anchored_input_paths = intersect_contour_support_anchors(upper.supported_anchor_paths, lower_supported);
            filter_contour_support_paths_connected_to_anchors(patch_paths_to_support, anchored_input_paths, double(lower.line_width));
        }
        filter_short_free_contour_support_paths(patch_paths_to_support, max_nonpropagating_free_length, double(lower.line_width));
        // legal_region is only the original tree footprint for this layer.  Extra
        // contour patches may legitimately be outside that footprint, so using it as the
        // propagation bound would stop valid model-outside repairs.  For propagation we only
        // need to prevent paths from continuing into the model itself.
        clip_contour_support_paths_from_model_region(patch_paths_to_support, lower.model_region);
        filter_short_contour_support_paths(patch_paths_to_support, 2.0 * double(lower.line_width));
        filter_small_flat_contour_support_paths(patch_paths_to_support, lower.line_width);
        clip_contour_support_paths_from_model_region(patch_paths, lower.model_region);
        filter_short_contour_support_paths(patch_paths, 2.0 * double(lower.line_width));
        filter_small_flat_contour_support_paths(patch_paths, lower.line_width);
        if (patch_paths.empty())
            continue;

        if (write_debug) {
            dbg.propagation_break        = !patch_paths.empty() && patch_paths_to_support.empty();
            dbg.lower_supported_snap     = lower_supported;
            dbg.unsupported_region_snap  = unsupported_region;
            dbg.raw_patches_snap         = std::move(raw_patches);
            dbg.edge_graph_print_snap    = std::move(dbg_edge_graph_print);
            dbg.edge_graph_bridged_snap  = std::move(dbg_edge_graph_bridged);
            dbg.edge_graph_round_counts  = std::move(dbg_edge_graph_round_counts);
            dbg.after_overlap_remove_snap = std::move(dbg_after_overlap);
            dbg.simplified_patches_snap  = patch_paths;
            dbg.to_support_snap          = patch_paths_to_support;
            dbg_entries.push_back(std::move(dbg));
        }

        append(plan.patch_paths_by_layer[lower_idx], patch_paths);
        append(lower.printed_paths, std::move(patch_paths));
        append(plan.paths_to_support_by_layer[lower_idx], patch_paths_to_support);
        append(lower.paths_to_support, std::move(patch_paths_to_support));
    }

    if (write_debug) {
        fprintf(stderr, "[patch_debug] entries=%zu\n", dbg_entries.size());
        boost::filesystem::create_directories("C:/temp");
        const std::string json_path = "C:/temp/patch_debug.json";
        std::ofstream f(json_path, std::ios::trunc);
        if (!f.is_open()) {
            fprintf(stderr, "[patch_debug] ERROR: cannot open %s\n", json_path.c_str());
        } else {
            fprintf(stderr, "[patch_debug] writing %s\n", json_path.c_str());
            auto write_pts = [&](const Points& pts, bool close) {
                f << "[";
                for (size_t i = 0; i < pts.size(); ++i) {
                    if (i)
                        f << ",";
                    f << "[" << std::fixed << std::setprecision(3) << unscale<double>(pts[i].x()) << ","
                      << unscale<double>(pts[i].y()) << "]";
                }
                if (close && !pts.empty())
                    f << ",[" << unscale<double>(pts[0].x()) << "," << unscale<double>(pts[0].y()) << "]";
                f << "]";
            };
            auto write_polylines = [&](const Polylines& pls) {
                f << "[";
                for (size_t i = 0; i < pls.size(); ++i) {
                    if (i)
                        f << ",";
                    write_pts(pls[i].points, false);
                }
                f << "]";
            };
            auto write_size_values = [&](const std::vector<size_t>& values) {
                f << "[";
                for (size_t i = 0; i < values.size(); ++i) {
                    if (i)
                        f << ",";
                    f << values[i];
                }
                f << "]";
            };
            auto write_polygons = [&](const Polygons& polys) {
                f << "[";
                for (size_t i = 0; i < polys.size(); ++i) {
                    if (i)
                        f << ",";
                    write_pts(polys[i].points, true);
                }
                f << "]";
            };

            f << "{\"layers\":[\n";
            for (size_t ei = 0; ei < dbg_entries.size(); ++ei) {
                const PatchDebugEntry& e = dbg_entries[ei];
                if (ei)
                    f << ",\n";
                const char* st = e.skip_legal        ? "skip_legal" :
                                 e.skip_upper        ? "skip_upper" :
                                 e.skip_unsupported  ? "skip_unsupported" :
                                 e.skip_simplified   ? "skip_simplified" :
                                 e.propagation_break ? "break" : "ok";
                f << "{\"upper_idx\":" << e.upper_idx << ",\"lower_idx\":" << e.lower_idx << ",\"z\":" << std::fixed
                  << std::setprecision(3) << e.z << ",\"status\":\"" << st << "\",\"stages\":{"
                  << "\"legal_lower\":";
                write_polygons(e.legal_lower);
                f << ",\"lower_contours\":";
                write_polylines(e.lower_contours_snap);
                f << ",\"lower_supported\":";
                write_polygons(e.lower_supported_snap);
                f << ",\"upper_contours\":";
                write_polylines(e.upper_contours_snap);
                f << ",\"input_paths\":";
                write_polylines(e.input_paths_snap);
                f << ",\"unsupported_region\":";
                write_polygons(e.unsupported_region_snap);
                f << ",\"raw_patches\":";
                write_polylines(e.raw_patches_snap);
                f << ",\"edge_graph_print\":";
                write_polylines(e.edge_graph_print_snap);
                f << ",\"edge_graph_bridged\":";
                write_polylines(e.edge_graph_bridged_snap);
                f << ",\"edge_graph_rounds\":";
                write_size_values(e.edge_graph_round_counts);
                f << ",\"after_overlap_remove\":";
                write_polylines(e.after_overlap_remove_snap);
                f << ",\"simplified_patches\":";
                write_polylines(e.simplified_patches_snap);
                f << ",\"to_support\":";
                write_polylines(e.to_support_snap);
                f << "}}";
            }
            f << "\n]}\n";
            fprintf(stderr, "[patch_debug] done\n");
        }
    }

    return plan;
}

void fill_expolygons_with_sheath_generate_paths(ExtrusionEntitiesPtr&    dst,
                                                const Polygons&          polygons,
                                                Fill*                    filler,
                                                float                    density,
                                                ExtrusionRole            role,
                                                const Flow&              flow,
                                                const SupportParameters& support_params,
                                                int                      wall_count,
                                                bool                     no_sort)
{
    if (polygons.empty())
        return;

    if (wall_count > 0) {
        if (density == 0 && wall_count == 1) {
            tree_supports_generate_paths(dst, polygons, flow, support_params);
            return;
        }
    } else {
        fill_expolygons_generate_paths(dst, closing_ex(polygons, float(SCALED_EPSILON)), filler, density, role, flow);
        return;
    }

    FillParams fill_params;
    fill_params.density     = density;
    fill_params.dont_adjust = true;

    const double spacing = flow.scaled_spacing();
    // Clip the sheath path to avoid the extruder to get exactly on the first point of the loop.
    const double clip_length = spacing * 0.15;

    for (ExPolygon& expoly : closing_ex(polygons, float(SCALED_EPSILON), float(SCALED_EPSILON + 0.5 * flow.scaled_width()))) {
        // Don't reorder the skirt and its infills.
        std::unique_ptr<ExtrusionEntityCollection> eec;
        if (no_sort) {
            eec          = std::make_unique<ExtrusionEntityCollection>();
            eec->no_sort = true;
        }
        ExtrusionEntitiesPtr& out = no_sort ? eec->entities : dst;
        extrusion_entities_append_paths(out, draw_perimeters(expoly, clip_length), ExtrusionRole::erSupportMaterial, flow.mm3_per_mm(),
                                        flow.width(), flow.height());
        for (int wall = 1; wall < wall_count; ++wall) {
            for (const ExPolygon& inset : offset_ex(expoly, float(-wall * spacing)))
                extrusion_entities_append_paths(out, draw_perimeters(inset, clip_length), erSupportMaterial,
                                                flow.mm3_per_mm(), flow.width(), flow.height());
        }
        if (density > 0)
            fill_expolygons_generate_paths(out, offset_ex(expoly, float(-(wall_count - 1 + 0.4) * spacing)),
                                           filler, fill_params, density, role, flow);
        if (no_sort && !eec->empty())
            dst.emplace_back(eec.release());
    }
}

// Support layers, partially processed.
struct SupportGeneratorLayerExtruded
{
    SupportGeneratorLayerExtruded& operator=(SupportGeneratorLayerExtruded&& rhs)
    {
        this->layer           = rhs.layer;
        this->extrusions      = std::move(rhs.extrusions);
        this->extrusion_sources = std::move(rhs.extrusion_sources);
        this->geometry_source = rhs.geometry_source;
        this->ordinary_interface_only = rhs.ordinary_interface_only;
        this->ordinary_body_shell_program = rhs.ordinary_body_shell_program;
        this->ordinary_body_shell_bucket = rhs.ordinary_body_shell_bucket;
        this->ordinary_body_with_transition = rhs.ordinary_body_with_transition;
        this->organic_tree_base_program = rhs.organic_tree_base_program;
        this->organic_minimum_section_area_mm2 = rhs.organic_minimum_section_area_mm2;
        this->organic_generated_islands = std::move(rhs.organic_generated_islands);
        this->organic_line_width_mm = rhs.organic_line_width_mm;
        this->organic_overhang_rejections = rhs.organic_overhang_rejections;
        this->organic_base_bucket = rhs.organic_base_bucket;
        this->organic_producer_merged = rhs.organic_producer_merged;
        rhs.geometry_source = SupportFlushPathSource::Unknown;
        rhs.ordinary_interface_only = false;
        rhs.ordinary_body_shell_program = false;
        rhs.ordinary_body_shell_bucket = false;
        rhs.ordinary_body_with_transition = false;
        rhs.organic_tree_base_program = false;
        rhs.organic_minimum_section_area_mm2 = 0.;
        rhs.organic_line_width_mm = 0.;
        rhs.organic_overhang_rejections = TreeReceiverRejection::UnknownDependency;
        rhs.organic_base_bucket = false;
        rhs.organic_producer_merged = false;
        m_polygons_to_extrude = std::move(rhs.m_polygons_to_extrude);
        rhs.layer             = nullptr;
        return *this;
    }

    bool empty() const { return layer == nullptr || layer->polygons.empty(); }

    // Record provenance while the original generation buckets are still distinct.
    // In particular, assigning a contact layer to the base bucket must never turn
    // it into BodyInfill merely because its eventual extrusion role is support.
    void set_layer(SupportGeneratorLayer* source_layer, SupportFlushPathSource source)
    {
        layer = source_layer;
        geometry_source = source_layer->flush_source_mixed ? SupportFlushPathSource::Mixed : source;
        ordinary_interface_only = !source_layer->flush_source_mixed &&
            (source == SupportFlushPathSource::TopContact || source == SupportFlushPathSource::BottomContact ||
             source == SupportFlushPathSource::Interface || source == SupportFlushPathSource::InterfaceAsBase ||
             source == SupportFlushPathSource::BaseInterface);
        if (geometry_source == SupportFlushPathSource::BodyInfill && source_layer->layer_type != sltBase)
            geometry_source = SupportFlushPathSource::Unknown;
    }

    void tag_new_extrusions(size_t first, SupportFlushPathSource source)
    {
        assert(first <= extrusions.size());
        extrusion_sources.resize(extrusions.size(), SupportFlushPathSource::Unknown);
        std::fill(extrusion_sources.begin() + first, extrusion_sources.end(), source);
    }

    bool all_extrusions_from(SupportFlushPathSource source) const
    {
        return !extrusions.empty() && extrusion_sources.size() == extrusions.size() &&
            std::all_of(extrusion_sources.begin(), extrusion_sources.end(),
                [source](SupportFlushPathSource item) { return item == source; });
    }

    void set_polygons_to_extrude(Polygons&& polygons)
    {
        if (m_polygons_to_extrude == nullptr)
            m_polygons_to_extrude = std::make_unique<Polygons>(std::move(polygons));
        else
            *m_polygons_to_extrude = std::move(polygons);
    }
    Polygons&       polygons_to_extrude() { return (m_polygons_to_extrude == nullptr) ? layer->polygons : *m_polygons_to_extrude; }
    const Polygons& polygons_to_extrude() const { return (m_polygons_to_extrude == nullptr) ? layer->polygons : *m_polygons_to_extrude; }

    bool could_merge(const SupportGeneratorLayerExtruded& other) const
    {
        return !this->empty() && !other.empty() && std::abs(this->layer->height - other.layer->height) < EPSILON &&
               this->layer->bridging == other.layer->bridging;
    }

    // Merge regions, perform boolean union over the merged polygons.
    void merge(SupportGeneratorLayerExtruded&& other)
    {
        assert(this->could_merge(other));
        // Organic admission records only an unchanged, complete Base
        // bucket. Native merging stays intact, but cannot mint local
        // ownership after contacts or another producer were combined.
        organic_tree_base_program = false;
        organic_minimum_section_area_mm2 = 0.;
        organic_generated_islands.clear();
        organic_line_width_mm = 0.;
        organic_overhang_rejections = TreeReceiverRejection::UnknownDependency;
        organic_base_bucket = organic_base_bucket || other.organic_base_bucket;
        organic_producer_merged = true;
        // Contacts may be unioned into the base before ANY paths exist. Preserve
        // that contamination independently of the surviving layer pointer/type.
        // Already generated paths retain their separate proven source tags.
        ordinary_body_with_transition = false;
        ordinary_interface_only = ordinary_interface_only && other.ordinary_interface_only;
        ordinary_body_shell_bucket = ordinary_body_shell_bucket || other.ordinary_body_shell_bucket;
        if (geometry_source != other.geometry_source) {
            geometry_source = SupportFlushPathSource::Mixed;
            ordinary_body_shell_program = false;
        }
        // 1) Merge the rest polygons to extrude, if there are any.
        if (other.m_polygons_to_extrude != nullptr) {
            if (m_polygons_to_extrude == nullptr) {
                // This layer has no extrusions generated yet, if it has no m_polygons_to_extrude (its area to extrude was not reduced yet).
                assert(this->extrusions.empty());
                m_polygons_to_extrude = std::make_unique<Polygons>(this->layer->polygons);
            }
            Slic3r::polygons_append(*m_polygons_to_extrude, std::move(*other.m_polygons_to_extrude));
            *m_polygons_to_extrude = union_safety_offset(*m_polygons_to_extrude);
            other.m_polygons_to_extrude.reset();
        } else if (m_polygons_to_extrude != nullptr) {
            assert(other.m_polygons_to_extrude == nullptr);
            // The other layer has no extrusions generated yet, if it has no m_polygons_to_extrude (its area to extrude was not reduced yet).
            assert(other.extrusions.empty());
            Slic3r::polygons_append(*m_polygons_to_extrude, other.layer->polygons);
            *m_polygons_to_extrude = union_safety_offset(*m_polygons_to_extrude);
        }
        // 2) Merge the extrusions and their direct-child source sidecars.
        extrusion_sources.resize(extrusions.size(), SupportFlushPathSource::Unknown);
        other.extrusion_sources.resize(other.extrusions.size(), SupportFlushPathSource::Unknown);
        extrusion_sources.insert(extrusion_sources.end(), other.extrusion_sources.begin(), other.extrusion_sources.end());
        other.extrusion_sources.clear();
        this->extrusions.insert(this->extrusions.end(), other.extrusions.begin(), other.extrusions.end());
        other.extrusions.clear();
        if (other.layer->bottom_interface_polygons) {
            if (layer->bottom_interface_polygons)
                *layer->bottom_interface_polygons = union_(*layer->bottom_interface_polygons, *other.layer->bottom_interface_polygons);
            else
                layer->bottom_interface_polygons = std::move(other.layer->bottom_interface_polygons);
        }
        // 3) Merge the infill polygons.
        Slic3r::polygons_append(this->layer->polygons, std::move(other.layer->polygons));
        this->layer->polygons = union_safety_offset(this->layer->polygons);
        other.layer->polygons.clear();
    }

    void polygons_append(Polygons& dst) const
    {
        if (layer != NULL && !layer->polygons.empty())
            Slic3r::polygons_append(dst, layer->polygons);
    }

    // The source layer. It carries the height and extrusion type (bridging / non bridging, extrusion height).
    SupportGeneratorLayer* layer{nullptr};
    // Collect extrusions. They will be exported sorted by the bottom height.
    ExtrusionEntitiesPtr extrusions;
    std::vector<SupportFlushPathSource> extrusion_sources;
    SupportFlushPathSource geometry_source{SupportFlushPathSource::Unknown};
    // Complete native ordinary Base ownership before final height modulation.
    // This fact cannot be reconstructed from a BodyShell tag after caching or
    // from the eventual erSupportMaterial role of a contact/raft extrusion.
    bool ordinary_body_shell_program = false;
    // Retain the generating Base identity even when native merging removes
    // receiver eligibility. Its complete final bucket still needs ownership.
    bool ordinary_body_shell_bucket = false;
    // Only the explicit post-extrusion Base/BaseInterface merge may establish
    // this partition. Unrelated merges and heterogeneous modulation invalidate it.
    bool ordinary_body_with_transition = false;
    bool ordinary_interface_only = false;
    // Separate trusted capabilities; neither is inferred from a tag.
    bool organic_tree_base_program = false;
    // Travels with the complete bucket through native height modulation.
    double organic_minimum_section_area_mm2 = 0.;
    // The generator's outer centerline domains, before inner-wall offsets.
    std::vector<GeneratedOrganicIsland> organic_generated_islands;
    double organic_line_width_mm = 0.;
    TreeReceiverRejection organic_overhang_rejections = TreeReceiverRejection::UnknownDependency;
    // This is a real Base producer even if its final cohort is excluded.
    // Explicit exclusion seals ownership without turning tags into credit.
    bool organic_base_bucket = false;
    bool organic_producer_merged = false;

private:
    // In case the extrusions are non-empty, m_polygons_to_extrude may contain the rest areas yet to be filled by additional support.
    // This is useful mainly for the loop interfaces, which are generated before the zig-zag infills.
    std::unique_ptr<Polygons> m_polygons_to_extrude;
};

typedef std::vector<SupportGeneratorLayerExtruded*> SupportGeneratorLayerExtrudedPtrs;

struct LoopInterfaceProcessor
{
    LoopInterfaceProcessor(coordf_t circle_r) : n_contact_loops(0), circle_radius(circle_r), circle_distance(circle_r * 3.)
    {
        // Shape of the top contact area.
        circle.points.reserve(6);
        for (size_t i = 0; i < 6; ++i) {
            double angle = double(i) * M_PI / 3.;
            circle.points.push_back(Point(circle_radius * cos(angle), circle_radius * sin(angle)));
        }
    }

    // Generate loop contacts at the top_contact_layer,
    // trim the top_contact_layer->polygons with the areas covered by the loops.
    void generate(SupportGeneratorLayerExtruded& top_contact_layer, const Flow& interface_flow_src) const;

    int      n_contact_loops;
    coordf_t circle_radius;
    coordf_t circle_distance;
    Polygon  circle;
};

void LoopInterfaceProcessor::generate(SupportGeneratorLayerExtruded& top_contact_layer, const Flow& interface_flow_src) const
{
    if (n_contact_loops == 0 || top_contact_layer.empty())
        return;

    Flow flow = interface_flow_src.with_height(top_contact_layer.layer->height);

    Polygons overhang_polygons;
    if (top_contact_layer.layer->overhang_polygons != nullptr)
        overhang_polygons = std::move(*top_contact_layer.layer->overhang_polygons);

    // Generate the outermost loop.
    // Find centerline of the external loop (or any other kind of extrusions should the loop be skipped)
    ExPolygons top_contact_expolygons = offset_ex(union_ex(top_contact_layer.layer->polygons), -0.5f * flow.scaled_width());

    // Grid size and bit shifts for quick and exact to/from grid coordinates manipulation.
    coord_t circle_grid_resolution = 1;
    coord_t circle_grid_powerof2   = 0;
    {
        // epsilon to account for rounding errors
        coord_t circle_grid_resolution_non_powerof2 = coord_t(2. * circle_distance + 3.);
        while (circle_grid_resolution < circle_grid_resolution_non_powerof2) {
            circle_grid_resolution <<= 1;
            ++circle_grid_powerof2;
        }
    }

    struct PointAccessor
    {
        const Point* operator()(const Point& pt) const { return &pt; }
    };
    typedef ClosestPointInRadiusLookup<Point, PointAccessor> ClosestPointLookupType;

    Polygons loops0;
    {
        // find centerline of the external loop of the contours
        // Only consider the loops facing the overhang.
        Polygons external_loops;
        // Holes in the external loops.
        Polygons circles;
        Polygons overhang_with_margin = offset(union_ex(overhang_polygons), 0.5f * flow.scaled_width());
        for (ExPolygons::iterator it_contact_expoly = top_contact_expolygons.begin(); it_contact_expoly != top_contact_expolygons.end();
             ++it_contact_expoly) {
            // Store the circle centers placed for an expolygon into a regular grid, hashed by the circle centers.
            ClosestPointLookupType circle_centers_lookup(coord_t(circle_distance - SCALED_EPSILON));
            Points                 circle_centers;
            Point                  center_last;
            // For each contour of the expolygon, start with the outer contour, continue with the holes.
            for (size_t i_contour = 0; i_contour <= it_contact_expoly->holes.size(); ++i_contour) {
                Polygon&     contour        = (i_contour == 0) ? it_contact_expoly->contour : it_contact_expoly->holes[i_contour - 1];
                const Point* seg_current_pt = nullptr;
                coordf_t     seg_current_t  = 0.;
                if (!intersection_pl(contour.split_at_first_point(), overhang_with_margin).empty()) {
                    // The contour is below the overhang at least to some extent.
                    // FIXME ideally one would place the circles below the overhang only.
                    // Walk around the contour and place circles so their centers are not closer than circle_distance from each other.
                    if (circle_centers.empty()) {
                        // Place the first circle.
                        seg_current_pt = &contour.points.front();
                        seg_current_t  = 0.;
                        center_last    = *seg_current_pt;
                        circle_centers_lookup.insert(center_last);
                        circle_centers.push_back(center_last);
                    }
                    for (Points::const_iterator it = contour.points.begin() + 1; it != contour.points.end(); ++it) {
                        // Is it possible to place a circle on this segment? Is it not too close to any of the circles already placed on
                        // this contour?
                        const Point& p1 = *(it - 1);
                        const Point& p2 = *it;
                        // Intersection of a ray (p1, p2) with a circle placed at center_last, with radius of circle_distance.
                        const Vec2d v_seg(coordf_t(p2(0)) - coordf_t(p1(0)), coordf_t(p2(1)) - coordf_t(p1(1)));
                        const Vec2d v_cntr(coordf_t(p1(0) - center_last(0)), coordf_t(p1(1) - center_last(1)));
                        coordf_t    a    = v_seg.squaredNorm();
                        coordf_t    b    = 2. * v_seg.dot(v_cntr);
                        coordf_t    c    = v_cntr.squaredNorm() - circle_distance * circle_distance;
                        coordf_t    disc = b * b - 4. * a * c;
                        if (disc > 0.) {
                            // The circle intersects a ray. Avoid the parts of the segment inside the circle.
                            coordf_t t1 = (-b - sqrt(disc)) / (2. * a);
                            coordf_t t2 = (-b + sqrt(disc)) / (2. * a);
                            coordf_t t0 = (seg_current_pt == &p1) ? seg_current_t : 0.;
                            // Take the lowest t in <t0, 1.>, excluding <t1, t2>.
                            coordf_t t;
                            if (t0 <= t1)
                                t = t0;
                            else if (t2 <= 1.)
                                t = t2;
                            else {
                                // Try the following segment.
                                seg_current_pt = nullptr;
                                continue;
                            }
                            seg_current_pt = &p1;
                            seg_current_t  = t;
                            center_last    = Point(p1(0) + coord_t(v_seg(0) * t), p1(1) + coord_t(v_seg(1) * t));
                            // It has been verified that the new point is far enough from center_last.
                            // Ensure, that it is far enough from all the centers.
                            std::pair<const Point*, coordf_t> circle_closest = circle_centers_lookup.find(center_last);
                            if (circle_closest.first != nullptr) {
                                --it;
                                continue;
                            }
                        } else {
                            // All of the segment is outside the circle. Take the first point.
                            seg_current_pt = &p1;
                            seg_current_t  = 0.;
                            center_last    = p1;
                        }
                        // Place the first circle.
                        circle_centers_lookup.insert(center_last);
                        circle_centers.push_back(center_last);
                    }
                    external_loops.push_back(std::move(contour));
                    for (const Point& center : circle_centers) {
                        circles.push_back(circle);
                        circles.back().translate(center);
                    }
                }
            }
        }
        // Apply a pattern to the external loops.
        loops0 = diff(external_loops, circles);
    }

    Polylines loop_lines;
    {
        // make more loops
        Polygons loop_polygons = loops0;
        for (int i = 1; i < n_contact_loops; ++i)
            polygons_append(loop_polygons,
                            opening(loops0, i * flow.scaled_spacing() + 0.5f * flow.scaled_spacing(), 0.5f * flow.scaled_spacing()));
        // Clip such loops to the side oriented towards the object.
        // Collect split points, so they will be recognized after the clipping.
        // At the split points the clipped pieces will be stitched back together.
        loop_lines.reserve(loop_polygons.size());
        std::unordered_map<Point, int, PointHash> map_split_points;
        for (Polygons::const_iterator it = loop_polygons.begin(); it != loop_polygons.end(); ++it) {
            assert(map_split_points.find(it->first_point()) == map_split_points.end());
            map_split_points[it->first_point()] = -1;
            loop_lines.push_back(it->split_at_first_point());
        }
        loop_lines = intersection_pl(loop_lines, expand(overhang_polygons, scale_(SUPPORT_MATERIAL_MARGIN)));
        // Because a closed loop has been split to a line, loop_lines may contain continuous segments split to 2 pieces.
        // Try to connect them.
        for (int i_line = 0; i_line < int(loop_lines.size()); ++i_line) {
            Polyline& polyline = loop_lines[i_line];
            auto      it       = map_split_points.find(polyline.first_point());
            if (it != map_split_points.end()) {
                // This is a stitching point.
                // If this assert triggers, multiple source polygons likely intersected at this point.
                assert(it->second != -2);
                if (it->second < 0) {
                    // First occurence.
                    it->second = i_line;
                } else {
                    // Second occurence. Join the lines.
                    Polyline& polyline_1st = loop_lines[it->second];
                    assert(polyline_1st.first_point() == it->first || polyline_1st.last_point() == it->first);
                    if (polyline_1st.first_point() == it->first)
                        polyline_1st.reverse();
                    polyline_1st.append(std::move(polyline));
                    it->second = -2;
                }
                continue;
            }
            it = map_split_points.find(polyline.last_point());
            if (it != map_split_points.end()) {
                // This is a stitching point.
                // If this assert triggers, multiple source polygons likely intersected at this point.
                assert(it->second != -2);
                if (it->second < 0) {
                    // First occurence.
                    it->second = i_line;
                } else {
                    // Second occurence. Join the lines.
                    Polyline& polyline_1st = loop_lines[it->second];
                    assert(polyline_1st.first_point() == it->first || polyline_1st.last_point() == it->first);
                    if (polyline_1st.first_point() == it->first)
                        polyline_1st.reverse();
                    polyline.reverse();
                    polyline_1st.append(std::move(polyline));
                    it->second = -2;
                }
            }
        }
        // Remove empty lines.
        remove_degenerate(loop_lines);
    }

    // add the contact infill area to the interface area
    // note that growing loops by $circle_radius ensures no tiny
    // extrusions are left inside the circles; however it creates
    // a very large gap between loops and contact_infill_polygons, so maybe another
    // solution should be found to achieve both goals
    // Store the trimmed polygons into a separate polygon set, so the original infill area remains intact for
    // "modulate by layer thickness".
    top_contact_layer.set_polygons_to_extrude(diff(top_contact_layer.layer->polygons, offset(loop_lines, float(circle_radius * 1.1))));

    // Transform loops into ExtrusionPath objects.
    extrusion_entities_append_paths(top_contact_layer.extrusions, std::move(loop_lines), ExtrusionRole::erSupportMaterialInterface,
                                    flow.mm3_per_mm(), flow.width(), flow.height());
}

#ifdef SLIC3R_DEBUG
static std::string dbg_index_to_color(int idx)
{
    if (idx < 0)
        return "yellow";
    idx = idx % 3;
    switch (idx) {
    case 0: return "red";
    case 1: return "green";
    default: return "blue";
    }
}
#endif /* SLIC3R_DEBUG */

// When extruding a bottom interface layer over an object, the bottom interface layer is extruded in a thin air, therefore
// it is being extruded with a bridging flow to not shrink excessively (the die swell effect).
// Tiny extrusions are better avoided and it is always better to anchor the thread to an existing support structure if possible.
// Therefore the bottom interface spots are expanded a bit. The expanded regions may overlap with another bottom interface layers,
// leading to over extrusion, where they overlap. The over extrusion is better avoided as it often makes the interface layers
// to stick too firmly to the object.
//
// Modulate thickness (increase bottom_z) of extrusions_in_out generated for this_layer
// if they overlap with overlapping_layers, whose print_z is above this_layer.bottom_z() and below this_layer.print_z.
static void modulate_extrusion_by_overlapping_layers(
    // Extrusions generated for this_layer.
    ExtrusionEntitiesPtr&        extrusions_in_out,
    const SupportGeneratorLayer& this_layer,
    // Multiple layers overlapping with this_layer, sorted bottom up.
    const SupportGeneratorLayersPtr& overlapping_layers,
    std::vector<SupportFlushPathSource>& extrusion_sources)
{
    size_t n_overlapping_layers = overlapping_layers.size();
    if (n_overlapping_layers == 0 || extrusions_in_out.empty())
        // The extrusions do not overlap with any other extrusion.
        return;

    // The modulation below may flatten existing ordered collections and reconnect
    // fragments using geometric proximity. A heterogeneous batch no longer proves
    // which protected source owns a resulting fragment: reject that whole batch.
    // Homogeneous ordinary-body input keeps its tag without changing the geometry
    // algorithm. Residual fragments without an original path owner remain Mixed.
    const SupportFlushPathSource modulated_source = extrusion_sources.size() != extrusions_in_out.size() ?
        SupportFlushPathSource::Unknown :
        (std::all_of(extrusion_sources.begin(), extrusion_sources.end(), [&](SupportFlushPathSource source) {
            return source == extrusion_sources.front();
        }) ? extrusion_sources.front() : SupportFlushPathSource::Mixed);

    // Get the initial extrusion parameters.
    ExtrusionPath* extrusion_path_template = dynamic_cast<ExtrusionPath*>(extrusions_in_out.front());
    assert(extrusion_path_template != nullptr);
    if (extrusion_path_template == nullptr)
        return;
    ExtrusionRole extrusion_role  = extrusion_path_template->role();
    float         extrusion_width = extrusion_path_template->width;

    struct ExtrusionPathFragment
    {
        ExtrusionPathFragment() : mm3_per_mm(-1), width(-1), height(-1) {};
        ExtrusionPathFragment(double mm3_per_mm, float width, float height) : mm3_per_mm(mm3_per_mm), width(width), height(height) {};

        Polylines polylines;
        double    mm3_per_mm;
        float     width;
        float     height;
    };

    // Split the extrusions by the overlapping layers, reduce their extrusion rate.
    // The last path_fragment is from this_layer.
    std::vector<ExtrusionPathFragment> path_fragments(n_overlapping_layers + 1, ExtrusionPathFragment(extrusion_path_template->mm3_per_mm,
                                                                                                      extrusion_path_template->width,
                                                                                                      extrusion_path_template->height));
    // Don't use it, it will be released.
    extrusion_path_template = nullptr;

#ifdef SLIC3R_DEBUG
    static int iRun = 0;
    ++iRun;
    BoundingBox bbox;
    for (size_t i_overlapping_layer = 0; i_overlapping_layer < n_overlapping_layers; ++i_overlapping_layer) {
        const SupportGeneratorLayer& overlapping_layer = *overlapping_layers[i_overlapping_layer];
        bbox.merge(get_extents(overlapping_layer.polygons));
    }
    for (ExtrusionEntitiesPtr::const_iterator it = extrusions_in_out.begin(); it != extrusions_in_out.end(); ++it) {
        ExtrusionPath* path = dynamic_cast<ExtrusionPath*>(*it);
        assert(path != nullptr);
        bbox.merge(get_extents(path->polyline));
    }
    SVG         svg(debug_out_path("support-fragments-%d-%lf.svg", iRun, this_layer.print_z).c_str(), bbox);
    const float transparency = 0.5f;
    // Filled polygons for the overlapping regions.
    svg.draw(union_ex(this_layer.polygons), dbg_index_to_color(-1), transparency);
    for (size_t i_overlapping_layer = 0; i_overlapping_layer < n_overlapping_layers; ++i_overlapping_layer) {
        const SupportGeneratorLayer& overlapping_layer = *overlapping_layers[i_overlapping_layer];
        svg.draw(union_ex(overlapping_layer.polygons), dbg_index_to_color(int(i_overlapping_layer)), transparency);
    }
    // Contours of the overlapping regions.
    svg.draw(to_polylines(this_layer.polygons), dbg_index_to_color(-1), scale_(0.2));
    for (size_t i_overlapping_layer = 0; i_overlapping_layer < n_overlapping_layers; ++i_overlapping_layer) {
        const SupportGeneratorLayer& overlapping_layer = *overlapping_layers[i_overlapping_layer];
        svg.draw(to_polylines(overlapping_layer.polygons), dbg_index_to_color(int(i_overlapping_layer)), scale_(0.1));
    }
    // Fill extrusion, the source.
    for (ExtrusionEntitiesPtr::const_iterator it = extrusions_in_out.begin(); it != extrusions_in_out.end(); ++it) {
        ExtrusionPath* path = dynamic_cast<ExtrusionPath*>(*it);
        std::string    color_name;
        switch ((it - extrusions_in_out.begin()) % 9) {
        case 0: color_name = "magenta"; break;
        case 1: color_name = "deepskyblue"; break;
        case 2: color_name = "coral"; break;
        case 3: color_name = "goldenrod"; break;
        case 4: color_name = "orange"; break;
        case 5: color_name = "olivedrab"; break;
        case 6: color_name = "blueviolet"; break;
        case 7: color_name = "brown"; break;
        default: color_name = "orchid"; break;
        }
        svg.draw(path->polyline, color_name, scale_(0.2));
    }
#endif /* SLIC3R_DEBUG */

    // End points of the original paths.
    std::vector<std::pair<Point, Point>> path_ends;
    // Collect the paths of this_layer.
    {
        Polylines& polylines = path_fragments.back().polylines;
        for (ExtrusionEntity* ee : extrusions_in_out) {
            if (ExtrusionEntityCollection* collection = dynamic_cast<ExtrusionEntityCollection*>(ee)) {
                for (size_t i = 0; i < collection->entities.size(); i++) {
                    if (ExtrusionPath* path = dynamic_cast<ExtrusionPath*>(collection->entities[i])) {
                        polylines.emplace_back(Polyline(std::move(path->polyline)));
                        path_ends.emplace_back(std::pair<Point, Point>(polylines.back().points.front(), polylines.back().points.back()));
                        delete path;
                    }
                }
            } else if (const ExtrusionPath* path = dynamic_cast<ExtrusionPath*>(ee)) {
                polylines.emplace_back(Polyline(std::move(path->polyline)));
                path_ends.emplace_back(std::pair<Point, Point>(polylines.back().points.front(), polylines.back().points.back()));
                delete path;
            } else if (const ExtrusionMultiPath* multipath = dynamic_cast<ExtrusionMultiPath*>(ee)) {
                for (const ExtrusionPath& path : multipath->paths) {
                    polylines.emplace_back(Polyline(std::move(path.polyline)));
                    path_ends.emplace_back(std::pair<Point, Point>(polylines.back().points.front(), polylines.back().points.back()));
                }
            }
        }
    }
    // Destroy the original extrusion paths, their polylines were moved to path_fragments already.
    // This will be the destination for the new paths.
    extrusions_in_out.clear();

    // Fragment the path segments by overlapping layers. The overlapping layers are sorted by an increasing print_z.
    // Trim by the highest overlapping layer first.
    for (int i_overlapping_layer = int(n_overlapping_layers) - 1; i_overlapping_layer >= 0; --i_overlapping_layer) {
        const SupportGeneratorLayer& overlapping_layer = *overlapping_layers[i_overlapping_layer];
        ExtrusionPathFragment&       frag              = path_fragments[i_overlapping_layer];
        Polygons                     polygons_trimming = offset(union_ex(overlapping_layer.polygons), float(scale_(0.5 * extrusion_width)));
        frag.polylines                                 = intersection_pl(path_fragments.back().polylines, polygons_trimming);
        path_fragments.back().polylines                = diff_pl(path_fragments.back().polylines, polygons_trimming);
        // Adjust the extrusion parameters for a reduced layer height and a non-bridging flow (nozzle_dmr = -1, does not matter).
        assert(this_layer.print_z > overlapping_layer.print_z);
        frag.height     = float(this_layer.print_z - overlapping_layer.print_z);
        frag.mm3_per_mm = Flow(frag.width, frag.height, -1.f).mm3_per_mm();
#ifdef SLIC3R_DEBUG
        svg.draw(frag.polylines, dbg_index_to_color(i_overlapping_layer), scale_(0.1));
#endif /* SLIC3R_DEBUG */
    }

#ifdef SLIC3R_DEBUG
    svg.draw(path_fragments.back().polylines, dbg_index_to_color(-1), scale_(0.1));
    svg.Close();
#endif /* SLIC3R_DEBUG */

    // Now chain the split segments using hashing and a nearly exact match, maintaining the order of segments.
    // Create a single ExtrusionPath or ExtrusionEntityCollection per source ExtrusionPath.
    // Map of fragment start/end points to a pair of <i_overlapping_layer, i_polyline_in_layer>
    // Because a non-exact matching is used for the end points, a multi-map is used.
    // As the clipper library may reverse the order of some clipped paths, store both ends into the map.
    struct ExtrusionPathFragmentEnd
    {
        ExtrusionPathFragmentEnd(size_t alayer_idx, size_t apolyline_idx, bool ais_start)
            : layer_idx(alayer_idx), polyline_idx(apolyline_idx), is_start(ais_start)
        {}
        size_t layer_idx;
        size_t polyline_idx;
        bool   is_start;
    };
    class ExtrusionPathFragmentEndPointAccessor
    {
    public:
        ExtrusionPathFragmentEndPointAccessor(const std::vector<ExtrusionPathFragment>& path_fragments) : m_path_fragments(path_fragments)
        {}
        // Return an end point of a fragment, or nullptr if the fragment has been consumed already.
        const Point* operator()(const ExtrusionPathFragmentEnd& fragment_end) const
        {
            const Polyline& polyline = m_path_fragments[fragment_end.layer_idx].polylines[fragment_end.polyline_idx];
            return polyline.points.empty() ? nullptr : (fragment_end.is_start ? &polyline.points.front() : &polyline.points.back());
        }

    private:
        ExtrusionPathFragmentEndPointAccessor& operator=(const ExtrusionPathFragmentEndPointAccessor&) { return *this; }

        const std::vector<ExtrusionPathFragment>& m_path_fragments;
    };
    const coord_t search_radius = 7;
    ClosestPointInRadiusLookup<ExtrusionPathFragmentEnd, ExtrusionPathFragmentEndPointAccessor>
        map_fragment_starts(search_radius, ExtrusionPathFragmentEndPointAccessor(path_fragments));
    for (size_t i_overlapping_layer = 0; i_overlapping_layer <= n_overlapping_layers; ++i_overlapping_layer) {
        const Polylines& polylines = path_fragments[i_overlapping_layer].polylines;
        for (size_t i_polyline = 0; i_polyline < polylines.size(); ++i_polyline) {
            // Map a starting point of a polyline to a pair of <layer, polyline>
            if (polylines[i_polyline].points.size() >= 2) {
                map_fragment_starts.insert(ExtrusionPathFragmentEnd(i_overlapping_layer, i_polyline, true));
                map_fragment_starts.insert(ExtrusionPathFragmentEnd(i_overlapping_layer, i_polyline, false));
            }
        }
    }

    // For each source path:
    for (size_t i_path = 0; i_path < path_ends.size(); ++i_path) {
        const Point& pt_start   = path_ends[i_path].first;
        const Point& pt_end     = path_ends[i_path].second;
        Point        pt_current = pt_start;
        // Find a chain of fragments with the original / reduced print height.
        ExtrusionMultiPath multipath;
        for (;;) {
            // Find a closest end point to pt_current.
            std::pair<const ExtrusionPathFragmentEnd*, coordf_t> end_and_dist2 = map_fragment_starts.find(pt_current);
            // There may be a bug in Clipper flipping the order of two last points in a fragment?
            // assert(end_and_dist2.first != nullptr);
            assert(end_and_dist2.first == nullptr || end_and_dist2.second < search_radius * search_radius);
            if (end_and_dist2.first == nullptr) {
                // New fragment connecting to pt_current was not found.
                // Verify that the last point found is close to the original end point of the unfragmented path.
                // const double d2 = (pt_end - pt_current).cast<double>.squaredNorm();
                // assert(d2 < coordf_t(search_radius * search_radius));
                // End of the path.
                break;
            }
            const ExtrusionPathFragmentEnd& fragment_end_min = *end_and_dist2.first;
            // Fragment to consume.
            ExtrusionPathFragment& frag          = path_fragments[fragment_end_min.layer_idx];
            Polyline&              frag_polyline = frag.polylines[fragment_end_min.polyline_idx];
            // Path to append the fragment to.
            ExtrusionPath* path = multipath.paths.empty() ? nullptr : &multipath.paths.back();
            if (path != nullptr) {
                // Verify whether the path is compatible with the current fragment.
                assert(this_layer.layer_type == sltBottomContact || path->height != frag.height || path->mm3_per_mm != frag.mm3_per_mm);
                if (path->height != frag.height || path->mm3_per_mm != frag.mm3_per_mm) {
                    path = nullptr;
                }
                // Merging with the previous path. This can only happen if the current layer was reduced by a base layer, which was split
                // into a base and interface layer.
            }
            if (path == nullptr) {
                // Allocate a new path.
                multipath.paths.push_back(ExtrusionPath(extrusion_role, frag.mm3_per_mm, frag.width, frag.height));
                path = &multipath.paths.back();
            }
            // The Clipper library may flip the order of the clipped polylines arbitrarily.
            // Reverse the source polyline, if connecting to the end.
            if (!fragment_end_min.is_start)
                frag_polyline.reverse();
            // Enforce exact overlap of the end points of successive fragments.
            assert(frag_polyline.points.front() == pt_current);
            frag_polyline.points.front() = pt_current;
            // Don't repeat the first point.
            if (!path->polyline.points.empty())
                path->polyline.points.pop_back();
            // Consume the fragment's polyline, remove it from the input fragments, so it will be ignored the next time.
            path->polyline.append(std::move(frag_polyline));
            frag_polyline.points.clear();
            pt_current = path->polyline.points.back();
            if (pt_current == pt_end) {
                // End of the path.
                break;
            }
        }
        if (!multipath.paths.empty()) {
            if (multipath.paths.size() == 1) {
                // This path was not fragmented.
                extrusions_in_out.push_back(new ExtrusionPath(std::move(multipath.paths.front())));
            } else {
                // This path was fragmented. Copy the collection as a whole object, so the order inside the collection will not be changed
                // during the chaining of extrusions_in_out.
                extrusions_in_out.push_back(new ExtrusionMultiPath(std::move(multipath)));
            }
        }
    }
    extrusion_sources.assign(extrusions_in_out.size(), modulated_source);
    // If there are any non-consumed fragments, add them separately.
    // FIXME this shall not happen, if the Clipper works as expected and all paths split to fragments could be re-connected.
    for (auto it_fragment = path_fragments.begin(); it_fragment != path_fragments.end(); ++it_fragment)
        extrusion_entities_append_paths(extrusions_in_out, std::move(it_fragment->polylines), extrusion_role, it_fragment->mm3_per_mm,
                                        it_fragment->width, it_fragment->height);
    extrusion_sources.resize(extrusions_in_out.size(), SupportFlushPathSource::Mixed);
}

// Support layer that is covered by some form of dense interface.
static constexpr const std::initializer_list<SupporLayerType> support_types_interface{SupporLayerType::sltRaftInterface,
                                                                                      SupporLayerType::sltBottomContact,
                                                                                      SupporLayerType::sltBottomInterface,
                                                                                      SupporLayerType::sltTopContact,
                                                                                      SupporLayerType::sltTopInterface};

SupportGeneratorLayersPtr generate_support_layers(PrintObject&                     object,
                                                  const SupportGeneratorLayersPtr& raft_layers,
                                                  const SupportGeneratorLayersPtr& bottom_contacts,
                                                  const SupportGeneratorLayersPtr& top_contacts,
                                                  const SupportGeneratorLayersPtr& intermediate_layers,
                                                  const SupportGeneratorLayersPtr& interface_layers,
                                                  const SupportGeneratorLayersPtr& base_interface_layers)
{
    // Install support layers into the object.
    // A support layer installed on a PrintObject has a unique print_z.
    SupportGeneratorLayersPtr layers_sorted;
    layers_sorted.reserve(raft_layers.size() + bottom_contacts.size() + top_contacts.size() + intermediate_layers.size() +
                          interface_layers.size() + base_interface_layers.size());
    append(layers_sorted, raft_layers);
    append(layers_sorted, bottom_contacts);
    append(layers_sorted, top_contacts);
    append(layers_sorted, intermediate_layers);
    append(layers_sorted, interface_layers);
    append(layers_sorted, base_interface_layers);
    // remove dupliated layers
    std::sort(layers_sorted.begin(), layers_sorted.end());
    layers_sorted.erase(std::unique(layers_sorted.begin(), layers_sorted.end()), layers_sorted.end());

    // Sort the layers lexicographically by a raising print_z and a decreasing height.
    std::sort(layers_sorted.begin(), layers_sorted.end(), [](auto* l1, auto* l2) { return *l1 < *l2; });
    int layer_id           = 0;
    int layer_id_interface = 0;
    assert(object.support_layers().empty());
    for (size_t i = 0; i < layers_sorted.size();) {
        // Find the last layer with roughly the same print_z, find the minimum layer height of all.
        // Due to the floating point inaccuracies, the print_z may not be the same even if in theory they should.
        size_t   j    = i + 1;
        coordf_t zmax = layers_sorted[i]->print_z + EPSILON;
        for (; j < layers_sorted.size() && layers_sorted[j]->print_z <= zmax; ++j)
            ;
        // Assign an average print_z to the set of layers with nearly equal print_z.
        coordf_t zavg       = 0.5 * (layers_sorted[i]->print_z + layers_sorted[j - 1]->print_z);
        coordf_t height_min = layers_sorted[i]->height;
        bool     empty      = true;
        // For snug supports, layers where the direction of the support interface shall change are accounted for.
        size_t num_interfaces       = 0;
        size_t num_top_contacts     = 0;
        double top_contact_bottom_z = 0;
        for (size_t u = i; u < j; ++u) {
            SupportGeneratorLayer& layer = *layers_sorted[u];
            if (!layer.polygons.empty()) {
                empty = false;
                num_interfaces += one_of(layer.layer_type, support_types_interface);
                if (layer.layer_type == SupporLayerType::sltTopContact) {
                    ++num_top_contacts;
                    assert(num_top_contacts <= 1);
                    // All top contact layers sharing this print_z shall also share bottom_z.
                    // assert(num_top_contacts == 1 || (top_contact_bottom_z - layer.bottom_z) < EPSILON);
                    top_contact_bottom_z = layer.bottom_z;
                }
            }
            layer.print_z = zavg;
            height_min    = std::min(height_min, layer.height);
        }
        if (!empty) {
            // Here the upper_layer and lower_layer pointers are left to null at the support layers,
            // as they are never used. These pointers are candidates for removal.
            bool   this_layer_contacts_only = num_top_contacts > 0 && num_top_contacts == num_interfaces;
            size_t this_layer_id_interface  = layer_id_interface;
            if (this_layer_contacts_only) {
                // Find a supporting layer for its interface ID.
                for (auto it = object.support_layers().rbegin(); it != object.support_layers().rend(); ++it)
                    if (const SupportLayer& other_layer = **it; std::abs(other_layer.print_z - top_contact_bottom_z) < EPSILON) {
                        // other_layer supports this top contact layer. Assign a different support interface direction to this layer
                        // from the layer that supports it.
                        this_layer_id_interface = other_layer.interface_id() + 1;
                    }
            }
            object.add_support_layer(layer_id++, this_layer_id_interface, height_min, zavg);
            if (num_interfaces && !this_layer_contacts_only)
                ++layer_id_interface;
        }
        i = j;
    }
    return layers_sorted;
}

static void fill_support_interface_region(ExtrusionEntitiesPtr& extrusions, ExPolygons regions, Fill* filler,
                                          double density, ExtrusionRole role, const Flow& interface_flow,
                                          bool interface_outline_fallback, coordf_t print_z)
{
    if (regions.empty())
        return;
    if (!interface_outline_fallback) {
        fill_expolygons_generate_paths(
            extrusions, std::move(regions),
            filler, float(density), role, interface_flow);
    } else {
        // Keep the native pattern parameters. Only a contact island for which
        // it produces no paths gets Bambu's inset-outline fallback, using the
        // same actual Flow and role as the original interface or base task.
        size_t fallback_islands = 0, empty_islands = 0;
        for (const ExPolygon &expoly : regions) {
            const size_t before = extrusions.size();
            fill_expolygons_generate_paths(extrusions, ExPolygons {expoly},
                filler, float(density), role, interface_flow);
            if (extrusions.size() != before)
                continue;
            ++fallback_islands;
            const double clip_length = 0.5 * interface_flow.scaled_spacing();
            const ExPolygons fallback_regions = offset_ex(expoly, float(-clip_length));
            for (const ExPolygon &inset : fallback_regions)
                extrusion_entities_append_paths(extrusions, draw_perimeters(inset, clip_length),
                    role, interface_flow.mm3_per_mm(), interface_flow.width(), interface_flow.height(), false);
            const size_t added = extrusions.size() - before;
            if (added == 0) ++empty_islands;
            if (fallback_islands <= 4)
                BOOST_LOG_TRIVIAL(warning) << "[K3 support outline fallback] z=" << print_z
                    << " role=" << static_cast<unsigned>(role) << " height=" << interface_flow.height()
                    << " width=" << interface_flow.width() << " spacing=" << interface_flow.spacing()
                    << " mm3_per_mm=" << interface_flow.mm3_per_mm() << " angle=" << filler->angle
                    << " density=" << density << " island_mm2=" << expoly.area() * SCALING_FACTOR * SCALING_FACTOR
                    << " inset_empty=" << fallback_regions.empty() << " added_paths=" << added;
        }
        if (fallback_islands != 0)
            BOOST_LOG_TRIVIAL(warning) << "[K3 support outline summary] z=" << print_z
                << " role=" << static_cast<unsigned>(role) << " fallback_islands=" << fallback_islands
                << " empty_islands=" << empty_islands;
    }
}

void generate_support_toolpaths(const PrintObject&               print_object,
                                SupportLayerPtrs&                support_layers,
                                const PrintObjectConfig&         config,
                                const SupportParameters&         support_params,
                                const SlicingParameters&         slicing_params,
                                const SupportGeneratorLayersPtr& raft_layers,
                                const SupportGeneratorLayersPtr& bottom_contacts,
                                const SupportGeneratorLayersPtr& top_contacts,
                                const SupportGeneratorLayersPtr& intermediate_layers,
                                const SupportGeneratorLayersPtr& interface_layers,
                                const SupportGeneratorLayersPtr& base_interface_layers,
                                bool interface_outline_fallback)
{
    // loop_interface_processor with a given circle radius.
    LoopInterfaceProcessor loop_interface_processor(1.5 * support_params.support_material_interface_flow.scaled_width());
    loop_interface_processor.n_contact_loops = config.support_interface_loop_pattern.value ? 1 : 0;

    std::vector<float> angles{support_params.base_angle};
    // if ((is_tree(config.support_type) ? config.support_base_pattern_tree : config.support_base_pattern) == smpRectilinearGrid)
    if (config.support_base_pattern == smpRectilinearGrid)
        angles.push_back(support_params.interface_angle);

    bool have_infill = config.support_base_pattern != smpNone;
    // Fresh producer facts belong to this native generation only. Preserve all
    // printable geometry and source tags; the later explicit capture call is
    // the only operation allowed to seal a post-simplification program.
    for (SupportLayer* layer : support_layers) {
        layer->ordinary_receiver_metadata.reset();
        layer->organic_receiver_metadata.reset();
    }

    BoundingBox bbox_object(Point(-scale_(1.), -scale_(1.0)), Point(scale_(1.), scale_(1.)));

    //    const coordf_t link_max_length_factor = 3.;
    const coordf_t link_max_length_factor = 0.;

    // Insert the raft base layers.
    auto n_raft_layers = std::min<size_t>(support_layers.size(), std::max(0, int(slicing_params.raft_layers()) - 1));

    tbb::parallel_for(tbb::blocked_range<size_t>(0, n_raft_layers), [&support_layers, &raft_layers, &intermediate_layers, &config,
                                                                     &support_params, &slicing_params, &bbox_object,
                                                                     link_max_length_factor](const tbb::blocked_range<size_t>& range) {
        for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++support_layer_id) {
            assert(support_layer_id < raft_layers.size());
            SupportLayer& support_layer = *support_layers[support_layer_id];
            assert(support_layer.support_fills.entities.empty());
            SupportGeneratorLayer& raft_layer = *raft_layers[support_layer_id];

            std::unique_ptr<Fill> filler_interface = std::unique_ptr<Fill>(Fill::new_from_type(support_params.raft_interface_fill_pattern));
            std::unique_ptr<Fill> filler_support   = std::unique_ptr<Fill>(Fill::new_from_type(support_params.base_fill_pattern));
            filler_interface->set_bounding_box(bbox_object);
            filler_support->set_bounding_box(bbox_object);

            // Print the tree supports cutting through the raft with the exception of the 1st layer, where a full support layer will be
            // printed below both the raft and the trees. Trim the raft layers with the tree polygons.
            const Polygons& tree_polygons = support_layer_id > 0 && support_layer_id < intermediate_layers.size() &&
                                                    is_approx(intermediate_layers[support_layer_id]->print_z, support_layer.print_z) ?
                                                intermediate_layers[support_layer_id]->polygons :
                                                Polygons();

            // Print the support base below the support columns, or the support base for the support columns plus the contacts.
            if (support_layer_id > 0) {
                const Polygons& to_infill_polygons = (support_layer_id < slicing_params.base_raft_layers) ?
                                                         raft_layer.polygons :
                                                         // FIXME misusing contact_polygons for support columns.
                                                         ((raft_layer.contact_polygons == nullptr) ? Polygons() :
                                                                                                     *raft_layer.contact_polygons);
                // Trees may cut through the raft layers down to a print bed.
                Flow flow(float(support_params.support_material_flow.width()), float(raft_layer.height),
                          support_params.support_material_flow.nozzle_diameter());
                assert(!raft_layer.bridging);
                if (!to_infill_polygons.empty()) {
                    Fill* filler            = filler_support.get();
                    filler->angle           = support_params.raft_angle_base;
                    filler->spacing         = support_params.support_material_flow.spacing();
                    filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / support_params.support_density));
                    fill_expolygons_with_sheath_generate_paths(
                        // Destination
                        support_layer.support_fills.entities,
                        // Regions to fill
                        tree_polygons.empty() ? to_infill_polygons : diff(to_infill_polygons, tree_polygons),
                        // Filler and its parameters
                        filler, float(support_params.support_density),
                        // Extrusion parameters
                        ExtrusionRole::erSupportMaterial, flow, support_params, support_params.with_sheath, false);
                }
                if (!tree_polygons.empty())
                    tree_supports_generate_paths(support_layer.support_fills.entities, tree_polygons, flow, support_params);
            }

            Fill* filler  = filler_interface.get();
            Flow  flow    = support_params.first_layer_flow;
            float density = 0.f;
            if (support_layer_id == 0) {
                // Base flange.
                filler->angle   = support_params.raft_angle_1st_layer;
                filler->spacing = support_params.first_layer_flow.spacing();
                density         = float(config.raft_first_layer_density.value * 0.01);
            } else if (support_layer_id >= slicing_params.base_raft_layers) {
                filler->angle = support_params.raft_interface_angle(support_layer.interface_id());
                // We don't use $base_flow->spacing because we need a constant spacing
                // value that guarantees that all layers are correctly aligned.
                filler->spacing = support_params.support_material_flow.spacing();
                assert(!raft_layer.bridging);
                flow    = Flow(float(support_params.raft_interface_flow.width()), float(raft_layer.height),
                               support_params.raft_interface_flow.nozzle_diameter());
                density = float(support_params.raft_interface_density);
            } else {
                support_layer.support_fills.set_support_flush_source(0, support_layer.support_fills.size(), SupportFlushPathSource::Raft);
                continue;
            }
            filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / density));
            fill_expolygons_with_sheath_generate_paths(
                // Destination
                support_layer.support_fills.entities,
                // Regions to fill
                tree_polygons.empty() ? raft_layer.polygons : diff(raft_layer.polygons, tree_polygons),
                // Filler and its parameters
                filler, density,
                // Extrusion parameters
                (support_layer_id < slicing_params.base_raft_layers) ? ExtrusionRole::erSupportMaterial :
                                                                       ExtrusionRole::erSupportMaterialInterface,
                flow,
                // sheath at first layer
                support_params, support_layer_id == 0, support_layer_id == 0);
            support_layer.support_fills.set_support_flush_source(0, support_layer.support_fills.size(), SupportFlushPathSource::Raft);
        }
    });

    struct LayerCacheItem
    {
        LayerCacheItem(SupportGeneratorLayerExtruded* layer_extruded = nullptr) : layer_extruded(layer_extruded) {}
        SupportGeneratorLayerExtruded*      layer_extruded;
        std::vector<SupportGeneratorLayer*> overlapping;
    };
    struct LayerCache
    {
        SupportGeneratorLayerExtruded                      bottom_contact_layer;
        SupportGeneratorLayerExtruded                      top_contact_layer;
        SupportGeneratorLayerExtruded                      base_layer;
        SupportGeneratorLayerExtruded                      interface_layer;
        SupportGeneratorLayerExtruded                      base_interface_layer;
        boost::container::static_vector<LayerCacheItem, 5> nonempty;

        float    ironing_angle;
        Polygons polys_to_iron;

        void add_nonempty_and_sort()
        {
            for (SupportGeneratorLayerExtruded* item :
                 {&bottom_contact_layer, &top_contact_layer, &interface_layer, &base_interface_layer, &base_layer})
                if (!item->empty())
                    this->nonempty.emplace_back(item);
            // Sort the layers with the same print_z coordinate by their heights, thickest first.
            std::stable_sort(this->nonempty.begin(), this->nonempty.end(), [](const LayerCacheItem& lc1, const LayerCacheItem& lc2) {
                return lc1.layer_extruded->layer->height > lc2.layer_extruded->layer->height;
            });
        }
    };
    std::vector<LayerCache> layer_caches(support_layers.size());
    const bool record_receivers = print_object.print()->should_collect_support_receiver_metadata();
    const bool is_organic_tree_support = support_params.support_style == SupportMaterialStyle::smsTreeOrganic;
    const bool organic_contour_repair_enabled = config.tree_support_organic_validate_repair.value;

    const auto prepare_layer_batch = [&config, &slicing_params, &support_params,
                                                                                         &support_layers, &bottom_contacts, &top_contacts,
                                                                                         &intermediate_layers, &interface_layers,
                                                                                         &base_interface_layers, &layer_caches,
                                                                                         &loop_interface_processor, &bbox_object, &angles,
                                                                                         &have_infill, n_raft_layers,
                                                                                         link_max_length_factor, is_organic_tree_support, record_receivers, &print_object,
                                                                                         organic_contour_repair_enabled, interface_outline_fallback](
                                                                                            const tbb::blocked_range<size_t>& range) {
        // Indices of the 1st layer in their respective container at the support layer height.
        size_t     idx_layer_bottom_contact = size_t(-1);
        size_t     idx_layer_top_contact    = size_t(-1);
        size_t     idx_layer_intermediate   = size_t(-1);
        size_t     idx_layer_interface      = size_t(-1);
        size_t     idx_layer_base_interface = size_t(-1);
        const auto fill_type_first_layer    = ipRectilinear;
        auto       filler_interface         = std::unique_ptr<Fill>(Fill::new_from_type(support_params.contact_fill_pattern));
        // Filler for the 1st layer interface, if different from filler_interface.
        auto filler_first_layer_ptr = std::unique_ptr<Fill>(range.begin() == 0 &&
                                                                    support_params.contact_fill_pattern != fill_type_first_layer ?
                                                                Fill::new_from_type(fill_type_first_layer) :
                                                                nullptr);
        // Pointer to the 1st layer interface filler.
        auto filler_first_layer = filler_first_layer_ptr ? filler_first_layer_ptr.get() : filler_interface.get();
        // Filler for the 1st layer interface, if different from filler_interface.
        auto filler_raft_contact_ptr = std::unique_ptr<Fill>(range.begin() == n_raft_layers &&
                                                                     config.support_interface_top_layers.value == 0 ?
                                                                 Fill::new_from_type(support_params.raft_interface_fill_pattern) :
                                                                 nullptr);
        // Pointer to the 1st layer interface filler.
        auto filler_raft_contact = filler_raft_contact_ptr ? filler_raft_contact_ptr.get() : filler_interface.get();
        // Filler for the base interface (to be used for soluble interface / non soluble base, to produce non soluble interface layer below
        // soluble interface layer).
        auto filler_base_interface = std::unique_ptr<Fill>(
            base_interface_layers.empty() ?
                nullptr :
                Fill::new_from_type(support_params.interface_density > 0.95 || support_params.with_sheath ? ipRectilinear : ipSupportBase));
        auto filler_support = std::unique_ptr<Fill>(Fill::new_from_type(support_params.base_fill_pattern));
        filler_interface->set_bounding_box(bbox_object);
        if (filler_first_layer_ptr)
            filler_first_layer_ptr->set_bounding_box(bbox_object);
        if (filler_raft_contact_ptr)
            filler_raft_contact_ptr->set_bounding_box(bbox_object);
        if (filler_base_interface)
            filler_base_interface->set_bounding_box(bbox_object);
        filler_support->set_bounding_box(bbox_object);
        for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++support_layer_id) {
            SupportLayer& support_layer = *support_layers[support_layer_id];
            LayerCache&   layer_cache   = layer_caches[support_layer_id];
            const bool interlaced_interface = config.support_interface_pattern == smipRectilinearInterlaced;

            float support_interface_angle;
            if (interlaced_interface) {
                // Interlacing follows the position in the print_z-sorted support layer sequence.
                // Do not use interface_id(): a contact-only layer may inherit the interface ID of
                // the layer supporting it, so adjacent physical layers (for example 48 and 49) do
                // not necessarily have adjacent interface IDs.
                support_interface_angle = support_params.interface_angle +
                                          ((support_layer_id & 1) ? float(M_PI_2) : 0.f);
            } else if (config.support_interface_pattern == smipRectilinear) {
                // Plain rectilinear keeps the same direction on every interface layer.
                support_interface_angle = support_params.interface_angle;
            } else if (support_params.support_style == smsGrid) {
                // Grid-style support aligns its interface with the configured interface angle.
                support_interface_angle = support_params.interface_angle;
            } else {
                // Other interface patterns retain the existing alternating raft-angle strategy.
                support_interface_angle = support_params.raft_interface_angle(support_layer.interface_id());
            }

            // Find polygons with the same print_z.
            SupportGeneratorLayerExtruded& bottom_contact_layer = layer_cache.bottom_contact_layer;
            SupportGeneratorLayerExtruded& top_contact_layer    = layer_cache.top_contact_layer;
            SupportGeneratorLayerExtruded& base_layer           = layer_cache.base_layer;
            SupportGeneratorLayerExtruded& interface_layer      = layer_cache.interface_layer;
            SupportGeneratorLayerExtruded& base_interface_layer = layer_cache.base_interface_layer;
            // Increment the layer indices to find a layer at support_layer.print_z.
            {
                auto fun = [&support_layer](const SupportGeneratorLayer* l) { return l->print_z >= support_layer.print_z - EPSILON; };
                idx_layer_bottom_contact = idx_higher_or_equal(bottom_contacts, idx_layer_bottom_contact, fun);
                idx_layer_top_contact    = idx_higher_or_equal(top_contacts, idx_layer_top_contact, fun);
                idx_layer_intermediate   = idx_higher_or_equal(intermediate_layers, idx_layer_intermediate, fun);
                idx_layer_interface      = idx_higher_or_equal(interface_layers, idx_layer_interface, fun);
                idx_layer_base_interface = idx_higher_or_equal(base_interface_layers, idx_layer_base_interface, fun);
            }
            // Copy polygons from the layers.
            if (idx_layer_bottom_contact < bottom_contacts.size() &&
                bottom_contacts[idx_layer_bottom_contact]->print_z < support_layer.print_z + EPSILON)
                bottom_contact_layer.set_layer(bottom_contacts[idx_layer_bottom_contact], SupportFlushPathSource::BottomContact);
            if (idx_layer_top_contact < top_contacts.size() &&
                top_contacts[idx_layer_top_contact]->print_z < support_layer.print_z + EPSILON)
                top_contact_layer.set_layer(top_contacts[idx_layer_top_contact], SupportFlushPathSource::TopContact);
            if (idx_layer_interface < interface_layers.size() &&
                interface_layers[idx_layer_interface]->print_z < support_layer.print_z + EPSILON)
                interface_layer.set_layer(interface_layers[idx_layer_interface], SupportFlushPathSource::Interface);
            if (idx_layer_base_interface < base_interface_layers.size() &&
                base_interface_layers[idx_layer_base_interface]->print_z < support_layer.print_z + EPSILON)
                base_interface_layer.set_layer(base_interface_layers[idx_layer_base_interface], SupportFlushPathSource::BaseInterface);
            if (idx_layer_intermediate < intermediate_layers.size() &&
                intermediate_layers[idx_layer_intermediate]->print_z < support_layer.print_z + EPSILON)
                base_layer.set_layer(intermediate_layers[idx_layer_intermediate], SupportFlushPathSource::BodyInfill);

            if (!bottom_contact_layer.empty() && config.support_interface_bottom_layers != 0 &&
                config.support_bottom_interface_spacing.value != config.support_interface_spacing.value)
                bottom_contact_layer.layer->bottom_interface_polygons = std::make_unique<Polygons>(bottom_contact_layer.layer->polygons);

            // This layer is a raft contact layer. Any contact polygons at this layer are raft contacts.
            bool raft_layer = slicing_params.interface_raft_layers && top_contact_layer.layer &&
                              is_approx(top_contact_layer.layer->print_z, slicing_params.raft_contact_top_z);
            if (config.support_interface_top_layers == 0) {
                // If no top interface layers were requested, we treat the contact layer exactly as a generic base layer.
                // Don't merge the raft contact layer though.
                if (support_params.can_merge_support_regions && !raft_layer) {
                    if (base_layer.could_merge(top_contact_layer))
                        base_layer.merge(std::move(top_contact_layer));
                    else if (base_layer.empty())
                        base_layer = std::move(top_contact_layer);
                }
            } else {
                if (support_params.ironing && !top_contact_layer.empty()) {
                    // Orca: save the top surface to be ironed later
                    layer_cache.ironing_angle = support_interface_angle; // TODO: should we rotate 90 degrees?
                    layer_cache.polys_to_iron = top_contact_layer.polygons_to_extrude();
                }
                const size_t first_contact_path = top_contact_layer.extrusions.size();
                loop_interface_processor.generate(top_contact_layer, support_params.support_material_interface_flow);
                top_contact_layer.tag_new_extrusions(first_contact_path, top_contact_layer.geometry_source);
                // If no loops are allowed, we treat the contact layer exactly as a generic interface layer.
                // Merge interface_layer into top_contact_layer, as the top_contact_layer is not synchronized and therefore it will be used
                // to trim other layers.
                if (top_contact_layer.could_merge(interface_layer) && !raft_layer)
                    top_contact_layer.merge(std::move(interface_layer));
            }
            if ((config.support_interface_top_layers == 0 || config.support_interface_bottom_layers == 0) &&
                support_params.can_merge_support_regions) {
                if (base_layer.could_merge(bottom_contact_layer))
                    base_layer.merge(std::move(bottom_contact_layer));
                else if (base_layer.empty() && !bottom_contact_layer.empty() && !bottom_contact_layer.layer->bridging)
                    base_layer = std::move(bottom_contact_layer);
            } else if (bottom_contact_layer.could_merge(top_contact_layer) && !raft_layer)
                top_contact_layer.merge(std::move(bottom_contact_layer));
            else if (bottom_contact_layer.could_merge(interface_layer))
                bottom_contact_layer.merge(std::move(interface_layer));

#if 0
            if ( ! interface_layer.empty() && ! base_layer.empty()) {
                // turn base support into interface when it's contained in our holes
                // (this way we get wider interface anchoring)
                //FIXME The intention of the code below is unclear. One likely wanted to just merge small islands of base layers filling in the holes
                // inside interface layers, but the code below fills just too much, see GH #4570
                Polygons islands = top_level_islands(interface_layer.layer->polygons);
                polygons_append(interface_layer.layer->polygons, intersection(base_layer.layer->polygons, islands));
                base_layer.layer->polygons = diff(base_layer.layer->polygons, islands);
            }
#endif

            // Top and bottom contacts, interface layers.
            enum class InterfaceLayerType { TopContact, BottomContact, RaftContact, Interface, InterfaceAsBase };
            auto extrude_interface = [&](SupportGeneratorLayerExtruded& layer_ex, InterfaceLayerType interface_layer_type) {
                if (!layer_ex.empty() && !layer_ex.polygons_to_extrude().empty()) {
                    bool interface_as_base = interface_layer_type == InterfaceLayerType::InterfaceAsBase;
                    bool raft_contact      = interface_layer_type == InterfaceLayerType::RaftContact;
                    bool top_contact       = interface_layer_type == InterfaceLayerType::TopContact;
                    // FIXME Bottom interfaces are extruded with the briding flow. Some bridging layers have its height slightly reduced,
                    // therefore
                    //  the bridging flow does not quite apply. Reduce the flow to area of an ellipse? (A = pi * a * b)
                    Fill* filler = filler_interface.get();
                    if (raft_contact)
                        filler = filler_raft_contact;

                    Flow interface_flow;
                    if (layer_ex.layer->bridging) {
                        interface_flow = Flow::bridging_flow(
                            layer_ex.layer->height,
                            support_params.support_material_bottom_interface_flow.nozzle_diameter());
                    } else if (raft_contact) {
                        interface_flow = support_params.raft_interface_flow.with_height(float(layer_ex.layer->height));
                    } else if (interface_as_base) {
                        interface_flow = support_params.support_material_flow.with_height(float(layer_ex.layer->height));
                    } else {
                        interface_flow = support_params.support_material_interface_flow.with_height(float(layer_ex.layer->height));
                    }

                    // Angle priority matches the original nested expression:
                    // interface-as-base first, raft contact second, normal interface last.
                    if (interface_as_base) {
                        filler->angle = angles[support_layer_id % angles.size()];
                    } else if (raft_contact) {
                        filler->angle = support_params.raft_interface_angle(support_layer.interface_id());
                    } else {
                        filler->angle = support_interface_angle;
                    }

                    // Spacing and density have a different priority from angle. A raft contact may
                    // also be interface-as-base, but it must still use raft spacing and density.
                    double density;
                    if (raft_contact) {
                        filler->spacing = support_params.raft_interface_flow.spacing();
                        density         = support_params.raft_interface_density;
                    } else if (interface_as_base) {
                        filler->spacing = support_params.support_material_flow.spacing();
                        density         = support_params.support_density;
                    } else {
                        filler->spacing = support_params.support_material_interface_flow.spacing();
                        density         = support_params.interface_density;
                    }

                    // Interlaced rotation is already included in support_interface_angle. Leaving
                    // layer_id undefined prevents FillRectilinear from applying a second 90-degree
                    // rotation and cancelling the explicit layer-parity angle above.
                    filler->layer_id = size_t(-1);

                    ExtrusionRole role = ExtrusionRole::erSupportMaterialInterface;
                    if (interface_as_base)
                        role = ExtrusionRole::erSupportMaterial;

                    const size_t first_interface_path = layer_ex.extrusions.size();
                    const auto fill_region = [&](ExPolygons regions, double region_density) {
                        filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / region_density));
                        fill_support_interface_region(layer_ex.extrusions, std::move(regions), filler, region_density, role,
                                                      interface_flow, interface_outline_fallback, layer_ex.layer->print_z);
                    };
                    ExPolygons regions = union_safety_offset_ex(layer_ex.polygons_to_extrude());
                    const auto& floor = layer_ex.layer->bottom_interface_polygons;
                    if (floor && !floor->empty() && !raft_contact && !interface_as_base) {
                        const double floor_density = filler->spacing / (config.support_bottom_interface_spacing.value + filler->spacing);
                        fill_region(intersection_ex(regions, *floor), floor_density);
                        fill_region(diff_ex(regions, *floor), density);
                    } else {
                        fill_region(std::move(regions), density);
                    }
                    layer_ex.tag_new_extrusions(first_interface_path,
                        raft_contact ? SupportFlushPathSource::Raft :
                        interface_as_base ? SupportFlushPathSource::InterfaceAsBase : layer_ex.geometry_source);

                    // if (!is_tree(config.support_type) && interface_layer_type == InterfaceLayerType::TopContact) {
                    //     if (config.ironing_support_layer && slicing_params.gap_support_object >
                    //     support_params.support_material_ironing_flow.height())
                    //     {
                    //         interface_flow                    = support_params.support_material_ironing_flow;
                    //         filler_interface->angle           = Geometry::deg2rad(support_params.base_angle + 45);
                    //         filler_interface->spacing         = support_params.support_material_ironing_flow.spacing();
                    //         filler_interface->link_max_length = coord_t(scale_(3. * filler_interface->spacing));
                    //         FillParams fill_params;
                    //         fill_params.density     = 0.98;
                    //         fill_params.dont_adjust = true;
                    //         fill_params.monotonic   = true;
                    //         fill_params.dont_sort   = false;

                    //        Polygons ironing        = offset(layer_ex.polygons_to_extrude(),-(float)
                    //        scale_(support_params.support_material_ironing_flow.width()), SUPPORT_SURFACES_OFFSET_PARAMETERS); BoundingBox
                    //        bbox           = get_extents(ironing); if (bbox.size().x() >= area_ironing_interface_supported &&
                    //        bbox.size().y() >= area_ironing_interface_supported) {
                    //            fill_expolygon_generate_paths_ironing(
                    //                // Destination
                    //                layer_ex.extrusions,
                    //                // Regions to fill
                    //                union_safety_offset_ex(ironing),
                    //                // Filler and its parameters
                    //                filler_interface.get(), fill_params,
                    //                // Extrusion parameters
                    //                erIroning, interface_flow);
                    //        }
                    //    }
                    //}
                }
            };
            const bool top_interfaces    = config.support_interface_top_layers.value != 0;
            const bool bottom_interfaces = top_interfaces && config.support_interface_bottom_layers != 0;
            extrude_interface(top_contact_layer, raft_layer     ? InterfaceLayerType::RaftContact :
                                                 top_interfaces ? InterfaceLayerType::TopContact :
                                                                  InterfaceLayerType::InterfaceAsBase);
            extrude_interface(bottom_contact_layer,
                              bottom_interfaces ? InterfaceLayerType::BottomContact : InterfaceLayerType::InterfaceAsBase);
            extrude_interface(interface_layer, top_interfaces ? InterfaceLayerType::Interface : InterfaceLayerType::InterfaceAsBase);

            // Base interface layers under soluble interfaces
            if (!base_interface_layer.empty() && !base_interface_layer.polygons_to_extrude().empty()) {
                Fill* filler = filler_base_interface.get();
                // FIXME Bottom interfaces are extruded with the briding flow. Some bridging layers have its height slightly reduced, therefore
                //  the bridging flow does not quite apply. Reduce the flow to area of an ellipse? (A = pi * a * b)
                assert(!base_interface_layer.layer->bridging);
                Flow interface_flow     = support_params.support_material_flow.with_height(float(base_interface_layer.layer->height));
                filler->angle           = support_interface_angle;
                filler->spacing         = support_params.support_material_interface_flow.spacing();
                filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / support_params.interface_density));
                const size_t first_base_interface_path = base_interface_layer.extrusions.size();
                fill_expolygons_generate_paths(
                    // Destination
                    base_interface_layer.extrusions,
                    // base_layer_interface.extrusions,
                    //  Regions to fill
                    union_safety_offset_ex(base_interface_layer.polygons_to_extrude()),
                    // Filler and its parameters
                    filler, float(support_params.interface_density),
                    // Extrusion parameters
                    ExtrusionRole::erSupportTransition, interface_flow);
                base_interface_layer.tag_new_extrusions(first_base_interface_path, SupportFlushPathSource::BaseInterface);
            }

            // Base support or flange.
            if (!base_layer.empty() && !base_layer.polygons_to_extrude().empty()) {
                Fill* filler  = filler_support.get();
                filler->angle = angles[support_layer_id % angles.size()];
                // We don't use $base_flow->spacing because we need a constant spacing
                // value that guarantees that all layers are correctly aligned.
                assert(!base_layer.layer->bridging);
                auto flow               = support_params.support_material_flow.with_height(float(base_layer.layer->height));
                filler->spacing         = support_params.support_material_flow.spacing();
                filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / support_params.support_density));
                float density           = float(support_params.support_density);
                int wall_count = int(support_params.with_sheath);
                if (!is_tree(config.support_type))
                    wall_count = std::clamp(config.tree_support_wall_count.value, wall_count, 2);
                if (support_layer_id > 0 && !have_infill) {
                    density = 0;
                    wall_count = std::max(1, wall_count);
                }
                bool no_sort = false;
                bool done    = false;
                const size_t first_base_path = base_layer.extrusions.size();
                SupportFlushPathSource base_source = base_layer.geometry_source;
                if (base_layer.layer->bottom_z < EPSILON) {
                    // Base flange (the 1st layer).
                    base_source = SupportFlushPathSource::FirstLayerFlange;
                    filler        = filler_first_layer;
                    filler->angle = Geometry::deg2rad(float(config.support_angle.value + 90.));
                    density       = float(config.raft_first_layer_density.value * 0.01);
                    flow          = support_params.first_layer_flow;
                    // use the proper spacing for first layer as we don't need to align
                    // its pattern to the other layers
                    // FIXME When paralellizing, each thread shall have its own copy of the fillers.
                    filler->spacing         = flow.spacing();
                    filler->link_max_length = coord_t(scale_(filler->spacing * link_max_length_factor / density));
                    wall_count              = std::max(1, wall_count);
                    no_sort                 = true;
                } else if (is_organic_tree_support) {
                    base_source = SupportFlushPathSource::OrganicContour;
                    if (!organic_contour_repair_enabled) {
                        // Original organic tree path generation.
                        tree_supports_generate_paths_impl(base_layer.extrusions, base_layer.polygons_to_extrude(), flow, support_params,
                            nullptr, flow.scaled_spacing(), record_receivers ? &base_layer.organic_minimum_section_area_mm2 : nullptr,
                            record_receivers ? &base_layer.organic_generated_islands : nullptr);
                        base_layer.organic_line_width_mm = flow.width();
                    }
                    // When contour repair is enabled, organic tree contours are
                    // planned after all base layers are known.
                    done = true;
                }
                if (!done)
                    fill_expolygons_with_sheath_generate_paths(
                        // Destination
                        base_layer.extrusions,
                        // Regions to fill
                        base_layer.polygons_to_extrude(),
                        // Filler and its parameters
                        filler, density,
                        // Extrusion parameters
                        ExtrusionRole::erSupportMaterial, flow, support_params, wall_count, no_sort);
                // The MVP does not split a sheath and its associated infill into
                // new groups. Only an existing pure ordinary Base without sheath
                // is marked BodyInfill; geometry and source-group order stay intact.
                if (base_source == SupportFlushPathSource::BodyInfill) {
                    if (is_tree(config.support_type))
                        base_source = SupportFlushPathSource::TreeBranch;
                    else if (wall_count > 0)
                        base_source = SupportFlushPathSource::BodyShell;
                }
                base_layer.tag_new_extrusions(first_base_path, base_source);
                base_layer.ordinary_body_shell_program = record_receivers && !is_tree(config.support_type) &&
                    base_source == SupportFlushPathSource::BodyShell &&
                    base_layer.layer->layer_type == sltBase && base_layer.layer->bottom_z > EPSILON;
                base_layer.ordinary_body_shell_bucket = base_layer.ordinary_body_shell_program;
                // Organic has a different producer and keeps its original
                // layer representation. Trust only this real native Base
                // generation, not the OrganicContour label also used by
                // repaired/merged paths. No native extrusion is changed.
                base_layer.organic_base_bucket = is_organic_tree_support &&
                    base_layer.layer->layer_type == sltBase &&
                    base_layer.layer->bottom_z > EPSILON;
                base_layer.organic_tree_base_program = record_receivers && is_organic_tree_support &&
                    !base_layer.organic_producer_merged &&
                    first_base_path == 0 && base_layer.geometry_source == SupportFlushPathSource::BodyInfill &&
                    base_source == SupportFlushPathSource::OrganicContour &&
                    base_layer.layer->layer_type == sltBase && base_layer.layer->bottom_z > EPSILON;
                // A sheath with infill is still ONE producer program: separate
                // direct contour/infill roots must not become independent wall
                // candidates. The post-modulation hook captures the WHOLE pure
                // bucket, after all native replacements and reconnections.
            }

            // Merge base_interface_layers to base_layers to avoid unneccessary retractions
            if (!base_layer.empty() && !base_interface_layer.empty() && !base_layer.polygons_to_extrude().empty() &&
                !base_interface_layer.polygons_to_extrude().empty() && base_layer.could_merge(base_interface_layer)) {
                const bool known_ordinary_partition = base_layer.ordinary_body_shell_program &&
                    base_layer.all_extrusions_from(SupportFlushPathSource::BodyShell) &&
                    base_interface_layer.geometry_source == SupportFlushPathSource::BaseInterface &&
                    base_interface_layer.all_extrusions_from(SupportFlushPathSource::BaseInterface);
                base_layer.merge(std::move(base_interface_layer));
                base_layer.ordinary_body_with_transition = known_ordinary_partition;
            }

            layer_cache.add_nonempty_and_sort();

            // Collect the support areas with this print_z into islands, as there is no need
            // for retraction over these islands.
            Polygons polys;
            // Collect the extrusions, sorted by the bottom extrusion height.
            for (LayerCacheItem& layer_cache_item : layer_cache.nonempty) {
                // Collect islands to polys.
                layer_cache_item.layer_extruded->polygons_append(polys);
                // The print_z of the top contact surfaces and bottom_z of the bottom contact surfaces are "free"
                // in a sense that they are not synchronized with other support layers. As the top and bottom contact surfaces
                // are inflated to achieve a better anchoring, it may happen, that these surfaces will at least partially
                // overlap in Z with another support layers, leading to over-extrusion.
                // Mitigate the over-extrusion by modulating the extrusion rate over these regions.
                // The print head will follow the same print_z, but the layer thickness will be reduced
                // where it overlaps with another support layer.
                // FIXME When printing a briging path, what is an equivalent height of the squished extrudate of the same width?
                // Collect overlapping top/bottom surfaces.
                layer_cache_item.overlapping.reserve(20);
                coordf_t bottom_z        = layer_cache_item.layer_extruded->layer->bottom_print_z() + EPSILON;
                auto     add_overlapping = [&layer_cache_item, bottom_z](const SupportGeneratorLayersPtr& layers, size_t idx_top) {
                    for (int i = int(idx_top) - 1; i >= 0 && layers[i]->print_z > bottom_z; --i)
                        layer_cache_item.overlapping.push_back(layers[i]);
                };
                add_overlapping(top_contacts, idx_layer_top_contact);
                if (layer_cache_item.layer_extruded->layer->layer_type == SupporLayerType::sltBottomContact) {
                    // Bottom contact layer may overlap with a base layer, which may be changed to interface layer.
                    add_overlapping(intermediate_layers, idx_layer_intermediate);
                    add_overlapping(interface_layers, idx_layer_interface);
                    add_overlapping(base_interface_layers, idx_layer_base_interface);
                }
                // Order the layers by lexicographically by an increasing print_z and a decreasing layer height.
                std::stable_sort(layer_cache_item.overlapping.begin(), layer_cache_item.overlapping.end(),
                                 [](auto* l1, auto* l2) { return *l1 < *l2; });
            }
            assert(support_layer.support_islands.empty());
            if (!polys.empty()) {
                support_layer.support_islands = union_ex(polys);
                // support_layer.support_islands_bboxes.reserve(support_layer.support_islands.size());
                // for (const ExPolygon &expoly : support_layer.support_islands)
                //     support_layer.support_islands_bboxes.emplace_back(get_extents(expoly).inflated(SCALED_EPSILON));
            }
        } // for each support_layer_id
    };
    if (is_organic_tree_support)
        tbb::parallel_for(tbb::blocked_range<size_t>(n_raft_layers, support_layers.size(), 1),
                          prepare_layer_batch, tbb::simple_partitioner());
    else
        tbb::parallel_for(tbb::blocked_range<size_t>(n_raft_layers, support_layers.size()), prepare_layer_batch);

    std::vector<ExtrusionEntitiesPtr> organic_contour_repair_extrusions(layer_caches.size());
    std::vector<Polygons> organic_repair_domains(record_receivers ? layer_caches.size() : 0);
    if (is_organic_tree_support && organic_contour_repair_enabled && layer_caches.size() > 1) {
        std::vector<Polygons>  legal_regions(layer_caches.size());
        std::vector<Polylines> legal_contours(layer_caches.size());
        std::vector<Polylines> patch_contours(layer_caches.size());

        tbb::parallel_for(tbb::blocked_range<size_t>(n_raft_layers, layer_caches.size()),
                          [&layer_caches, &legal_regions](const tbb::blocked_range<size_t>& range) {
                              for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                                  const SupportGeneratorLayerExtruded& base_layer = layer_caches[layer_idx].base_layer;
                                  if (!base_layer.empty() && !base_layer.polygons_to_extrude().empty() &&
                                      base_layer.layer->bottom_z >= EPSILON)
                                      legal_regions[layer_idx] = union_safety_offset(base_layer.polygons_to_extrude());
                              }
                          });

        const coord_t line_width = coord_t(support_params.support_material_flow.scaled_width());
        const double  max_bridge_length = scale_(config.max_bridge_length.value);

        std::vector<ContourSupportLayerInput> contour_support_layers(layer_caches.size());
        const PrintObject* object = support_layers.empty() ? nullptr : support_layers.front()->object();
        auto append_special_surface_geometry = [](const SupportGeneratorLayerExtruded& layer_ex,
                                                  Polygons& regions,
                                                  Polylines& fallback_paths) {
            if (!layer_ex.empty() && !layer_ex.polygons_to_extrude().empty()) {
                append(regions, layer_ex.polygons_to_extrude());
                return;
            }
            for (const ExtrusionEntity* entity : layer_ex.extrusions)
                if (entity != nullptr)
                    entity->collect_polylines(fallback_paths);
        };
        auto find_model_region = [object](coordf_t print_z) -> const ExPolygons* {
            if (object == nullptr || object->layer_count() == 0)
                return nullptr;

            size_t lo = 0;
            size_t hi = object->layer_count();
            while (lo < hi) {
                const size_t mid = lo + (hi - lo) / 2;
                if (object->get_layer(int(mid))->print_z <= print_z + EPSILON)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            return lo == 0 ? nullptr : &object->get_layer(int(lo - 1))->lslices;
        };
        tbb::parallel_for(tbb::blocked_range<size_t>(n_raft_layers, layer_caches.size()),
                          [&layer_caches, &support_layers, &legal_regions, &legal_contours, &contour_support_layers,
                           &append_special_surface_geometry, &find_model_region, line_width](
                              const tbb::blocked_range<size_t>& range) {
                              for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                                  const LayerCache& layer_cache = layer_caches[layer_idx];
                                  const SupportGeneratorLayerExtruded& base_layer = layer_cache.base_layer;
                                  Polylines special_surface_paths;
                                  Polygons  special_surface_regions;
                                  append_special_surface_geometry(
                                      layer_cache.bottom_contact_layer, special_surface_regions, special_surface_paths);
                                  append_special_surface_geometry(
                                      layer_cache.top_contact_layer, special_surface_regions, special_surface_paths);
                                  append_special_surface_geometry(
                                      layer_cache.interface_layer, special_surface_regions, special_surface_paths);
                                  append_special_surface_geometry(
                                      layer_cache.base_interface_layer, special_surface_regions, special_surface_paths);
                                  // The first-layer base flange is generated before organic contour repair and is
                                  // therefore an existing printed support surface, not repair demand. It is excluded
                                  // from legal_regions by the bottom_z check above, so add its physical coverage here.
                                  if (legal_regions[layer_idx].empty() && !base_layer.empty())
                                      append_special_surface_geometry(
                                          base_layer, special_surface_regions, special_surface_paths);
                                  if (!special_surface_regions.empty())
                                      special_surface_regions = union_safety_offset(special_surface_regions);
                                  const coordf_t support_print_z = support_layers[layer_idx]->print_z;
                                  ContourSupportLayerInput& input = contour_support_layers[layer_idx];
                                  input.layer_contours         = legal_contours[layer_idx];
                                  input.legal_region           = legal_regions[layer_idx];
                                  input.printed_paths          = std::move(special_surface_paths);
                                  input.support_surface_region = std::move(special_surface_regions);
                                  input.model_region           = find_model_region(support_print_z);
                                  input.print_z                = support_print_z;
                                  input.line_width             = line_width;
                                  input.valid                  = true;
                              }
                          });


        ContourSupportPlan contour_support_plan =
            plan_tree_contour_repair_paths(std::move(contour_support_layers), n_raft_layers, max_bridge_length,
                false, /* capture_receiver_influence */ true);
        patch_contours = std::move(contour_support_plan.patch_paths_by_layer);


        // Stage 4: emit the original exterior contours and any extra patch
        // contours. They are emitted separately only to preserve the planned
        // contour set; semantically they are one complete layer path set.
        for (size_t layer_idx = n_raft_layers; layer_idx < layer_caches.size(); ++layer_idx) {
            SupportGeneratorLayerExtruded& base_layer = layer_caches[layer_idx].base_layer;
            if (legal_regions[layer_idx].empty() && patch_contours[layer_idx].empty())
                continue;

            SupportParameters support_params2 = support_params;
            const float layer_height = float(base_layer.empty() ? support_layers[layer_idx]->height : base_layer.layer->height);
            Flow flow = support_params.support_material_flow.with_height(layer_height);
            if (!legal_regions[layer_idx].empty() && !base_layer.empty()) {
                const auto first = base_layer.extrusions.size();
                tree_supports_generate_paths_impl(base_layer.extrusions, legal_regions[layer_idx], flow, support_params2,
                    nullptr, flow.scaled_spacing(), record_receivers ? &base_layer.organic_minimum_section_area_mm2 : nullptr,
                    record_receivers ? &base_layer.organic_generated_islands : nullptr);
                base_layer.organic_line_width_mm = flow.width();
                base_layer.tag_new_extrusions(first, SupportFlushPathSource::OrganicContour);
                // Deferred originals can also belong to a merged bucket. Retain
                // explicit unknown exclusion instead of inventing pure ownership.
                base_layer.organic_base_bucket = true;
                for (auto& island : base_layer.organic_generated_islands)
                    island.repair_protected = !intersection_ex(ExPolygons{island.section},
                        contour_support_plan.repair_influence_by_layer[layer_idx]).empty();
            }
            if (!patch_contours[layer_idx].empty()) {
                ExtrusionEntitiesPtr& repair_extrusions = base_layer.empty() ?
                    organic_contour_repair_extrusions[layer_idx] : base_layer.extrusions;
                const auto first = repair_extrusions.size();
                if (record_receivers)
                    organic_repair_domains[layer_idx] = offset(patch_contours[layer_idx],
                        scale_(0.5 * flow.width()) + SCALED_EPSILON, ClipperLib::jtSquare,
                        DefaultLineMiterLimit, ClipperLib::etOpenSquare);
                extrusion_entities_append_paths(repair_extrusions, std::move(patch_contours[layer_idx]),
                                                ExtrusionRole::erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height(), false);
                if (!base_layer.empty()) {
                    base_layer.tag_new_extrusions(first, SupportFlushPathSource::TreeRepair);
                    base_layer.organic_base_bucket = true;
                }
            }
        }
    }

    // All source merges have finished. Freeze bearing evidence once here;
    // later exports only consume it, and sparse infill gaps are not overhangs.
    if (record_receivers && is_organic_tree_support) {
        tbb::parallel_for(tbb::blocked_range<std::size_t>(0, layer_caches.size()),
            [&layer_caches, &support_layers](const tbb::blocked_range<std::size_t>& range) {
            for (std::size_t index = range.begin(); index < range.end(); ++index) {
                SupportGeneratorLayerExtruded& base = layer_caches[index].base_layer;
                if (!base.organic_tree_base_program || base.layer == nullptr)
                    continue;
                if (base.organic_generated_islands.empty() || !std::isfinite(base.organic_line_width_mm) ||
                    base.organic_line_width_mm <= 0. || base.organic_line_width_mm > 100. ||
                    !std::isfinite(base.layer->height) || base.layer->height <= 0.)
                    continue;
                const double bottom_z = base.layer->bottom_print_z();
                if (!std::isfinite(bottom_z) || bottom_z <= EPSILON)
                    continue;
                const auto lower = std::lower_bound(support_layers.begin(), support_layers.end(), bottom_z - EPSILON,
                    [](const SupportLayer* layer, double z) { return layer->print_z < z; });
                if (lower == support_layers.end() || (*lower)->print_z >= base.layer->print_z - EPSILON ||
                    std::abs((*lower)->print_z - bottom_z) > EPSILON || (*lower)->support_islands.empty())
                    continue;

                // Keep the generator's complete island boundary and ownership together.
                base.organic_overhang_rejections = TreeReceiverRejection::None;
                ExPolygons bearing;
                bool bearing_ready = false;
                for (auto& island : base.organic_generated_islands) {
                    auto& rejections = island.evidence.rejections;
                    // These islands cannot become receivers, but their roots and dependency
                    // regions must still guard neighbouring islands during capture.
                    if (!FlushReceiver::tree_receiver_section_eligible(island.evidence.section_area_mm2)) {
                        rejections = TreeReceiverRejection::SmallCrossSection;
                        base.organic_overhang_rejections |= rejections;
                        continue;
                    }
                    if (!bearing_ready) {
                        bearing = offset_ex((*lower)->support_islands, scale_(0.5 * base.organic_line_width_mm) + 2.);
                        bearing_ready = true;
                    }
                    const auto& nominal = island.ensure_nominal_region(base.organic_line_width_mm);
                    rejections = !nominal.empty() && !bearing.empty() && diff_ex(nominal, bearing).empty() ?
                        TreeReceiverRejection::None : TreeReceiverRejection::InsufficientBearing;
                    if (base.layer->bridging)
                        rejections |= TreeReceiverRejection::StructuralObligation;
                    for (const LayerCacheItem& item : layer_caches[index].nonempty) {
                        if (item.layer_extruded != &base) continue;
                        for (const SupportGeneratorLayer* overlapping : item.overlapping)
                            if (!intersection_ex(nominal, overlapping->polygons).empty()) {
                                rejections |= TreeReceiverRejection::StructuralObligation;
                                break;
                            }
                        break;
                    }
                    base.organic_overhang_rejections |= rejections;
                }
            }
        });
    }

    // Now modulate the support layer height in parallel.
    tbb::parallel_for(tbb::blocked_range<size_t>(n_raft_layers, support_layers.size()),
                      [&support_layers, &layer_caches, &organic_contour_repair_extrusions, &organic_repair_domains, record_receivers,
                       &support_params, &bbox_object](const tbb::blocked_range<size_t>& range) {
                          for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++support_layer_id) {
                              SupportLayer& support_layer = *support_layers[support_layer_id];
                              LayerCache&   layer_cache   = layer_caches[support_layer_id];
                              // For all extrusion types at this print_z, ordered by decreasing layer height:
                              for (LayerCacheItem& layer_cache_item : layer_cache.nonempty) {
                                  auto& generated = *layer_cache_item.layer_extruded;
                                  // Modulation may reconnect roots across islands. Preserve its output,
                                  // but never reconstruct island ownership after that operation.
                                  const bool organic_modulated = record_receivers && !layer_cache_item.overlapping.empty() &&
                                      !generated.extrusions.empty() &&
                                      dynamic_cast<const ExtrusionPath*>(generated.extrusions.front()) != nullptr;
                                  // Trim the extrusion height from the bottom by the overlapping layers.
                                  modulate_extrusion_by_overlapping_layers(layer_cache_item.layer_extruded->extrusions,
                                                                           *layer_cache_item.layer_extruded->layer,
                                                                           layer_cache_item.overlapping,
                                                                           layer_cache_item.layer_extruded->extrusion_sources);
                                  if (!record_receivers) {
                                      support_layer.support_fills.append(std::move(generated.extrusions), generated.extrusion_sources);
                                      continue;
                                  }
                                  const size_t first_native = support_layer.support_fills.size();
                                  const bool complete_ordinary_shell = generated.ordinary_body_shell_program &&
                                      !generated.extrusions.empty() && generated.extrusion_sources.size() == generated.extrusions.size() &&
                                      std::all_of(generated.extrusion_sources.begin(), generated.extrusion_sources.end(),
                                          [](SupportFlushPathSource source) { return source == SupportFlushPathSource::BodyShell; });
                                  const bool complete_ordinary_transition = generated.ordinary_body_with_transition &&
                                      !organic_modulated && !generated.extrusions.empty() &&
                                      generated.extrusion_sources.size() == generated.extrusions.size() &&
                                      std::all_of(generated.extrusion_sources.begin(), generated.extrusion_sources.end(),
                                          [](SupportFlushPathSource source) {
                                              return source == SupportFlushPathSource::BodyShell ||
                                                  source == SupportFlushPathSource::BaseInterface;
                                          });
                                  bool complete_organic_base = generated.organic_tree_base_program && !organic_modulated &&
                                      !generated.organic_generated_islands.empty() &&
                                      !generated.extrusions.empty() && generated.extrusion_sources.size() == generated.extrusions.size();
                                  if (complete_organic_base) {
                                      std::size_t root = 0;
                                      for (const auto& island : generated.organic_generated_islands) {
                                          if (island.evidence.roots.empty()) complete_organic_base = false;
                                          for (const auto* entity : island.evidence.roots) {
                                              if (root >= generated.extrusions.size() || generated.extrusions[root] != entity ||
                                                  generated.extrusion_sources[root] != SupportFlushPathSource::OrganicContour)
                                                  complete_organic_base = false;
                                              ++root;
                                          }
                                      }
                                      // The original prefix retains every complete island;
                                      // only explicitly generated repair patches may follow.
                                      for (; root < generated.extrusions.size(); ++root)
                                          if (generated.extrusion_sources[root] != SupportFlushPathSource::TreeRepair)
                                              complete_organic_base = false;
                                  }
                                  support_layer.support_fills.append(std::move(generated.extrusions), generated.extrusion_sources);
                                  if (generated.organic_base_bucket && first_native < support_layer.support_fills.size()) {
                                      if (complete_organic_base) {
                                          std::size_t first = first_native;
                                          for (auto& island : generated.organic_generated_islands) {
                                              const auto end = first + island.evidence.roots.size();
                                              if (island.repair_protected)
                                                  FlushReceiver::record_organic_support_repair_roots(support_layer, first, end);
                                              else
                                                  FlushReceiver::record_organic_support_body_program(support_layer, first, end,
                                                      island.evidence.section_area_mm2, island.evidence.rejections);
                                              // Bearing may have been skipped. Prepare on demand, then transfer
                                              // the same contours; dependency registration still applies union_ex.
                                              island.ensure_nominal_region(generated.organic_line_width_mm);
                                              FlushReceiver::record_organic_support_dependencies(support_layer, first, end,
                                                  to_polygons(std::move(island.nominal_region)));
                                              island.nominal_region_ready = false;
                                              first = end;
                                          }
                                          if (first < support_layer.support_fills.size()) {
                                              FlushReceiver::record_organic_support_repair_roots(support_layer, first,
                                                  support_layer.support_fills.size());
                                              FlushReceiver::record_organic_support_dependencies(support_layer, first,
                                                  support_layer.support_fills.size(), organic_repair_domains[support_layer_id]);
                                          }
                                      } else
                                          FlushReceiver::record_organic_support_excluded_roots(support_layer, first_native,
                                              support_layer.support_fills.size());
                                  }
                                  if (!complete_organic_base)
                                      FlushReceiver::record_organic_support_dependencies(support_layer, first_native,
                                          support_layer.support_fills.size(), generated.layer->polygons, generated.ordinary_interface_only);
                                  FlushReceiver::record_ordinary_support_dependencies(support_layer, first_native,
                                      support_layer.support_fills.size(), generated.layer->polygons, generated.ordinary_interface_only);
                                  if (complete_ordinary_shell)
                                      FlushReceiver::record_ordinary_support_body_program(support_layer, first_native,
                                          support_layer.support_fills.size());
                                  else if (complete_ordinary_transition)
                                      FlushReceiver::record_ordinary_support_transition_program(support_layer, first_native,
                                          support_layer.support_fills.size());
                                  else if (generated.ordinary_body_shell_bucket &&
                                           first_native < support_layer.support_fills.size())
                                      FlushReceiver::record_ordinary_support_excluded_roots(support_layer, first_native,
                                          support_layer.support_fills.size());
                              }
                              const size_t first_repair_path = support_layer.support_fills.size();
                              support_layer.support_fills.append(
                                  std::move(organic_contour_repair_extrusions[support_layer_id]));
                              support_layer.support_fills.set_support_flush_source(first_repair_path,
                                  support_layer.support_fills.size(), SupportFlushPathSource::TreeRepair);
                              if (record_receivers && first_repair_path < support_layer.support_fills.size()) {
                                  FlushReceiver::record_organic_support_repair_roots(support_layer, first_repair_path,
                                      support_layer.support_fills.size());
                                  FlushReceiver::record_organic_support_dependencies(support_layer, first_repair_path,
                                      support_layer.support_fills.size(), organic_repair_domains[support_layer_id]);
                              }

                              // Orca: Generate iron toolpath for contact layer
                              if (!layer_cache.polys_to_iron.empty()) {
                                  auto f = std::unique_ptr<Fill>(Fill::new_from_type(support_params.ironing_pattern));
                                  f->set_bounding_box(bbox_object);
                                  f->layer_id        = support_layer.id();
                                  f->z               = support_layer.print_z;
                                  f->overlap         = 0;
                                  f->angle           = layer_cache.ironing_angle;
                                  f->spacing         = support_params.ironing_spacing;
                                  f->link_max_length = (coord_t) scale_(3. * f->spacing);

                                  ExPolygons polys_to_iron = union_safety_offset_ex(layer_cache.polys_to_iron);
                                  layer_cache.polys_to_iron.clear();

                                  // Find the layer above that directly overlaps current layer, clip the overlapped part
                                  if (support_layer_id < support_layers.size() - 1) {
                                      const auto& upper_layer = support_layers[support_layer_id + 1];
                                      if (!upper_layer->support_islands.empty() &&
                                          upper_layer->bottom_z() <= support_layer.print_z + EPSILON) {
                                          polys_to_iron = diff_ex(polys_to_iron, upper_layer->support_islands);
                                      }
                                  }

                                  // Generate separately so appending through the collection API
                                  // preserves all previously recorded direct-child source tags.
                                  ExtrusionEntitiesPtr ironing_extrusions;
                                  fill_expolygons_generate_paths(
                                      // Destination
                                      ironing_extrusions,
                                      // Regions to fill
                                      std::move(polys_to_iron),
                                      // Filler and its parameters
                                      f.get(), 1.f,
                                      // Extrusion parameters
                                      ExtrusionRole::erIroning, support_params.ironing_flow);
                                  const std::vector<SupportFlushPathSource> ironing_sources(ironing_extrusions.size(), SupportFlushPathSource::Ironing);
                                  support_layer.support_fills.append(std::move(ironing_extrusions), ironing_sources);
                              }
                          }
                      });



#ifndef NDEBUG
    struct Test
    {
        static bool verify_nonempty(const ExtrusionEntityCollection* collection)
        {
            for (const ExtrusionEntity* ee : collection->entities) {
                if (const ExtrusionPath* path = dynamic_cast<const ExtrusionPath*>(ee))
                    assert(!path->empty());
                else if (const ExtrusionMultiPath* multipath = dynamic_cast<const ExtrusionMultiPath*>(ee))
                    assert(!multipath->empty());
                else if (const ExtrusionEntityCollection* eecol = dynamic_cast<const ExtrusionEntityCollection*>(ee)) {
                    assert(!eecol->empty());
                    return verify_nonempty(eecol);
                } else
                    assert(false);
            }
            return true;
        }
    };
    for (const SupportLayer* support_layer : support_layers)
        assert(Test::verify_nonempty(&support_layer->support_fills));
#endif // NDEBUG
}

/*
void PrintObjectSupportMaterial::clip_by_pillars(
    const PrintObject   &object,
    LayersPtr           &bottom_contacts,
    LayersPtr           &top_contacts,
    LayersPtr           &intermediate_contacts);

{
    // this prevents supplying an empty point set to BoundingBox constructor
    if (top_contacts.empty())
        return;

    coord_t pillar_size    = scale_(PILLAR_SIZE);
    coord_t pillar_spacing = scale_(PILLAR_SPACING);

    // A regular grid of pillars, filling the 2D bounding box.
    Polygons grid;
    {
        // Rectangle with a side of 2.5x2.5mm.
        Polygon pillar;
        pillar.points.push_back(Point(0, 0));
        pillar.points.push_back(Point(pillar_size, 0));
        pillar.points.push_back(Point(pillar_size, pillar_size));
        pillar.points.push_back(Point(0, pillar_size));

        // 2D bounding box of the projection of all contact polygons.
        BoundingBox bbox;
        for (LayersPtr::const_iterator it = top_contacts.begin(); it != top_contacts.end(); ++ it)
            bbox.merge(get_extents((*it)->polygons));
        grid.reserve(size_t(ceil(bb.size()(0) / pillar_spacing)) * size_t(ceil(bb.size()(1) / pillar_spacing)));
        for (coord_t x = bb.min(0); x <= bb.max(0) - pillar_size; x += pillar_spacing) {
            for (coord_t y = bb.min(1); y <= bb.max(1) - pillar_size; y += pillar_spacing) {
                grid.push_back(pillar);
                for (size_t i = 0; i < pillar.points.size(); ++ i)
                    grid.back().points[i].translate(Point(x, y));
            }
        }
    }

    // add pillars to every layer
    for my $i (0..n_support_z) {
        $shape->[$i] = [ @$grid ];
    }

    // build capitals
    for my $i (0..n_support_z) {
        my $z = $support_z->[$i];

        my $capitals = intersection(
            $grid,
            $contact->{$z} // [],
        );

        // work on one pillar at time (if any) to prevent the capitals from being merged
        // but store the contact area supported by the capital because we need to make
        // sure nothing is left
        my $contact_supported_by_capitals = [];
        foreach my $capital (@$capitals) {
            // enlarge capital tops
            $capital = offset([$capital], +($pillar_spacing - $pillar_size)/2);
            push @$contact_supported_by_capitals, @$capital;

            for (my $j = $i-1; $j >= 0; $j--) {
                my $jz = $support_z->[$j];
                $capital = offset($capital, -$self->interface_flow->scaled_width/2);
                last if !@$capitals;
                push @{ $shape->[$j] }, @$capital;
            }
        }

        // Capitals will not generally cover the whole contact area because there will be
        // remainders. For now we handle this situation by projecting such unsupported
        // areas to the ground, just like we would do with a normal support.
        my $contact_not_supported_by_capitals = diff(
            $contact->{$z} // [],
            $contact_supported_by_capitals,
        );
        if (@$contact_not_supported_by_capitals) {
            for (my $j = $i-1; $j >= 0; $j--) {
                push @{ $shape->[$j] }, @$contact_not_supported_by_capitals;
            }
        }
    }
}

sub clip_with_shape {
    my ($self, $support, $shape) = @_;

    foreach my $i (keys %$support) {
        // don't clip bottom layer with shape so that we
        // can generate a continuous base flange
        // also don't clip raft layers
        next if $i == 0;
        next if $i < $self->object_config->raft_layers;
        $support->{$i} = intersection(
            $support->{$i},
            $shape->[$i],
        );
    }
}
*/

/*!
 * \brief Unions two Polygons. Ensures that if the input is non empty that the output also will be non empty.
 * \param first[in] The first Polygon.
 * \param second[in] The second Polygon.
 * \return The union of both Polygons
 */
[[nodiscard]] Polygons safe_union(const Polygons& first, const Polygons& second)
{
    // unionPolygons can slowly remove Polygons under certain circumstances, because of rounding issues (Polygons that have a thin area).
    // This does not cause a problem when actually using it on large areas, but as influence areas (representing centerpoints) can be very
    // thin, this does occur so this ugly workaround is needed Here is an example of a Polygons object that will loose vertices when
    // unioning, and will be gone after a few times unionPolygons was called:
    /*
    Polygons example;
    Polygon exampleInner;
    exampleInner.add(Point(120410,83599));//A
    exampleInner.add(Point(120384,83643));//B
    exampleInner.add(Point(120399,83618));//C
    exampleInner.add(Point(120414,83591));//D
    exampleInner.add(Point(120423,83570));//E
    exampleInner.add(Point(120419,83580));//F
    example.add(exampleInner);
    for(int i=0;i<10;i++){
         log("Iteration %d Example area: %f\n",i,area(example));
         example=example.unionPolygons();
    }
*/

    Polygons result;
    if (!first.empty() || !second.empty()) {
        result = first.empty() ? union_(second) : second.empty() ? union_(first) : union_(first, second);
        if (result.empty()) {
            BOOST_LOG_TRIVIAL(debug) << "Caught an area destroying union, enlarging areas a bit.";
            // just take the few lines we have, and offset them a tiny bit. Needs to be offsetPolylines, as offset may aleady have problems
            // with the area.
            result = union_(offset(to_polylines(first), scaled<float>(0.002), jtMiter, 1.2),
                            offset(to_polylines(second), scaled<float>(0.002), jtMiter, 1.2));
        }
    }

    return result;
}
[[nodiscard]] ExPolygons safe_union(const ExPolygons& first, const ExPolygons& second)
{
    ExPolygons result;
    if (!first.empty() || !second.empty()) {
        result = first.empty() ? union_ex(second) : second.empty() ? union_ex(first) : union_ex(first, second);
        if (result.empty()) {
            BOOST_LOG_TRIVIAL(debug) << "Caught an area destroying union, enlarging areas a bit.";
            // just take the few lines we have, and offset them a tiny bit. Needs to be offsetPolylines, as offset may aleady have problems
            // with the area.
            Polygons result_polys = union_(offset(to_polylines(first), scaled<float>(0.002), jtMiter, 1.2),
                                           offset(to_polylines(second), scaled<float>(0.002), jtMiter, 1.2));
            for (auto& poly : result_polys)
                result.emplace_back(ExPolygon(poly));
        }
    }

    return result;
}

/*!
 * \brief Offsets (increases the area of) a polygons object in multiple steps to ensure that it does not lag through over a given obstacle.
 * \param me[in] Polygons object that has to be offset.
 * \param distance[in] The distance by which me should be offset. Expects values >=0.
 * \param collision[in] The area representing obstacles.
 * \param last_step_offset_without_check[in] The most it is allowed to offset in one step.
 * \param min_amount_offset[in] How many steps have to be done at least. As this uses round offset this increases the amount of vertices,
 * which may be required if Polygons get very small. Required as arcTolerance is not exposed in offset, which should result with a similar
 * result. \return The resulting Polygons object.
 * \param input_is_normalized[in] True only when me is already the direct result of safe_union and does not need to be normalized again.
 */
[[nodiscard]] Polygons safe_offset_inc(const Polygons& me,
                                       coord_t         distance,
                                       const Polygons& collision,
                                       coord_t         safe_step_size,
                                       coord_t         last_step_offset_without_check,
                                       size_t          min_amount_offset,
                                       bool            input_is_normalized)
{
    bool     do_final_difference = last_step_offset_without_check == 0;
    Polygons ret                 = input_is_normalized ? me : safe_union(me); // ensure sane input

    // Trim the collision polygons with the region of interest for diff() efficiency.
    Polygons collision_trimmed_buffer;
    auto     collision_trimmed = [&collision_trimmed_buffer, &collision, &ret, distance]() -> const Polygons& {
        if (collision_trimmed_buffer.empty() && !collision.empty()) {
            coord_t _distance        = distance < 0 ? 0 : distance;
            collision_trimmed_buffer = ClipperUtils::clip_clipper_polygons_with_subject_bbox(collision, get_extents(ret).inflated(
                                                                                                            _distance + SCALED_EPSILON));
        }

        return collision_trimmed_buffer;
    };

    if (distance == 0)
        return do_final_difference ? diff(ret, collision_trimmed()) : union_(ret);
    if (safe_step_size < 0 || last_step_offset_without_check < 0) {
        BOOST_LOG_TRIVIAL(error) << "Offset increase got invalid parameter!";
        return do_final_difference ? diff(ret, collision_trimmed()) : union_(ret);
    }

    coord_t step_size = safe_step_size;
    int     steps     = distance > last_step_offset_without_check ? (distance - last_step_offset_without_check) / step_size : 0;
    if (distance - steps * step_size > last_step_offset_without_check) {
        if ((steps + 1) * step_size <= distance)
            // This will be the case when last_step_offset_without_check >= safe_step_size
            ++steps;
        else
            do_final_difference = true;
    }
    if (steps + (distance < last_step_offset_without_check || (distance % step_size) != 0) < int(min_amount_offset) &&
        min_amount_offset > 1) {
        // yes one can add a bool as the standard specifies that a result from compare operators has to be 0 or 1
        // reduce the stepsize to ensure it is offset the required amount of times
        step_size = distance / min_amount_offset;
        if (step_size >= safe_step_size) {
            // effectivly reduce last_step_offset_without_check
            step_size = safe_step_size;
            steps     = min_amount_offset;
        } else
            steps = distance / step_size;
    }
    // offset in steps
    for (int i = 0; i < steps; ++i) {
        ret = diff(offset(ret, step_size, ClipperLib::jtRound, scaled<float>(0.01)), collision_trimmed());
        // ensure that if many offsets are done the performance does not suffer extremely by the new vertices of jtRound.
        if (i % 10 == 7)
            ret = polygons_simplify(ret, scaled<double>(0.015));
    }
    // offset the remainder
    float last_offset = distance - steps * step_size;
    if (last_offset > SCALED_EPSILON)
        ret = offset(ret, distance - steps * step_size, ClipperLib::jtRound, scaled<float>(0.01));
    ret = polygons_simplify(ret, scaled<double>(0.015));

    if (do_final_difference)
        ret = diff(ret, collision_trimmed());
    return union_(ret);
}

} // namespace Slic3r
