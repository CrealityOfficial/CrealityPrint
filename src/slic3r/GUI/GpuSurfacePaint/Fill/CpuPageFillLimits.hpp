#pragma once
#include <cstdint>
namespace Slic3r::GUI::PageFill::cpu_sparse {
// Private click preparation, including shared exact members. This does not
// change hover, global Host, history, GPU scratch or Working root budgets.
inline constexpr uint64_t kFillHostLimitBytes = 1ull << 30;
// Direct Page commit retains exact members while producing and archiving Pages.
// This is an independent ceiling, still intersected with global Host admission.
inline constexpr uint64_t kFillCommitHostLimitBytes = 3ull << 30;
}
