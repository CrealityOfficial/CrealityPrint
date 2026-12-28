#ifndef slic3r_FDM_FlushReceiver_ProgramInternal_hpp_
#define slic3r_FDM_FlushReceiver_ProgramInternal_hpp_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// PRIVATE implementation contract, included only by the native-continuity and
// whole-program translation units. Do not store a scope in metadata, a plan,
// an exporter, static storage or any cross-call cache. The creating finalizer /
// collector owns an immutable source for its single synchronous invocation.

namespace Slic3r {
class PrintObject;
class SupportLayer;
struct TreeReceiverProgram;
struct TreeProgramFoundationRoot;
struct TreeProgramNativeRootProof;
struct NativeSupportNativeSnapshot;
struct NativeSupportProgram;
struct NativeSupportDependencies;
class ExtrusionEntity;

namespace FlushReceiver {

enum class FoundationResult;
namespace detail {

// A synchronous, read-only group of reservation checks inside a layer
// export batch. Never extend this lifetime across a tool-change template.
struct TreeValidationBatchState;
class OrganicReservationValidation {
public:
    OrganicReservationValidation();
    ~OrganicReservationValidation();
    OrganicReservationValidation(const OrganicReservationValidation&) = delete;
    OrganicReservationValidation& operator=(const OrganicReservationValidation&) = delete;

private:
    TreeValidationBatchState* m_batch = nullptr;
    bool m_previous = false;
};

// Optional identity bytes for the roots of one native tree receipt.
// A complete root is appended or the buffer stays unchanged. The returned
// fingerprint is identical in both cases.
std::uint64_t capture_tree_root_identity(const ExtrusionEntity& root,
    std::vector<unsigned char>& bytes, std::size_t byte_limit);
bool matches_tree_root_identity(const ExtrusionEntity& root, const unsigned char* bytes, std::size_t count);

// Opaque and const: only the factory can create a successful capability. It
// performs the SAME complete native-stack check used by the public API. A
// failed factory returns null, which the scoped validator always rejects.
struct NativeTreeValidationScope;
std::shared_ptr<const NativeTreeValidationScope> make_native_tree_validation_scope(
    const PrintObject& object, const SupportLayer& layer);

// A read-only enumeration calls this AFTER all source metadata is finalized.
// Organic binds its own native snapshot without 2D tree metadata. The source
// stack stays immutable until this capability dies; issuing program value
// records is the only permitted mutation.
std::shared_ptr<const NativeTreeValidationScope> make_native_tree_stack_validation_scope(
    const PrintObject& object, const SupportLayer& layer);
// Only a frozen whole-stack invocation retains this fully checked Organic source.
// Valid single-layer scopes return true with a null source and remain fresh;
// a supplied stale or foreign scope returns false and must never fall back.
std::shared_ptr<const NativeSupportNativeSnapshot> validate_organic_source_view_for_scope(
    const PrintObject& object, const SupportLayer& anchor);
// Shares the completed whole-stack check only. Rechecks current source geometry,
// producer partition, configuration/seam and exact native stack membership.
bool organic_source_current_layer_valid_for_scope(const PrintObject& object,
    const SupportLayer& layer, const NativeSupportNativeSnapshot& source, const SupportLayer& anchor);
bool native_tree_scoped_organic_source(const PrintObject& object, const SupportLayer& layer,
    const NativeTreeValidationScope* scope, const NativeSupportNativeSnapshot*& source,
    const SupportLayer*& source_anchor);
std::vector<const NativeSupportProgram*> collect_organic_support_receiver_programs_scoped(
    const PrintObject& object, const SupportLayer& layer, const NativeTreeValidationScope* scope);
const NativeSupportDependencies* organic_support_dependencies_scoped(const PrintObject& object,
    const SupportLayer& layer, const NativeTreeValidationScope* scope);
bool organic_support_excluded_roots_scoped(const PrintObject& object, const SupportLayer& layer,
    std::vector<const ExtrusionEntity*>& output, const NativeTreeValidationScope* scope);
bool validate_organic_support_program_scoped(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint,
    const NativeTreeValidationScope* scope);
void finalize_tree_receiver_programs_scoped(SupportLayer& layer,
    const NativeTreeValidationScope* scope);
bool validate_tree_receiver_program_scoped(const PrintObject& object, const SupportLayer& layer,
    std::size_t id, std::uint64_t generation, std::uint64_t fingerprint,
    bool seal_valid, const NativeTreeValidationScope* scope);

// Reuses only the other layers' whole-epoch geometry check. Every call still
// checks the current layer's entire native root order, geometry and producer
// facts, object/receipt/generation, all program members and their current source
// identities. The caller must not change ANY source while this local scope
// lives. Public validators never accept this capability and always start fresh.
FoundationResult native_tree_program_continuity_scoped(const PrintObject& object,
    const SupportLayer& layer, const TreeReceiverProgram& program,
    const NativeTreeValidationScope* scope,
    std::vector<TreeProgramFoundationRoot>* used = nullptr,
    std::vector<TreeProgramNativeRootProof>* inherited = nullptr);

} // namespace detail

} // namespace FlushReceiver
} // namespace Slic3r

#endif // slic3r_FDM_FlushReceiver_ProgramInternal_hpp_
