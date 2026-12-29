#include "Plan.hpp"

#include <algorithm>
#include <numeric>
#include <map>
#include <stdexcept>

// Same global coordinate scale used by scaled<coord_t>(); supplied by libslic3r.
extern double SCALING_FACTOR;

namespace Slic3r {
namespace FlushReceiver {
namespace {
constexpr std::size_t exact_group_limit = 16;
bool finite_sum(double left, double right, double& sum)
{
    if (right > std::numeric_limits<double>::max() - left)
        return false;
    sum = left + right;
    return std::isfinite(sum);
}
bool window_order(const WholeGroupCandidate& left, const WholeGroupCandidate& right)
{
    if (left.latest_tool_position != right.latest_tool_position)
        return left.latest_tool_position < right.latest_tool_position;
    const auto left_width = left.latest_tool_position - left.earliest_tool_position;
    const auto right_width = right.latest_tool_position - right.earliest_tool_position;
    if (left_width != right_width)
        return left_width < right_width;
    return left.stable_index < right.stable_index;
}
} // namespace

void QualificationAudit::merge(const QualificationAudit& other)
{
    for (std::size_t i = 0; i < counts.size(); ++i)
        counts[i] += other.counts[i];
}

std::vector<ReceiverKey> ReceiverReservation::physical_keys() const
{
    if (support_members.empty())
        return {key()};
    std::vector<ReceiverKey> result;
    result.reserve(support_members.size());
    for (const auto& member : support_members) {
        auto physical = key();
        physical.source_entity_index = member.root_index;
        result.push_back(physical);
    }
    return result;
}

double TransitionPlan::ordinary_support_credit_mm3() const
{
    double sum = 0.;
    for (const auto& receiver : receivers)
        if (receiver.kind == ReceiverKind::SupportBody && !is_tree_receiver_source(receiver.support_source))
            sum += receiver.credit_mm3;
    return sum;
}

double TransitionPlan::remaining_credit_mm3() const
{
    return std::max(0., required_mm3 - external_min_mm3 - internal_credit_mm3);
}

bool TransitionPlan::full_internal_coverage() const
{
    return required_mm3 > 0. && external_min_mm3 == 0. && external_mm3 == 0. &&
           internal_credit_mm3 >= required_mm3 && !receivers.empty();
}

double TransitionPlan::tree_credit() const
{
    double sum = 0.;
    for (const auto& receiver : receivers) {
        if (receiver.kind != ReceiverKind::SupportBody || !is_tree_receiver_source(receiver.support_source))
            continue;
        sum += receiver.credit_mm3;
    }
    return sum;
}

double TransitionPlan::credit_for(ReceiverKind kind) const
{
    double sum = 0.;
    for (const ReceiverReservation& receiver : receivers)
        if (receiver.kind == kind)
            sum += receiver.credit_mm3;
    return sum;
}

const TransitionPlan* LayerPlan::find(unsigned int old_filament, unsigned int new_filament,
                           std::size_t occurrence) const
{
    for (const TransitionPlan& transition : transitions)
        if (transition.old_filament_id == old_filament && transition.new_filament_id == new_filament &&
            transition.occurrence == occurrence)
            return &transition;
    return nullptr;
}

TransitionPlan& LayerPlan::add_transition(double print_z, unsigned int old_filament, unsigned int new_filament,
                               double required_mm3, double external_min_mm3)
{
    TransitionPlan transition;
    transition.print_z = print_z;
    transition.old_filament_id = old_filament;
    transition.new_filament_id = new_filament;
    transition.required_mm3 = finite_nonnegative(required_mm3);
    transition.external_min_mm3 = finite_nonnegative(external_min_mm3);
    transition.external_mm3 = std::max(transition.required_mm3, transition.external_min_mm3);
    for (const TransitionPlan& existing : transitions)
        if (existing.old_filament_id == old_filament && existing.new_filament_id == new_filament)
            ++transition.occurrence;
    transitions.emplace_back(std::move(transition));
    return transitions.back();
}

bool LayerPlan::reserve(TransitionPlan& transition, ReceiverReservation candidate,
             double available_credit_mm3,
             const std::vector<double>& member_credit_limits)
{
    if (!std::isfinite(candidate.expected_print_mm3) || candidate.expected_print_mm3 <= 0.)
        return false;
    if (std::isnan(available_credit_mm3) || available_credit_mm3 <= 0.)
        return false;
    const bool program = is_support_program_source(candidate.support_source);
    if (program != !candidate.support_members.empty() ||
        (!member_credit_limits.empty() && (!program ||
            member_credit_limits.size() != candidate.support_members.size())))
        return false;
    const auto physical = candidate.physical_keys();
    std::set<ReceiverKey> unique;
    double program_volume = 0., program_available = 0., program_limit = 0.;
    if (program && (candidate.kind != ReceiverKind::SupportBody || candidate.source_generation == 0 ||
        candidate.support_program_fingerprint == 0 ||
        candidate.support_program_id == std::numeric_limits<std::size_t>::max() ||
        candidate.source_entity_index != candidate.support_members.front().root_index ||
        candidate.entity != candidate.support_members.front().entity))
        return false;
    for (std::size_t i = 0; i < physical.size(); ++i) {
        if (!unique.insert(physical[i]).second || is_reserved(physical[i]))
            return false;
        if (program) {
            const auto& member = candidate.support_members[i];
            if (member.root_index == std::numeric_limits<std::size_t>::max() ||
                member.entity == nullptr || member.geometry_fingerprint == 0 ||
                !std::isfinite(member.expected_print_mm3) || member.expected_print_mm3 <= 0. ||
                !std::isfinite(member.available_credit_mm3) || member.available_credit_mm3 < 0. ||
                member.available_credit_mm3 > member.expected_print_mm3)
                return false;
            const double limit = member_credit_limits.empty() ? member.available_credit_mm3 : member_credit_limits[i];
            if (!std::isfinite(limit) || limit < 0. || limit > member.available_credit_mm3)
                return false;
            program_volume += member.expected_print_mm3;
            program_available += member.available_credit_mm3;
            program_limit += limit;
        }
    }
    if (program && (!std::isfinite(program_volume) || !std::isfinite(program_available) ||
        !std::isfinite(program_limit) ||
        std::abs(program_volume - candidate.expected_print_mm3) > 1e-8 * std::max(1., program_volume)))
        return false;
    const double credit = std::min({candidate.expected_print_mm3, available_credit_mm3,
        transition.remaining_credit_mm3(), program ? program_limit : available_credit_mm3});
    if (credit <= 0.)
        return false;
    // Nothing has been inserted until the complete multi-root claim passes.
    // Program membership is direct-root-only; geometric finalization rejects
    // shared ancestor aliases rather than selling descendants separately.
    if (program) {
        double remaining = credit;
        for (std::size_t i = 0; i < candidate.support_members.size(); ++i) {
            auto& member = candidate.support_members[i];
            const double limit = member_credit_limits.empty() ? member.available_credit_mm3 : member_credit_limits[i];
            member.credit_mm3 = std::min(remaining, limit);
            remaining = std::max(0., remaining - member.credit_mm3);
        }
    }
    for (const auto& key : physical)
        m_reserved.insert(key);
    candidate.credit_mm3 = credit;
    transition.receivers.emplace_back(std::move(candidate));
    transition.internal_credit_mm3 += credit;
    transition.external_mm3 = std::max(transition.external_min_mm3,
                                      std::max(0., transition.required_mm3 - transition.internal_credit_mm3));
    return true;
}

bool LayerPlan::append_program_tail(ReceiverKey owner,
    const std::vector<SupportProgramMemberReservation>& tail)
{
    for (auto& transition : transitions)
        for (auto& receiver : transition.receivers) {
            if (receiver.key() < owner || owner < receiver.key()) continue;
            if (!is_support_program_source(receiver.support_source)) return false;
            std::set<ReceiverKey> keys;
            for (const auto& member : tail) {
                auto key = owner;
                key.source_entity_index = member.root_index;
                if (is_reserved(key) || !keys.insert(key).second || member.credit_mm3 != 0. ||
                    !std::isfinite(member.expected_print_mm3) || member.expected_print_mm3 <= 0.) return false;
            }
            m_reserved.insert(keys.begin(), keys.end());
            for (const auto& member : tail) {
                receiver.support_members.push_back(member);
                receiver.expected_print_mm3 += member.expected_print_mm3;
            }
            return true;
        }
    return false;
}

bool LayerPlan::is_reserved(ReceiverKey key) const
{
    if (key.kind == ReceiverKind::SupportBody)
        key.region_id = 0;
    return m_reserved.find(key) != m_reserved.end();
}

void LayerPlan::release(TransitionPlan& transition)
{
    for (const auto& receiver : transition.receivers)
        for (const auto& key : receiver.physical_keys())
            m_reserved.erase(key);
    transition.receivers.clear();
    transition.internal_credit_mm3 = 0.;
    transition.external_mm3 = std::max(transition.required_mm3, transition.external_min_mm3);
}

double LayerPlan::finite_nonnegative(double value)
{
    return std::isfinite(value) ? std::max(0., value) : 0.;
}

bool accumulate_receiver_e_quantization_steps(std::size_t point_count, std::size_t& steps) noexcept
{
    constexpr std::size_t maximum = std::numeric_limits<std::size_t>::max();
    if (point_count < 2 || point_count > (maximum - 4) / 2)
        return false;
    const std::size_t contribution = point_count * 2 + 4;
    if (steps > maximum - contribution)
        return false;
    steps += contribution;
    return true;
}

double receiver_available_credit_mm3(double expected_print_mm3, std::size_t steps,
                                           double incoming_filament_area_mm2) noexcept
{
    if (!std::isfinite(expected_print_mm3) || expected_print_mm3 <= 0. || steps == 0 ||
        !std::isfinite(incoming_filament_area_mm2) || incoming_filament_area_mm2 <= 0.)
        return 0.;
    constexpr double e_quantum_mm = 1e-5;
    const double margin_mm3 = double(steps) * e_quantum_mm * incoming_filament_area_mm2;
    if (!std::isfinite(margin_mm3))
        return 0.;
    return std::max(0., expected_print_mm3 - margin_mm3);
}

double receiver_available_credit_after_clipping_mm3(double expected_print_mm3,
    double maximum_clip_loss_mm3, std::size_t steps, double incoming_filament_area_mm2) noexcept
{
    if (!std::isfinite(maximum_clip_loss_mm3) || maximum_clip_loss_mm3 < 0. ||
        !std::isfinite(expected_print_mm3) || expected_print_mm3 <= maximum_clip_loss_mm3)
        return 0.;
    return receiver_available_credit_mm3(expected_print_mm3 - maximum_clip_loss_mm3,
                                         steps, incoming_filament_area_mm2);
}

DensityEventKey make_density_event_key(double print_z, unsigned int old_extruder,
                                               unsigned int new_extruder, std::size_t occurrence)
{
    if (!std::isfinite(print_z) || !std::isfinite(::SCALING_FACTOR) || ::SCALING_FACTOR <= 0.)
        throw std::invalid_argument("Receiver density audit: invalid canonical Z or coordinate scale.");
    const double scaled_z = print_z / ::SCALING_FACTOR;
    if (!std::isfinite(scaled_z) || scaled_z < double(std::numeric_limits<std::int64_t>::min()) ||
        scaled_z >= double(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("Receiver density audit: canonical Z is outside coordinate range.");
    return {std::int64_t(scaled_z), old_extruder, new_extruder, occurrence};
}

std::vector<ModelRegionAllocation> allocate_model_receiver_regions(
    const std::vector<ModelRegionCandidate>& candidates, double remaining_mm3)
{
    std::vector<ModelRegionAllocation> result;
    if (!std::isfinite(remaining_mm3) || remaining_mm3 <= 0.)
        return result;
    std::vector<ModelRegionCandidate> regions;
    std::set<std::size_t> identities;
    std::map<unsigned int, double> host_capacity;
    for (const auto& candidate : candidates) {
        if (!std::isfinite(candidate.capacity_mm3) || candidate.capacity_mm3 <= 0. ||
            !identities.insert(candidate.stable_index).second)
            continue;
        regions.push_back(candidate);
        auto& capacity = host_capacity[candidate.host_filament];
        if (!finite_sum(capacity, candidate.capacity_mm3, capacity))
            capacity = std::numeric_limits<double>::max();
    }
    std::sort(regions.begin(), regions.end(), [](const auto& left, const auto& right) {
        const auto ordering_capacity = [](const ModelRegionCandidate& region) {
            return std::isfinite(region.ordering_capacity_mm3) && region.ordering_capacity_mm3 > 0. ?
                region.ordering_capacity_mm3 : region.capacity_mm3;
        };
        const double left_capacity = ordering_capacity(left), right_capacity = ordering_capacity(right);
        if (left_capacity != right_capacity)
            return left_capacity > right_capacity;
        return left.stable_index < right.stable_index;
    });
    // Match plate packing: prefer the host-material pool with the least
    // excess capacity; use all hosts only if none can cover this transition.
    auto host = host_capacity.end();
    for (auto it = host_capacity.begin(); it != host_capacity.end(); ++it)
        if (it->second >= remaining_mm3 && (host == host_capacity.end() || it->second < host->second))
            host = it;
    for (const auto& region : regions) {
        if (host != host_capacity.end() && region.host_filament != host->first)
            continue;
        const double take = std::min(region.capacity_mm3, remaining_mm3);
        result.push_back({region.stable_index, take});
        remaining_mm3 -= take;
        if (remaining_mm3 <= 0.) break;
    }
    return result;
}

WholeGroupSelection select_receiver_groups(const std::vector<WholeGroupCandidate>& candidates,
                                                   double remaining_mm3)
{
    WholeGroupSelection result;
    if (!std::isfinite(remaining_mm3) || remaining_mm3 <= 0.)
        return result;

    std::vector<WholeGroupCandidate> groups;
    groups.reserve(candidates.size());
    std::set<std::size_t> identities;
    for (const auto& group : candidates) {
        if (std::isfinite(group.volume_mm3) && group.volume_mm3 > 0. &&
            group.earliest_tool_position <= group.latest_tool_position &&
            identities.insert(group.stable_index).second)
            groups.push_back(group);
    }
    std::sort(groups.begin(), groups.end(), window_order);
    if (groups.empty())
        return result;

    const std::size_t count = groups.size();
    double total = 0.;
    bool total_finite = true;
    for (const auto& group : groups) {
        double next = 0.;
        if (!finite_sum(total, group.volume_mm3, next)) {
            total_finite = false;
            break;
        }
        total = next;
    }
    if (total_finite && total < remaining_mm3) {
        for (const auto& group : groups)
            result.indices.push_back(group.stable_index);
        result.selected_volume_mm3 = total;
        result.exact = true;
        return result;
    }

    std::vector<std::size_t> best;
    double best_volume = std::numeric_limits<double>::infinity();
    auto consider = [&](std::vector<std::size_t> selected) {
        std::sort(selected.begin(), selected.end());
        double volume = 0.;
        for (std::size_t position : selected) {
            double next = 0.;
            if (!finite_sum(volume, groups[position].volume_mm3, next))
                return;
            volume = next;
        }
        if (volume < remaining_mm3)
            return;
        if (best.empty() || volume < best_volume ||
            (volume == best_volume && (selected.size() < best.size() ||
             (selected.size() == best.size() && selected < best)))) {
            best_volume = volume;
            best = std::move(selected);
        }
    };

    // An exact single match is the global optimum for both volume and count,
    // regardless of pool size. Canonical order resolves equal-volume matches.
    for (std::size_t index = 0; index < count; ++index) {
        if (groups[index].volume_mm3 == remaining_mm3) {
            result.indices.push_back(groups[index].stable_index);
            result.selected_volume_mm3 = remaining_mm3;
            result.fully_covers = true;
            result.exact = true;
            return result;
        }
    }

    if (count <= exact_group_limit) {
        std::vector<std::size_t> selected;
        selected.reserve(count);
        auto search = [&](auto&& self, std::size_t index, double volume) -> void {
            if (volume >= remaining_mm3) {
                // Every additional group has positive volume; supersets cannot
                // improve the primary objective and need not be enumerated.
                if (best.empty() || volume < best_volume ||
                    (volume == best_volume && (selected.size() < best.size() ||
                     (selected.size() == best.size() && selected < best)))) {
                    best_volume = volume;
                    best = selected;
                }
                return;
            }
            if (index == count)
                return;
            double next = 0.;
            if (finite_sum(volume, groups[index].volume_mm3, next) &&
                (best.empty() || next <= best_volume)) {
                selected.push_back(index);
                self(self, index + 1, next);
                selected.pop_back();
            }
            self(self, index + 1, volume);
        };
        search(search, 0, 0.);
        result.exact = true;
    } else {
        std::vector<std::size_t> by_volume(count);
        std::iota(by_volume.begin(), by_volume.end(), 0);
        std::stable_sort(by_volume.begin(), by_volume.end(), [&](std::size_t left, std::size_t right) {
            return groups[left].volume_mm3 < groups[right].volume_mm3;
        });
        for (std::size_t index : by_volume)
            if (groups[index].volume_mm3 >= remaining_mm3)
                consider({index});

        // Find best two-group volume without a quadratic pair enumeration.
        std::size_t left = 0, right = count - 1;
        while (left < right) {
            double volume = 0.;
            if (!finite_sum(groups[by_volume[left]].volume_mm3,
                                             groups[by_volume[right]].volume_mm3, volume)) {
                --right;
            } else if (volume >= remaining_mm3) {
                consider({by_volume[left], by_volume[right]});
                --right;
            } else {
                ++left;
            }
        }

        auto greedy = [&](const std::vector<std::size_t>& order) {
            std::vector<std::size_t> selected;
            double volume = 0.;
            for (std::size_t index : order) {
                double next = 0.;
                if (!finite_sum(volume, groups[index].volume_mm3, next))
                    continue;
                selected.push_back(index);
                volume = next;
                if (volume >= remaining_mm3)
                    break;
            }
            if (volume >= remaining_mm3) {
                // A single bounded trim pass removes avoidable tail while the
                // final consider() recomputes finite volume in canonical order.
                std::vector<bool> keep(selected.size(), true);
                for (std::size_t index = selected.size(); index > 0; --index) {
                    const std::size_t position = index - 1;
                    if (volume - groups[selected[position]].volume_mm3 >= remaining_mm3) {
                        volume -= groups[selected[position]].volume_mm3;
                        keep[position] = false;
                    }
                }
                std::vector<std::size_t> trimmed;
                trimmed.reserve(selected.size());
                for (std::size_t position = 0; position < selected.size(); ++position)
                    if (keep[position])
                        trimmed.push_back(selected[position]);
                consider(std::move(trimmed));
            }
        };
        std::vector<std::size_t> deadline_order(count);
        std::iota(deadline_order.begin(), deadline_order.end(), 0);
        greedy(deadline_order);
        greedy(by_volume);
        std::reverse(by_volume.begin(), by_volume.end());
        greedy(by_volume);
    }

    if (!best.empty()) {
        for (std::size_t position : best)
            result.indices.push_back(groups[position].stable_index);
        result.selected_volume_mm3 = best_volume;
        result.fully_covers = best_volume >= remaining_mm3;
    }
    return result;
}

WholeGroupSelection select_receiver_groups_for_event(
    const std::vector<WholeGroupCandidate>& candidates, double remaining_mm3,
    std::size_t incoming_tool_position)
{
    WholeGroupSelection result;
    if (!std::isfinite(remaining_mm3) || remaining_mm3 <= 0.)
        return result;
    std::vector<WholeGroupCandidate> urgent, flexible;
    std::set<std::size_t> identities;
    for (const auto& candidate : candidates) {
        if (!std::isfinite(candidate.volume_mm3) || candidate.volume_mm3 <= 0. ||
            candidate.earliest_tool_position > incoming_tool_position ||
            candidate.latest_tool_position < incoming_tool_position ||
            !identities.insert(candidate.stable_index).second)
            continue;
        (candidate.latest_tool_position == incoming_tool_position ? urgent : flexible).push_back(candidate);
    }
    const auto urgent_selection = select_receiver_groups(urgent, remaining_mm3);
    result = urgent_selection;
    const double urgent_credit = std::min(remaining_mm3, urgent_selection.selected_volume_mm3);
    const double remainder = std::max(0., remaining_mm3 - urgent_credit);
    if (remainder <= 0.)
        return result;
    const auto flexible_selection = select_receiver_groups(flexible, remainder);
    double total = 0.;
    if (!finite_sum(result.selected_volume_mm3, flexible_selection.selected_volume_mm3, total))
        return WholeGroupSelection{};
    result.indices.insert(result.indices.end(), flexible_selection.indices.begin(), flexible_selection.indices.end());
    result.selected_volume_mm3 = total;
    result.fully_covers = flexible_selection.fully_covers;
    // Exact means each hard-priority pool was solved exactly, not that the
    // urgency constraint was dropped for an unconstrained global optimum.
    result.exact = (urgent.empty() || urgent_selection.exact) &&
                   (flexible.empty() || flexible_selection.exact);
    return result;
}

} // namespace FlushReceiver
} // namespace Slic3r
