#ifndef slic3r_FDM_FlushReceiver_ExportSessionInternal_hpp_
#define slic3r_FDM_FlushReceiver_ExportSessionInternal_hpp_

#include "Plan.hpp"

namespace Slic3r::FlushReceiver::detail {

// Shared source validation for preparation and the live template boundary.
bool flush_receiver_is_base_program(SupportReceiverSource source);
bool flush_receiver_validate_base_programs(const Print& print, const LayerTools& tools, const TransitionPlan& transition);

} // namespace Slic3r::FlushReceiver::detail

#endif // slic3r_FDM_FlushReceiver_ExportSessionInternal_hpp_
