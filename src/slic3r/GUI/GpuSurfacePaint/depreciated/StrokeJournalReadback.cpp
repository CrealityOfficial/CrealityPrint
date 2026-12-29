#include "../Working/StrokePipeline.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace Slic3r::GUI {

bool GpuPaintStrokePipeline::readback_validated_journal(
    const GpuPaintStrokeMeshResources&      dst,
    const GpuPaintStrokeSession&            session,
    const GpuPaintStrokeReadbackResult&     readback,
    std::vector<SurfacePaintJournalDelta>&  out_deltas) const
{
    if (!readback.success || !session.active || session.mesh_idx != dst.mesh_idx ||
        session.mesh_revision != dst.mesh_revision || session.domain_revision != dst.domain_revision ||
        readback.revision.mesh_revision != session.mesh_revision ||
        readback.revision.domain_revision != session.domain_revision ||
        readback.revision.base_commit_revision != session.base_commit_revision ||
        readback.journal_delta_count != readback.dirty_cell_count ||
        readback.journal_delta_count > dst.domain_cell_count ||
        dst.journal_delta_ssbo == 0u)
        return false;

    std::vector<GpuPaintJournalDeltaGpuRecord> records(readback.journal_delta_count);
    if (!records.empty()) {
        ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
        ::glBindBuffer(GL_SHADER_STORAGE_BUFFER, dst.journal_delta_ssbo);
        ::glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
            static_cast<GLsizeiptr>(records.size() * sizeof(GpuPaintJournalDeltaGpuRecord)), records.data());
        ::glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    uint64_t raw_hash = 1469598103934665603ULL;
    const auto hash_word = [&](uint32_t value) {
        for (unsigned int shift = 0u; shift < 32u; shift += 8u) {
            raw_hash ^= static_cast<uint8_t>((value >> shift) & 0xffu);
            raw_hash *= 1099511628211ULL;
        }
    };

    std::vector<SurfacePaintJournalDelta> candidate;
    candidate.reserve(records.size());
    for (const GpuPaintJournalDeltaGpuRecord& record : records) {
        if (record.working_cell_idx >= dst.journal_logical_keys.size())
            return false;
        const GpuPaintJournalLogicalKeyRecord& expected_key = dst.journal_logical_keys[record.working_cell_idx];
        if (record.facet_id != expected_key.facet_id || record.level != expected_key.level ||
            record.child_path_lo != expected_key.child_path_lo || record.child_path_hi != expected_key.child_path_hi ||
            record.kind != static_cast<uint32_t>(SurfacePaintJournalDeltaKind::Label) ||
            !surface_paint_state_code_is_valid(record.old_state) ||
            !surface_paint_state_code_is_valid(record.new_state) ||
            record.physical_present != 0u || record.reserved != 0u)
            return false;

        const uint32_t* words = reinterpret_cast<const uint32_t*>(&record);
        for (size_t word_idx = 0u; word_idx < sizeof(record) / sizeof(uint32_t); ++word_idx)
            hash_word(words[word_idx]);

        SurfacePaintJournalDelta delta;
        delta.key.facet_id = record.facet_id;
        delta.key.level = static_cast<uint16_t>(record.level);
        delta.key.child_path = uint64_t(record.child_path_lo) | (uint64_t(record.child_path_hi) << 32u);
        delta.kind = SurfacePaintJournalDeltaKind::Label;
        delta.old_header = record.old_header;
        delta.new_header = record.new_header;
        delta.old_state = static_cast<SurfacePaintState>(record.old_state);
        delta.new_state = static_cast<SurfacePaintState>(record.new_state);
        delta.old_child_version = record.old_child_version;
        delta.new_child_version = record.new_child_version;
        delta.stroke_seq = session.stroke_id;
        delta.domain_revision = session.domain_revision;
        candidate.emplace_back(delta);
    }
    if (raw_hash != readback.journal_logical_hash)
        return false;

    // GPU atomics define append ownership but intentionally not durable order.
    // Canonical key sorting is therefore part of the CPU readback boundary.
    std::sort(candidate.begin(), candidate.end(), [](const auto& lhs, const auto& rhs) { return lhs.key < rhs.key; });
    for (size_t idx = 1u; idx < candidate.size(); ++idx) {
        if (!(candidate[idx - 1u].key < candidate[idx].key))
            return false;
    }
    out_deltas = std::move(candidate);
    return true;
}

} // namespace Slic3r::GUI
