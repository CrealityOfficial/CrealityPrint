#include "GCodeExportBuffer.hpp"

#include "GCodeProcessor.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

namespace Slic3r {

size_t GCodeExportBuffer::checked_add(size_t a, size_t b)
{
    if (b > std::numeric_limits<size_t>::max() - a)
        throw std::length_error("G-code export size overflow");
    return a + b;
}

GCodeExportBuffer::Block GCodeExportBuffer::make_block(std::string bytes)
{
    Block result;
    result.bytes = std::move(bytes);
    for (size_t i = 0; i < result.bytes.size(); ++i)
        if (result.bytes[i] == '\n')
            result.lf_ends.push_back(i + 1);
    return result;
}

void GCodeExportBuffer::append(std::string_view bytes)
{
    append(bytes, false, 0);
}

void GCodeExportBuffer::append(std::string_view bytes, bool has_layer, size_t layer_id)
{
    if (state_ != State::Collecting)
        throw std::logic_error("Cannot append to a sealed G-code export");
    if (bytes.empty())
        return;
    Block block;
    block.bytes.assign(bytes.data(), bytes.size());
    block.has_layer = has_layer;
    block.layer_id = layer_id;
    append_block(std::move(block));
}

void GCodeExportBuffer::append_owned(std::string bytes, bool has_layer, size_t layer_id)
{
    if (state_ != State::Collecting)
        throw std::logic_error("Cannot append to a sealed G-code export");
    if (bytes.empty())
        return;
    Block block;
    block.bytes = std::move(bytes);
    block.has_layer = has_layer;
    block.layer_id = layer_id;
    append_block(std::move(block));
}

void GCodeExportBuffer::append_block(Block block)
{
    const std::string_view bytes(block.bytes);
    const size_t begin = size_;
    const size_t end = checked_add(begin, bytes.size());
    std::vector<size_t> new_records;
    bool new_cr = pending_cr_;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (new_cr) {
            if (bytes[i] != '\n')
                new_records.push_back(begin + i);
            new_cr = false;
        }
        if (bytes[i] == '\n') {
            block.lf_ends.push_back(i + 1);
            new_records.push_back(begin + i + 1);
        } else if (bytes[i] == '\r') {
            new_cr = true;
        }
    }
    const size_t old_blocks = blocks_.size();
    const size_t old_ends = block_ends_.size();
    const size_t old_records = generation_record_ends_.size();
    const bool old_cr = pending_cr_;
    const size_t old_events = generation_events_.size();
    const size_t old_filaments = filament_candidates_.size();
    const size_t old_frag_start = frag_start_;
    const size_t old_frag_filled = frag_filled_;
    const size_t old_size = size_;
    try {
        blocks_.push_back(std::move(block));
        block_ends_.push_back(end);
        generation_record_ends_.insert(generation_record_ends_.end(), new_records.begin(), new_records.end());
        pending_cr_ = new_cr;
        size_ = end;
        note_new_block(old_blocks);
        classify_appended_records(old_blocks, old_records);
    } catch (...) {
        blocks_.resize(old_blocks);
        block_ends_.resize(old_ends);
        generation_record_ends_.resize(old_records);
        pending_cr_ = old_cr;
        size_ = old_size;
        generation_events_.resize(old_events);
        filament_candidates_.resize(old_filaments);
        frag_start_ = old_frag_start;
        frag_filled_ = old_frag_filled;
        throw;
    }
}

void GCodeExportBuffer::record_last_block_motion_lines(GCodeProcessor& processor) const
{
    if (state_ != State::Collecting || blocks_.empty())
        throw std::logic_error("No appended G-code block to record");
    const Block& block = blocks_.back();
    const std::string_view bytes(block.bytes);
    size_t begin = 0;
    for (size_t end : block.lf_ends) {
        processor.record_written_line(bytes.substr(begin, end - begin));
        begin = end;
    }
    if (begin < bytes.size())
        processor.record_written_line(bytes.substr(begin));
}

const std::string& GCodeExportBuffer::last_appended_text() const
{
    if (state_ != State::Collecting || blocks_.empty())
        throw std::logic_error("No appended G-code block to read");
    return blocks_.back().bytes;
}

void GCodeExportBuffer::seal_generation()
{
    if (state_ != State::Collecting)
        throw std::logic_error("G-code generation has already been sealed");
    const size_t closed_before = generation_record_ends_.size();
    if (size_ != 0 && (generation_record_ends_.empty() || generation_record_ends_.back() != size_))
        generation_record_ends_.push_back(size_);
    classify_closed_records(closed_before);
    close_open_fragment();
    pieces_.reserve(blocks_.size());
    piece_ends_.reserve(blocks_.size());
    size_t logical = 0;
    for (size_t index = 0; index < blocks_.size(); ++index) {
        const size_t length = blocks_[index].bytes.size();
        if (length == 0)
            continue;
        pieces_.push_back({index, 0, length});
        logical = checked_add(logical, length);
        piece_ends_.push_back(logical);
    }
    state_ = State::Editing;
}

void GCodeExportBuffer::check_revision(Revision expected) const
{
    if (state_ != State::Editing || expected != revision_)
        throw std::logic_error("Stale or unavailable G-code text revision");
}

void GCodeExportBuffer::check_range(size_t offset, size_t length) const
{
    if (offset > size_ || length > size_ - offset)
        throw std::out_of_range("G-code text range is outside the current revision");
}

void GCodeExportBuffer::append_piece(std::vector<Piece>& output, Piece piece)
{
    if (piece.size == 0)
        return;
    if (!output.empty()) {
        Piece& last = output.back();
        if (last.block == piece.block && last.begin + last.size == piece.begin) {
            last.size = checked_add(last.size, piece.size);
            return;
        }
    }
    output.push_back(piece);
}

std::vector<size_t> GCodeExportBuffer::piece_ends(const std::vector<Piece>& pieces)
{
    std::vector<size_t> ends;
    ends.reserve(pieces.size());
    size_t position = 0;
    for (const Piece& piece : pieces) {
        position = checked_add(position, piece.size);
        ends.push_back(position);
    }
    return ends;
}

void GCodeExportBuffer::copy_pieces(size_t from, size_t to, Cursor& cursor,
                                   std::vector<Piece>& output) const
{
    while (cursor.piece < pieces_.size() && cursor.logical < to) {
        const Piece& piece = pieces_[cursor.piece];
        const size_t end = cursor.logical + piece.size;
        if (end > from) {
            const size_t begin = std::max(from, cursor.logical);
            const size_t stop = std::min(to, end);
            append_piece(output, {piece.block, piece.begin + begin - cursor.logical,
                                   stop - begin});
        }
        if (end > to)
            break;
        cursor.logical = end;
        ++cursor.piece;
    }
}

void GCodeExportBuffer::apply_edits(Revision expected, std::vector<Edit> edits)
{
    check_revision(expected);
    if (edits.empty())
        return;
    if (revision_ == std::numeric_limits<Revision>::max())
        throw std::overflow_error("G-code text revision overflow");
    std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) {
        return a.offset < b.offset || (a.offset == b.offset && a.order < b.order);
    });

    size_t new_size = size_;
    size_t consumed = 0;
    size_t prior_start = 0;
    bool prior = false;
    for (const Edit& edit : edits) {
        check_range(edit.offset, edit.erase_size);
        // Same-position inserts may appear either side of one replacement.
        if (edit.offset < consumed &&
            !(prior && edit.offset == prior_start && edit.erase_size == 0))
            throw std::invalid_argument("Overlapping G-code text replacements");
        consumed = std::max(consumed, edit.offset + edit.erase_size);
        prior_start = edit.offset;
        prior = true;
        new_size -= edit.erase_size;
        new_size = checked_add(new_size, edit.bytes.size());
    }

    std::vector<FilamentCandidate> remapped_filaments;
    const bool remapped = revision_ == 0 && remap_filament_candidates(edits, remapped_filaments);
    if (revision_ != 0)
        filament_index_usable_ = false;

    std::vector<Block> additions;
    additions.reserve(edits.size());
    std::vector<Piece> layout;
    Cursor cursor;
    size_t position = 0;
    for (Edit& edit : edits) {
        if (edit.offset > position)
            copy_pieces(position, edit.offset, cursor, layout);
        if (!edit.bytes.empty()) {
            const size_t length = edit.bytes.size();
            const size_t id = checked_add(blocks_.size(), additions.size());
            additions.push_back(make_block(std::move(edit.bytes)));
            append_piece(layout, {id, 0, length});
        }
        position = std::max(position, edit.offset + edit.erase_size);
    }
    copy_pieces(position, size_, cursor, layout);
    auto ends = piece_ends(layout);
    blocks_.reserve(checked_add(blocks_.size(), additions.size()));
    for (Block& block : additions)
        blocks_.push_back(std::move(block));
    pieces_.swap(layout);
    piece_ends_.swap(ends);
    size_ = new_size;
    if (revision_ == 0) {
        if (remapped)
            filament_candidates_.swap(remapped_filaments);
        else
            filament_index_usable_ = false;
    }
    ++revision_;
}

void GCodeExportBuffer::replace_suffix(Revision expected, size_t offset, std::string tail)
{
    check_revision(expected);
    check_range(offset, 0);
    std::vector<Edit> edits;
    edits.push_back({offset, size_ - offset, std::move(tail), 0});
    apply_edits(expected, std::move(edits));
}

std::string GCodeExportBuffer::copy_range(Revision expected, size_t offset, size_t length) const
{
    check_revision(expected);
    check_range(offset, length);
    std::string result;
    result.reserve(length);
    const auto first = std::upper_bound(piece_ends_.begin(), piece_ends_.end(), offset);
    const size_t first_piece = static_cast<size_t>(first - piece_ends_.begin());
    size_t logical = first_piece == 0 ? 0 : piece_ends_[first_piece - 1];
    const size_t stop = offset + length;
    for (size_t index = first_piece; index < pieces_.size(); ++index) {
        const Piece& piece = pieces_[index];
        const size_t end = logical + piece.size;
        if (end > offset && logical < stop) {
            const size_t begin = std::max(offset, logical);
            const size_t count = std::min(stop, end) - begin;
            result.append(blocks_[piece.block].bytes.data() + piece.begin + begin - logical, count);
        }
        logical = end;
        if (logical >= stop)
            break;
    }
    return result;
}

void GCodeExportBuffer::visit_spans(Revision expected,
                                   const std::function<void(std::string_view)>& visitor) const
{
    check_revision(expected);
    for (const Piece& piece : pieces_)
        visitor(std::string_view(blocks_[piece.block].bytes).substr(piece.begin, piece.size));
}

void GCodeExportBuffer::visit_generated_lines(
    const std::function<void(size_t, size_t, std::string_view)>& visitor) const
{
    check_revision(0);
    std::string scratch;
    size_t begin = 0;
    size_t line = 0;
    for (size_t end : generation_record_ends_) {
        visitor(begin, ++line, read_logical(begin, end - begin, scratch));
        begin = end;
    }
}

size_t GCodeExportBuffer::generated_line_count() const
{
    check_revision(0);
    return generation_record_ends_.size();
}

GCodeExportBuffer::SourceLine GCodeExportBuffer::generated_line(size_t index) const
{
    check_revision(0);
    if (index >= generation_record_ends_.size())
        throw std::out_of_range("G-code generation line index");
    const size_t begin = index == 0 ? 0 : generation_record_ends_[index - 1];
    const size_t end = generation_record_ends_[index];
    return {begin, read_logical(begin, end - begin, generated_line_storage_)};
}

GCodeExportBuffer::FinalText GCodeExportBuffer::take_final_text()
{
    check_revision(revision_);
    FinalText result;
    if (pieces_.size() == 1 && pieces_[0].begin == 0 &&
        pieces_[0].size == blocks_[pieces_[0].block].bytes.size()) {
        Block& block = blocks_[pieces_[0].block];
        result.bytes = std::move(block.bytes);
        result.lf_ends = std::move(block.lf_ends);
    } else {
        result.bytes.reserve(size_);
        result.lf_ends.reserve(count_lf(revision_, 0, size_));
        size_t written = 0;
        for (const Piece& piece : pieces_) {
            const Block& block = blocks_[piece.block];
            result.bytes.append(block.bytes.data() + piece.begin, piece.size);
            auto first = std::upper_bound(block.lf_ends.begin(), block.lf_ends.end(), piece.begin);
            auto last = std::upper_bound(first, block.lf_ends.end(), piece.begin + piece.size);
            for (; first != last; ++first)
                result.lf_ends.push_back(written + *first - piece.begin);
            written += piece.size;
        }
    }
    blocks_.clear();
    pieces_.clear();
    piece_ends_.clear();
    size_ = 0;
    state_ = State::Released;
    return result;
}

std::vector<size_t> GCodeExportBuffer::final_lf_ends(bool parallel_fill) const
{
    check_revision(revision_);
    std::vector<size_t> ends;
    if (pieces_.size() == 1 && pieces_[0].begin == 0 &&
        pieces_[0].size == blocks_[pieces_[0].block].bytes.size()) {
        ends = blocks_[pieces_[0].block].lf_ends;
        return ends;
    }
    if (parallel_fill) {
        struct IndexRange {
            size_t block;
            size_t first;
            size_t count;
            size_t piece_begin;
            size_t logical_begin;
            size_t output_begin;
        };
        std::vector<IndexRange> ranges;
        size_t total = 0;
        size_t logical_begin = 0;
        // Bound individual jobs even when one piece contains most of the lines.
        // This is scheduling granularity, not a measured activation threshold.
        constexpr size_t indices_per_job = 65536;
        for (const Piece& piece : pieces_) {
            const Block& block = blocks_[piece.block];
            const size_t piece_end = checked_add(piece.begin, piece.size);
            auto first = std::upper_bound(block.lf_ends.begin(), block.lf_ends.end(), piece.begin);
            auto last = std::upper_bound(first, block.lf_ends.end(), piece_end);
            size_t index = static_cast<size_t>(first - block.lf_ends.begin());
            size_t remaining = static_cast<size_t>(last - first);
            while (remaining != 0) {
                const size_t count = std::min(remaining, indices_per_job);
                ranges.push_back({piece.block, index, count, piece.begin, logical_begin, total});
                total = checked_add(total, count);
                index += count;
                remaining -= count;
            }
            logical_begin = checked_add(logical_begin, piece.size);
        }
        ends.resize(total);
        const auto fill = [&](const IndexRange& range) {
            const auto& source = blocks_[range.block].lf_ends;
            for (size_t i = 0; i < range.count; ++i)
                ends[range.output_begin + i] = range.logical_begin + source[range.first + i] - range.piece_begin;
        };
        if (ranges.size() < 2) {
            for (const IndexRange& range : ranges)
                fill(range);
        } else {
            // No buffer mutation or ownership transfer until parallel_for joins.
            tbb::parallel_for(tbb::blocked_range<size_t>(0, ranges.size()),
                [&](const tbb::blocked_range<size_t>& jobs) {
                    for (size_t i = jobs.begin(); i != jobs.end(); ++i)
                        fill(ranges[i]);
                });
        }
        return ends;
    }
    ends.reserve(count_lf(revision_, 0, size_));
    size_t written = 0;
    for (const Piece& piece : pieces_) {
        const Block& block = blocks_[piece.block];
        auto first = std::upper_bound(block.lf_ends.begin(), block.lf_ends.end(), piece.begin);
        auto last = std::upper_bound(first, block.lf_ends.end(), piece.begin + piece.size);
        for (; first != last; ++first)
            ends.push_back(written + *first - piece.begin);
        written += piece.size;
    }
    return ends;
}

GCodeExportPieces GCodeExportBuffer::take_pieces()
{
    check_revision(revision_);
    GCodeExportPieces result;
    result.blocks.reserve(blocks_.size());
    for (Block& block : blocks_) {
        GCodeExportPieces::Block out;
        out.bytes = std::move(block.bytes);
        out.has_layer = block.has_layer;
        out.layer_id = block.layer_id;
        result.blocks.push_back(std::move(out));
    }
    result.pieces.reserve(pieces_.size());
    for (const Piece& piece : pieces_)
        result.pieces.push_back({piece.block, piece.begin, piece.size});
    blocks_.clear();
    pieces_.clear();
    piece_ends_.clear();
    block_ends_.clear();
    size_ = 0;
    state_ = State::Released;
    return result;
}

bool GCodeExportBuffer::next_fragment(FragmentCursor& cursor, char* output, size_t capacity) const
{
    check_revision(cursor.revision);
    if (!output || capacity < 2)
        throw std::invalid_argument("G-code fragment output capacity");
    size_t written = 0;
    while (cursor.piece < pieces_.size() && written < capacity - 1) {
        const Piece& piece = pieces_[cursor.piece];
        const char* source = blocks_[piece.block].bytes.data() + piece.begin + cursor.within_piece;
        const size_t available = std::min(piece.size - cursor.within_piece, capacity - 1 - written);
        const char* newline = static_cast<const char*>(std::memchr(source, '\n', available));
        const size_t count = newline ? static_cast<size_t>(newline - source) + 1 : available;
        std::memcpy(output + written, source, count);
        written += count;
        cursor.within_piece += count;
        if (cursor.within_piece == piece.size) {
            ++cursor.piece;
            cursor.within_piece = 0;
        }
        if (newline)
            break;
    }
    output[written] = 0;
    return written != 0;
}

void GCodeExportBuffer::visit_fragments(Revision expected, size_t max_bytes,
    const std::function<void(size_t, std::string_view)>& visitor) const
{
    check_revision(expected);
    if (max_bytes == 0)
        throw std::invalid_argument("G-code fragment size must be positive");
    size_t logical = 0;
    size_t fragment_begin = 0;
    std::string pending;
    for (const Piece& piece : pieces_) {
        const Block& block = blocks_[piece.block];
        size_t position = piece.begin;
        const size_t stop = piece.begin + piece.size;
        auto lf = std::upper_bound(block.lf_ends.begin(), block.lf_ends.end(), position);
        while (position < stop) {
            const size_t line_stop = lf == block.lf_ends.end() ? stop : std::min(stop, *lf);
            const size_t count = std::min(line_stop - position, max_bytes - pending.size());
            const bool end_of_line = lf != block.lf_ends.end() && position + count == *lf;
            const bool complete = end_of_line || pending.size() + count == max_bytes;
            const std::string_view part(block.bytes.data() + position, count);
            if (pending.empty() && complete)
                visitor(fragment_begin, part);
            else {
                pending.append(part.data(), part.size());
                if (complete) {
                    visitor(fragment_begin, pending);
                    pending.clear();
                }
            }
            position += count;
            logical += count;
            if (complete)
                fragment_begin = logical;
            if (end_of_line)
                ++lf;
        }
    }
    if (!pending.empty())
        visitor(fragment_begin, pending);
}

size_t GCodeExportBuffer::count_lf(Revision expected, size_t offset, size_t length) const
{
    check_revision(expected);
    check_range(offset, length);
    const size_t stop = offset + length;
    size_t result = 0;
    const size_t first_piece = static_cast<size_t>(
        std::upper_bound(piece_ends_.begin(), piece_ends_.end(), offset) - piece_ends_.begin());
    size_t logical = first_piece == 0 ? 0 : piece_ends_[first_piece - 1];
    for (size_t index = first_piece; index < pieces_.size(); ++index) {
        const Piece& piece = pieces_[index];
        const size_t end = logical + piece.size;
        if (end > offset && logical < stop) {
            const auto& lf = blocks_[piece.block].lf_ends;
            const size_t first_byte = piece.begin + std::max(offset, logical) - logical;
            const size_t last_byte = piece.begin + std::min(stop, end) - logical;
            const auto first = std::upper_bound(lf.begin(), lf.end(), first_byte);
            const auto last = std::upper_bound(first, lf.end(), last_byte);
            result += static_cast<size_t>(last - first);
        }
        logical = end;
        if (logical >= stop)
            break;
    }
    return result;
}

void GCodeExportBuffer::apply_ordered_rewrite(Revision expected, std::vector<Edit> edits)
{
    check_revision(expected);
    filament_index_usable_ = false;
    if (edits.empty())
        return;
    if (revision_ == std::numeric_limits<Revision>::max())
        throw std::overflow_error("G-code text revision overflow");
    for (const Edit& edit : edits)
        check_range(edit.offset, edit.erase_size);
    std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) {
        return a.offset < b.offset;
    });
    std::vector<Block> additions;
    additions.reserve(edits.size());
    std::vector<Piece> layout;
    Cursor cursor;
    size_t position = 0;
    for (Edit& edit : edits) {
        if (edit.offset > position) {
            if (position < cursor.logical)
                cursor = {};
            copy_pieces(position, edit.offset, cursor, layout);
        }
        const size_t length = edit.bytes.size();
        if (length) {
            const size_t id = checked_add(blocks_.size(), additions.size());
            additions.push_back(make_block(std::move(edit.bytes)));
            append_piece(layout, {id, 0, length});
        }
        position = edit.offset + edit.erase_size;
    }
    if (position < cursor.logical)
        cursor = {};
    copy_pieces(position, size_, cursor, layout);
    auto ends = piece_ends(layout);
    const size_t new_size = ends.empty() ? 0 : ends.back();
    blocks_.reserve(checked_add(blocks_.size(), additions.size()));
    for (Block& block : additions)
        blocks_.push_back(std::move(block));
    pieces_.swap(layout);
    piece_ends_.swap(ends);
    size_ = new_size;
    ++revision_;
}

namespace {

bool command_is(std::string_view line, const char* cmd)
{
    return GCodeReader::GCodeLine::cmd_is(line, cmd);
}

bool placeholder_line(std::string_view raw)
{
    // Same bytes as process_placeholders: drop one trailing byte, then one leading byte.
    if (raw.size() <= 2)
        return false;
    const std::string_view tag = raw.substr(1, raw.size() - 2);
    const GCodeProcessor::ETags tags[] = {
        GCodeProcessor::ETags::First_Line_M73_Placeholder,
        GCodeProcessor::ETags::Last_Line_M73_Placeholder,
        GCodeProcessor::ETags::Estimated_Printing_Time_Placeholder,
        GCodeProcessor::ETags::Time_Filament_Used,
        GCodeProcessor::ETags::Total_Layer_Number_Placeholder
    };
    for (const GCodeProcessor::ETags tag_id : tags) {
        const std::string& expected = GCodeProcessor::reserved_tag(tag_id);
        if (tag.size() == expected.size() && std::memcmp(tag.data(), expected.data(), tag.size()) == 0)
            return true;
    }
    return false;
}

constexpr std::string_view filament_prefixes[] = {
    "; filament used [mm]",
    "; total filament used [g]",
    "; filament used [g]",
    "; filament used [cm3]",
    "; total filament cost",
    "; filament cost"
};

size_t filament_prefix_probe_length()
{
    size_t length = 0;
    for (const std::string_view prefix : filament_prefixes)
        length = std::max(length, prefix.size());
    return length;
}

bool filament_prefix(std::string_view text)
{
    for (const std::string_view prefix : filament_prefixes) {
        if (text.size() >= prefix.size() && std::memcmp(text.data(), prefix.data(), prefix.size()) == 0)
            return true;
    }
    return false;
}

void scan_inserted_fragments(std::string_view bytes, size_t logical, std::vector<GCodeExportBuffer::FilamentCandidate>& out)
{
    size_t index = 0;
    while (index < bytes.size()) {
        const size_t room = std::min<size_t>(4095, bytes.size() - index);
        const void* newline = std::memchr(bytes.data() + index, '\n', room);
        const size_t take = newline
            ? static_cast<size_t>(static_cast<const char*>(newline) - (bytes.data() + index)) + 1
            : room;
        const std::string_view fragment(bytes.data() + index, take);
        if (filament_prefix(fragment))
            out.push_back({logical + index, take});
        index += take;
    }
}

} // namespace

void GCodeExportBuffer::note_new_block(size_t block_index)
{
    const size_t block_begin = block_index == 0 ? 0 : block_ends_[block_index - 1];
    const Block& block = blocks_[block_index];
    const std::string& bytes = block.bytes;
    size_t local = 0;
    auto lf = block.lf_ends.begin();
    while (local < bytes.size()) {
        if (frag_filled_ == 0)
            frag_start_ = block_begin + local;
        const size_t room = 4095 - frag_filled_;
        size_t stop = local + std::min(room, bytes.size() - local);
        if (lf != block.lf_ends.end())
            stop = std::min(stop, *lf);
        const bool at_lf = lf != block.lf_ends.end() && stop == *lf;
        frag_filled_ += stop - local;
        local = stop;
        if (at_lf)
            ++lf;
        if (at_lf || frag_filled_ == 4095) {
            // Cross-block fragments retain the original logical-range lookup.
            if (frag_start_ < block_begin) {
                consider_filament_fragment(frag_start_, frag_filled_);
            } else {
                const size_t start = frag_start_ - block_begin;
                const std::string_view prefix(bytes.data() + start,
                    std::min(frag_filled_, filament_prefix_probe_length()));
                if (filament_prefix(prefix))
                    filament_candidates_.push_back({frag_start_, frag_filled_});
            }
            frag_filled_ = 0;
        }
    }
}

std::string_view GCodeExportBuffer::read_logical(size_t offset, size_t length, std::string& scratch) const
{
    if (length == 0) {
        scratch.clear();
        return {};
    }
    const size_t limit = state_ == State::Collecting
        ? (block_ends_.empty() ? 0 : block_ends_.back())
        : size_;
    if (offset > limit || length > limit - offset)
        throw std::out_of_range("G-code generation span");
    const auto it = std::upper_bound(block_ends_.begin(), block_ends_.end(), offset);
    const size_t block_index = static_cast<size_t>(it - block_ends_.begin());
    const size_t block_begin = block_index == 0 ? 0 : block_ends_[block_index - 1];
    const size_t local = offset - block_begin;
    const Block& block = blocks_[block_index];
    if (length <= block.bytes.size() - local) {
        scratch.clear();
        return std::string_view(block.bytes.data() + local, length);
    }
    scratch.clear();
    scratch.reserve(length);
    size_t remaining = length;
    size_t index = block_index;
    size_t local_offset = local;
    while (remaining > 0) {
        const Block& current = blocks_[index];
        const size_t take = std::min(remaining, current.bytes.size() - local_offset);
        scratch.append(current.bytes.data() + local_offset, take);
        remaining -= take;
        local_offset = 0;
        ++index;
    }
    return scratch;
}

void GCodeExportBuffer::close_open_fragment()
{
    if (frag_filled_ == 0)
        return;
    consider_filament_fragment(frag_start_, frag_filled_);
    frag_filled_ = 0;
}

void GCodeExportBuffer::consider_filament_fragment(size_t begin, size_t length)
{
    if (length == 0)
        return;
    const size_t limit = state_ == State::Collecting
        ? (block_ends_.empty() ? 0 : block_ends_.back())
        : size_;
    if (begin > limit || length > limit - begin)
        return;
    std::string scratch;
    const std::string_view text = read_logical(begin, std::min(length, filament_prefix_probe_length()), scratch);
    if (filament_prefix(text))
        filament_candidates_.push_back({begin, length});
}

void GCodeExportBuffer::classify_appended_records(size_t block_index, size_t from_index)
{
    const size_t block_begin = block_index == 0 ? 0 : block_ends_[block_index - 1];
    const std::string_view bytes(blocks_[block_index].bytes);
    std::string scratch;
    for (size_t index = from_index; index < generation_record_ends_.size(); ++index) {
        const size_t begin = index == 0 ? 0 : generation_record_ends_[index - 1];
        const size_t end = generation_record_ends_[index];
        const std::string_view raw = begin >= block_begin
            ? bytes.substr(begin - block_begin, end - begin)
            : read_logical(begin, end - begin, scratch);
        note_generation_event(begin, end, static_cast<unsigned>(index + 1), raw);
    }
}

void GCodeExportBuffer::classify_closed_records(size_t from_index)
{
    std::string scratch;
    for (size_t index = from_index; index < generation_record_ends_.size(); ++index) {
        const size_t begin = index == 0 ? 0 : generation_record_ends_[index - 1];
        const size_t end = generation_record_ends_[index];
        note_generation_event(begin, end, static_cast<unsigned>(index + 1),
                              read_logical(begin, end - begin, scratch));
    }
}

void GCodeExportBuffer::note_generation_event(size_t begin, size_t end, unsigned line_id, std::string_view raw)
{
    if (end <= begin)
        return;
    if (placeholder_line(raw)) {
        generation_events_.push_back({GenerationEventKind::Placeholder, begin, end - begin, line_id});
        return;
    }
    std::string_view command = raw;
    while (!command.empty() && (command.front() == ' ' || command.front() == '\t'))
        command.remove_prefix(1);
    if (command.empty())
        return;
    if (command.front() == 'G' &&
        (command_is(raw, "G1") || command_is(raw, "G2") || command_is(raw, "G3"))) {
        generation_events_.push_back({GenerationEventKind::Motion, begin, end - begin, line_id});
        return;
    }
    if (command.front() == 'M' && command_is(raw, "M73"))
        generation_events_.push_back({GenerationEventKind::ExistingM73, begin, end - begin, line_id});
}

bool GCodeExportBuffer::generation_boundary(size_t offset) const
{
    if (offset == 0 || offset == size_)
        return true;
    return std::binary_search(generation_record_ends_.begin(), generation_record_ends_.end(), offset);
}

bool GCodeExportBuffer::remap_filament_candidates(const std::vector<Edit>& edits, std::vector<FilamentCandidate>& remapped) const
{
    for (const Edit& edit : edits) {
        if (edit.offset > std::numeric_limits<size_t>::max() - edit.erase_size)
            return false;
        if (!generation_boundary(edit.offset) || !generation_boundary(edit.offset + edit.erase_size))
            return false;
    }
    remapped.clear();
    long long net = 0;
    size_t edit_index = 0;
    auto consume_edits_before = [&](size_t offset) -> bool {
        while (edit_index < edits.size() && edits[edit_index].offset + edits[edit_index].erase_size <= offset) {
            const Edit& edit = edits[edit_index];
            const long long at = static_cast<long long>(edit.offset) + net;
            if (at < 0)
                return false;
            scan_inserted_fragments(edit.bytes, static_cast<size_t>(at), remapped);
            net += static_cast<long long>(edit.bytes.size()) - static_cast<long long>(edit.erase_size);
            ++edit_index;
        }
        return true;
    };
    for (const FilamentCandidate& candidate : filament_candidates_) {
        if (!consume_edits_before(candidate.offset))
            return false;
        if (edit_index < edits.size()) {
            const Edit& edit = edits[edit_index];
            const bool overlaps = edit.erase_size > 0 &&
                candidate.offset < edit.offset + edit.erase_size &&
                edit.offset < candidate.offset + candidate.size;
            const bool splits = edit.erase_size == 0 &&
                edit.offset > candidate.offset &&
                edit.offset < candidate.offset + candidate.size;
            if (splits)
                return false;
            if (overlaps)
                continue;
        }
        const long long mapped = static_cast<long long>(candidate.offset) + net;
        if (mapped < 0)
            return false;
        remapped.push_back({static_cast<size_t>(mapped), candidate.size});
    }
    return consume_edits_before(std::numeric_limits<size_t>::max());
}

const std::vector<GCodeExportBuffer::GenerationEvent>& GCodeExportBuffer::generation_events() const
{
    check_revision(0);
    return generation_events_;
}

std::string_view GCodeExportBuffer::generation_span(size_t offset, size_t length, std::string& scratch) const
{
    check_revision(0);
    if (blocks_.empty())
        throw std::logic_error("G-code generation has no text");
    return read_logical(offset, length, scratch);
}

} // namespace Slic3r
