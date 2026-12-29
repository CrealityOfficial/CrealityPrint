#include "Execution.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace Slic3r {
namespace FlushReceiver {
namespace {
bool space(char value) noexcept
{
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
}
bool digit(char value) noexcept { return value >= '0' && value <= '9'; }
bool letter(char value) noexcept
{
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}
bool identifier_start(char value) noexcept { return letter(value) || value == '_'; }
bool identifier_char(char value) noexcept { return identifier_start(value) || digit(value); }
std::string_view trim(std::string_view value) noexcept
{
    while (!value.empty() && space(value.front())) value.remove_prefix(1);
    while (!value.empty() && space(value.back())) value.remove_suffix(1);
    return value;
}

// Bounded delimiter storage makes malformed/deep input fail closed without
// allocating a parser stack per line. Quotes and escapes are significant: a
// closing brace or a semicolon inside a string is not template/G-code syntax.
std::size_t expression_end(std::string_view text, std::size_t first) noexcept
{
    if (first >= text.size() || (text[first] != '{' && text[first] != '['))
        return std::string_view::npos;
    std::array<char, 64> closing{};
    std::size_t depth = 0;
    char quote = 0;
    for (std::size_t index = first; index < text.size(); ++index) {
        const char value = text[index];
        if (quote != 0) {
            if (value == '\\' && index + 1 < text.size()) ++index;
            else if (value == quote) quote = 0;
            continue;
        }
        if (value == '\'' || value == '"') { quote = value; continue; }
        char end = 0;
        if (value == '{') end = '}';
        else if (value == '[') end = ']';
        else if (value == '(') end = ')';
        if (end != 0) {
            if (depth == closing.size()) return std::string_view::npos;
            closing[depth++] = end;
        } else if (value == '}' || value == ']' || value == ')') {
            if (depth == 0 || closing[depth - 1] != value) return std::string_view::npos;
            if (--depth == 0) return index;
        }
    }
    return std::string_view::npos;
}

bool structural_directive(std::string_view body) noexcept
{
    body = trim(body);
    std::size_t end = 0;
    while (end < body.size() && identifier_char(body[end])) ++end;
    const auto word = body.substr(0, end);
    return word == "if" || word == "elsif" || word == "else" || word == "endif";
}

// A structural conditional can precede a real command on the same raw line.
// Arbitrary expression output/assignments are not guessed to be G-code. A line
// containing only {if flush_length_1 > 0} consequently supplies no command.
std::string_view after_directives(std::string_view text) noexcept
{
    text = trim(text);
    while (!text.empty() && text.front() == '{') {
        const auto end = expression_end(text, 0);
        if (end == std::string_view::npos || !structural_directive(text.substr(1, end - 1))) break;
        text = trim(text.substr(end + 1));
    }
    return text;
}

std::string_view without_comment(std::string_view text) noexcept
{
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == ';') return text.substr(0, index);
        if (text[index] == '{' || text[index] == '[') {
            const auto end = expression_end(text, index);
            if (end == std::string_view::npos) return text;
            index = end;
        } else if (text[index] == '\'' || text[index] == '"') {
            const char quote = text[index];
            for (++index; index < text.size() && text[index] != quote; ++index)
                if (text[index] == '\\' && index + 1 < text.size()) ++index;
        }
    }
    return text;
}

bool target_command(std::string_view code) noexcept
{
    code = after_directives(trim(without_comment(code)));
    if (code.empty() || (code.front() != 'T' && code.front() != 't')) return false;
    code = trim(code.substr(1));
    if (code.empty() || (code.front() != '[' && code.front() != '{')) return false;
    const auto end = expression_end(code, 0);
    if (end == std::string_view::npos || trim(code.substr(1, end - 1)) != "next_extruder") return false;
    // No quoted string, another command or bare suffix may impersonate a real
    // standalone target command. Closing conditionals are harmless.
    return after_directives(code.substr(end + 1)).empty();
}

// Keep raw multi-line template strings/expressions out of command evidence.
// Per-line recognition alone would mistake the middle of a quoted template
// value containing "T...\nG1 E..." for executable G-code.
struct LineContext {
    std::array<char, 64> closing{};
    std::size_t depth = 0;
    char quote = 0;
    bool invalid = false;
    bool outside() const noexcept { return depth == 0 && quote == 0 && !invalid; }
    void advance(std::string_view line) noexcept {
        for (std::size_t index = 0; index < line.size() && !invalid; ++index) {
            const char value = line[index];
            if (quote != 0) {
                if (value == '\\' && index + 1 < line.size()) ++index;
                else if (value == quote) quote = 0;
                continue;
            }
            if (depth == 0 && value == ';') break;
            if (depth != 0 && (value == '\'' || value == '"')) { quote = value; continue; }
            char end = 0;
            if (value == '{') end = '}';
            else if (value == '[') end = ']';
            else if (depth != 0 && value == '(') end = ')';
            if (end != 0) {
                if (depth == closing.size()) { invalid = true; break; }
                closing[depth++] = end;
            } else if (value == '}' || value == ']' || (depth != 0 && value == ')')) {
                if (depth == 0 || closing[depth - 1] != value) { invalid = true; break; }
                --depth;
            }
        }
    }
};

enum class Marker { None, Start, End };
Marker marker(std::string_view raw) noexcept
{
    raw = after_directives(raw);
    const auto matches = [raw](std::string_view prefix) {
        return raw.size() >= prefix.size() && raw.substr(0, prefix.size()) == prefix &&
            (raw.size() == prefix.size() || space(raw[prefix.size()]));
    };
    // Retain the exact marker spelling consumed by the existing execution
    // parser/cropper. Marker-looking text in a quoted expression or after an
    // actual command is not a standalone FLUSH boundary.
    if (matches("; FLUSH_START")) return Marker::Start;
    if (matches("; FLUSH_END")) return Marker::End;
    return Marker::None;
}
} // namespace

TemplateAdmission inspect_flush_receiver_template(std::string_view text) noexcept
{
    TemplateAdmission result;
    if (trim(text).empty()) return result;
    bool inside = false, saw_start = false, saw_end = false, invalid_markers = false;
    LineContext context;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        const auto boundary = context.outside() ? marker(line) : Marker::None;
        if (boundary == Marker::Start) {
            invalid_markers = invalid_markers || inside;
            inside = saw_start = true;
        } else if (boundary == Marker::End) {
            invalid_markers = invalid_markers || !inside;
            saw_end = true;
            inside = false;
        } else if (context.outside()) {
            result.target_tool = result.target_tool || target_command(line);
        }
        context.advance(line);
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    result.markers = saw_start && saw_end && !inside && !invalid_markers;
    if (!result.target_tool) result.failure = TemplateAdmissionFailure::MissingTargetTool;
    else if (!result.markers) result.failure = TemplateAdmissionFailure::InvalidFlushMarkers;
    else result.failure = TemplateAdmissionFailure::None;
    return result;
}

const char* toolchange_route_name(ToolchangeRoute route)
{
    return route == ToolchangeRoute::InternalFullCoverage ?
        "internal_full_coverage" : "full_template_external";
}

ToolchangeRoute select_toolchange_route(double required_mm3, double external_mm3,
                                               double internal_credit_mm3, std::size_t receivers)
{
    if (!std::isfinite(required_mm3) || !std::isfinite(external_mm3) ||
        !std::isfinite(internal_credit_mm3) || required_mm3 < 0. ||
        external_mm3 < 0. || internal_credit_mm3 < 0. || internal_credit_mm3 > required_mm3 + 1e-6)
        throw std::logic_error("Cannot freeze an invalid no-tower cleaning budget.");
    return required_mm3 > 0. && external_mm3 == 0. && internal_credit_mm3 >= required_mm3 && receivers != 0 ?
        ToolchangeRoute::InternalFullCoverage : ToolchangeRoute::FullTemplateExternal;
}

FrozenToolchangeRecipe FrozenToolchangeRecipe::prepare(const std::string& raw_template)
{
    FrozenToolchangeRecipe recipe;
    recipe.m_template = raw_template;
    std::uint64_t hash = 14695981039346656037ULL;
    for (unsigned char value : raw_template) {
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    recipe.m_stamp = hash == 0 ? 1 : hash;
    return recipe;
}

void ExecutionLedger::reset_export()
{
    m_groups.clear();
    m_member_owners.clear();
    m_transitions.clear();
    m_predecessors.clear();
    m_protections.clear();
    m_recipe_stamp = 0;
}

void ExecutionLedger::begin_event()
{
    // Do not discard the previous Z's missing receipts merely because the
    // normal layer-end assertion was bypassed by a future control path.
    require_event_complete();
    reset_export();
}

void ExecutionLedger::freeze_recipe(std::uint64_t stamp)
{
    if (stamp == 0 || m_recipe_stamp != 0)
        throw std::logic_error("A tool-change recipe must be frozen exactly once before event execution.");
    for (const auto& group : m_groups)
        if (group.second.withheld || group.second.output != ReceiverOutputState::Prepared)
            throw std::logic_error("Cannot choose a tool-change recipe after withholding or receiver output.");
    for (const auto& transition : m_transitions)
        if (transition.second.started)
            throw std::logic_error("Cannot choose a tool-change recipe after template generation.");
    m_recipe_stamp = stamp;
}

void ExecutionLedger::verify_recipe(std::uint64_t stamp) const
{
    if (m_recipe_stamp == 0 || stamp != m_recipe_stamp)
        throw std::logic_error("The prepared tool-change recipe changed during the event.");
}

void ExecutionLedger::freeze_route(const ExecutionTransitionKey& transition, ToolchangeRoute route)
{
    if (m_recipe_stamp == 0)
        throw std::logic_error("A route requires a frozen raw tool-change template.");
    for (const auto& group : m_groups)
        if (group.second.withheld || group.second.output != ReceiverOutputState::Prepared)
            throw std::logic_error("Cannot choose a route after withholding or receiver output.");
    for (const auto& item : m_transitions)
        if (item.second.started)
            throw std::logic_error("Cannot choose a route after event execution started.");
    auto& current = m_transitions[transition];
    if (current.route_frozen)
        throw std::logic_error("A tool-change route must be frozen exactly once.");
    current.route = route;
    current.route_frozen = true;
}

ToolchangeRoute ExecutionLedger::route(const ExecutionTransitionKey& transition) const
{
    const auto found = m_transitions.find(transition);
    // An unplanned actual pair has no claims and must use complete external
    // flushing. It may arise after earlier transitions have already started.
    if (found == m_transitions.end())
        return ToolchangeRoute::FullTemplateExternal;
    if (m_recipe_stamp != 0 && !found->second.route_frozen)
        throw std::logic_error("A claimed receiver transition has no frozen execution route.");
    return found->second.route;
}

bool ExecutionLedger::claim(const ReceiverKey& group, const ExecutionTransitionKey& transition,
           const std::vector<PredecessorExecutionRequirement>& predecessors,
           const std::vector<ProtectionExecutionRequirement>& protections)
{
    if (group.kind == ReceiverKind::SupportBody && group.region_id != 0)
        throw std::logic_error("Support execution keys must name the canonical physical source container.");
    if (m_groups.find(group) != m_groups.end() || m_member_owners.find(group) != m_member_owners.end())
        return false;
    if (m_transitions[transition].started || m_transitions[transition].route_frozen)
        throw std::logic_error("Cannot add a receiver after its execution route is frozen or its template started.");
    auto is_claimed_receiver = [&](const PredecessorExecutionRequirement& requirement) {
        ReceiverKey physical{requirement.key.object_id, requirement.key.instance_id,
            requirement.key.source_layer_id, 0, requirement.key.root_index, ReceiverKind::SupportBody};
        return m_member_owners.find(physical) != m_member_owners.end();
    };
    for (const auto& requirement : predecessors)
        if (is_claimed_receiver(requirement))
            throw std::logic_error("A normal tree prerequisite cannot simultaneously be a receiver member.");
    for (const auto& requirement : protections)
        if (is_claimed_receiver(requirement))
            throw std::logic_error("A protected normal root cannot simultaneously be a receiver member.");
    std::set<PredecessorExecutionKey> unique;
    for (const auto& requirement : predecessors) {
        const auto& key = requirement.key;
        if (key.object_id != group.object_id || key.instance_id != group.instance_id ||
            key.source_layer_id != group.source_layer_id || key.root_index == group.source_entity_index ||
            key.source_generation == 0 || requirement.geometry_fingerprint == 0 ||
            requirement.original_extruder == std::numeric_limits<unsigned int>::max() || !unique.insert(key).second)
            throw std::logic_error("A receiver predecessor has an invalid, duplicate or foreign instance identity.");
        auto inserted = m_predecessors.emplace(key, PredecessorState{requirement});
        if (!inserted.second &&
            (inserted.first->second.requirement.geometry_fingerprint != requirement.geometry_fingerprint ||
             inserted.first->second.requirement.original_extruder != requirement.original_extruder))
            throw std::logic_error("Shared predecessor requirements disagree about source geometry or original tool.");
    }
    unique.clear();
    for (const auto& requirement : protections) {
        const auto& key = requirement.key;
        if (key.object_id != group.object_id || key.instance_id != group.instance_id ||
            key.source_layer_id != group.source_layer_id || key.root_index == group.source_entity_index ||
            key.source_generation == 0 || requirement.geometry_fingerprint == 0 ||
            requirement.original_extruder == std::numeric_limits<unsigned int>::max() || !unique.insert(key).second)
            throw std::logic_error("A receiver protection has an invalid, duplicate or foreign instance identity.");
        auto inserted = m_protections.emplace(key, ProtectionState{requirement});
        if (!inserted.second &&
            (inserted.first->second.requirement.geometry_fingerprint != requirement.geometry_fingerprint ||
             inserted.first->second.requirement.original_extruder != requirement.original_extruder))
            throw std::logic_error("Shared protection requirements disagree about geometry or their earliest original tool.");
        if (inserted.first->second.output != ProtectionOutputState::NotStarted)
            throw std::logic_error("Cannot claim a receiver after a related protection path started.");
    }
    ReceiverExecutionState current;
    current.transition = transition;
    current.predecessors = predecessors;
    current.protections = protections;
    const bool inserted = m_groups.emplace(group, std::move(current)).second;
    if (inserted)
        m_member_owners.emplace(group, group);
    return inserted;
}

bool ExecutionLedger::claim_program(const ReceiverKey& owner, const ExecutionTransitionKey& transition,
                   const std::vector<ReceiverKey>& members,
                   const std::vector<PredecessorExecutionRequirement>& predecessors,
                   const std::vector<ProtectionExecutionRequirement>& protections)
{
    auto equal = [](const ReceiverKey& left, const ReceiverKey& right) {
        return !(left < right) && !(right < left);
    };
    if (members.empty() || !equal(members.front(), owner) || owner.kind != ReceiverKind::SupportBody ||
        owner.region_id != 0)
        return false;
    std::set<ReceiverKey> unique;
    for (const auto& member : members) {
        if (member.object_id != owner.object_id || member.instance_id != owner.instance_id ||
            member.source_layer_id != owner.source_layer_id || member.kind != owner.kind ||
            member.region_id != 0 || !unique.insert(member).second ||
            m_member_owners.find(member) != m_member_owners.end())
            return false;
        auto intersects = [&](const PredecessorExecutionRequirement& requirement) {
            return requirement.key.object_id == member.object_id &&
                requirement.key.instance_id == member.instance_id &&
                requirement.key.source_layer_id == member.source_layer_id &&
                requirement.key.root_index == member.source_entity_index;
        };
        for (const auto& required : predecessors)
            if (intersects(required))
                return false;
        for (const auto& protected_root : protections)
            if (intersects(protected_root))
                return false;
        for (const auto& group : m_groups) {
            for (const auto& required : group.second.predecessors)
                if (intersects(required))
                    return false;
            for (const auto& protected_root : group.second.protections)
                if (intersects(protected_root))
                    return false;
        }
    }
    // claim() also validates all shared prerequisite/guard requirements.
    // Use a scratch ledger so any throwing validation leaves this ledger
    // exactly unchanged, including newly discovered normal-root facts.
    ExecutionLedger staged = *this;
    if (!staged.claim(owner, transition, predecessors, protections))
        return false;
    auto& current = staged.require_group(owner);
    for (std::size_t index = 0; index < members.size(); ++index) {
        const auto& member = members[index];
        current.support_members.push_back({member});
        staged.m_member_owners.emplace(member, owner);
    }
    *this = std::move(staged);
    return true;
}

ProtectionOutputState ExecutionLedger::protection_state(const ProtectionExecutionKey& key) const
{
    const auto found = m_protections.find(key);
    if (found == m_protections.end())
        throw std::logic_error("Normal protection output does not belong to a tracked receiver window.");
    return found->second.output;
}

void ExecutionLedger::begin_protection(const ProtectionExecutionKey& key, std::uint64_t actual_fingerprint)
{
    const auto found = m_protections.find(key);
    if (found == m_protections.end() || actual_fingerprint != found->second.requirement.geometry_fingerprint ||
        found->second.output == ProtectionOutputState::Started)
        throw std::logic_error("A related protection path lost its frozen identity or started an overlapping normal dispatch.");
    // This is a normal dispatcher boundary, not a positive-E receipt. Even
    // a path that later emits no material has already closed the window.
    // Repeated native passes remain native: keep the irreversible Started
    // fact rather than suppressing output or manufacturing a new capacity.
    found->second.output = ProtectionOutputState::Started;
}

void ExecutionLedger::complete_protection(const ProtectionExecutionKey& key, std::uint64_t actual_fingerprint)
{
    const auto found = m_protections.find(key);
    if (found == m_protections.end() || found->second.output != ProtectionOutputState::Started ||
        actual_fingerprint != found->second.requirement.geometry_fingerprint)
        throw std::logic_error("A related protection path cannot complete without its normal-output start and frozen geometry.");
    found->second.output = ProtectionOutputState::Completed;
}

bool ExecutionLedger::protection_window_open(const ReceiverKey& group) const
{
    const auto* current = state(group);
    if (current == nullptr)
        return false;
    for (const auto& protection : current->protections)
        if (protection_state(protection.key) != ProtectionOutputState::NotStarted)
            return false;
    return true;
}

bool ExecutionLedger::predecessor_completed(const PredecessorExecutionKey& key) const
{
    const auto found = m_predecessors.find(key);
    return found != m_predecessors.end() && found->second.completed;
}

void ExecutionLedger::complete_predecessor(const PredecessorExecutionKey& key, unsigned int actual_tool,
                          std::uint64_t actual_fingerprint, double actual_motion_mm3)
{
    const auto found = m_predecessors.find(key);
    if (found == m_predecessors.end())
        throw std::logic_error("Normal wall completion does not belong to a tracked receiver predecessor.");
    auto& current = found->second;
    if (current.completed || actual_tool != current.requirement.original_extruder ||
        actual_fingerprint != current.requirement.geometry_fingerprint ||
        !std::isfinite(actual_motion_mm3) || actual_motion_mm3 <= 0.)
        throw std::logic_error("Normal wall completion is repeated or lacks its expected tool, geometry or positive motion extrusion.");
    current.completed = true;
}

bool ExecutionLedger::predecessors_completed(const ReceiverKey& group) const
{
    const auto* current = state(group);
    if (current == nullptr)
        return false;
    for (const auto& predecessor : current->predecessors)
        if (!predecessor_completed(predecessor.key))
            return false;
    return true;
}

const ReceiverExecutionState* ExecutionLedger::state(const ReceiverKey& group) const
{
    const auto found = m_groups.find(group);
    return found == m_groups.end() ? nullptr : &found->second;
}

bool ExecutionLedger::completed(const ReceiverKey& group) const
{
    const auto* current = state(group);
    return current != nullptr && current->output == ReceiverOutputState::Completed;
}

bool ExecutionLedger::can_refund(const ReceiverKey& group) const
{
    const auto* current = state(group);
    if (current == nullptr || current->withheld || current->output != ReceiverOutputState::Prepared)
        return false;
    const auto transition = m_transitions.find(current->transition);
    return transition != m_transitions.end() && !transition->second.started && !transition->second.route_frozen;
}

void ExecutionLedger::release(const ReceiverKey& group)
{
    if (!can_refund(group))
        throw std::logic_error("Cannot refund a receiver after withholding, template generation or receiver output.");
    const auto& current = require_group(group);
    for (const auto& member : current.support_members)
        m_member_owners.erase(member.key);
    m_member_owners.erase(group);
    m_groups.erase(group);
}

void ExecutionLedger::note_withheld(const ReceiverKey& group)
{
    auto& current = require_group(group);
    if (current.output == ReceiverOutputState::Emitting || current.output == ReceiverOutputState::Failed)
        throw std::logic_error("Cannot traverse a failed or currently emitting receiver as normal support.");
    const auto transition = m_transitions.find(current.transition);
    if (m_recipe_stamp != 0 && (transition == m_transitions.end() || !transition->second.route_frozen))
        throw std::logic_error("A normal slot cannot be withheld before its execution route is frozen.");
    current.withheld = true;
}

void ExecutionLedger::note_withheld_member(const ReceiverKey& owner, std::size_t member_index)
{
    auto& current = require_group(owner);
    if (member_index >= current.support_members.size())
        throw std::logic_error("A support program normal slot has no matching complete member.");
    auto& member = current.support_members[member_index];
    if (member.withheld || member.output == ReceiverOutputState::Emitting ||
        member.output == ReceiverOutputState::Failed)
        throw std::logic_error("A support member normal slot was repeated or overlaps failed output.");
    note_withheld(owner);
    member.withheld = true;
}

void ExecutionLedger::begin_member(const ReceiverKey& owner, std::size_t member_index)
{
    auto& current = require_group(owner);
    if (current.output != ReceiverOutputState::Emitting || member_index != current.next_member ||
        member_index >= current.support_members.size() ||
        current.support_members[member_index].output != ReceiverOutputState::Prepared)
        throw std::logic_error("A support program must execute every whole native member once in frozen order.");
    current.support_members[member_index].output = ReceiverOutputState::Emitting;
}

void ExecutionLedger::complete_member(const ReceiverKey& owner, std::size_t member_index, double actual_mm3)
{
    auto& current = require_group(owner);
    if (current.output != ReceiverOutputState::Emitting || member_index != current.next_member ||
        member_index >= current.support_members.size() ||
        current.support_members[member_index].output != ReceiverOutputState::Emitting ||
        !std::isfinite(actual_mm3) || actual_mm3 <= 0.)
        throw std::logic_error("A support member lacks one complete native dispatch and positive net XY deposition.");
    auto& member = current.support_members[member_index];
    member.actual_mm3 = actual_mm3;
    member.output = ReceiverOutputState::Completed;
    ++current.next_member;
}

void ExecutionLedger::begin_template(const ExecutionTransitionKey& transition)
{
    // Query before insertion: an unplanned external-only pair deliberately
    // has no recipe, whereas every claimed pair must have been frozen.
    const ToolchangeRoute selected = route(transition);
    auto& current = m_transitions[transition];
    current.route = selected;
    if (current.started)
        throw std::logic_error("A receiver tool-change template was executed more than once.");
    // Readiness is a runtime fact, separate from the finalizer's static
    // same-island proof. Check EVERY instance before spending any external
    // discount. An earlier original slot may already have been withheld;
    // missing walls must abort, never release that claim and continue.
    for (const auto& group : m_groups) {
        if ((group.second.transition < transition) || (transition < group.second.transition))
            continue;
        if (!predecessors_completed(group.first))
            throw std::logic_error("A required normal tree wall was not completed before the receiver tool change.");
        if (!protection_window_open(group.first))
            throw std::logic_error("A related interface/contact protection path started before the receiver tool change.");
    }
    // A failed readiness check above has not generated output. Preserve
    // that preflight state instead of freezing an implicit external route
    // on a throwing call. Explicitly frozen routes remain immutable.
    // Mark before calling the writer: even generation of a string can
    // advance extrusion, travel, retraction and object-label state.
    current.route_frozen = true;
    current.started = true;
}

void ExecutionLedger::complete_template(const ExecutionTransitionKey& transition)
{
    auto found = m_transitions.find(transition);
    if (found == m_transitions.end() || !found->second.started || found->second.verified)
        throw std::logic_error("A receiver template cannot complete before starting or complete twice.");
    found->second.verified = true;
}

void ExecutionLedger::begin_receiver(const ReceiverKey& group)
{
    auto& current = require_group(group);
    const auto transition = m_transitions.find(current.transition);
    if (current.output != ReceiverOutputState::Prepared || transition == m_transitions.end() ||
        !transition->second.verified || !predecessors_completed(group) || !protection_window_open(group))
        throw std::logic_error("A receiver needs one verified tool-change template and one unused output slot.");
    current.output = ReceiverOutputState::Emitting;
}

void ExecutionLedger::complete_receiver(const ReceiverKey& group)
{
    auto& current = require_group(group);
    if (current.output != ReceiverOutputState::Emitting)
        throw std::logic_error("A receiver cannot complete before output or complete twice.");
    if (current.next_member != current.support_members.size())
        throw std::logic_error("A support program cannot complete with missing mandatory members.");
    for (const auto& member : current.support_members)
        if (member.output != ReceiverOutputState::Completed)
            throw std::logic_error("A support program contains an incomplete native member.");
    current.output = ReceiverOutputState::Completed;
}

void ExecutionLedger::fail_receiver(const ReceiverKey& group)
{
    require_group(group).output = ReceiverOutputState::Failed;
}

void ExecutionLedger::require_event_complete() const
{
    for (const auto& group : m_groups)
        if (group.second.output != ReceiverOutputState::Completed)
            throw std::logic_error("A reserved receiver was not completely emitted at its canonical-Z event.");
    for (const auto& transition : m_transitions)
        if (transition.second.started && !transition.second.verified)
            throw std::logic_error("A receiver tool-change template started but was not verified.");
    for (const auto& protection : m_protections)
        if (protection.second.output == ProtectionOutputState::Started)
            throw std::logic_error("A related protection root started but its native dispatch did not complete.");
}

ReceiverExecutionState& ExecutionLedger::require_group(const ReceiverKey& group)
{
    const auto found = m_groups.find(group);
    if (found == m_groups.end())
        throw std::logic_error("Receiver execution identity is not claimed in this event.");
    return found->second;
}

} // namespace FlushReceiver
} // namespace Slic3r
