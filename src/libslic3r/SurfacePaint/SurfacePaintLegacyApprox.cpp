#include "SurfacePaintLegacyApprox.hpp"
#include "SurfacePaintHostMemory.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <limits>
#include <new>
#include <vector>

namespace Slic3r::SurfacePaintLegacyApprox {
namespace {
constexpr int64_t denominator = int64_t{1} << 30;
struct Point { int64_t x, y; };
struct Triangle { std::array<Point, 3> v; };
struct Leaf { Triangle triangle; uint16_t state; };
struct Stop { Failure failure; const char* detail; };
constexpr uint64_t output_fixed_bytes = sizeof(TriangleSelector::TriangleSplittingData) + 32u + 32u + 32u;
Triangle root() { return {{{{denominator, 0}, {0, denominator}, {0, 0}}}}; }
Point midpoint(Point a, Point b) { return {(a.x + b.x) / 2, (a.y + b.y) / 2}; }

// These native-child formulas mirror TriangleSelector::perform_split and the
// exact preflight implementation; the wire traversal is reverse native DFS.
std::array<Triangle, 4> split(const Triangle& t, unsigned sides, unsigned special)
{
    const auto a = t.v[special], b = t.v[(special + 1) % 3], c = t.v[(special + 2) % 3];
    const auto ab = midpoint(a, b), bc = midpoint(b, c), ca = midpoint(c, a);
    std::array<Triangle, 4> out{};
    if (sides == 1) {
        out[0].v = {{a, b, bc}}; out[1].v = {{bc, c, a}};
    } else if (sides == 2) {
        out[0].v = {{a, ab, ca}}; out[1].v = {{ab, b, ca}}; out[2].v = {{b, c, ca}};
    } else {
        out[0].v = {{a, ab, ca}}; out[1].v = {{ab, b, bc}};
        out[2].v = {{bc, c, ca}}; out[3].v = {{ab, bc, ca}};
    }
    return out;
}

bool overlaps(const Triangle& a, const Triangle& b)
{
    // Coordinates are in [0,2^30]. Each projection is a sum of two signed
    // products bounded by 2^60, hence lies in [-2^61,2^61] without overflow.
    for (const auto* t : {&a, &b}) for (unsigned edge = 0; edge < 3; ++edge) {
        const auto p = t->v[edge], q = t->v[(edge + 1) % 3];
        const int64_t nx = p.y - q.y, ny = q.x - p.x;
        const auto projection = [=](Point r) { return nx * r.x + ny * r.y; };
        int64_t amin = projection(a.v[0]), amax = amin;
        int64_t bmin = projection(b.v[0]), bmax = bmin;
        for (unsigned i = 1; i < 3; ++i) {
            amin = (std::min)(amin, projection(a.v[i])); amax = (std::max)(amax, projection(a.v[i]));
            bmin = (std::min)(bmin, projection(b.v[i])); bmax = (std::max)(bmax, projection(b.v[i]));
        }
        if (amax <= bmin || bmax <= amin) return false;
    }
    return true;
}

struct Context {
    const Options& options;
    Metrics& m;
    SurfacePaintHostMemoryScope scope{options.max_scratch_bytes};
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    uint64_t bytes = 0, completed_roots = 0, total_roots = 0, work_units = 0, last_progress_ms = 0;
    ~Context() { release(bytes); }
    void check(bool force = false) {
        if (options.cancelled && options.cancelled()) throw Stop{Failure::Cancelled, "cancelled"};
        // Geometry loops call this at bounded work intervals, including inside
        // one root. Avoid a system clock query for every bit/overlap operation.
        if (!force && (++work_units & 1023u) != 0u) return;
        m.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count());
        if (m.elapsed_ms >= options.max_time_ms) throw Stop{Failure::TimeBudget, "time quota reached"};
        if (options.progress && (force || m.elapsed_ms - last_progress_ms >= options.progress_interval_ms)) {
            last_progress_ms = m.elapsed_ms;
            options.progress({completed_roots, total_roots, m.source_nodes, m.output_nodes, work_units, m.elapsed_ms});
            if (options.cancelled && options.cancelled()) throw Stop{Failure::Cancelled, "cancelled"};
        }
    }
    void acquire(uint64_t n) {
        if (n > (std::numeric_limits<size_t>::max)())
            throw Stop{Failure::ScratchBudget, "accounted scratch/output capacity quota reached"};
        surface_paint_host_memory().acquire(size_t(n), SurfacePaintHostMemoryKind::Scratch);
        bytes += n;
    }
    void release(uint64_t n) noexcept {
        surface_paint_host_memory().release(size_t(n), SurfacePaintHostMemoryKind::Scratch);
        bytes -= n;
    }
    void source_node() {
        check(); if (m.source_nodes >= options.max_nodes) throw Stop{Failure::NodeBudget, "source node quota reached"};
        ++m.source_nodes;
    }
    void output_nodes(uint64_t count, uint16_t depth) {
        check(); if (count > options.max_nodes || m.output_nodes > options.max_nodes - count)
            throw Stop{Failure::NodeBudget, "output node quota reached"};
        m.output_nodes += count; m.max_depth = (std::max)(m.max_depth, depth);
    }
};

template<class T> struct Buffer {
    SurfacePaintHostVector<T> v;
    explicit Buffer(Context&) {}
    void reserve(size_t n) {
        if (n <= v.capacity()) return;
        const size_t capacity = (std::max)(n, (std::max)(size_t{16}, v.capacity() * 2));
        v.reserve(capacity);
    }
    void push(const T& value) { reserve(v.size() + 1); v.push_back(value); }
};

struct Reader {
    Context& c;
    const std::vector<bool>& bits;
    size_t position, end;
    Buffer<Leaf>& leaves;
    bool red_only = true;
    uint16_t max_depth = 0;
    unsigned nibble() {
        c.check();
        if (position > end || end - position < 4) throw Stop{Failure::Malformed, "truncated node/state extension"};
        unsigned n = 0;
        for (unsigned b = 0; b < 4; ++b) if (bits[position++]) n |= 1u << b;
        return n;
    }
    void node(const Triangle& triangle, uint16_t depth) {
        c.source_node(); max_depth = (std::max)(max_depth, depth);
        const auto code = nibble(), sides = code & 3u, special = code >> 2;
        if (sides == 0) {
            unsigned state = special;
            if (state == 3) {
                unsigned extension;
                do {
                    extension = nibble(); state += extension;
                    if (!surface_paint_state_code_is_valid(state))
                        throw Stop{Failure::UnsupportedState, "material state exceeds application limit"};
                } while (extension == 15);
            }
            leaves.push({triangle, static_cast<uint16_t>(state)}); return;
        }
        if (special > 2 || (sides == 3 && special != 0))
            throw Stop{Failure::Malformed, "illegal split/special-side combination"};
        if (depth >= 30) throw Stop{Failure::PrecisionLimit, "source midpoint depth exceeds exact dyadic range 30"};
        red_only = red_only && sides == 3;
        const auto children = split(triangle, sides, special);
        for (unsigned child = sides + 1; child-- > 0;) node(children[child], uint16_t(depth + 1));
    }
};

struct Writer {
    Context& c;
    TriangleSelector::TriangleSplittingData data;
    std::array<bool, 256> root_used{};
    uint64_t output_bytes = output_fixed_bytes;
    void reserve_bits(size_t n) {
        if (n > size_t(INT32_MAX))
            throw Stop{Failure::NodeBudget, "serialized mapping exceeds signed index range"};
        if (n <= data.bitstream.capacity()) return;
        const size_t capacity = ((std::max)(n, (std::max)(size_t{64}, data.bitstream.capacity() * 2)) + 63) / 64 * 64;
        const auto old_bytes = data.bitstream.capacity() ? uint64_t(data.bitstream.capacity()) / 8 + 32u : 0u;
        const auto new_bytes = uint64_t(capacity) / 8 + 32u;
        c.acquire(new_bytes);
        data.bitstream.reserve(capacity);
        const auto actual_bytes = uint64_t(data.bitstream.capacity()) / 8 + 32u;
        if (actual_bytes > new_bytes) c.acquire(actual_bytes - new_bytes);
        c.release(old_bytes);
        output_bytes += actual_bytes - old_bytes;
    }
    void nibble(unsigned code) {
        reserve_bits(data.bitstream.size() + 4);
        for (unsigned bit = 0; bit < 4; ++bit) data.bitstream.push_back((code & (1u << bit)) != 0);
    }
    void state(unsigned state) {
        root_used[state] = true;
        if (state < 3) nibble(state << 2);
        else {
            nibble(12); state -= 3;
            while (state >= 15) { nibble(15); state -= 15; }
            nibble(state);
        }
    }
};

struct RealPoint { long double x, y; };
RealPoint real(Point p) { return {static_cast<long double>(p.x) / denominator, static_cast<long double>(p.y) / denominator}; }
long double side(RealPoint a, RealPoint b, RealPoint p) { return (b.x-a.x)*(p.y-a.y) - (b.y-a.y)*(p.x-a.x); }
long double intersection_area(const Triangle& source, const Triangle& cell)
{
    std::array<RealPoint, 12> polygon{}, next{};
    size_t count = 3;
    for (size_t i = 0; i < count; ++i) polygon[i] = real(source.v[i]);
    for (unsigned edge = 0; edge < 3 && count != 0; ++edge) {
        const auto a = real(cell.v[edge]), b = real(cell.v[(edge + 1) % 3]);
        size_t next_count = 0;
        auto previous = polygon[count - 1];
        long double previous_side = side(a, b, previous);
        for (size_t i = 0; i < count; ++i) {
            const auto current = polygon[i];
            const long double current_side = side(a, b, current);
            if ((previous_side >= 0) != (current_side >= 0)) {
                const long double ratio = previous_side / (previous_side - current_side);
                if (next_count >= next.size()) throw Stop{Failure::PrecisionLimit, "clipping polygon overflow"};
                next[next_count++] = {previous.x + ratio*(current.x-previous.x), previous.y + ratio*(current.y-previous.y)};
            }
            if (current_side >= 0) {
                if (next_count >= next.size()) throw Stop{Failure::PrecisionLimit, "clipping polygon overflow"};
                next[next_count++] = current;
            }
            previous = current; previous_side = current_side;
        }
        polygon = next; count = next_count;
    }
    long double area = 0;
    // Translating to vertex zero avoids subtracting large shoelace sums.
    for (size_t i = 1; i + 1 < count; ++i) area += side(polygon[0], polygon[i], polygon[i + 1]);
    return std::abs(area) / 2;
}

struct Normalizer {
    Context& c;
    Writer& writer;
    const SurfacePaintHostVector<Leaf>& leaves;
    Vec3d axis_x, axis_y;
    long double area_scale;
    bool force_exact;
    bool approximate = false;
    double max_edge(const Triangle& t) const {
        double maximum = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const auto a = t.v[i], b = t.v[(i + 1) % 3];
            const double dx = double(a.x - b.x) / double(denominator), dy = double(a.y - b.y) / double(denominator);
            maximum = (std::max)(maximum, (dx * axis_x + dy * axis_y).norm());
        }
        return maximum;
    }
    void approximate_leaf(const Triangle& t, const SurfacePaintHostVector<size_t>& candidates, double edge) {
        std::array<long double, 256> areas{};
        for (const size_t i : candidates) {
            c.check();
            const auto area = intersection_area(leaves[i].triangle, t);
            if (!(area > 0) || !std::isfinite(area))
                throw Stop{Failure::PrecisionLimit, "positive exact overlap lost by numeric area clipping"};
            areas[leaves[i].state] += area;
        }
        unsigned winner = 0;
        long double total = 0;
        for (unsigned i = 0; i < areas.size(); ++i) {
            total += areas[i];
            if (areas[i] > areas[winner]) winner = i; // Exact numeric ties choose the smaller discrete state.
        }
        const long double expected = intersection_area(t, t);
        if (!(expected > 0) || std::abs(total - expected) > expected * 1e-8L)
            throw Stop{Failure::PrecisionLimit, "clipped partition failed area conservation check"};
        writer.state(winner); approximate = true; ++c.m.approximate_nodes;
        c.m.max_approx_cell_mm = (std::max)(c.m.max_approx_cell_mm, edge);
        for (unsigned i = 0; i < areas.size(); ++i) if (i != winner) {
            const double lost = static_cast<double>(areas[i] * area_scale);
            c.m.per_state_loss_mm2[i] += lost; c.m.mismatch_mm2 += lost;
        }
    }
    void node(const Triangle& triangle, uint16_t depth, const SurfacePaintHostVector<size_t>& candidates) {
        c.output_nodes(1, depth);
        if (candidates.empty()) throw Stop{Failure::PrecisionLimit, "empty exact overlap partition"};
        const unsigned state = leaves[candidates.front()].state;
        const bool uniform = std::all_of(candidates.begin(), candidates.end(), [&](size_t i) { return leaves[i].state == state; });
        if (uniform) { writer.state(state); return; }
        const double edge = max_edge(triangle);
        if (edge <= c.options.tolerance_mm && (!force_exact || depth >= c.options.max_depth)) {
            approximate_leaf(triangle, candidates, edge); return;
        }
        if (depth >= c.options.max_depth)
            throw Stop{Failure::PrecisionLimit, "maximum red depth cannot satisfy requested world-space tolerance"};
        writer.nibble(3);
        const auto children = split(triangle, 3, 0);
        for (unsigned child = 4; child-- > 0;) {
            Buffer<size_t> selected(c); selected.reserve(candidates.size());
            for (size_t i : candidates) {
                c.check(); if (overlaps(leaves[i].triangle, children[child])) selected.push(i);
            }
            node(children[child], uint16_t(depth + 1), selected.v);
        }
    }
};

bool exact_grid_boundaries(Context& c, const SurfacePaintHostVector<Leaf>& leaves)
{
    const auto cross = [](Point a, Point b, Point p) {
        return (b.x-a.x)*(p.y-a.y) - (b.y-a.y)*(p.x-a.x);
    };
    // Exactness is an optional proof, not permission to spend quadratic work
    // on a large valid root. Above this bound use the same tolerance-certified
    // clipping path; uniform cells still remain exact and no color is invented.
    if (leaves.size() > 1024u) return false;
    unsigned required_depth = 0;
    for (size_t i = 0; i < leaves.size(); ++i) for (size_t j = i + 1; j < leaves.size(); ++j) {
        c.check(); if (leaves[i].state == leaves[j].state) continue;
        for (unsigned e = 0; e < 3; ++e) for (unsigned f = 0; f < 3; ++f) {
            const auto a = leaves[i].triangle.v[e], b = leaves[i].triangle.v[(e + 1) % 3];
            const auto p = leaves[j].triangle.v[f], q = leaves[j].triangle.v[(f + 1) % 3];
            if (cross(a, b, p) != 0 || cross(a, b, q) != 0) continue;
            const bool use_x = a.x != b.x;
            const int64_t av = use_x ? a.x : a.y, bv = use_x ? b.x : b.y;
            const int64_t pv = use_x ? p.x : p.y, qv = use_x ? q.x : q.y;
            if ((std::max)((std::min)(av, bv), (std::min)(pv, qv)) >=
                (std::min)((std::max)(av, bv), (std::max)(pv, qv))) continue;
            int64_t offset;
            if (a.x == b.x) offset = a.x;
            else if (a.y == b.y) offset = a.y;
            else if (a.x + a.y == b.x + b.y) offset = a.x + a.y;
            else return false; // A visible non-grid diagonal cannot be represented by any red subdivision.
            unsigned depth = offset == 0 ? 0 : 30;
            while (depth > 0 && (offset & 1) == 0) { --depth; offset /= 2; }
            required_depth = (std::max)(required_depth, depth);
            if (required_depth > c.options.max_depth) return false;
        }
    }
    // Grammar partitions are complete. Every inter-material edge now lies on
    // a dyadic grid line at this depth, proving finite exact red refinement.
    return true;
}

} // namespace

void AnnotationDeleter::operator()(TriangleSelector::TriangleSplittingData* data) const noexcept
{
    delete data;
    surface_paint_host_memory().release(size_t(charged_bytes), SurfacePaintHostMemoryKind::Scratch);
}

const char* failure_name(Failure failure)
{
    switch (failure) {
    case Failure::None: return "None";
    case Failure::InvalidInput: return "InvalidInput";
    case Failure::Malformed: return "Malformed";
    case Failure::UnsupportedState: return "UnsupportedState";
    case Failure::Cancelled: return "Cancelled";
    case Failure::NodeBudget: return "NodeBudget";
    case Failure::ScratchBudget: return "ScratchBudget";
    case Failure::TimeBudget: return "TimeBudget";
    case Failure::PrecisionLimit: return "PrecisionLimit";
    }
    return "Unknown";
}

Result convert(const TriangleSelector::TriangleSplittingData& source,
               const indexed_triangle_set& mesh, const Transform3d& metric, const Options& options)
{
    Result result;
    Context c{options, result.metrics};
    c.total_roots = source.triangles_to_split.size();
    try {
        c.check(true);
        if (!(options.tolerance_mm > 0) || !std::isfinite(options.tolerance_mm) || options.max_depth > 16 ||
            !metric.matrix().allFinite() || metric.matrix()(3, 0) != 0 || metric.matrix()(3, 1) != 0 ||
            metric.matrix()(3, 2) != 0 || metric.matrix()(3, 3) != 1)
            throw Stop{Failure::InvalidInput, "invalid tolerance, depth, or affine transform"};
        // Reserve recursion, diagnostic strings, output object and its small
        // default state vector before any corresponding allocation.
        c.acquire(65536u + 512u + output_fixed_bytes);
        result.metrics.numeric_qualification = "Exact uniformity: dyadic int64 SAT, source depth<=30; numeric area: long double mantissa="
            + std::to_string(LDBL_MANT_DIG) + "; areas/ties are numeric, not certified exact; memory includes global ledger charges, vector capacity/reallocation overlap, allocation allowance and 64KiB recursion allowance.";
        Writer writer{c};
        if (writer.data.used_states.capacity() > 256u)
            throw Stop{Failure::ScratchBudget, "state vector exceeded reserved capacity"};
        const auto& mappings = source.triangles_to_split;
        if (mappings.empty() != source.bitstream.empty() || source.bitstream.size() % 4 != 0)
            throw Stop{Failure::Malformed, "inconsistent mappings/bitstream or non-nibble data"};
        const uint64_t mapping_reserve = mappings.empty() ? 0u :
            uint64_t(mappings.size()) * sizeof(TriangleSelector::TriangleBitStreamMapping) + 32u;
        c.acquire(mapping_reserve);
        writer.data.triangles_to_split.reserve(mappings.size());
        const uint64_t mapping_bytes = writer.data.triangles_to_split.capacity() ?
            uint64_t(writer.data.triangles_to_split.capacity()) * sizeof(TriangleSelector::TriangleBitStreamMapping) + 32u : 0u;
        if (mapping_bytes > mapping_reserve) c.acquire(mapping_bytes - mapping_reserve);
        writer.output_bytes += mapping_bytes;
        Buffer<Leaf> leaves(c);
        int previous_facet = -1;
        for (size_t root_index = 0; root_index < mappings.size(); ++root_index) {
            c.check();
            const auto& mapping = mappings[root_index];
            const int facet = mapping.triangle_idx;
            const int begin_index = mapping.bitstream_start_idx;
            const size_t end = root_index + 1 < mappings.size() ? size_t(mappings[root_index + 1].bitstream_start_idx) : source.bitstream.size();
            if (facet <= previous_facet || facet < 0 || size_t(facet) >= mesh.indices.size() || begin_index < 0 ||
                (root_index == 0 && begin_index != 0) || size_t(begin_index) % 4 != 0 || end % 4 != 0 ||
                size_t(begin_index) >= end || end > source.bitstream.size())
                throw Stop{Failure::Malformed, "invalid facet or bitstream mapping"};
            previous_facet = facet;
            const auto& indices = mesh.indices[size_t(facet)];
            std::array<Vec3d, 3> vertices;
            for (unsigned i = 0; i < 3; ++i) {
                if (indices[i] < 0 || size_t(indices[i]) >= mesh.vertices.size())
                    throw Stop{Failure::InvalidInput, "mesh vertex index out of range"};
                vertices[i] = mesh.vertices[size_t(indices[i])].cast<double>();
                if (!vertices[i].allFinite()) throw Stop{Failure::InvalidInput, "nonfinite mesh vertex"};
            }
            const Vec3d axis_x = metric.linear() * (vertices[0] - vertices[2]);
            const Vec3d axis_y = metric.linear() * (vertices[1] - vertices[2]);
            const double area_scale = axis_x.cross(axis_y).norm();
            if (!(area_scale > 0) || !std::isfinite(area_scale) || !std::isfinite(axis_x.norm()) || !std::isfinite(axis_y.norm()))
                throw Stop{Failure::InvalidInput, "degenerate or overflowing transformed facet"};
            leaves.v.clear();
            const auto before_source_nodes = c.m.source_nodes;
            Reader reader{c, source.bitstream, size_t(begin_index), end, leaves}; reader.node(root(), 0);
            if (reader.position != end) throw Stop{Failure::Malformed, "extra data after root tree"};
            if (writer.data.bitstream.size() > size_t((std::numeric_limits<int>::max)()))
                throw Stop{Failure::NodeBudget, "serialized mapping exceeds signed index range"};
            const auto root_begin = writer.data.bitstream.size();
            writer.root_used.fill(false);
            writer.data.triangles_to_split.emplace_back(facet, int(root_begin));
            const unsigned state = leaves.v.front().state;
            if (std::all_of(leaves.v.begin(), leaves.v.end(), [=](const Leaf& leaf) { return leaf.state == state; })) {
                c.output_nodes(1, 0); writer.state(state); ++c.m.exact_roots;
            } else if (reader.red_only && reader.max_depth <= options.max_depth) {
                c.output_nodes(c.m.source_nodes - before_source_nodes, reader.max_depth);
                writer.reserve_bits(writer.data.bitstream.size() + end - size_t(begin_index));
                for (size_t bit = size_t(begin_index); bit < end; ++bit) { c.check(); writer.data.bitstream.push_back(source.bitstream[bit]); }
                for (const auto& leaf : leaves.v) writer.root_used[leaf.state] = true;
                ++c.m.exact_roots;
            } else {
                Buffer<size_t> candidates(c); candidates.reserve(leaves.v.size());
                for (size_t i = 0; i < leaves.v.size(); ++i) candidates.push(i);
                const bool force_exact = exact_grid_boundaries(c, leaves.v);
                Normalizer normalizer{c, writer, leaves.v, axis_x, axis_y, area_scale, force_exact};
                normalizer.node(root(), 0, candidates.v);
                if (normalizer.approximate) ++c.m.approximate_roots; else ++c.m.exact_roots;
            }
            // Canonical selector streams represent an all-default root by its
            // absence. Dropped roots must not contribute to used-state flags.
            if (std::none_of(writer.root_used.begin() + 1, writer.root_used.end(), [](bool used) { return used; })) {
                writer.data.bitstream.resize(root_begin);
                writer.data.triangles_to_split.pop_back();
            } else {
                for (size_t state_index = 0; state_index < writer.root_used.size(); ++state_index)
                    if (writer.root_used[state_index]) writer.data.used_states[state_index] = true;
            }
            c.completed_roots = root_index + 1u;
        }
        c.check(true); c.m.exact_nodes = c.m.output_nodes - c.m.approximate_nodes;
        result.annotation = decltype(result.annotation)(
            new TriangleSelector::TriangleSplittingData(std::move(writer.data)), AnnotationDeleter{writer.output_bytes});
        c.bytes -= writer.output_bytes; // The returned owner retains these global charges.
    } catch (const Stop& stop) {
        result.failure = stop.failure; result.detail = stop.detail;
    } catch (const std::bad_alloc&) {
        result.failure = Failure::ScratchBudget; result.detail = "allocation failed";
    }
    result.metrics.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - c.start).count());
    result.metrics.peak_scratch_bytes = c.scope.peak_bytes;
    return result;
}

} // namespace Slic3r::SurfacePaintLegacyApprox
