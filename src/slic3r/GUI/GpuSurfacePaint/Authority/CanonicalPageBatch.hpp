#pragma once
#include "CanonicalStoreValue.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include <algorithm>

namespace Slic3r::GUI {

// Each preparation runs the normal retention and Page verification code on
// private history metadata. The immutable Page payloads are shared. Readers
// (including compatibility projection) continue to see the old value until
// every part has an exact residency and the application accepts one action.
class GpuPaintCanonicalPageBatch {
    using Owner = GpuPaintCanonicalStoreOwner;
    using Status = GpuPaintCanonicalStoreShadowStatus;
    struct Edit {
        std::shared_ptr<Owner> owner;
        std::unique_ptr<Owner> candidate;
        uint64_t epoch;
    };
    std::vector<Edit> m_edits;
    bool m_valid = true;
    static bool use_cold_history(Owner& copy, Owner& source,
        const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold);

    Owner* fork(const std::shared_ptr<Owner>& owner) {
        if (!owner || std::any_of(m_edits.begin(), m_edits.end(),
                [&](const Edit& e) { return e.owner == owner; })) return nullptr;
        auto copy = std::make_unique<Owner>();
        std::lock_guard<std::mutex> lock(owner->m_mutex);
        if (owner->m_page_publication_in_flight || owner->m_page_authority_circuit_broken ||
            !owner->m_current) return nullptr;
        copy->m_current = owner->m_current;
        copy->m_history = owner->m_history;
        copy->m_history_cursor = owner->m_history_cursor;
        copy->m_history_horizon = owner->m_history_horizon;
        copy->m_retained_budget_bytes = owner->m_retained_budget_bytes;
        copy->m_epoch = owner->m_epoch;
        m_edits.push_back({owner, std::move(copy), owner->m_epoch});
        return m_edits.back().candidate.get();
    }

public:
    bool stage(const std::shared_ptr<Owner>& owner,
               const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
               const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold = {}) {
        if (!m_valid) return false;
        m_valid = false;
        auto* copy = fork(owner);
        if (!copy || !receipt || (cold && !use_cold_history(*copy, *owner, cold))) return false;
        const auto& revision = receipt->revision();
        const auto& identity = receipt->page_semantic_identity();
        const auto retention = copy->preflight_page_publication(receipt, revision, identity);
        GpuPaintCanonicalStorePublicationToken token;
        GpuPaintCanonicalStoreShadowReport report;
        m_valid = copy->publish_terminal_page_transaction(receipt, revision, identity,
                   kSurfacePaintDefaultHistoryHorizon, retention, token, report) == Status::Published &&
            token.armed() && report.page_authority_active && !report.authority_circuit_broken &&
            copy->current()->matches(revision, identity) && copy->commit_page_publication(token);
        return m_valid;
    }

    bool navigate(const std::shared_ptr<Owner>& owner, GpuPaintCanonicalStoreHistoryDirection direction,
                  GpuPaintCanonicalPageBaseline& target) {
        if (!m_valid) return false;
        m_valid = false;
        auto* copy = fork(owner);
        if (!copy) return false;
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalStoreShadowReport report;
        m_valid = copy->prepare_page_history_transition(direction, preflight, target, report) == Status::HistoryPrepared &&
            target.valid() && preflight.armed() &&
            copy->commit_history_transition(preflight, report) == Status::HistorySwitched;
        return m_valid;
    }

    // Reserve every owner before TakeSnapshot. App history collection inside
    // that callback reads Page positions, so it must run without owner locks.
    // Only the GUI thread writes owners. Projection/budget updates are blocked
    // by the same reservation used by single Page publication.
    template<class Accept>
    bool commit(Accept accept) {
        if (m_edits.empty() || !m_valid) return false;
        m_valid = false;
        std::sort(m_edits.begin(), m_edits.end(), [](const Edit& a, const Edit& b) {
            return std::less<Owner*>{}(a.owner.get(), b.owner.get());
        });
        std::vector<std::unique_lock<std::mutex>> locks;
        locks.reserve(m_edits.size());
        for (const auto& edit : m_edits) {
            locks.emplace_back(edit.owner->m_mutex);
            if (edit.owner->m_epoch != edit.epoch || edit.owner->m_page_publication_in_flight ||
                edit.owner->m_page_authority_circuit_broken) return false;
        }
        for (auto& edit : m_edits) edit.owner->m_page_publication_in_flight = true;
        for (auto& lock : locks) lock.unlock();
        bool accepted = false;
        try { accepted = accept(); } catch (...) { accepted = false; }
        for (auto& lock : locks) lock.lock();
        for (auto& edit : m_edits) {
            auto& owner = *edit.owner;
            if (accepted) {
                auto& next = *edit.candidate;
                owner.cancel_projection_unlocked();
                owner.m_current.swap(next.m_current);
                owner.m_history.swap(next.m_history);
                owner.m_history_cursor = next.m_history_cursor;
                owner.m_history_horizon = next.m_history_horizon;
                owner.advance_epoch_unlocked();
            }
            owner.m_page_publication_in_flight = false;
        }
        return accepted;
    }
};

} // namespace Slic3r::GUI
