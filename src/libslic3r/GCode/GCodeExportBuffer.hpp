#ifndef slic3r_GCodeExportBuffer_hpp_
#define slic3r_GCodeExportBuffer_hpp_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace Slic3r {

// A single export owns this buffer. Only the ordered output stage appends text.
// Post-processors edit logical byte ranges without repeatedly copying the whole
// export. References returned through visit_spans are borrowed for that call only.
struct GCodeExportPieces {
    struct Block {
        std::string bytes;
        bool has_layer = false;
        size_t layer_id = 0;
    };
    struct Piece {
        size_t block = 0;
        size_t begin = 0;
        size_t size = 0;
    };
    std::vector<Block> blocks;
    std::vector<Piece> pieces;
};

class GCodeProcessor;

class GCodeExportBuffer {
public:
    using Revision = uint64_t;
    enum class State { Collecting, Editing, Released };

    struct Edit {
        size_t offset = 0;
        size_t erase_size = 0;
        std::string bytes;
        uint64_t order = 0;
    };

    struct FinalText {
        std::string bytes;
        // Absolute byte positions immediately after LF; no synthetic EOF entry.
        std::vector<size_t> lf_ends;
    };
    struct SourceLine {
        size_t offset;
        std::string_view bytes;
    };
    struct FragmentCursor {
        Revision revision = 0;
        size_t piece = 0;
        size_t within_piece = 0;
    };

    GCodeExportBuffer() = default;
    GCodeExportBuffer(const GCodeExportBuffer&) = delete;
    GCodeExportBuffer& operator=(const GCodeExportBuffer&) = delete;

    void append(std::string_view bytes);
    // has_layer is false for preamble, config and end text. layer_id is the
    // LayerResult::layer_id of the write that produced these bytes.
    void append(std::string_view bytes, bool has_layer, size_t layer_id);
    // Transfers a finished output string; borrowed append keeps copying semantics.
    void append_owned(std::string bytes, bool has_layer, size_t layer_id);
    // Called after a nonempty append and after Processor has parsed the text.
    // Uses LF boundaries of that append only, including its unterminated tail.
    void record_last_block_motion_lines(GCodeProcessor& processor) const;
    // Borrow only until the next append; synchronous Processor parsing must not append.
    const std::string& last_appended_text() const;
    void seal_generation();
    size_t size() const noexcept { return size_; }
    Revision revision() const noexcept { return revision_; }
    State state() const noexcept { return state_; }

    // Edits use the supplied version's coordinates, not coordinates shifted by
    // earlier edits in the same batch. Overlapping erasures are rejected.
    void apply_edits(Revision expected, std::vector<Edit> edits);
    void replace_suffix(Revision expected, size_t offset, std::string tail);
    std::string copy_range(Revision expected, size_t offset, size_t length) const;
    void visit_spans(Revision expected,
                     const std::function<void(std::string_view)>& visitor) const;
    // Generation-time physical records (CR, LF or CRLF). Available only before
    // the first edit. Offsets refer to bytes actually appended by OutputStream.
    void visit_generated_lines(
        const std::function<void(size_t, size_t, std::string_view)>& visitor) const;
    size_t generated_line_count() const;
    SourceLine generated_line(size_t index) const;
    // The metadata/preheat pass historically consumes fgets(4096) fragments.
    // This cursor preserves those boundaries across editing pieces, without
    // flattening the export or introducing a disk-backed stream abstraction.
    bool next_fragment(FragmentCursor& cursor, char* output, size_t capacity) const;
    // Iterate fgets-compatible fragments from LF indices. Most fragments borrow
    // a single block; only a fragment crossing an edit boundary is assembled.
    void visit_fragments(Revision expected, size_t max_bytes,
        const std::function<void(size_t, std::string_view)>& visitor) const;

    size_t count_lf(Revision expected, size_t offset, size_t length) const;

    enum class GenerationEventKind : unsigned char { Motion, Placeholder, ExistingM73 };
    struct GenerationEvent {
        GenerationEventKind kind;
        size_t offset = 0;
        size_t size = 0;
        unsigned line_id = 0;
    };
    struct FilamentCandidate {
        size_t offset = 0;
        size_t size = 0;
    };
    // Generation coordinates. Valid only before the first edit.
    const std::vector<GenerationEvent>& generation_events() const;
    // scratch is used only when the range crosses two generation blocks.
    std::string_view generation_span(size_t offset, size_t length, std::string& scratch) const;
    // Offsets match the current revision. False means the caller must scan.
    bool filament_index_usable() const noexcept { return filament_index_usable_; }
    const std::vector<FilamentCandidate>& filament_candidates() const { return filament_candidates_; }
    // Preserve the legacy post-process writer's ordered source-copy semantics,
    // including same-offset insertions and overlapping source replacements.
    void apply_ordered_rewrite(Revision expected, std::vector<Edit> edits);

    // LF positions of the current revision, without copying the text.
    // Parallel filling is opt-in until a workload threshold has been measured.
    std::vector<size_t> final_lf_ends(bool parallel_fill = false) const;
    // Transfers the only final contiguous payload. A second take is an error.
    // Also used before the existing whole-text protection filter.
    FinalText take_final_text();
    // Moves the current pieces without concatenating them. A second take is an error.
    GCodeExportPieces take_pieces();

private:
    struct Block {
        std::string bytes;
        std::vector<size_t> lf_ends;
        std::vector<size_t> record_ends;
        bool has_layer = false;
        size_t layer_id = 0;
    };
    struct Piece {
        size_t block;
        size_t begin;
        size_t size;
    };
    struct Cursor {
        size_t piece = 0;
        size_t logical = 0;
    };

    static size_t checked_add(size_t a, size_t b);
    static Block make_block(std::string bytes);
    void append_block(Block block);
    void note_new_block(size_t block_index);
    std::string_view read_logical(size_t offset, size_t length, std::string& scratch) const;
    void close_open_fragment();
    void classify_closed_records(size_t from_index);
    void classify_appended_records(size_t block_index, size_t from_index);
    void note_generation_event(size_t begin, size_t end, unsigned line_id, std::string_view raw);
    void consider_filament_fragment(size_t begin, size_t length);
    bool generation_boundary(size_t offset) const;
    bool remap_filament_candidates(const std::vector<Edit>& edits, std::vector<FilamentCandidate>& remapped) const;
    static void append_piece(std::vector<Piece>& output, Piece piece);
    static std::vector<size_t> piece_ends(const std::vector<Piece>& pieces);
    void check_revision(Revision expected) const;
    void check_range(size_t offset, size_t length) const;
    void copy_pieces(size_t from, size_t to, Cursor& cursor,
                     std::vector<Piece>& output) const;

    State state_ = State::Collecting;
    Revision revision_ = 0;
    size_t size_ = 0;
    bool pending_cr_ = false;
    std::vector<size_t> block_ends_;
    std::vector<size_t> generation_record_ends_;
    size_t frag_start_ = 0;
    size_t frag_filled_ = 0;
    std::vector<GenerationEvent> generation_events_;
    std::vector<FilamentCandidate> filament_candidates_;
    bool filament_index_usable_ = true;
    // Blocks never change while referenced by an editing layout. Vector growth
    // may relocate objects, so pieces store indices, never string pointers.
    std::vector<Block> blocks_;
    std::vector<Piece> pieces_;
    std::vector<size_t> piece_ends_;
    mutable std::string generated_line_storage_;
};

} // namespace Slic3r
#endif
