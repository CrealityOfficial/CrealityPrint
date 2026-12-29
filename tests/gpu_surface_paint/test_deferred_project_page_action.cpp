#include "slic3r/GUI/GpuSurfacePaint/Integration/DeferredProjectPageAction.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PainterDeferredAction.hpp"

#include <iostream>
#include <stdexcept>
#include <vector>

using Slic3r::GUI::GpuPaintDeferredProjectPageAction;
using Slic3r::GUI::GpuPaintDeferredPainterAction;
using Slic3r::GUI::GpuPaintDeferredPainterActionCallbacks;
using Slic3r::GUI::gpu_paint_complete_deferred_painter_action;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

int main()
{
    try {
        {
            unsigned saves = 0u, cancelled = 0u, exits = 0u, unlocks = 0u;
            auto action = GpuPaintDeferredPainterAction::save_project(
                [&] { ++saves; }, [&] { ++cancelled; });
            const auto posted = action;
            GpuPaintDeferredPainterActionCallbacks callbacks;
            callbacks.scope_valid = [] { return true; };
            callbacks.before_exit = [&] { ++exits; };
            callbacks.after_internal_reset = [&] { ++unlocks; };
            require(gpu_paint_complete_deferred_painter_action(action, callbacks),
                "Save must resume after local Page publication");
            posted.cancel();
            require(!gpu_paint_complete_deferred_painter_action(posted, callbacks) &&
                saves == 1u && cancelled == 0u && exits == 0u && unlocks == 1u,
                "Save must release its conversion UI once and never hand off to Scene");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            {
                auto action = GpuPaintDeferredPainterAction::exit_painter(
                    [&] { ++success; }, [&] { ++cancelled; });
                {
                    const auto admission_argument = action;
                    // Off/idle painter declines without retaining its argument.
                }
                require(cancelled == 0u, "admission must retain the cancellation decision until its result");
                action.discard_unaccepted();
                action();
                action.cancel();
                require(!action, "unaccepted painter action remained executable");
            }
            require(success == 0u && cancelled == 0u,
                "declined painter deferral must not cancel the export waiting on project publication");
            GpuPaintDeferredProjectPageAction page([&] { ++success; }, [&] { ++cancelled; });
            page.run_success();
            require(success == 1u && cancelled == 0u, "project publication did not retain the consumer action");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            auto action = GpuPaintDeferredPainterAction::exit_painter(
                [&] { ++success; }, [&] { ++cancelled; });
            const auto posted = action;
            action.cancel();
            posted();
            posted.cancel();
            require(success == 0u && cancelled == 1u && !action,
                "cleared painter action must cancel once and prevent posted completion");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            {
                auto action = GpuPaintDeferredPainterAction::exit_painter(
                    [&] { ++success; }, [&] { ++cancelled; });
                const auto posted = action;
                action = {};
                require(cancelled == 0u, "live posted copy still owns the accepted exit");
            }
            require(success == 0u && cancelled == 1u,
                "discarded callback must cancel when its last copy is released");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            bool valid = true;
            auto action = GpuPaintDeferredPainterAction::exit_painter(
                [&] { ++success; }, [&] { ++cancelled; });
            GpuPaintDeferredPainterActionCallbacks callbacks;
            callbacks.scope_valid = [&] { return valid; };
            callbacks.before_exit = [&] { valid = false; };
            require(!gpu_paint_complete_deferred_painter_action(action, callbacks) &&
                success == 0u && cancelled == 1u && !action,
                "scope mutation during scene handoff must cancel the claimed exit");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            GpuPaintDeferredProjectPageAction action([&] { ++success; }, [&] { ++cancelled; });
            const auto posted = action;
            action.run_cancel();
            posted.run_success();
            posted.run_cancel();
            require(success == 0u && cancelled == 1u && !action,
                "terminal failure must cancel once and prevent a posted success callback");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            GpuPaintDeferredProjectPageAction action([&] { ++success; }, [&] { ++cancelled; });
            const auto invalidation = action;
            action.run_success();
            invalidation.run_cancel();
            invalidation.run_success();
            require(success == 1u && cancelled == 0u,
                "a published action must not be cancelled or executed twice");
        }
        {
            std::vector<unsigned> order;
            std::vector<GpuPaintDeferredProjectPageAction> pending;
            pending.emplace_back([&] { order.push_back(1u); }, [&] { order.push_back(4u); });
            pending.emplace_back([&] { order.push_back(2u); }, [&] { order.push_back(5u); });
            const auto posted = pending;
            for (const auto& action : posted) action.run_success();
            for (const auto& action : pending) action.run_cancel();
            require(order == std::vector<unsigned>({1u, 2u}),
                "success batch must preserve FIFO without later cancellation");
        }
        {
            unsigned success = 0u, cancelled = 0u;
            std::vector<GpuPaintDeferredProjectPageAction> pending;
            pending.emplace_back([&] { ++success; }, [&] { ++cancelled; });
            pending.emplace_back([&] { ++success; }, [&] { ++cancelled; });
            const auto posted = pending;
            for (const auto& action : pending) action.run_cancel();
            pending.clear();
            for (const auto& action : posted) action.run_success();
            require(success == 0u && cancelled == 2u,
                "project invalidation must cancel every pending action after dispatch copies exist");
        }
        {
            unsigned cancelled = 0u;
            GpuPaintDeferredProjectPageAction action({}, [&] {
                ++cancelled;
                throw std::runtime_error("cancel error");
            });
            const auto posted = action;
            action.run_cancel();
            posted.run_cancel();
            require(cancelled == 1u,
                "a throwing cancellation callback must remain claimed and must not escape");
        }
        {
            GpuPaintDeferredProjectPageAction empty;
            empty.run_success();
            empty.run_cancel();
            require(!empty, "empty actions must be harmless");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "Deferred project Page action tests passed\n";
    return 0;
}
