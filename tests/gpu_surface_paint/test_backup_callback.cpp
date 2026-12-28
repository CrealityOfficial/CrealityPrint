// Deterministic real _BBS_Backup_Manager worker regression. The executable
// compiles bbs_3mf.cpp with one test-only barrier; application builds omit it.
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/miniz_extension.hpp"
#include <boost/filesystem.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace Slic3r {
bool backup_dispatch_test_paint_meshes_ready(Model& model);
}

namespace backup_callback_test {
using namespace std::chrono_literals;
void check(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

// Constructed before main, hence outlives the function-local production manager
// and its joined worker. The barrier is independent of the manager's mutex.
struct Control {
    std::mutex mutex;
    std::condition_variable changed;
    bool pause_next = false;
    bool paused = false;
    bool release_work = true;
    bool callback_entered = false;
    bool release_callback = true;
    unsigned completed = 0;
} control;

void checkpoint(unsigned phase)
{
    std::unique_lock lock(control.mutex);
    if (phase == 0 && control.pause_next) {
        control.pause_next = false;
        control.paused = true;
        control.changed.notify_all();
        control.changed.wait(lock, [] { return control.release_work; });
        control.paused = false;
    } else if (phase == 1) {
        ++control.completed;
        control.changed.notify_all();
    }
}

void release_all() noexcept
{
    std::lock_guard lock(control.mutex);
    control.release_work = true;
    control.release_callback = true;
    control.changed.notify_all();
}
struct Reset {
    ~Reset()
    {
        release_all();
        Slic3r::set_backup_callback(nullptr);
        Slic3r::run_backup_ui_tasks();
    }
};

unsigned queue_paused_backup()
{
    unsigned before;
    {
        std::lock_guard lock(control.mutex);
        before = control.completed;
        control.pause_next = true;
        control.release_work = false;
        control.paused = false;
    }
    Slic3r::backup_soon();
    std::unique_lock lock(control.mutex);
    check(control.changed.wait_for(lock, 10s, [] { return control.paused; }),
        "real backup worker did not reach its unlocked work barrier");
    return before;
}

void release_and_finish(unsigned before)
{
    std::unique_lock lock(control.mutex);
    control.release_work = true;
    control.changed.notify_all();
    check(control.changed.wait_for(lock, 10s, [&] { return control.completed > before; }),
        "real backup worker did not complete notification dispatch");
}

struct Receiver {
    std::atomic<unsigned> posted{0};
    std::atomic<unsigned> ui_actions{0};
    std::atomic<unsigned> post_after_close{0};
    std::atomic<bool> alive{true};
    void call(int action)
    {
        if (!alive.load()) ++post_after_close;
        if (action == 0) ++posted;
        else if (action == 1) ++ui_actions;
        else throw std::runtime_error("unexpected production backup callback action");
    }
};

void normal_backup()
{
    auto receiver = std::make_shared<Receiver>();
    Slic3r::set_backup_callback([receiver](int action) { receiver->call(action); });
    release_and_finish(queue_paused_backup());
    check(receiver->posted == 1, "normal backup must still post exactly one UI notification");
    check(receiver->ui_actions == 0, "background worker must not execute UI backup work");
    Slic3r::run_backup_ui_tasks();
    check(receiver->ui_actions == 1, "normal backup notification must still run real UI action1");
    Slic3r::set_backup_callback(nullptr);
    std::cout << "backup_lifetime normal post=1 ui_action=1\n";
}

void deferred_backup_retains_changes()
{
    Slic3r::put_other_changes();
    Slic3r::set_backup_callback([](int) {}); // No acknowledgement while painting.
    release_and_finish(queue_paused_backup());
    Slic3r::run_backup_ui_tasks();
    check(Slic3r::has_other_changes(true) && Slic3r::has_other_changes(false),
        "a deferred backup must not clear either dirty flag");
    Slic3r::set_backup_callback([](int action) {
        if (action == 1) Slic3r::clear_other_changes(true); // Plater::up_to_date(true, true)
    });
    release_and_finish(queue_paused_backup());
    Slic3r::run_backup_ui_tasks();
    check(!Slic3r::has_other_changes(true) && Slic3r::has_other_changes(false),
        "a successful retry may acknowledge only the automatic backup");
    Slic3r::clear_other_changes(false);
    Slic3r::set_backup_callback(nullptr);
}

void painted_backup_requires_current_mesh()
{
    namespace fs = boost::filesystem;
    using namespace Slic3r;
    const auto dir = fs::temp_directory_path() / fs::unique_path("paint-backup-%%%%-%%%%-%%%%");
    check(fs::create_directory(dir), "could not create isolated backup directory");
    Model model;
    auto* object = model.add_object();
    auto* volume = object->add_volume(make_cube(2., 2., 2.));
    object->add_instance();
    model.set_backup_path(dir.string());
    model.set_need_backup();
    const auto file = dir / "3D/Objects" / ("object_" + std::to_string(model.get_object_backup_id(*object)) + ".model");
    auto verify_archive = [&] {
        mz_zip_archive zip{};
        check(open_zip_reader(&zip, file.string()), "cannot open the published mesh archive");
        size_t size = 0;
        std::unique_ptr<void, decltype(&mz_free)> data(mz_zip_reader_extract_to_heap(&zip, 0, &size, 0), &mz_free);
        check(close_zip_reader(&zip) && data && size, "mesh archive failed decompression");
        const std::string xml(static_cast<const char*>(data.get()), size);
        check(xml.find("<triangle ") != std::string::npos, "archive is missing the object mesh");
        auto verify_channel = [&](const char* name, const FacetsAnnotation& facets) {
            const std::string attr = std::string(" ") + name + "=\"";
            const auto value = facets.get_triangle_as_string(0);
            check(value.empty() ? xml.find(attr) == std::string::npos :
                xml.find(attr + value + "\"") != std::string::npos, "stale paint XML in the published archive");
        };
        verify_channel("paint_color", volume->mmu_segmentation_facets);
        verify_channel("paint_supports", volume->supported_facets);
        verify_channel("paint_seam", volume->seam_facets);
        verify_channel("paint_fuzzy_skin", volume->fuzzy_skin_facets);
    };
    auto refresh = [&] {
        unsigned before;
        {
            std::lock_guard lock(control.mutex);
            before = control.completed;
        }
        check(!backup_dispatch_test_paint_meshes_ready(model), "metadata admitted with a stale painting mesh");
        backup_soon(); // Marker behind the real AddObject job.
        std::unique_lock lock(control.mutex);
        check(control.changed.wait_for(lock, 15s, [&] { return control.completed >= before + 2; }),
            "missing background mesh refresh");
        lock.unlock();
        run_backup_ui_tasks();
    };
    check(backup_dispatch_test_paint_meshes_ready(model), "unpainted project should use the existing backup path");
    TriangleSelector selector(volume->mesh());
    selector.set_facet(0, EnforcerBlockerType(1));
    volume->mmu_segmentation_facets.set_serialized(selector.serialize());
    refresh(); // No 3D/Objects yet, so the worker cannot publish.
    check(!fs::exists(file), "expected the mesh write to fail");
    fs::create_directories(file.parent_path());
    refresh();
    check(fs::file_size(file) > 0 && backup_dispatch_test_paint_meshes_ready(model),
        "an exact retry should allow metadata backup");
    verify_archive();
    volume->supported_facets.set_serialized(selector.serialize());
    volume->seam_facets.set_serialized(selector.serialize());
    volume->fuzzy_skin_facets.set_serialized(selector.serialize());
    refresh();
    check(backup_dispatch_test_paint_meshes_ready(model), "second paint channel was not acknowledged");
    verify_archive();
    volume->mmu_segmentation_facets.reset();
    volume->supported_facets.reset();
    volume->seam_facets.reset();
    volume->fuzzy_skin_facets.reset();
    refresh();
    check(backup_dispatch_test_paint_meshes_ready(model), "clearing all paint was not acknowledged");
    verify_archive();
    model.set_backup_path("detach");
    fs::remove_all(dir);
    clear_other_changes(true);
    std::cout << "backup_paint deferred=1 failed_write=1 retry=1 repainted=1 cleared=1\n";
}

void unregister_during_unlocked_work()
{
    auto receiver = std::make_shared<Receiver>();
    Slic3r::set_backup_callback([receiver](int action) { receiver->call(action); });
    const auto before = queue_paused_backup();
    // This is the same production setter used by MainFrame::shutdown. It must
    // return without waiting for the long unlocked work, and retire its target.
    Slic3r::set_backup_callback(nullptr);
    receiver->alive = false;
    release_and_finish(before);
    Slic3r::run_backup_ui_tasks();
    std::cout << "backup_lifetime unregister post=" << receiver->posted
              << " after_close=" << receiver->post_after_close << '\n';
    check(receiver->post_after_close == 0 && receiver->posted == 0 && receiver->ui_actions == 0,
        "backup callback captured before background work survived completed unregistration");
}

void replace_during_unlocked_work()
{
    auto old_receiver = std::make_shared<Receiver>();
    auto current_receiver = std::make_shared<Receiver>();
    Slic3r::set_backup_callback([old_receiver](int action) { old_receiver->call(action); });
    const auto before = queue_paused_backup();
    Slic3r::set_backup_callback([current_receiver](int action) { current_receiver->call(action); });
    old_receiver->alive = false;
    release_and_finish(before);
    check(old_receiver->posted == 0 && old_receiver->post_after_close == 0,
        "backup notification used the retired frame after callback replacement");
    check(current_receiver->posted == 1, "replacement frame did not receive the pending backup notification");
    Slic3r::run_backup_ui_tasks();
    check(current_receiver->ui_actions == 1, "replacement callback lost the real pending UI backup task");
    Slic3r::set_backup_callback(nullptr);
    std::cout << "backup_lifetime replace old=0 current=1 ui_action=1\n";
}

void unregister_after_dispatch_started()
{
    std::atomic<bool> callback_finished{false};
    std::atomic<bool> setter_started{false};
    std::atomic<bool> setter_observed_finished{false};
    Reset reset;
    {
        std::lock_guard lock(control.mutex);
        control.callback_entered = false;
        control.release_callback = false;
    }
    Slic3r::set_backup_callback([&](int action) {
        if (action != 0) return;
        std::unique_lock lock(control.mutex);
        control.callback_entered = true;
        control.changed.notify_all();
        control.changed.wait(lock, [] { return control.release_callback; });
        callback_finished = true;
    });
    const auto before = queue_paused_backup();
    {
        std::unique_lock lock(control.mutex);
        control.release_work = true;
        control.changed.notify_all();
        check(control.changed.wait_for(lock, 10s, [] { return control.callback_entered; }),
            "real backup worker did not enter its notification callback");
    }
    std::thread unregister([&] {
        {
            std::lock_guard lock(control.mutex);
            setter_started = true;
            control.changed.notify_all();
        }
        Slic3r::set_backup_callback(nullptr);
        setter_observed_finished = callback_finished.load();
    });
    // No scheduling delay is asserted. The final happens-before check proves
    // completed unregistration cannot leave an already-executing notification.
    {
        std::unique_lock lock(control.mutex);
        control.changed.wait(lock, [&] { return setter_started.load(); });
        control.release_callback = true;
        control.changed.notify_all();
    }
    unregister.join();
    release_and_finish(before);
    Slic3r::run_backup_ui_tasks();
    check(setter_observed_finished, "unregistration returned before the current backup callback completed");
    std::cout << "backup_lifetime in_flight unregister_after_callback=1\n";
}

void run()
{
    Reset reset;
    Slic3r::set_backup_interval(0);
    Slic3r::set_backup_callback(nullptr);
    Slic3r::run_backup_ui_tasks();
    normal_backup();
    deferred_backup_retains_changes();
    unregister_during_unlocked_work();
    replace_during_unlocked_work();
    unregister_after_dispatch_started();
    painted_backup_requires_current_mesh();
}
} // namespace backup_callback_test

namespace Slic3r {
void backup_dispatch_test_checkpoint(unsigned phase)
{
    backup_callback_test::checkpoint(phase);
}
} // namespace Slic3r

void test_backup_callback_lifetime()
{
    backup_callback_test::run();
}
