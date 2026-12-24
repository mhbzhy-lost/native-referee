// Phase 2C-1 Task 4: throttled single-flight background catalog refresh. The trigger only validates and arms a
// worker (zero caller blocking); the worker runs the same catalog sync as the foreground entry with
// record_fallback == false, so the foreground (fallback code, reason) pair is never clobbered.
#include "engine_internal.hpp"
#include "mde_internal.hpp"

#include "mde/mde_c_api.h"
#include "mini_json.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>

namespace {

using mini_json::Value;

// One-iteration borrow with the RawEngineRef (engine_c_api.cpp) discipline: looked up under the table lock and
// retained only while the engine is still live, so a destroy() issued from inside a host callback running on
// the refresh thread itself cannot free the engine under the loop. Never held while the worker idles, so an
// idle worker never delays destroy.
class IterationBorrow {
public:
    explicit IterationBorrow(mde_engine* engine) {
        std::lock_guard<std::mutex> lock(mde::g_handle_mu);
        if (mde::g_live_engines.count(engine) != 0) {
            engine_ = engine;
            engine_->retain();
        }
    }
    ~IterationBorrow() {
        if (engine_ != nullptr) {
            engine_->release();
        }
    }
    IterationBorrow(const IterationBorrow&) = delete;
    IterationBorrow& operator=(const IterationBorrow&) = delete;
    bool live() const { return engine_ != nullptr; }

private:
    mde_engine* engine_ = nullptr;
};

std::string verdict_fields(mde_engine* engine, int32_t force) {
    return mde::obs_fields({{"force", Value(force != 0)},
                            {"min_interval_ms", Value(static_cast<int64_t>(engine->catalog_refresh_min_interval_ms))}});
}

}  // namespace

namespace mde {

// Caller holds a live borrow (raw or handle). Every engine lock taken here is a leaf lock and released before
// the observability callback runs.
mde_status_t request_background_refresh(mde_engine* engine, int32_t force) {
    mde_catalog_port_t port{};
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        port = engine->catalog_port;
    }
    if (port.fetch_catalog == nullptr && !mde::pump_catalog_enabled(engine)) {
        engine->emit_obs_event(MDE_OBS_WARN, "catalog.refresh.unavailable",
                               mde::obs_fields({{"reason", Value(std::string("no_catalog_provider"))}}));
        return MDE_ERR_NOT_READY;
    }
    {
        std::lock_guard<std::mutex> lock(engine->fetch_book->mu);
        if (engine->fetch_book->stopped) {
            return MDE_ERR_ENGINE_STOPPED;
        }
    }
    const char* verdict = nullptr;
    {
        std::lock_guard<std::mutex> lock(engine->refresh_mu);
        if (engine->refresh_stop) {
            return MDE_ERR_ENGINE_STOPPED;
        }
        if (engine->refresh_in_flight) {
            verdict = "catalog.refresh.coalesced";
        } else if (force == 0 && engine->catalog_refresh_min_interval_ms > 0 && engine->refresh_succeeded &&
                   mde::Clock::now() - engine->last_refresh_ok_at <
                       std::chrono::milliseconds(engine->catalog_refresh_min_interval_ms)) {
            verdict = "catalog.refresh.throttled";
        } else {
            engine->refresh_in_flight = true;
            engine->refresh_requested = true;
            if (!engine->refresh_started) {
                engine->refresh_thread = std::thread(&mde_engine::refresh_loop, engine);   // under refresh_mu
                engine->refresh_started = true;
            }
            engine->refresh_cv.notify_all();
        }
    }
    if (verdict != nullptr) {
        engine->emit_obs_event(MDE_OBS_INFO, verdict, verdict_fields(engine, force));
    }
    return MDE_OK;
}

}  // namespace mde

void mde_engine::refresh_loop() {
    {
        std::lock_guard<std::mutex> lock(refresh_mu);
        refresh_thread_id = std::this_thread::get_id();
    }
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(refresh_mu);
            refresh_cv.wait(lock, [&] { return refresh_stop || refresh_requested; });
            if (refresh_stop) {
                return;   // destroy is joining (or detached this very thread): nothing of the engine is touched
            }
            refresh_requested = false;
        }
        const IterationBorrow borrow(this);
        if (!borrow.live()) {
            return;
        }
        mde_sync_outcome_t outcome = MDE_SYNC_NO_DELIVERY;
        int32_t fallback_code = 0;
        // record_fallback == false: the foreground diagnostics keep whatever the last foreground sync left.
        const mde_status_t status = ::sync_catalog_impl(this, default_timeout_ms, &outcome, &fallback_code, false);
        bool stopping = false;
        {
            std::lock_guard<std::mutex> lock(refresh_mu);
            if (status == MDE_OK && outcome == MDE_SYNC_OK) {
                last_refresh_ok_at = mde::Clock::now();
                refresh_succeeded = true;
            }
            refresh_in_flight = false;
            stopping = refresh_stop;
        }
        emit_obs_event(MDE_OBS_INFO, "catalog.refresh.done",
                       mde::obs_fields({{"status", Value(static_cast<int64_t>(status))},
                                        {"outcome", Value(static_cast<int64_t>(outcome))},
                                        {"fallback_code", Value(static_cast<int64_t>(fallback_code))}}));
        // Re-check refresh_stop while IterationBorrow still keeps `this` alive: if destroy() ran inside a
        // callback on this thread, ~IterationBorrow may free `this`, so we must not loop back to refresh_mu.
        if (stopping) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(refresh_mu);
            if (refresh_stop) {
                return;
            }
        }
    }
}

void mde_engine::mark_refresh_stopped() {
    {
        std::lock_guard<std::mutex> lock(refresh_mu);
        refresh_stop = true;
    }
    refresh_cv.notify_all();
}

bool mde_engine::on_refresh_thread() const {
    std::lock_guard<std::mutex> lock(refresh_mu);
    return refresh_started && refresh_thread_id == std::this_thread::get_id();
}

// Both destroy paths run it after post_stop() and pump_shutdown(): the fetch book is already stopped, so a
// worker parked on a fetch reply is awake; one wedged inside a host callback is joined when it returns. From
// the refresh thread itself (destroy inside a host callback) the thread is detached and exits on its own.
// refresh_stop_mu only serializes the stop: it is never taken by the worker, so the join below cannot deadlock.
void mde_engine::stop_refresh_worker() {
    std::lock_guard<std::mutex> serial(refresh_stop_mu);   // destroy thread and Actor::shutdown may both arrive here
    {
        std::lock_guard<std::mutex> lock(refresh_mu);
        refresh_stop = true;   // set unconditionally so a concurrent trigger cannot spawn after destroy
        if (!refresh_started) {
            return;
        }
    }
    refresh_cv.notify_all();
    if (refresh_thread.get_id() == std::this_thread::get_id()) {
        refresh_thread.detach();
        return;
    }
    if (refresh_thread.joinable()) {
        refresh_thread.join();
    }
}
