#pragma once

// TEST ONLY: stabilize slicing inputs; export itself keeps normal parallelism.
#include "libslic3r/Print.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include <cstdlib>
#include <iostream>
#include <utility>
#include <tbb/task_arena.h>

namespace receiver_export_experiment {
inline std::uint64_t source_fingerprint(const Slic3r::Print& print)
{
    std::uint64_t hash = 1469598103934665603ULL;
    const auto mix = [&](std::uint64_t value) {
        for (unsigned int byte = 0; byte < 8; ++byte) {
            hash ^= (value >> (byte * 8)) & 255;
            hash *= 1099511628211ULL;
        }
    };
    const auto entity = [&](const Slic3r::ExtrusionEntity& value) {
        mix(Slic3r::FlushReceiver::tree_support_entity_fingerprint(value));
    };
    for (const auto* object : print.objects()) {
        mix(object->support_layers().size());
        for (const auto* layer : object->support_layers()) entity(layer->support_fills);
        mix(object->layers().size());
        for (const auto* layer : object->layers()) {
            mix(layer->regions().size());
            for (const auto* region : layer->regions()) {
                entity(region->perimeters);
                entity(region->fills);
            }
        }
    }
    return hash;
}

template<class Work> void prepare(Work&& work)
{
    if (std::getenv("RECEIVER_EXPERIMENT_SERIAL_SLICE")) {
        tbb::task_arena serial(1);
        serial.execute(std::forward<Work>(work));
    } else std::forward<Work>(work)();
}
}
