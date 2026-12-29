// Private implementation, included once by Materialization.cpp.
namespace {
constexpr uint64_t encoded_process_limit = 512ull << 20;
std::atomic<uint64_t> encoded_process_bytes{0u};
struct EncodedPersistentScope {
    SurfacePaintHostMemoryScope* previous = surface_paint_host_memory_scope();
    EncodedPersistentScope() { surface_paint_host_memory_scope() = nullptr; }
    ~EncodedPersistentScope() { surface_paint_host_memory_scope() = previous; }
};
bool encoded_stopped(const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{ return (cancel && cancel->load(std::memory_order_relaxed)) || (work && !work->wait(cancel)); }
uint64_t encoded_data_capacity(const TriangleSelector::TriangleSplittingData& data)
{
    return uint64_t(data.triangles_to_split.capacity()) * sizeof(TriangleSelector::TriangleBitStreamMapping) +
        uint64_t((data.bitstream.capacity() + 7u) / 8u) + uint64_t((data.used_states.capacity() + 7u) / 8u) + 96u;
}
struct EncodedOutputHashes {
    uint64_t output = 0u;
    uint64_t annotation = 0u;
};
EncodedOutputHashes encoded_output_hashes(const TriangleSelector::TriangleSplittingData& data,
    const std::atomic<bool>* cancel = nullptr, const SurfacePaintBackgroundWorkControl* work = nullptr)
{
    uint64_t hash = 14695981039346656037ULL;
    uint64_t annotation = hash;
    // This lane identifies TriangleSplittingData bytes. Its established domain
    // is independent of the version sealing a producer's input hierarchy.
    constexpr uint32_t kEncodedOutputHashVersion = 8u;
    fnv1a_append_integer(hash, kEncodedOutputHashVersion);
    fnv1a_append_integer(annotation, kSurfacePaintCompatibilityAnnotationTokenVersion);
    const auto append_integer = [&](auto value) {
        fnv1a_append_integer(hash, value);
        fnv1a_append_integer(annotation, value);
    };
    const auto append_byte = [&](uint8_t value) {
        fnv1a_append_byte(hash, value);
        fnv1a_append_byte(annotation, value);
    };
    append_integer(uint64_t(data.triangles_to_split.size()));
    size_t mapping_index = 0u;
    for (const auto& mapping : data.triangles_to_split) {
        if ((mapping_index++ & 4095u) == 0u && encoded_stopped(cancel, work)) return {};
        append_integer(uint32_t(mapping.triangle_idx));
        append_integer(uint32_t(mapping.bitstream_start_idx));
    }
    append_integer(uint64_t(data.bitstream.size()));
    for (size_t i = 0; i < data.bitstream.size(); ++i) {
        if ((i & 16383u) == 0u && encoded_stopped(cancel, work)) return {};
        append_byte(data.bitstream[i] ? 1u : 0u);
    }
    append_integer(uint64_t(data.used_states.size()));
    for (const auto bit : data.used_states) append_byte(bit ? 1u : 0u);
    return {hash, annotation};
}
uint64_t encoded_snapshot_hash(const SurfacePaintHierarchySnapshot& snapshot,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, kSurfacePaintHierarchyHashVersion);
    fnv1a_append_integer(hash, snapshot.snapshot_version);
    fnv1a_append_integer(hash, uint8_t(snapshot.default_state));
    fnv1a_append_integer(hash, uint64_t(snapshot.nodes.size()));
    size_t i = 0u;
    for (const auto& node : snapshot.nodes) {
        if ((i++ & 4095u) == 0u && encoded_stopped(cancel, work)) return 0u;
        fnv1a_append_integer(hash, node.key.facet_id);
        fnv1a_append_integer(hash, node.key.level);
        fnv1a_append_integer(hash, node.key.child_path);
        fnv1a_append_integer(hash, uint8_t(node.kind));
        fnv1a_append_integer(hash, uint8_t(node.state));
        fnv1a_append_integer(hash, uint8_t(node.subdivision));
    }
    return hash;
}
uint64_t encoded_root_seal(uint32_t facet_count, uint32_t facet, SurfacePaintState default_state,
    bool implicit, uint64_t source_nodes, uint64_t source_hash, const SurfacePaintCompatibilityMemoryUsage& usage,
    const SurfacePaintCompatibilityStateMask& mask, const uint8_t* bytes, size_t byte_count,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, kSurfacePaintCompatibilityEncodedProofVersion);
    fnv1a_append_integer(hash, facet_count); fnv1a_append_integer(hash, facet);
    fnv1a_append_integer(hash, uint8_t(default_state)); fnv1a_append_integer(hash, uint8_t(implicit));
    fnv1a_append_integer(hash, source_nodes); fnv1a_append_integer(hash, source_hash);
    fnv1a_append_integer(hash, usage.nodes); fnv1a_append_integer(hash, usage.leaves);
    fnv1a_append_integer(hash, usage.selector_nibbles);
    for (const auto word : mask) fnv1a_append_integer(hash, word);
    for (size_t i = 0u; i < byte_count; ++i) {
        if ((i & 4095u) == 0u && encoded_stopped(cancel, work)) return 0u;
        fnv1a_append_byte(hash, bytes[i]);
    }
    return hash;
}
}

struct SurfacePaintCompatibilityEncodedMemoryLease::Impl {
    std::mutex mutex;
    std::atomic<uint64_t> bytes{0u};
};
SurfacePaintCompatibilityEncodedMemoryLease::SurfacePaintCompatibilityEncodedMemoryLease()
    : m_impl(new Impl) {}
SurfacePaintCompatibilityEncodedMemoryLease::~SurfacePaintCompatibilityEncodedMemoryLease()
{ try_resize(0u); }
std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease>
SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(uint64_t bytes) noexcept
{
    try {
        auto value = std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease>(new SurfacePaintCompatibilityEncodedMemoryLease);
        if (!value->try_resize(bytes)) return {};
        return value;
    } catch (...) { return {}; }
}
bool SurfacePaintCompatibilityEncodedMemoryLease::try_resize(uint64_t bytes) noexcept
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const uint64_t old = m_impl->bytes.load(std::memory_order_relaxed);
    if (bytes == old) return true;
    EncodedPersistentScope scope;
    if (bytes < old) {
        surface_paint_host_memory().release(size_t(old - bytes), SurfacePaintHostMemoryKind::Scratch);
        encoded_process_bytes.fetch_sub(old - bytes, std::memory_order_relaxed);
    } else {
        const uint64_t delta = bytes - old;
        uint64_t current = encoded_process_bytes.load(std::memory_order_relaxed);
        do {
            if (delta > encoded_process_limit || current > encoded_process_limit - delta) return false;
        } while (!encoded_process_bytes.compare_exchange_weak(current, current + delta, std::memory_order_relaxed));
        try { surface_paint_host_memory().acquire(size_t(delta), SurfacePaintHostMemoryKind::Scratch); }
        catch (...) { encoded_process_bytes.fetch_sub(delta, std::memory_order_relaxed); return false; }
    }
    m_impl->bytes.store(bytes, std::memory_order_relaxed);
    return true;
}
uint64_t SurfacePaintCompatibilityEncodedMemoryLease::bytes() const noexcept
{ return m_impl->bytes.load(std::memory_order_relaxed); }
uint64_t SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() noexcept
{ return encoded_process_bytes.load(std::memory_order_relaxed); }
uint64_t SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes() noexcept
{ return encoded_process_limit; }

struct SurfacePaintCompatibilityEncodedRoot::Impl {
    // First owner dies last, after its separately allocated payload.
    std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> lease;
    uint32_t facet = 0u, facet_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    bool implicit = false;
    uint64_t source_nodes = 0u, source_hash = 0u, proof = 0u;
    SurfacePaintCompatibilityMemoryUsage usage;
    SurfacePaintCompatibilityStateMask mask{};
    std::vector<uint8_t> bytes;
};
struct SurfacePaintCompatibilityEncodedReceipt::Impl {
    std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> lease;
    uint32_t facet_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    uint64_t source_nodes = 0u, proof = 0u, output_hash = 0u, annotation_token = 0u;
    bool valid = false;
    SurfacePaintCompatibilityMemoryUsage usage;
    TriangleSelector::TriangleSplittingData data;
};

class SurfacePaintCompatibilityEncodedAccess {
public:
    static const SurfacePaintCompatibilityEncodedRoot::Impl& root(const SurfacePaintCompatibilityEncodedRoot& value)
    { return *value.m_impl; }
    static std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> root(std::unique_ptr<SurfacePaintCompatibilityEncodedRoot::Impl> value)
    { return std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>(new SurfacePaintCompatibilityEncodedRoot(std::move(value))); }
    static std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> receipt(std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt::Impl> value)
    { return std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt>(new SurfacePaintCompatibilityEncodedReceipt(std::move(value))); }
    static uint64_t root_hash(const SurfacePaintCompatibilityEncodedRoot::Impl& value,
        const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
    {
        return encoded_root_seal(value.facet_count, value.facet, value.default_state, value.implicit,
            value.source_nodes, value.source_hash, value.usage, value.mask, value.bytes.data(), value.bytes.size(), cancel, work);
    }
    template<class Root> static SurfacePaintCompatibilityResult encode(const Root& snapshot,
        uint32_t facet_count, uint32_t facet, const SurfacePaintCompatibilityBudget& budget,
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
        SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel,
        const SurfacePaintBackgroundWorkControl* work,
        SurfacePaintSparseStructuralIdentityBuilder* identity = nullptr);
};

SurfacePaintCompatibilityEncodedRoot::SurfacePaintCompatibilityEncodedRoot(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
SurfacePaintCompatibilityEncodedRoot::~SurfacePaintCompatibilityEncodedRoot() = default;
uint32_t SurfacePaintCompatibilityEncodedRoot::facet_id() const noexcept { return m_impl->facet; }
uint32_t SurfacePaintCompatibilityEncodedRoot::facet_count() const noexcept { return m_impl->facet_count; }
SurfacePaintState SurfacePaintCompatibilityEncodedRoot::default_state() const noexcept { return m_impl->default_state; }
uint64_t SurfacePaintCompatibilityEncodedRoot::source_node_count() const noexcept { return m_impl->source_nodes; }
uint64_t SurfacePaintCompatibilityEncodedRoot::selector_nibble_count() const noexcept { return m_impl->usage.selector_nibbles; }
uint64_t SurfacePaintCompatibilityEncodedRoot::source_hierarchy_hash() const noexcept { return m_impl->source_hash; }
uint64_t SurfacePaintCompatibilityEncodedRoot::proof_hash() const noexcept { return m_impl->proof; }
uint64_t SurfacePaintCompatibilityEncodedRoot::capacity_bytes() const noexcept { return m_impl->lease->bytes(); }
bool SurfacePaintCompatibilityEncodedRoot::implicit_default() const noexcept { return m_impl->implicit; }
const std::vector<uint8_t>& SurfacePaintCompatibilityEncodedRoot::packed_bytes() const noexcept { return m_impl->bytes; }
const SurfacePaintCompatibilityStateMask& SurfacePaintCompatibilityEncodedRoot::state_mask() const noexcept { return m_impl->mask; }
const SurfacePaintCompatibilityMemoryUsage& SurfacePaintCompatibilityEncodedRoot::memory_usage() const noexcept { return m_impl->usage; }
SurfacePaintCompatibilityEncodedReceipt::SurfacePaintCompatibilityEncodedReceipt(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
SurfacePaintCompatibilityEncodedReceipt::~SurfacePaintCompatibilityEncodedReceipt() = default;
bool SurfacePaintCompatibilityEncodedReceipt::valid() const noexcept { return m_impl->valid; }
uint32_t SurfacePaintCompatibilityEncodedReceipt::facet_count() const noexcept { return m_impl->facet_count; }
SurfacePaintState SurfacePaintCompatibilityEncodedReceipt::default_state() const noexcept { return m_impl->default_state; }
uint64_t SurfacePaintCompatibilityEncodedReceipt::source_node_count() const noexcept { return m_impl->source_nodes; }
uint64_t SurfacePaintCompatibilityEncodedReceipt::selector_nibble_count() const noexcept { return m_impl->usage.selector_nibbles; }
uint64_t SurfacePaintCompatibilityEncodedReceipt::proof_hash() const noexcept { return m_impl->proof; }
uint64_t SurfacePaintCompatibilityEncodedReceipt::output_hash() const noexcept { return m_impl->output_hash; }
uint64_t SurfacePaintCompatibilityEncodedReceipt::annotation_token() const noexcept { return m_impl->annotation_token; }
uint64_t SurfacePaintCompatibilityEncodedReceipt::capacity_bytes() const noexcept { return m_impl->lease->bytes(); }
const TriangleSelector::TriangleSplittingData& SurfacePaintCompatibilityEncodedReceipt::data() const noexcept { return m_impl->data; }
const SurfacePaintCompatibilityMemoryUsage& SurfacePaintCompatibilityEncodedReceipt::memory_usage() const noexcept { return m_impl->usage; }
std::shared_ptr<const SurfacePaintCompatibilityEncodedMemoryLease> SurfacePaintCompatibilityEncodedReceipt::allocation_lease() const noexcept
{ return m_impl->lease; }
void SurfacePaintCompatibilityEncodedReceipt::take_data(TriangleSelector::TriangleSplittingData& out) noexcept
{ if (m_impl->valid) { out = std::move(m_impl->data); m_impl->valid = false; } }

namespace {
// Static readers are inlined into each encoder specialization. No callback,
// virtual dispatch or converted root allocation is used by a hot node access.
struct EncodedSnapshotRootView {
    const SurfacePaintHierarchySnapshot& source;
    uint32_t snapshot_version;
    SurfacePaintState default_state;
    explicit EncodedSnapshotRootView(const SurfacePaintHierarchySnapshot& value)
        : source(value), snapshot_version(value.snapshot_version), default_state(value.default_state) {}
    size_t size() const noexcept { return source.nodes.size(); }
    bool valid() const noexcept { return true; }
    bool valid_node(size_t) const noexcept { return true; }
    const SurfacePaintHierarchyNodeSnapshot& node(size_t i) const noexcept { return source.nodes[i]; }
};
template<class View> struct EncodedProjectedRootView {
    const View& source;
    uint32_t facet;
    uint32_t snapshot_version;
    SurfacePaintState default_state;
    EncodedProjectedRootView(const View& value, uint32_t id)
        : source(value), facet(id), snapshot_version(value.snapshot_version), default_state(value.default_state) {}
    size_t size() const noexcept { return source.count; }
    bool valid() const noexcept { return source.count == 0u || source.nodes != nullptr; }
    bool valid_node(size_t i) const noexcept {
        return source.nodes[i].level <= kSurfacePaintMaxLevel &&
            (source.nodes[i].kind == 1u || ((source.nodes[i].kind & 7u) == 3u &&
                source.nodes[i].kind < (uint32_t(SurfacePaintSubdivision::Invalid) << 3u))) &&
            source.nodes[i].state <= UINT8_MAX;
    }
    SurfacePaintHierarchyNodeSnapshot node(size_t i) const noexcept {
        const auto& value = source.nodes[i];
        SurfacePaintHierarchyNodeSnapshot result;
        result.key = {facet, value.level, value.child_path};
        result.subdivision = static_cast<SurfacePaintSubdivision>(value.kind >> 3u);
        result.kind = (value.kind & 7u) == 3u ? SurfacePaintHierarchyNodeKind::Mixed : SurfacePaintHierarchyNodeKind::Uniform;
        result.state = static_cast<SurfacePaintState>(value.state);
        return result;
    }
};
}
template<class Root>
SurfacePaintCompatibilityResult SurfacePaintCompatibilityEncodedAccess::encode(
    const Root& snapshot, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget, std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel,
    const SurfacePaintBackgroundWorkControl* work, SurfacePaintSparseStructuralIdentityBuilder* identity)
{
    using Result = SurfacePaintCompatibilityResult;
    report = {}; report.source_node_count = snapshot.size();
    const auto reject = [&](Result result) { return fail(result, report); };
    if (encoded_stopped(cancel, work)) return reject(Result::PendingWork);
    if (facet_count == 0u || facet_count > uint32_t(INT_MAX) || facet >= facet_count ||
        snapshot.snapshot_version != kSurfacePaintHierarchySnapshotVersion ||
        !snapshot.valid() || !surface_paint_state_is_valid(snapshot.default_state)) return reject(Result::InvalidInput);
    if (snapshot.size() > uint64_t(UINT32_MAX)) return reject(Result::LegacyIndexOverflow);
    try {
        const size_t n = snapshot.size();
        auto private_identity = identity ? *identity : SurfacePaintSparseStructuralIdentityBuilder{};
        uint64_t source_hash = 14695981039346656037ULL;
        fnv1a_append_integer(source_hash, kSurfacePaintHierarchyHashVersion);
        fnv1a_append_integer(source_hash, snapshot.snapshot_version);
        fnv1a_append_integer(source_hash, uint8_t(snapshot.default_state));
        fnv1a_append_integer(source_hash, uint64_t(n));
        std::array<size_t, kSurfacePaintMaxLevel + 1u> begin{}, end{}, stride{};
        SurfacePaintHostVector<uint32_t> child_base;
        if (n > 1u) child_base.resize(n, UINT32_MAX);
        uint64_t leaves = 0u, nibbles = 0u;
        uint16_t max_level = 0u;
        SurfacePaintCellKey previous;
        bool have_previous = false;
        for (size_t i = 0u; i < n; ++i) {
            if ((i & 4095u) == 0u && encoded_stopped(cancel, work)) return reject(Result::PendingWork);
            if (!snapshot.valid_node(i)) return reject(Result::InvalidSnapshot);
            const auto node = snapshot.node(i);
            if (!surface_paint_subdivision_is_valid(node.subdivision) ||
                (node.kind == SurfacePaintHierarchyNodeKind::Uniform && node.subdivision != SurfacePaintSubdivision::Red))
                return reject(Result::InvalidSnapshot);
            if (node.key.facet_id != facet || !surface_paint_cell_key_is_valid(node.key) ||
                (have_previous && !(previous < node.key))) return reject(Result::InvalidSnapshot);
            previous = node.key; have_previous = true; max_level = std::max(max_level, node.key.level);
            if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
                if (!surface_paint_state_is_valid(node.state) || (node.key.level == 0u && node.state == snapshot.default_state))
                    return reject(Result::InvalidSnapshot);
                ++leaves; nibbles += selector_nibbles_for_state(node.state);
            } else if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                if (node.state != SurfacePaintState::Invalid || node.key.level >= kSurfacePaintMaxLevel)
                    return reject(Result::InvalidSnapshot);
                ++nibbles;
            } else return reject(Result::InvalidSnapshot);
            fnv1a_append_integer(source_hash, node.key.facet_id);
            fnv1a_append_integer(source_hash, node.key.level);
            // This field is still exactly eight little-endian bytes. The
            // validated short path has six zero tail bytes: FNV(h,0)^6
            // equals h*prime^6 modulo 2^64. The 32-bit case folds four zeros;
            // larger defensive paths keep the original full-width loop.
            if (node.key.child_path <= uint64_t(UINT16_MAX)) {
                fnv1a_append_integer(source_hash, uint16_t(node.key.child_path));
                source_hash *= 0xdc966432edf1c639ULL; // 1099511628211^6 mod 2^64.
            } else if (node.key.child_path <= uint64_t(UINT32_MAX)) {
                fnv1a_append_integer(source_hash, uint32_t(node.key.child_path));
                source_hash *= 0x9ffaac085635bc91ULL; // Four zero tail bytes.
            } else {
                fnv1a_append_integer(source_hash, node.key.child_path);
            }
            fnv1a_append_integer(source_hash, uint8_t(node.kind));
            fnv1a_append_integer(source_hash, uint8_t(node.state));
            fnv1a_append_integer(source_hash, uint8_t(node.subdivision));
            if (identity) {
                if (!private_identity.append(node)) return reject(Result::InvalidSnapshot);
                ++report.encoded_identity_nodes;
            }
        }
        size_t cursor = 0u;
        for (uint16_t level = 0u; level <= kSurfacePaintMaxLevel; ++level) {
            begin[level] = cursor;
            while (cursor < n && snapshot.node(cursor).key.level == level) ++cursor;
            end[level] = cursor;
        }
        if (n && (cursor != n || end[0u] != 1u || snapshot.node(0u).key != surface_paint_root_cell_key(facet)))
            return reject(Result::InvalidSnapshot);
        for (uint16_t level = 0u; level < kSurfacePaintMaxLevel; ++level) {
            std::array<size_t, 4> widths{}, positions{};
            for (size_t i = begin[level]; i < end[level]; ++i) {
                const auto parent = snapshot.node(i);
                if (parent.kind == SurfacePaintHierarchyNodeKind::Mixed)
                    for (uint8_t child = 0; child < surface_paint_subdivision_child_count(parent.subdivision); ++child)
                        ++widths[child];
            }
            size_t next = begin[level + 1];
            for (uint8_t child = 0; child < 4; ++child) {
                positions[child] = next;
                next += widths[child];
            }
            if (next != end[level + 1]) return reject(Result::InvalidSnapshot);
            // Equal-width ordinal runs permit constant-stride DFS emission.
            // In heterogeneous levels, resolve only the noncontiguous ordinal by its exact key.
            stride[level] = widths[0] == widths[3] ? widths[0] : 0;
            for (size_t i = begin[level]; i < end[level]; ++i) {
                if ((i & 4095u) == 0u && encoded_stopped(cancel, work)) return reject(Result::PendingWork);
                const auto parent = snapshot.node(i);
                if (parent.kind != SurfacePaintHierarchyNodeKind::Mixed) continue;
                child_base[i] = uint32_t(positions[0]);
                bool all_equal = true; SurfacePaintState first = SurfacePaintState::Invalid;
                for (uint8_t child = 0u; child < surface_paint_subdivision_child_count(parent.subdivision); ++child) {
                    const auto node = snapshot.node(positions[child]++);
                    // The first scan validated every parent key, and Mixed
                    // parents have level < MaxLevel. Child is in [0,4), so
                    // this is the exact public child-key relation without
                    // revalidating that same parent four more times.
                    const uint64_t expected_path = parent.key.child_path |
                        (uint64_t(child) << (2u * parent.key.level));
                    if (node.key.facet_id != parent.key.facet_id ||
                        node.key.level != uint16_t(parent.key.level + 1u) ||
                        node.key.child_path != expected_path)
                        return reject(Result::InvalidSnapshot);
                    if (node.kind != SurfacePaintHierarchyNodeKind::Uniform) all_equal = false;
                    else if (child == 0u) first = node.state;
                    else if (node.state != first) all_equal = false;
                }
                if (all_equal) return reject(Result::InvalidSnapshot);
            }
        }
        const bool implicit = n == 0u;
        const bool materialized = !implicit || snapshot.default_state != SurfacePaintState::Unpainted;
        if (implicit && materialized) { leaves = 1u; nibbles = selector_nibbles_for_state(snapshot.default_state); }
        if (nibbles > uint64_t(INT_MAX / 4)) return reject(Result::LegacyIndexOverflow);
        auto usage = make_usage(materialized ? 1u : 0u, n ? n : uint64_t(materialized), leaves, 3u * leaves, 0u, nibbles);
        const uint64_t root_base = sizeof(SurfacePaintCompatibilityEncodedRoot) + sizeof(SurfacePaintCompatibilityEncodedRoot::Impl) + 256u;
        usage.total_accounted_bytes = root_base + (nibbles + 1u) / 2u + (nibbles ? 32u : 0u);
        report.required = usage; report.peak_scratch_bytes = child_base.capacity() * sizeof(uint32_t) + (child_base.empty() ? 0u : 32u);
        if (!within_budget(usage, budget) || report.peak_scratch_bytes > budget.max_accounted_bytes - usage.total_accounted_bytes)
            return reject(Result::BudgetExceeded);
        auto lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(usage.total_accounted_bytes);
        if (!lease) return reject(Result::BudgetExceeded);
        auto value = std::unique_ptr<SurfacePaintCompatibilityEncodedRoot::Impl>(new SurfacePaintCompatibilityEncodedRoot::Impl);
        value->lease = std::move(lease); value->facet = facet; value->facet_count = facet_count;
        value->default_state = snapshot.default_state; value->implicit = implicit; value->source_nodes = n;
        value->usage = usage; value->bytes.resize(size_t((nibbles + 1u) / 2u), 0u);
        const uint64_t actual = root_base + value->bytes.capacity() + (value->bytes.capacity() ? 32u : 0u);
        if (actual > budget.max_accounted_bytes || !value->lease->try_resize(actual)) return reject(Result::BudgetExceeded);
        value->usage.total_accounted_bytes = actual;
        // The versioned selector permutation is constant for this root.
        // Check its inverse once, rather than search it at every Mixed node.
        // Four distinct in-range destinations prove the complete bijection.
        std::array<uint8_t, 4u> source_for_selector{{255u, 255u, 255u, 255u}};
        if (n > 1u) {
            for (uint8_t child = 0u; child < 4u; ++child) {
                const auto selector_child = surface_paint_triangle_selector_child_index(
                    static_cast<SurfacePaintChild>(child));
                if (selector_child >= 4u || source_for_selector[selector_child] != 255u)
                    return reject(Result::PlanMismatch);
                source_for_selector[selector_child] = child;
            }
        }
        size_t emitted = 0u, visited = 0u;
        const auto nibble = [&](uint8_t code) {
            if ((emitted & 1u) == 0u) value->bytes[emitted / 2u] = code;
            else value->bytes[emitted / 2u] |= uint8_t(code << 4u);
            ++emitted;
        };
        const auto uniform = [&](SurfacePaintState state) {
            const uint8_t code = uint8_t(state); value->mask[code / 32u] |= uint32_t(1u) << (code % 32u);
            if (code < 3u) nibble(uint8_t(code << 2u));
            else { nibble(12u); unsigned remainder = code - 3u; while (remainder >= 15u) { nibble(15u); remainder -= 15u; } nibble(uint8_t(remainder)); }
        };
        const auto emit = [&](const auto& self, size_t index) -> bool {
            if ((visited++ & 4095u) == 0u && encoded_stopped(cancel, work)) return false;
            const auto node = snapshot.node(index);
            if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) { uniform(node.state); return true; }
            const uint8_t sides = surface_paint_subdivision_split_sides(node.subdivision);
            nibble(uint8_t((surface_paint_subdivision_special_side(node.subdivision) << 2) | sides));
            for (int selector_child = sides; selector_child >= 0; --selector_child) {
                const auto child = source_for_selector[size_t(selector_child)];
                size_t child_index = child_base[index] + child * stride[node.key.level];
                if (child && !stride[node.key.level]) {
                    const auto target = node.key.child_path | (uint64_t(child) << (2u * node.key.level));
                    size_t lo = child_index + 1, hi = end[node.key.level + 1];
                    while (lo < hi) {
                        const auto mid = lo + (hi - lo) / 2;
                        if (snapshot.node(mid).key.child_path < target) lo = mid + 1;
                        else hi = mid;
                    }
                    child_index = lo; // Validated in the ordinal-run scan above.
                }
                if (!self(self, child_index)) return false;
            }
            return true;
        };
        if (implicit) { if (materialized) uniform(snapshot.default_state); }
        else if (!emit(emit, 0u)) return reject(Result::PendingWork);
        if (visited != n || emitted != nibbles) return reject(Result::PlanMismatch);
        value->source_hash = source_hash;
        value->proof = root_hash(*value, cancel, work);
        if (!value->source_hash || !value->proof || encoded_stopped(cancel, work)) return reject(Result::PendingWork);
        report.required = value->usage; report.retained_output_bytes = actual;
        auto completed = root(std::move(value));
        if (identity) *identity = private_identity;
        out = std::move(completed); return reject(Result::Success);
    } catch (const std::bad_alloc&) { return reject(Result::BudgetExceeded); }
}

SurfacePaintCompatibilityResult surface_paint_encode_compatibility_root(
    const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget, std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{ return SurfacePaintCompatibilityEncodedAccess::encode(EncodedSnapshotRootView(snapshot), facet_count, facet, budget, out, report, cancel, work); }

SurfacePaintCompatibilityResult surface_paint_encode_compatibility_root(
    const SurfacePaintCompatibilityRootNodeView& root, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget, std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report, SurfacePaintSparseStructuralIdentityBuilder* identity,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{ return SurfacePaintCompatibilityEncodedAccess::encode(EncodedProjectedRootView(root, facet), facet_count, facet, budget, out, report, cancel, work, identity); }

SurfacePaintCompatibilityResult surface_paint_encode_compatibility_root(
    const SurfacePaintCompatibilityCompactRootNodeView& root, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget, std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report, SurfacePaintSparseStructuralIdentityBuilder* identity,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{ return SurfacePaintCompatibilityEncodedAccess::encode(EncodedProjectedRootView(root, facet), facet_count, facet, budget, out, report, cancel, work, identity); }

SurfacePaintCompatibilityResult surface_paint_decode_compatibility_encoded_root(
    const SurfacePaintCompatibilityEncodedRoot& root, SurfacePaintHierarchySnapshot& out,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    using Result = SurfacePaintCompatibilityResult;
    report = {}; const auto reject = [&](Result result) { return fail(result, report); };
    const auto& value = SurfacePaintCompatibilityEncodedAccess::root(root);
    if (encoded_stopped(cancel, work)) return reject(Result::PendingWork);
    if (SurfacePaintCompatibilityEncodedAccess::root_hash(value, cancel, work) != value.proof)
        return reject(encoded_stopped(cancel, work) ? Result::PendingWork : Result::PlanMismatch);
    try {
        SurfacePaintHierarchySnapshot candidate; candidate.default_state = value.default_state;
        SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot> nodes;
        nodes.reserve(size_t(value.source_nodes));
        size_t position = 0u;
        const auto read = [&](uint8_t& nibble) {
            if (position >= value.usage.selector_nibbles) return false;
            nibble = uint8_t((value.bytes[position / 2u] >> ((position & 1u) * 4u)) & 15u); ++position; return true;
        };
        const auto decode = [&](const auto& self, SurfacePaintCellKey key) -> bool {
            if ((nodes.size() & 4095u) == 0u && encoded_stopped(cancel, work)) return false;
            uint8_t nibble; if (!read(nibble)) return false;
            if (nibble & 3u) {
                SurfacePaintSubdivision split;
                if (!surface_paint_subdivision_from_selector(nibble & 3u, nibble >> 2u, split)) return false;
                if (key.level >= kSurfacePaintMaxLevel || nodes.size() >= value.source_nodes) return false;
                nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid, split});
                for (int selector_child = surface_paint_subdivision_child_count(split) - 1; selector_child >= 0; --selector_child) {
                    uint8_t child = 0u; SurfacePaintCellKey child_key;
                    while (child < 4u && surface_paint_triangle_selector_child_index(static_cast<SurfacePaintChild>(child)) != selector_child) ++child;
                    if (child == 4u || !surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(child), child_key) || !self(self, child_key)) return false;
                }
                return true;
            }
            unsigned state = nibble >> 2u;
            if (state == 3u) {
                do { if (!read(nibble)) return false; state += nibble; if (state > kSurfacePaintMaterialCount) return false; } while (nibble == 15u);
            }
            if (!surface_paint_state_code_is_valid(uint8_t(state))) return false;
            if (!value.implicit) {
                if (nodes.size() >= value.source_nodes) return false;
                nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, static_cast<SurfacePaintState>(state)});
            } else if (key.level != 0u || state != unsigned(value.default_state)) return false;
            return true;
        };
        if (value.usage.selector_nibbles && !decode(decode, surface_paint_root_cell_key(value.facet)))
            return reject(encoded_stopped(cancel, work) ? Result::PendingWork : Result::PlanMismatch);
        if (position != value.usage.selector_nibbles || nodes.size() != value.source_nodes) return reject(Result::PlanMismatch);
        std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        if (encoded_stopped(cancel, work)) return reject(Result::PendingWork);
        candidate.nodes.assign(nodes.begin(), nodes.end());
        if (encoded_snapshot_hash(candidate, cancel, work) != value.source_hash)
            return reject(encoded_stopped(cancel, work) ? Result::PendingWork : Result::PlanMismatch);
        report.source_node_count = value.source_nodes; report.required = value.usage;
        out = std::move(candidate); return reject(Result::Success);
    } catch (const std::bad_alloc&) { return reject(Result::BudgetExceeded); }
}

SurfacePaintCompatibilityResult surface_paint_append_compatibility_encoded_root_identity(
    const SurfacePaintCompatibilityEncodedRoot& root, SurfacePaintSparseStructuralIdentityBuilder& builder,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    using Result = SurfacePaintCompatibilityResult;
    report = {}; const auto reject = [&](Result result) { return fail(result, report); };
    const auto& value = SurfacePaintCompatibilityEncodedAccess::root(root);
    if (encoded_stopped(cancel, work)) return reject(Result::PendingWork);
    if (SurfacePaintCompatibilityEncodedAccess::root_hash(value, cancel, work) != value.proof)
        return reject(encoded_stopped(cancel, work) ? Result::PendingWork : Result::PlanMismatch);
    // An end index and a printable state share one word. This private scratch
    // representation never enters encoded proofs, persistence, or identity.
    // The selector bit offset fits INT_MAX; even a one-nibble-per-node
    // root therefore fits 29 bits. The high three bits encode mixed descriptor + 1.
    constexpr uint32_t index_mask = (uint32_t(1) << 29) - 1;
    constexpr uint32_t mixed = ~index_mask;
    static_assert(kSurfacePaintMaxLevel <= 16u, "identity frontier paths require at most 32 bits");
    if (value.source_nodes > index_mask) return reject(Result::BudgetExceeded);
    if (value.implicit != (value.source_nodes == 0u) ||
        value.usage.selector_nibbles > uint64_t(value.bytes.size()) * 2u)
        return reject(Result::PlanMismatch);
    try {
        SurfacePaintHostVector<uint32_t> records;
        std::array<size_t, kSurfacePaintMaxLevel + 1u> widths{};
        if (value.source_nodes) records.reserve(size_t(value.source_nodes));
        size_t position = 0u, visited = 0u;
        const auto read = [&](uint8_t& nibble) {
            if (position >= value.usage.selector_nibbles) return false;
            nibble = uint8_t((value.bytes[position / 2u] >> ((position & 1u) * 4u)) & 15u); ++position; return true;
        };
        const auto parse = [&](const auto& self, uint16_t level) -> bool {
            if ((visited++ & 4095u) == 0u && encoded_stopped(cancel, work)) return false;
            uint8_t nibble; if (!read(nibble)) return false;
            const size_t index = records.size();
            if (!value.implicit) {
                if (index >= value.source_nodes) return false;
                records.push_back(0u); ++widths[level];
            }
            if (nibble & 3u) {
                SurfacePaintSubdivision split;
                if (!surface_paint_subdivision_from_selector(nibble & 3u, nibble >> 2u, split)) return false;
                if (value.implicit || level >= kSurfacePaintMaxLevel) return false;
                for (unsigned child = 0u; child < surface_paint_subdivision_child_count(split); ++child)
                    if (!self(self, uint16_t(level + 1u))) return false;
                records[index] = ((uint32_t(split) + 1) << 29) | uint32_t(records.size());
                return true;
            }
            unsigned state = nibble >> 2u;
            if (state == 3u) {
                do { if (!read(nibble)) return false; state += nibble;
                    if (state > kSurfacePaintMaterialCount) return false;
                } while (nibble == 15u);
            }
            if (!surface_paint_state_code_is_valid(state)) return false;
            if (value.implicit) return level == 0u && state == unsigned(value.default_state);
            records[index] = uint32_t(state); return true;
        };
        if (value.usage.selector_nibbles && !parse(parse, 0u))
            return reject(encoded_stopped(cancel, work) ? Result::PendingWork : Result::PlanMismatch);
        if (position != value.usage.selector_nibbles || records.size() != value.source_nodes)
            return reject(Result::PlanMismatch);
        struct Frontier { uint32_t index, path; };
        static_assert(sizeof(Frontier) == 8u, "identity frontier scratch accounting changed");
        SurfacePaintHostVector<Frontier> current, next;
        if (value.source_nodes) current.push_back({0u, 0u});
        const auto capture_scratch = [&] {
            report.peak_scratch_bytes = std::max(report.peak_scratch_bytes,
                uint64_t(records.capacity()) * sizeof(uint32_t) +
                uint64_t(current.capacity() + next.capacity()) * sizeof(Frontier) + 3u * 32u);
        };
        capture_scratch();
        auto candidate = builder;
        uint64_t source_hash = 14695981039346656037ULL;
        fnv1a_append_integer(source_hash, kSurfacePaintHierarchyHashVersion);
        fnv1a_append_integer(source_hash, kSurfacePaintHierarchySnapshotVersion);
        fnv1a_append_integer(source_hash, uint8_t(value.default_state));
        fnv1a_append_integer(source_hash, value.source_nodes);
        size_t emitted = 0u, processed = 0u;
        for (uint16_t level = 0u; !current.empty(); ++level) {
            if (level > kSurfacePaintMaxLevel) return reject(Result::PlanMismatch);
            for (const auto& entry : current) {
                if ((processed++ & 4095u) == 0u && encoded_stopped(cancel, work)) return reject(Result::PendingWork);
                if (entry.index >= records.size()) return reject(Result::PlanMismatch);
                const uint32_t record = records[entry.index];
                SurfacePaintHierarchyNodeSnapshot node;
                node.key = {value.facet, level, uint64_t(entry.path)};
                node.kind = (record & mixed) ? SurfacePaintHierarchyNodeKind::Mixed : SurfacePaintHierarchyNodeKind::Uniform;
                if (record & mixed) node.subdivision = static_cast<SurfacePaintSubdivision>((record >> 29) - 1);
                node.state = (record & mixed) ? SurfacePaintState::Invalid : static_cast<SurfacePaintState>(record);
                fnv1a_append_integer(source_hash, node.key.facet_id);
                fnv1a_append_integer(source_hash, node.key.level);
                fnv1a_append_integer(source_hash, node.key.child_path);
                fnv1a_append_integer(source_hash, uint8_t(node.kind));
                fnv1a_append_integer(source_hash, uint8_t(node.state));
                fnv1a_append_integer(source_hash, uint8_t(node.subdivision));
                if (!candidate.append(node)) return reject(Result::InvalidSnapshot);
                ++emitted;
            }
            // These are disjoint levels. Allocate their actual widths rather
            // than two copies of the widest level; never retain a third frontier
            // during growth. The index plus frontiers stay within 12 bytes/node.
            SurfacePaintHostVector<Frontier>().swap(next);
            const size_t next_width = level < kSurfacePaintMaxLevel ? widths[level + 1u] : 0u;
            next.reserve(next_width);
            capture_scratch();
            // Root-first path digits occupy the low bits. At the next level the
            // new child digit is most significant: child outside, parent inside
            // is exactly numeric path order even for unbalanced sparse trees.
            for (uint8_t child = 0u; child < 4u; ++child) {
                const uint8_t selector_child = surface_paint_triangle_selector_child_index(static_cast<SurfacePaintChild>(child));
                if (selector_child >= 4u) return reject(Result::PlanMismatch);
                for (const auto& parent : current) {
                    if ((processed++ & 4095u) == 0u && encoded_stopped(cancel, work)) return reject(Result::PendingWork);
                    const uint32_t parent_record = records[parent.index];
                    if (!(parent_record & mixed)) continue;
                    if (level >= kSurfacePaintMaxLevel) return reject(Result::PlanMismatch);
                    uint32_t index = parent.index + 1u;
                    const uint32_t parent_end = parent_record & index_mask;
                    if (parent_end <= index || parent_end > records.size()) return reject(Result::PlanMismatch);
                    const auto split = static_cast<SurfacePaintSubdivision>((parent_record >> 29) - 1);
                    const auto sides = surface_paint_subdivision_split_sides(split);
                    if (selector_child > sides) continue;
                    for (uint8_t selector = sides; selector > selector_child; --selector) {
                        if (index >= parent_end) return reject(Result::PlanMismatch);
                        const uint32_t record = records[index];
                        const uint32_t end = (record & mixed) ? record & index_mask : index + 1u;
                        if (end <= index || end > parent_end) return reject(Result::PlanMismatch);
                        index = end;
                    }
                    if (index >= parent_end) return reject(Result::PlanMismatch);
                    if (next.size() >= next_width) return reject(Result::PlanMismatch);
                    next.push_back({index, parent.path | (uint32_t(child) << (2u * level))});
                }
            }
            if (next.size() != next_width) return reject(Result::PlanMismatch);
            current.swap(next);
        }
        if (emitted != value.source_nodes || source_hash != value.source_hash) return reject(Result::PlanMismatch);
        if (encoded_stopped(cancel, work)) return reject(Result::PendingWork);
        builder = candidate;
        report.source_node_count = value.source_nodes; report.required = value.usage;
        return reject(Result::Success);
    } catch (const std::bad_alloc&) { return reject(Result::BudgetExceeded); }
}

struct SurfacePaintCompatibilityEncodedAssembler::Impl {
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt::Impl> value;
    SurfacePaintCompatibilityBudget budget;
    uint64_t capacity_limit = 0u, base_bytes = 0u;
    uint32_t next_facet = 0u;
    bool poisoned = false;
    uint64_t root_digest = 14695981039346656037ULL;
    SurfacePaintCompatibilityStateMask mask{};
    template<class Vector> bool reserve(Vector& vector, size_t count, bool bits = false)
    {
        if (count <= vector.capacity()) return true;
        const uint64_t old_bytes = bits ? (vector.capacity() + 7u) / 8u : uint64_t(vector.capacity()) * sizeof(typename Vector::value_type);
        size_t target = std::max(count, vector.capacity() + vector.capacity() / 2u + 64u);
        const auto allocation = [&](size_t size) { return bits ? ((uint64_t(size) + 63u) / 64u) * 8u : uint64_t(size) * sizeof(typename Vector::value_type); };
        uint64_t additional = allocation(target) + 32u;
        const uint64_t old = value->lease->bytes();
        if (additional > capacity_limit || old > capacity_limit - additional) { target = count; additional = allocation(target) + 32u; }
        if (additional > capacity_limit || old > capacity_limit - additional || !value->lease->try_resize(old + additional)) return false;
        try { vector.reserve(target); }
        catch (...) { value->lease->try_resize(old); throw; }
        const uint64_t actual = base_bytes + encoded_data_capacity(value->data);
        if (actual > capacity_limit || !value->lease->try_resize(actual)) { poisoned = true; return false; }
        (void)old_bytes; return true;
    }
    SurfacePaintCompatibilityResult append(uint32_t facet, uint64_t source_nodes,
        const SurfacePaintCompatibilityMemoryUsage& usage, const SurfacePaintCompatibilityStateMask& root_mask,
        const uint8_t* bytes, uint64_t digest, SurfacePaintCompatibilityBuildReport& report,
        const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
    {
        using Result = SurfacePaintCompatibilityResult;
        const auto result = [&](Result code) { report = {}; report.source_node_count = value->source_nodes;
            report.required = value->usage; report.retained_output_bytes = value->lease->bytes(); return fail(code, report); };
        if (poisoned || facet != next_facet || facet >= value->facet_count) return result(Result::InvalidInput);
        if (encoded_stopped(cancel, work)) return result(Result::PendingWork);
        auto next = value->usage;
        next.materialized_facets += usage.materialized_facets; next.nodes += usage.nodes; next.leaves += usage.leaves;
        next.leaf_edges += usage.leaf_edges; next.selector_nibbles += usage.selector_nibbles;
        next.total_accounted_bytes = 0u;
        if (!within_budget(next, budget)) return result(Result::BudgetExceeded);
        if (next.selector_nibbles > uint64_t(INT_MAX / 4)) return result(Result::LegacyIndexOverflow);
        try {
            if (usage.materialized_facets && (!reserve(value->data.triangles_to_split, size_t(next.materialized_facets)) ||
                !reserve(value->data.bitstream, size_t(next.selector_nibbles * 4u), true))) return result(Result::BudgetExceeded);
            if (usage.materialized_facets) {
                const size_t first_bit = value->data.bitstream.size();
                value->data.triangles_to_split.emplace_back(int(facet), int(first_bit));
                // Growth was fully charged above. Resize clears whole packed
                // words; only set bits need individual vector<bool> writes.
                // No implementation-specific vector storage or padding escapes.
                value->data.bitstream.resize(first_bit + size_t(usage.selector_nibbles * 4u), false);
                for (size_t i = 0u; i < usage.selector_nibbles; ++i) {
                    if ((i & 4095u) == 0u && encoded_stopped(cancel, work)) { poisoned = true; return result(Result::PendingWork); }
                    const uint8_t nibble = uint8_t((bytes[i / 2u] >> ((i & 1u) * 4u)) & 15u);
                    const size_t bit = first_bit + i * 4u;
                    if (nibble & 1u) value->data.bitstream[bit] = true;
                    if (nibble & 2u) value->data.bitstream[bit + 1u] = true;
                    if (nibble & 4u) value->data.bitstream[bit + 2u] = true;
                    if (nibble & 8u) value->data.bitstream[bit + 3u] = true;
                }
            }
            for (size_t i = 0u; i < mask.size(); ++i) mask[i] |= root_mask[i];
            value->source_nodes += source_nodes; next.total_accounted_bytes = value->lease->bytes(); value->usage = next;
            fnv1a_append_integer(root_digest, facet); fnv1a_append_integer(root_digest, digest);
            ++next_facet; return result(Result::Success);
        } catch (const std::bad_alloc&) { poisoned = true; return result(Result::BudgetExceeded); }
    }
};
SurfacePaintCompatibilityEncodedAssembler::SurfacePaintCompatibilityEncodedAssembler(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
SurfacePaintCompatibilityEncodedAssembler::~SurfacePaintCompatibilityEncodedAssembler() = default;
SurfacePaintCompatibilityResult SurfacePaintCompatibilityEncodedAssembler::begin(uint32_t facet_count, SurfacePaintState default_state,
    const SurfacePaintCompatibilityBudget& budget, uint64_t max_capacity_bytes,
    std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler>& out, SurfacePaintCompatibilityBuildReport& report,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    using Result = SurfacePaintCompatibilityResult;
    report = {};
    if (encoded_stopped(cancel, work)) return fail(Result::PendingWork, report);
    if (facet_count == 0u || facet_count > uint32_t(INT_MAX) || !surface_paint_state_is_valid(default_state)) return fail(Result::InvalidInput, report);
    try {
        auto impl = std::unique_ptr<Impl>(new Impl);
        impl->base_bytes = sizeof(Impl) + sizeof(SurfacePaintCompatibilityEncodedReceipt::Impl) +
            sizeof(SurfacePaintCompatibilityEncodedAssembler) + sizeof(SurfacePaintCompatibilityEncodedReceipt) + 512u;
        impl->capacity_limit = std::min(max_capacity_bytes, budget.max_accounted_bytes);
        impl->value.reset(new SurfacePaintCompatibilityEncodedReceipt::Impl);
        const uint64_t initial = impl->base_bytes + encoded_data_capacity(impl->value->data);
        if (initial > impl->capacity_limit) return fail(Result::BudgetExceeded, report);
        impl->value->lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(initial);
        if (!impl->value->lease) return fail(Result::BudgetExceeded, report);
        impl->value->facet_count = facet_count; impl->value->default_state = default_state; impl->budget = budget;
        fnv1a_append_integer(impl->root_digest, kSurfacePaintCompatibilityEncodedProofVersion);
        out.reset(new SurfacePaintCompatibilityEncodedAssembler(std::move(impl))); return fail(Result::Success, report);
    } catch (const std::bad_alloc&) { return fail(Result::BudgetExceeded, report); }
}
SurfacePaintCompatibilityResult SurfacePaintCompatibilityEncodedAssembler::append_uniform(uint32_t facet, SurfacePaintState state,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    if (!m_impl || !m_impl->value || !surface_paint_state_is_valid(state)) return fail(SurfacePaintCompatibilityResult::InvalidInput, report);
    const bool implicit = state == m_impl->value->default_state;
    const bool materialized = !implicit || state != SurfacePaintState::Unpainted;
    std::array<uint8_t, 8u> bytes{};
    SurfacePaintCompatibilityStateMask mask{};
    size_t count = 0u;
    const auto put = [&](uint8_t code) { bytes[count / 2u] |= uint8_t(code << ((count & 1u) * 4u)); ++count; };
    if (materialized) {
        const uint8_t code = uint8_t(state); mask[code / 32u] |= uint32_t(1u) << (code % 32u);
        if (code < 3u) put(uint8_t(code << 2u));
        else { put(12u); unsigned rest = code - 3u; while (rest >= 15u) { put(15u); rest -= 15u; } put(uint8_t(rest)); }
    }
    SurfacePaintCompatibilityMemoryUsage usage;
    usage.materialized_facets = materialized ? 1u : 0u; usage.nodes = materialized ? 1u : 0u;
    usage.leaves = materialized ? 1u : 0u; usage.leaf_edges = usage.leaves * 3u; usage.selector_nibbles = count;
    uint64_t source_hash = 14695981039346656037ULL;
    fnv1a_append_integer(source_hash, kSurfacePaintHierarchyHashVersion);
    fnv1a_append_integer(source_hash, kSurfacePaintHierarchySnapshotVersion);
    fnv1a_append_integer(source_hash, uint8_t(m_impl->value->default_state));
    fnv1a_append_integer(source_hash, uint64_t(implicit ? 0u : 1u));
    if (!implicit) {
        fnv1a_append_integer(source_hash, facet); fnv1a_append_integer(source_hash, uint16_t(0u));
        fnv1a_append_integer(source_hash, uint64_t(0u));
        fnv1a_append_integer(source_hash, uint8_t(SurfacePaintHierarchyNodeKind::Uniform));
        fnv1a_append_integer(source_hash, uint8_t(state));
        fnv1a_append_integer(source_hash, uint8_t(SurfacePaintSubdivision::Red));
    }
    const uint64_t digest = encoded_root_seal(m_impl->value->facet_count, facet, m_impl->value->default_state,
        implicit, implicit ? 0u : 1u, source_hash, usage, mask, bytes.data(), (count + 1u) / 2u, cancel, work);
    if (!digest) return fail(SurfacePaintCompatibilityResult::PendingWork, report);
    return m_impl->append(facet, implicit ? 0u : 1u, usage, mask, bytes.data(), digest, report, cancel, work);
}
SurfacePaintCompatibilityResult SurfacePaintCompatibilityEncodedAssembler::append_encoded(const SurfacePaintCompatibilityEncodedRoot& root,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    using Result = SurfacePaintCompatibilityResult;
    if (!m_impl || !m_impl->value || root.facet_count() != m_impl->value->facet_count || root.default_state() != m_impl->value->default_state)
        return fail(Result::InvalidInput, report);
    const auto& value = SurfacePaintCompatibilityEncodedAccess::root(root);
    const uint64_t verified = SurfacePaintCompatibilityEncodedAccess::root_hash(value, cancel, work);
    if (verified != value.proof) return fail(encoded_stopped(cancel, work) ? Result::PendingWork : Result::PlanMismatch, report);
    return m_impl->append(root.facet_id(), root.source_node_count(), root.memory_usage(), root.state_mask(),
        root.packed_bytes().data(), root.proof_hash(), report, cancel, work);
}
SurfacePaintCompatibilityResult SurfacePaintCompatibilityEncodedAssembler::finish(std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt>& out,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work)
{
    using Result = SurfacePaintCompatibilityResult;
    if (!m_impl || !m_impl->value || m_impl->poisoned || m_impl->next_facet != m_impl->value->facet_count) return fail(Result::InvalidInput, report);
    if (encoded_stopped(cancel, work)) return fail(Result::PendingWork, report);
    auto& value = *m_impl->value;
    for (size_t state = 0u; state < value.data.used_states.size(); ++state)
        value.data.used_states[state] = surface_paint_state_code_is_valid(state) &&
            (m_impl->mask[state / 32u] & (uint32_t(1u) << (state % 32u))) != 0u;
    const auto hashes = encoded_output_hashes(value.data, cancel, work);
    if (!hashes.output || !hashes.annotation || encoded_stopped(cancel, work)) return fail(Result::PendingWork, report);
    value.output_hash = hashes.output;
    value.annotation_token = hashes.annotation;
    uint64_t hash = m_impl->root_digest;
    fnv1a_append_integer(hash, value.facet_count); fnv1a_append_integer(hash, uint8_t(value.default_state));
    fnv1a_append_integer(hash, value.source_nodes); fnv1a_append_integer(hash, value.output_hash);
    value.proof = hash; value.valid = true;
    report = {}; report.source_node_count = value.source_nodes; report.required = value.usage;
    report.retained_output_bytes = value.lease->bytes();
    out = SurfacePaintCompatibilityEncodedAccess::receipt(std::move(m_impl->value));
    return fail(Result::Success, report);
}

SurfacePaintCompatibilityResult surface_paint_validate_compatibility_encoded_receipt(
    const SurfacePaintHierarchySnapshot& snapshot, const SurfacePaintCompatibilityEncodedReceipt& receipt,
    SurfacePaintCompatibilityBuildReport& report)
{
    using Result = SurfacePaintCompatibilityResult;
    if (!receipt.valid() || receipt.default_state() != snapshot.default_state || receipt.source_node_count() != snapshot.nodes.size())
        return fail(Result::PlanMismatch, report);
    SurfacePaintCompatibilityMaterializationPlan expected;
    const auto result = build_compatibility_materialization_impl(snapshot, receipt.facet_count(), {}, 0u, false,
        SurfacePaintCompatibilityBudget::unlimited(), expected, report);
    if (result != Result::Success) return result;
    TriangleSelector::TriangleSplittingData data;
    if (surface_paint_materialize_triangle_splitting_data_verified(expected, data, report) != Result::Success ||
        data != receipt.data()) return fail(Result::PlanMismatch, report);
    const auto hashes = encoded_output_hashes(receipt.data());
    if (hashes.output != receipt.output_hash() || hashes.annotation != receipt.annotation_token())
        return fail(Result::PlanMismatch, report);
    // Rebuild the versioned seal as well as the independent legacy output.
    // Capacity is deliberately excluded: allocator growth is not logical proof.
    std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembly;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    if (SurfacePaintCompatibilityEncodedAssembler::begin(receipt.facet_count(), snapshot.default_state,
            unlimited, encoded_process_limit, assembly, report) != Result::Success)
        return fail(Result::BudgetExceeded, report);
    size_t begin = 0u;
    for (uint32_t facet = 0u; facet < receipt.facet_count(); ++facet) {
        size_t end = begin;
        while (end < snapshot.nodes.size() && snapshot.nodes[end].key.facet_id == facet) ++end;
        Result appended;
        if (end == begin || end == begin + 1u) {
            const auto state = end == begin ? snapshot.default_state : snapshot.nodes[begin].state;
            appended = assembly->append_uniform(facet, state, report);
        } else {
            SurfacePaintHierarchySnapshot root; root.default_state = snapshot.default_state;
            root.nodes.assign(snapshot.nodes.begin() + begin, snapshot.nodes.begin() + end);
            std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
            appended = surface_paint_encode_compatibility_root(root, receipt.facet_count(), facet, unlimited, encoded, report);
            if (appended == Result::Success) appended = assembly->append_encoded(*encoded, report);
        }
        if (appended != Result::Success) return appended;
        begin = end;
    }
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> rebuilt;
    if (assembly->finish(rebuilt, report) != Result::Success || rebuilt->proof_hash() != receipt.proof_hash() ||
        rebuilt->selector_nibble_count() != receipt.selector_nibble_count() || rebuilt->data() != receipt.data())
        return fail(Result::PlanMismatch, report);
    return fail(Result::Success, report);
}

SurfacePaintCompatibilityResult surface_paint_make_encoded_compatibility_barrier_token(
    const SurfacePaintCompatibilityBarrierRequest& request, const SurfacePaintCompatibilityEncodedReceipt& receipt,
    uint64_t verified_topology_hash, SurfacePaintCompatibilityBarrierToken& out)
{
    using Result = SurfacePaintCompatibilityResult;
    if (request.has_pending_work) return Result::PendingWork;
    if (!request.committed_snapshot_published) return Result::UnpublishedSnapshot;
    if (!receipt.valid() || !receipt.proof_hash() || !verified_topology_hash ||
        request.volume_id == UINT64_MAX || !request.store_logical_hash)
        return Result::InvalidInput;
    if (request.store_logical_hash != request.expected_hierarchy_hash) return Result::HierarchyHashMismatch;
    SurfacePaintCompatibilityBarrierToken token;
    token.volume_id = request.volume_id; token.mesh_revision = request.mesh_revision;
    token.domain_revision = request.domain_revision; token.commit_revision = request.commit_revision;
    token.store_logical_hash = request.store_logical_hash; token.hierarchy_hash = request.expected_hierarchy_hash;
    uint64_t topology_proof = 14695981039346656037ULL;
    fnv1a_append_integer(topology_proof, kSurfacePaintCompatibilityEncodedProofVersion);
    fnv1a_append_integer(topology_proof, receipt.proof_hash());
    fnv1a_append_integer(topology_proof, verified_topology_hash);
    token.materialization_plan_hash = topology_proof; token.facet_count = receipt.facet_count();
    token.selector_bit_count = receipt.selector_nibble_count() * 4u;
    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, token.barrier_version); fnv1a_append_integer(hash, token.volume_id);
    fnv1a_append_integer(hash, token.mesh_revision); fnv1a_append_integer(hash, token.domain_revision);
    fnv1a_append_integer(hash, token.commit_revision); fnv1a_append_integer(hash, token.store_logical_hash);
    fnv1a_append_integer(hash, token.hierarchy_hash); fnv1a_append_integer(hash, token.materialization_plan_hash);
    fnv1a_append_integer(hash, token.facet_count); fnv1a_append_integer(hash, token.selector_bit_count);
    token.input_hash = hash; out = token; return Result::Success;
}
