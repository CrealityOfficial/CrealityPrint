#include "DualWallFilamentFallback.hpp"

#include "../MixedFilament.hpp"
#include "../TriangleSelector.hpp"

#include <algorithm>
#include <numeric>
#include <sstream>
#include <stdexcept>

namespace Slic3r {
namespace {

bool legacy_accepts_row(const MixedFilament& row, size_t num_physical)
{
    // Match the pre-double-wall loader's a/b validation. Zero placeholders are
    // valid incomplete rows and must keep their allocated virtual slots.
    // A missing inner selection only keeps its slot through the h marker.
    // The old format drops h, so exporting such a disabled row would shift
    // every following virtual ID. Use the physical fallback for it instead.
    return !row.internal && !row.has_missing_inner_wall() &&
           row.component_a <= num_physical && row.component_b <= num_physical &&
           !(row.component_a != 0 && row.component_a == row.component_b);
}

unsigned int physical_fallback(const MixedFilament& row, size_t num_physical)
{
    if (row.component_a >= 1 && row.component_a <= num_physical)
        return row.component_a;
    if (row.component_b >= 1 && row.component_b <= num_physical)
        return row.component_b;
    const auto components = row.referenced_component_ids(num_physical);
    return components.empty() ? 0 : components.front();
}

std::string legacy_definitions(MixedFilamentManager& manager)
{
    // The current serializer also normalizes manual patterns, weights and
    // escaped curve data. Remove only the three known double-wall metadata
    // tokens; a normalized manual pattern contains no h/n/k-prefixed token.
    std::stringstream rows(manager.serialize_custom_entries());
    std::ostringstream result;
    std::string row;
    bool first_row = true;
    while (std::getline(rows, row, ';')) {
        if (!first_row)
            result << ';';
        first_row = false;
        std::stringstream tokens(row);
        std::string token;
        size_t column = 0;
        bool first_token = true;
        while (std::getline(tokens, token, ',')) {
            const bool double_wall_token = column >= 6 && !token.empty() &&
                (token.front() == 'h' || token.front() == 'n' || token.front() == 'k');
            ++column;
            if (double_wall_token)
                continue;
            if (!first_token)
                result << ',';
            first_token = false;
            result << token;
        }
    }
    return result.str();
}

int hex_nibble(char value)
{
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'A' && value <= 'F')
        return value - 'A' + 10;
    return -1;
}

} // namespace

DualWallFilamentFallback make_dual_wall_filament_fallback(
    const MixedFilamentManager& manager, size_t num_physical)
{
    DualWallFilamentFallback result;
    result.id_remap.resize(manager.total_filaments(num_physical));
    std::iota(result.id_remap.begin(), result.id_remap.begin() + num_physical, 1u);

    const auto& rows = manager.mixed_filaments();
    std::vector<unsigned int> old_ids(rows.size(), 0);
    MixedFilamentManager legacy = manager;
    auto& legacy_rows = legacy.mixed_filaments();
    legacy_rows.clear();
    legacy_rows.reserve(rows.size());
    unsigned int next_old_id = unsigned(num_physical + 1);
    unsigned int next_new_id = unsigned(num_physical + 1);
    for (size_t i = 0; i < rows.size(); ++i) {
        const MixedFilament& row = rows[i];
        if (row.occupies_virtual_slot())
            old_ids[i] = next_old_id++;
        const bool keep = legacy_accepts_row(row, num_physical);
        result.needed |= !keep || !row.inner_wall_filaments.empty();
        if (!keep)
            continue;
        legacy_rows.push_back(row);
        // The old archive reader loads into an empty manager and drops complete
        // custom=false rows without pre-generated pair seeds. Export them as
        // explicit recipes while retaining their auto origin and exact order.
        if (!row.custom && !row.has_missing_component()) {
            legacy_rows.back().custom = true;
            legacy_rows.back().origin_auto = true;
        }
        if (old_ids[i] != 0)
            result.id_remap[old_ids[i] - 1] = next_new_id++;
    }

    // All public destination IDs are known before resolving hidden helpers.
    for (size_t i = 0; i < rows.size(); ++i)
        if (old_ids[i] != 0 && !rows[i].internal && !legacy_accepts_row(rows[i], num_physical))
            result.id_remap[old_ids[i] - 1] = physical_fallback(rows[i], num_physical);

    for (size_t i = 0; i < rows.size(); ++i) {
        const MixedFilament& helper = rows[i];
        if (!helper.internal || old_ids[i] == 0)
            continue;
        unsigned int replacement = 0;
        if (helper.inner_wall_owner_stable_id != 0) {
            for (size_t j = 0; j < rows.size(); ++j) {
                if (rows[j].internal || rows[j].stable_id != helper.inner_wall_owner_stable_id)
                    continue;
                replacement = old_ids[j] != 0 ? result.id_remap[old_ids[j] - 1] :
                                               physical_fallback(rows[j], num_physical);
                break;
            }
        }
        result.id_remap[old_ids[i] - 1] = replacement != 0 ? replacement : physical_fallback(helper, num_physical);
    }
    result.definitions = legacy_definitions(legacy);
    return result;
}

std::string remap_dual_wall_paint(const std::string& paint,
                                const std::vector<unsigned int>& id_remap)
{
    if (paint.empty() || id_remap.empty())
        return paint;

    // FacetsAnnotation stores the TriangleSelector nibble stream in reverse.
    // Non-leaves retain their split/special-side nibble and have split+1 children.
    // Leaves use state<<2 for 0..2, otherwise C followed by F chunks (+15) and
    // a final nibble (+3). See TriangleSelector::serialize()/deserialize().
    constexpr unsigned int max_state = unsigned(EnforcerBlockerType::ExtruderMax);
    constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(paint.size());
    size_t remaining = paint.size();
    size_t pending_nodes = 1;
    auto next_nibble = [&]() -> int {
        return remaining == 0 ? -1 : hex_nibble(paint[--remaining]);
    };

    while (pending_nodes != 0) {
        const int code = next_nibble();
        if (code < 0)
            throw std::invalid_argument("Invalid or truncated triangle paint encoding");
        --pending_nodes;
        const unsigned int split_sides = unsigned(code) & 3u;
        if (split_sides != 0) {
            output.push_back(hex[code]);
            pending_nodes += split_sides + 1;
            if (pending_nodes > remaining)
                throw std::invalid_argument("Triangle paint encoding is missing subdivision children");
            continue;
        }
        unsigned int state = unsigned(code) >> 2;
        if (state == 3) {
            int chunk;
            do {
                chunk = next_nibble();
                if (chunk < 0 || state + unsigned(chunk) > max_state)
                    throw std::invalid_argument("Invalid or unsupported triangle paint state");
                state += unsigned(chunk);
            } while (chunk == 15);
        }
        const unsigned int mapped = state == 0 ? 0 :
            (state <= id_remap.size() ? id_remap[state - 1] : 0);
        if (mapped > max_state)
            throw std::invalid_argument("Mapped triangle paint state exceeds the supported range");
        if (mapped < 3) {
            output.push_back(hex[mapped << 2]);
        } else {
            output.push_back('C');
            unsigned int rest = mapped - 3;
            while (rest >= 15) {
                output.push_back('F');
                rest -= 15;
            }
            output.push_back(hex[rest]);
        }
    }
    if (remaining != 0)
        throw std::invalid_argument("Triangle paint encoding contains trailing data");
    std::reverse(output.begin(), output.end());
    return output;
}

} // namespace Slic3r
