#pragma once

#include "ExtrusionProcessor.hpp"
#include <array>
#include <boost/functional/hash.hpp>
#include <cmath>
#include <new>
#include <unordered_map>

namespace Slic3r {

// One idle purge export, on the serial generator only. Print invalidates the
// cache unless the replan kept all model contours and curled lines frozen.
// Store points before any adjustment that depends on the adjacent paths.
class IdlePurgeMotion
{
public:
    // The estimator uses six fixed overlap levels and relative speeds.
    using Speeds = std::array<double, 6>;
    explicit IdlePurgeMotion(size_t budget = 48u * 1024 * 1024) : m_budget(budget) {}

    size_t bytes() const { return m_bytes; }
    size_t hits = 0, misses = 0;

    template<class Compute>
    std::vector<ProcessedPoint> estimate(const Layer& previous, const ExtrusionPath& path,
                                        const Speeds& speeds, double reference, double speed,
                                        bool curl, Compute&& compute)
    {
        const Points& points = path.polyline.points;
        if (points.empty()) return compute();
        const Input input{&previous, path.width, path.height, curl, reference, speed, speeds};
        // A cheap bucket key only. The ordered path and every input to the
        // estimator are compared exactly, including the live volumetric cap.
        size_t key = std::hash<const Layer*>{}(&previous);
        boost::hash_combine(key, points.front().x());
        boost::hash_combine(key, points.front().y());
        boost::hash_combine(key, points.size());
        auto range = m_entries.equal_range(key);
        for (auto it = range.first; it != range.second; ++it) {
            const Entry& entry = it->second;
            if (entry.input == input && entry.points == points) {
                ++hits;
                return entry.profile;
            }
        }

        ++misses;
        auto profile = compute();
        // The emitter ignores the entire profile for constant-speed paths.
        // Keep only their input, using the same 1 mm/s threshold as the caller.
        const bool variable = variable_speed(profile, speed);
        const size_t cost = sizeof(Entry) + 64 + points.size() * sizeof(Point) +
                            (variable ? profile.size() * sizeof(ProcessedPoint) : 0);
        if (cost <= m_budget - m_bytes) {
            try {
                m_entries.emplace(key, Entry{input, points, variable ? profile : std::vector<ProcessedPoint>{}});
                m_bytes += cost;
            } catch (const std::bad_alloc&) {
                // The live estimate is complete. Skip future insertions and
                // keep any entries already available to later passes.
                m_budget = m_bytes;
            }
        }
        return profile;
    }

    static bool variable_speed(const std::vector<ProcessedPoint>& points, double speed)
    {
        return std::any_of(points.begin(), points.end(),
            [speed](const ProcessedPoint& p) { return std::abs(double(p.speed) - speed) > 1.; });
    }

private:
    struct Input {
        const Layer* previous;
        float width, height;
        bool curl;
        double reference, speed;
        Speeds speeds;

        bool operator==(const Input& other) const
        {
            return previous == other.previous && width == other.width && height == other.height &&
                   curl == other.curl && reference == other.reference && speed == other.speed && speeds == other.speeds;
        }
    };
    struct Entry {
        Input input;
        Points points;
        std::vector<ProcessedPoint> profile;
    };
    size_t m_budget, m_bytes = 0;
    std::unordered_multimap<size_t, Entry> m_entries;
};

} // namespace Slic3r
