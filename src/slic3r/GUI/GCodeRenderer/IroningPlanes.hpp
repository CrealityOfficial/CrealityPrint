#pragma once

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "ColorBandLOD.hpp"

namespace Slic3r::GUI {

// A stepped model can have several ironed tops below the highest visible layer.
class IroningPlanes
{
public:
    explicit IroningPlanes(const GCodeProcessorResult& result)
    {
        for (size_t id = 0; id < result.moves.size(); ++id) {
            const auto& move = result.moves[id];
            if (move.type != EMoveType::Extrude || move.extrusion_role != erIroning || !std::isfinite(move.position.z()))
                continue;
            const auto plane = std::make_pair(object_id(result, id), move.position.z());
            if (m_planes.empty() || m_planes.back() != plane)
                m_planes.push_back(plane);
        }
        std::sort(m_planes.begin(), m_planes.end());
        m_planes.erase(std::unique(m_planes.begin(), m_planes.end()), m_planes.end());
    }
    IroningPlanes() = default;

    // The sign controls upward coverage only. Shading uses the physical height.
    float wall_lod_height(const GCodeProcessorResult& result, size_t id, float height) const
    {
        if (m_planes.empty())
            return height;
        const auto& move = result.moves[id];
        if (move.extrusion_role != erExternalPerimeter || !std::isfinite(move.position.z()))
            return height;
        const int object = object_id(result, id);
        const float z = move.position.z();
        const auto it = std::lower_bound(m_planes.begin(), m_planes.end(), std::make_pair(object, z - ColorBandLOD::epsilon));
        return it != m_planes.end() && it->first == object && it->second <= z + ColorBandLOD::epsilon ? -height : height;
    }

private:
    static int object_id(const GCodeProcessorResult& result, size_t id)
    {
        // Imports without object labels share the plate's physical Z planes.
        return id < result.object_id_by_move_id.size() ? result.object_id_by_move_id[id] : -1;
    }
    std::vector<std::pair<int, float>> m_planes;
};

} // namespace Slic3r::GUI
