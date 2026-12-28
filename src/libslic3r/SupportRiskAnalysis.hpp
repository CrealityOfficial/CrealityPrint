#ifndef slic3r_SupportRiskAnalysis_hpp_
#define slic3r_SupportRiskAnalysis_hpp_

#include "IndependentIslandAnalysis.hpp"
#include "Polyline.hpp"
#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {
class PrintObject;
}
namespace Slic3r::SupportRisk {

struct Options
{
    // Empirical limits for the island's own contact patches, independent of the plate threshold.
    static constexpr double contact_threshold_mm = 32.;
    static constexpr double contact_height_ratio = 24.;
    static constexpr double min_free_growth_mm   = 2.5;

    double eccentric_threshold_mm = 1.2;
    double z_epsilon_mm           = 0.003;
    double geometry_close_mm      = 0.015;
    double overlap_epsilon_mm2    = 1e-7;
};
struct Moment
{
    double  volume = 0.;
    Vec3d   first  = Vec3d::Zero();
    Moment& operator+=(const Moment& b)
    {
        volume += b.volume;
        first += b.first;
        return *this;
    }
};
// This function clips every segment separately; both volume and first moments
// are conserved when a path spans distinct components. All storage owns data.
struct Path
{
    Polyline line;
    double   mm3_per_mm = 0., width_mm = 0., height_mm = 0.;
};
Moment integrate(const Path&, double print_z, const ExPolygons* clip = nullptr);

enum class Evaluation { NotMatched, HighRisk, Unevaluable, NotApplicable };
struct EdgeResult
{
    Evaluation            evaluation   = Evaluation::Unevaluable;
    bool                  outside_base = false;
    std::optional<double> K_mm;
    std::optional<double> unconstrained_K_mm;
    double                area_mm2 = 0., signed_margin_mm = 0., outside_mm = 0., J_mm3 = 0.;
    Vec2d                 base_center = Vec2d::Zero(), normal = Vec2d::Zero();
    std::string           reason;
};
EdgeResult evaluate(const ExPolygons& base, const Moment& combined, const Options& = {});
// Signed displacement of model centroid from support centroid, along the SAME
// critical edge normal, normalized by J/A. A negative value unloads that edge.
std::optional<double> payload_offset_ratio(const EdgeResult&, const Moment& model, const Moment& support);
// Evaluate combined printed material; payload displacement is diagnostic only.
EdgeResult evaluate_payload(const ExPolygons& base, const Moment& model, const Moment& support, const Options& = {});

struct LayerInput
{
    double            print_z = 0., height = 0.;
    std::vector<Path> paths;
    bool              unsupported = false;
};
struct Input
{
    std::vector<LayerInput> model, support;
    double                  top_gap_mm = 0.2, bottom_gap_mm = 0.2, base_influence_mm = 0.;
    std::string             unsupported_reason;
    bool                    support_on_build_plate_only = false;
};
struct Evidence
{
    double                z = 0.;
    std::vector<size_t>   groups, roots;
    Moment                model, support;
    Vec3d                 center = Vec3d::Zero();
    EdgeResult            edge;
    std::optional<double> payload_ratio;
    ExPolygons            base, contacts;
    std::string           anchor_mode = "unresolved";
};
struct GroupResult
{
    size_t                group = 0, evaluated_layers = 0, unresolved_layers = 0, not_applicable_layers = 0;
    Evaluation            evaluation = Evaluation::Unevaluable;
    std::optional<double> first_hit_z, peak_z, peak_K;
    std::string           reason;
};
struct Analysis
{
    std::string              schema       = "support_eccentricity_v4";
    std::string              anchor_model = "local_structural_root_v1";
    Options                  options;
    double                   base_influence_mm = 0., elapsed_ms = 0.;
    size_t                   candidate_count = 0, high_risk_count = 0, unresolved_count = 0, not_applicable_count = 0;
    std::vector<GroupResult> groups;
    std::vector<Evidence>    evidence;
};

Analysis analyze(const IndependentIslands::Analysis&, const Input&, const Options& = {}, const std::function<void()>& cancel = [] {});
Input    snapshot(const PrintObject&, const std::function<void()>& cancel = [] {});
// Protection follows the complete independent history of high-risk groups.
// The connection layer and reliable body are excluded. All coordinates stay object-local.
ExPolygons protection_regions(const IndependentIslands::Analysis&, const Analysis&, double print_z);
bool       protection_intersects(const Polyline&, const ExPolygons&, double bead_width_mm = 0.);
struct ProtectionRamp
{
    size_t group   = 0;
    double start_z = 0., full_z = 0.;
};
struct ProtectionZone
{
    size_t     group = 0;
    ExPolygons regions;
    double     progress = 1.;
};
// Each high-risk group ramps from its own birth to its first geometric hit.
// A group already risky at birth gets full protection immediately.
std::vector<ProtectionRamp> protection_ramps(const IndependentIslands::Analysis&, const Analysis&);
double                      protection_progress(double print_z, double start_z, double full_z);
std::vector<ProtectionZone> protection_zones(const IndependentIslands::Analysis&, const Analysis&, double print_z);
// Interpolate acceleration (1 -> 1/k), not the divisor (1 -> k).
double progressive_factor(double final_factor, double progress);
double protection_factor(const Polyline&, const std::vector<ProtectionZone>&, double final_factor, double bead_width_mm = 0.);
double protected_acceleration(double current, double normal, double factor);
} // namespace Slic3r::SupportRisk
#endif
