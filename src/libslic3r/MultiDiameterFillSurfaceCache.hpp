#ifndef slic3r_MultiDiameterFillSurfaceCache_hpp_
#define slic3r_MultiDiameterFillSurfaceCache_hpp_

#include "MultiDiameterModel.hpp"
#include <map>
#include <memory>
#include <mutex>

namespace Slic3r::MultiDiameter::ModelPlanning {

// Lifetime is one model build, between classification and support contacts.
// Only an immediately requested sparse floor adjustment can consume the state.
class FillPlanner {
public:
    FillPlanner(const PrintObject &object, ModelWallPlan &plan, const std::function<void()> &cancel);
    ~FillPlanner();
    ValidationResult run(const SparseFillFloors &floors, const ModelCountProgress &progress = {});

private:
    struct Fixed;
    const PrintObject &object;
    ModelWallPlan &plan;
    std::function<void()> cancel;
    std::unique_ptr<Fixed> fixed;
};

// Scoped to one settled model. Geometric unions keep the original patch order.
class FillSurfaceCache {
    struct Area {
        std::once_flag ready;
        ExPolygons polygons;
    };

public:
    struct Footprint : Area {
        BoundingBox bounds;
    };
    struct Support {
        std::once_flag ready;
        ExPolygons floor;
        ExPolygons anchors;
        std::vector<size_t> walls;
        std::map<unsigned, Area> material_walls;
    };

    explicit FillSurfaceCache(const ModelWallPlan &plan, const std::function<void()> &cancel);
    const ExPolygons &upper_walls(size_t layer, const std::function<void()> &cancel);
    Support &support_at(double z, const std::function<void()> &cancel);
    const ExPolygons &material_walls(Support &support, unsigned filament, const std::function<void()> &cancel);
    const Footprint &wall_footprint(size_t index);
    // Called in plan order, only after all readers in the batch have finished.
    void finish_domain(const ModelFillBand &domain);

private:
    // Lock only map insertion. Independent layers build their polygons in
    // parallel, and readers of the same entry wait for the completed value.
    template<class Key, class Entry>
    Entry &lookup(std::map<Key, Entry> &entries, Key key)
    {
        std::lock_guard<std::mutex> lock(m_map_mutex);
        return entries.try_emplace(key).first->second;
    }

    std::mutex m_map_mutex;
    const ModelWallPlan &m_plan;
    std::vector<std::vector<size_t>> m_covering_walls;
    std::multimap<double, size_t> m_wall_tops, m_fill_tops;
    std::vector<Footprint> m_wall_footprints;
    std::map<size_t, Area> m_above;
    std::map<double, Support> m_support;
    std::map<size_t, PlanId> m_last_upper_domain;
    std::map<double, PlanId> m_last_floor_domain;
    std::once_flag m_checked_walls;
};

} // namespace Slic3r::MultiDiameter::ModelPlanning
#endif
