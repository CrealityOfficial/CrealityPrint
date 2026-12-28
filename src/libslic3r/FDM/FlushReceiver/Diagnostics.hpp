#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace Slic3r::FlushReceiver {

// These strings are persisted verbatim in flush_receiver_diagnostic comments.
// Keep them stable for previously exported files and out of the translated UI.
namespace DiagnosticMessage {
inline constexpr char object_exclusion[] =
    "Disable Exclude objects to reuse support: cancelling a receiver object would skip already credited flushing.";
inline constexpr char qualification_audit[] =
    "Zero-allocation counts are qualification checks, not unique paths; source groups may be checked at several events or instances.";
inline constexpr char no_credit[] =
    "No receiver credit was allocated; no recorded qualification rejection explains this result.";
inline constexpr char object_zaa[] = "Objects using ZAA compensation cannot supply receivers";
} // namespace DiagnosticMessage

enum class PreviewStatus { Inactive, Allocated, NoPaths, ObjectExclusion, NoPathsZaa };

inline bool is_object_zaa_diagnostic(std::string_view message)
{
    constexpr std::string_view reason = DiagnosticMessage::object_zaa;
    if (message.substr(0, reason.size()) != reason || message.substr(reason.size(), 2) != " (")
        return false;
    message.remove_prefix(reason.size() + 2);
    const auto count_end = message.find_first_not_of("0123456789");
    return count_end != std::string_view::npos && count_end != 0 && message.front() != '0' &&
           message.substr(count_end) == " object checks).";
}

inline PreviewStatus preview_status(bool has_receivers, unsigned filament_changes, const std::vector<std::string>& diagnostics)
{
    // Measured volumes take precedence over stale or partial diagnostics.
    if (has_receivers)
        return PreviewStatus::Allocated;
    if (filament_changes == 0)
        return PreviewStatus::Inactive;

    PreviewStatus status = PreviewStatus::Inactive;
    for (const auto& message : diagnostics) {
        if (message == DiagnosticMessage::object_exclusion || message == "Disable Exclude objects to reuse support.")
            return PreviewStatus::ObjectExclusion;
        if (is_object_zaa_diagnostic(message))
            status = PreviewStatus::NoPathsZaa;
        else if (status == PreviewStatus::Inactive &&
                 (message == DiagnosticMessage::qualification_audit || message == DiagnosticMessage::no_credit))
            status = PreviewStatus::NoPaths;
    }
    return status;
}

} // namespace Slic3r::FlushReceiver
