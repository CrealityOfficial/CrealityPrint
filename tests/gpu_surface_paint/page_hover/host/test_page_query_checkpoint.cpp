#include "slic3r/GUI/GpuSurfacePaint/Fill/PageQueryCheckpoint.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuSparsePageSource.hpp"

#include <atomic>
#include <iostream>
#include <stdexcept>

namespace page = Slic3r::GUI::PageFill::cpu_sparse;

static_assert(std::is_constructible_v<page::PageSource,
    Slic3r::GUI::GpuPaintCanonicalStoreOwner&, const Slic3r::SurfacePaintFacetTopology&>);
static_assert(std::is_constructible_v<page::PageSource,
    Slic3r::GUI::GpuPaintCanonicalStoreOwner&, const Slic3r::SurfacePaintFacetTopology&,
    page::PageSource::Progress, void*, page::PageSource::Costs*, uint32_t, uint32_t, bool, uint32_t, bool,
    page::QueryDeadline::Clock::time_point>);

namespace {
void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

template<class Action>
void rejects(Action&& action, const char* message)
{
    bool rejected = false;
    try { action(); } catch (const std::runtime_error&) { rejected = true; }
    require(rejected, message);
}

void geometry_batch()
{
    page::GeometryCheckpoint checkpoint;
    uint32_t cancellations = 0, validations = 0;
    const auto cancel = [&] { ++cancellations; };
    const auto validate = [&] { ++validations; };
    for (uint32_t i = 1; i <= 255u; ++i) {
        checkpoint.step(cancel, validate);
        require(cancellations == i && validations == 0u,
            "geometry-only steps still perform the expensive Page guard before the 256-step boundary");
    }
    checkpoint.step(cancel, validate);
    require(cancellations == 256u && validations == 1u,
        "geometry skipped the required first 256-step Page guard");
    for (uint32_t i = 0; i < 256u; ++i) checkpoint.step(cancel, validate);
    require(cancellations == 512u && validations == 2u,
        "geometry did not preserve the Page guard on subsequent batches");
}

void immediate_cancel()
{
    page::GeometryCheckpoint checkpoint;
    std::atomic<bool> cancelled{false};
    uint32_t validations = 0;
    const auto cancel = [&] {
        if (cancelled.load(std::memory_order_relaxed)) throw std::runtime_error("cancelled");
    };
    const auto validate = [&] { ++validations; };
    for (uint32_t i = 0; i < 255u; ++i) checkpoint.step(cancel, validate);
    cancelled.store(true, std::memory_order_relaxed);
    rejects([&] { checkpoint.step(cancel, validate); }, "geometry delayed cancellation until a Page read");
    require(validations == 0u, "cancelled geometry performed source work");
    cancelled.store(false, std::memory_order_relaxed);
    checkpoint.step(cancel, validate);
    require(validations == 1u, "cancellation consumed the pending validation boundary");
}

void validation_failures()
{
    // Both guards are supplied by PageSource::check in production. A failure
    // must neither publish progress nor consume the pending validation point.
    for (bool low_memory : {false, true}) {
        page::GeometryCheckpoint checkpoint;
        bool reject = false;
        uint32_t validations = 0;
        const auto validate = [&] {
            ++validations;
            if (reject) throw std::runtime_error(low_memory ? "low memory" : "stale source");
        };
        for (uint32_t i = 0; i < 255u; ++i) checkpoint.step([] {}, validate);
        reject = true;
        rejects([&] { checkpoint.step([] {}, validate); }, "geometry bypassed a stale/low-memory guard");
        rejects([&] { checkpoint.step([] {}, validate); }, "failed geometry consumed its validation boundary");
        require(validations == 2u, "failed geometry retried work without a Page guard");
        reject = false;
        checkpoint.step([] {}, validate);
        require(validations == 3u, "recovered guard did not validate the source");
        for (uint32_t i = 0; i < 255u; ++i) checkpoint.step([] {}, validate);
        require(validations == 3u, "successful validation did not start a new bounded batch");
        checkpoint.step([] {}, validate);
        require(validations == 4u, "recovered guard lost its next validation boundary");
    }
}

void absolute_deadlines()
{
    using Clock = page::QueryDeadline::Clock;
    using namespace std::chrono;
    const Clock::time_point started{seconds(100)};
    const page::QueryDeadline standard(started);
    require(!standard.expired(started + seconds(30) - nanoseconds(1)) &&
        standard.expired(started + seconds(30)), "default Page deadline changed from 30 seconds");
    const page::QueryDeadline original_request(started, started + seconds(3));
    require(!original_request.expired(started + seconds(3) - nanoseconds(1)) &&
        original_request.expired(started + seconds(3)), "Page source extended the caller's absolute deadline");
    const page::QueryDeadline already_expired(started, started - seconds(1));
    require(already_expired.expired(started), "Page source admitted an expired request");
    const page::QueryDeadline longer_request(started, started + seconds(90));
    require(longer_request.expired(started + seconds(30)), "caller extended the built-in 30 second cap");
}

void geometry_deadline()
{
    using Clock = page::QueryDeadline::Clock;
    const Clock::time_point started{std::chrono::seconds(100)};
    const auto expires = started + std::chrono::seconds(1);
    const page::QueryDeadline deadline(started, expires);
    auto now = started;
    page::GeometryCheckpoint checkpoint;
    const auto validate = [&] { require(!deadline.expired(now), "request deadline"); };
    for (uint32_t i = 0; i < 255u; ++i) checkpoint.step([] {}, validate);
    now = expires;
    rejects([&] { checkpoint.step([] {}, validate); }, "geometry batch ignored the original query deadline");
    rejects([&] { checkpoint.step([] {}, validate); }, "expired geometry resumed without validation");
}
}

int main()
{
    uint32_t failures = 0;
    const auto run = [&](const char* name, auto action) {
        try { action(); }
        catch (const std::exception& error) {
            ++failures;
            std::cerr << "FAIL: " << name << ": " << error.what() << '\n';
        }
    };
    run("geometry batch", geometry_batch);
    run("immediate cancellation", immediate_cancel);
    run("failed validation", validation_failures);
    run("absolute deadline", absolute_deadlines);
    run("geometry deadline", geometry_deadline);
    if (failures == 0u) std::cout << "Page query geometry guards and absolute deadlines passed\n";
    return failures == 0u ? 0 : 1;
}
