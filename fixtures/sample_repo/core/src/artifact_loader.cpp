// Phase 2C-1 lazy artifact loader: a bounded worker pool + a deadline watchdog owned by mde_engine. The Actor
// never blocks in load_artifact / disk reads any more: it submits a single-flight job keyed by
// (actor_applied_epoch, generation, module_key) and resumes the waiting calls from the mailbox completion.
// Workers and the watchdog borrow the engine (never retain() it) and stay valid until stop_and_join() returns.
#include "engine_internal.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mde {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kMaxRetries = 5;

bool read_file_bytes(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (in.bad()) {
        return false;
    }
    out = buffer.str();
    return true;
}

// Fail-closed MD5 rule: verified whenever a digest is declared and (engine option OR explicit delivery mode).
mde_status_t verify_bytes(const ArtifactRequest& request, const std::string& script) {
    if (request.verify_md5 && !request.md5.empty() && md5_hex(script) != request.md5) {
        return MDE_ERR_MALFORMED_JSON;
    }
    return MDE_OK;
}

bool transient_timeout(mde_status_t status) {
    return status == MDE_ERR_TIMEOUT;
}

}  // namespace

std::string ArtifactRequest::key() const {
    return std::to_string(epoch) + ":" + std::to_string(generation) + ":" + module_key;
}

// Remote path shared by the loader workers: the Core Duplex Pump when enabled, else the catalog port's
// synchronous load_artifact. Any thread except the Actor (the Actor would deadlock on the pump reply).
mde_status_t load_remote_artifact(mde_engine* engine, const std::string& url, const std::string& md5,
                                  std::string* script, std::string* error) {
    if (pump_catalog_enabled(engine)) {
        return pump_load_artifact(engine, url, md5, script, error);
    }
    mde_catalog_port_t port;
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        port = engine->catalog_port;
    }
    if (port.load_artifact == nullptr) {
        *error = "catalog port has no load_artifact";
        return MDE_ERR_NOT_READY;
    }
    mde_buffer_t loaded{};
    mde_status_t status = MDE_ERR_INTERNAL;
    try {
        status = port.load_artifact(port.ctx, url.c_str(), md5.c_str(), &loaded);
    } catch (...) {
        status = MDE_ERR_INTERNAL;
    }
    if (loaded.data != nullptr) {
        if (status == MDE_OK) {
            script->assign(loaded.data, loaded.len);
        }
        mde_buffer_free(&loaded);
    }
    if (status != MDE_OK) {
        *error = status_message(status);
        return status;
    }
    if (script->empty()) {
        *error = "load_artifact delivered an empty script";
        return MDE_ERR_NOT_READY;
    }
    error->clear();
    return MDE_OK;
}

struct ArtifactLoader::Job {
    ArtifactRequest request;
    std::chrono::steady_clock::time_point deadline;
};

ArtifactLoader::ArtifactLoader(mde_engine* engine, uint32_t workers, uint32_t timeout_ms, uint32_t retries, Deliver deliver)
    : engine_(engine), timeout_ms_(timeout_ms != 0 ? timeout_ms : 5000), retries_(std::min(retries, kMaxRetries)),
      deliver_(std::move(deliver)) {
    const size_t count = static_cast<size_t>(std::min(std::max(workers, 1u), 16u));
    for (size_t i = 0; i < count; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }
    watchdog_ = std::thread([this] { watchdog_loop(); });
}

ArtifactLoader::~ArtifactLoader() {
    stop_and_join();
}

uint64_t ArtifactLoader::submit(const ArtifactRequest& request) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = request.key();
    const auto existing = active_keys_.find(key);
    if (existing != active_keys_.end()) {
        return existing->second;   // single-flight: the caller joins the in-flight download
    }
    const uint64_t seq = next_seq_++;
    Job& job = jobs_[seq];
    job.request = request;
    job.deadline = Clock::now() + std::chrono::milliseconds(timeout_ms_);
    active_keys_[key] = seq;
    queue_.push_back(seq);
    cv_.notify_one();
    watchdog_cv_.notify_one();
    return seq;
}

size_t ArtifactLoader::in_flight() const {
    std::lock_guard<std::mutex> lock(mu_);
    return jobs_.size();
}

// Copies the job without removing it (the watchdog must still be able to time it out); false when the
// watchdog already settled that seq.
bool ArtifactLoader::take_job(uint64_t seq, Job* out) {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = jobs_.find(seq);
    if (it == jobs_.end()) {
        return false;
    }
    *out = it->second;
    return true;
}

void ArtifactLoader::worker_loop() {
    const std::thread::id self_id = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(mu_);
        worker_ids_.push_back(self_id);
    }
    struct IdGuard {
        ArtifactLoader* self;
        std::thread::id id;
        ~IdGuard() {
            std::lock_guard<std::mutex> lock(self->mu_);
            auto& ids = self->worker_ids_;
            ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
        }
    } id_guard{this, self_id};
    for (;;) {
        uint64_t seq = 0;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
            if (stopped_ && queue_.empty()) {
                return;
            }
            seq = queue_.front();
            queue_.pop_front();
        }
        Job job;
        if (!take_job(seq, &job)) {
            continue;
        }
        const Clock::time_point started = Clock::now();
        auto result = std::make_shared<ArtifactResult>();
        result->seq = seq;
        result->request = job.request;
        std::string script;
        for (;;) {
            ++result->attempts;
            result->status = fetch_once(job.request, &script, &result->reason);
            if (result->status != MDE_OK) {
                script.clear();
            }
            if (result->status == MDE_OK || !transient_timeout(result->status) ||
                static_cast<uint32_t>(result->attempts) > retries_) {
                break;   // only transient timeouts consume the per-sequence retry budget
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));   // bounded back-off between attempts
        }
        result->script = script;
        result->load_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        {   // settle only when the watchdog has not timed the sequence out meanwhile
            std::lock_guard<std::mutex> lock(mu_);
            if (jobs_.erase(seq) == 0) {
                continue;   // late real completion: dropped, the Actor already received the timeout
            }
            active_keys_.erase(job.request.key());
        }
        watchdog_cv_.notify_one();
        deliver_(result);   // no loader lock held: the delivery only posts to the Actor mailbox
    }
}

// Per-artifact timeout watchdog: one condvar wait_until over the earliest active deadline. Expiry settles the
// whole sequence with MDE_ERR_TIMEOUT (a worker wedged inside a host callback cannot retry by itself).
// Per-artifact timeout watchdog: one condvar wait_until over the earliest active deadline. Expiry settles the
// whole sequence with MDE_ERR_TIMEOUT (a worker wedged inside a host callback cannot retry by itself); the
// worker's late real completion finds the job gone and is dropped.
void ArtifactLoader::watchdog_loop() {
    std::unique_lock<std::mutex> lock(mu_);
    using TimePoint = std::chrono::steady_clock::time_point;
    for (;;) {
        if (stopped_) {
            return;
        }
        TimePoint earliest = TimePoint::max();
        for (const auto& entry : jobs_) {
            earliest = std::min(earliest, entry.second.deadline);
        }
        if (earliest == TimePoint::max()) {
            watchdog_cv_.wait(lock, [&] { return stopped_ || !jobs_.empty(); });
            continue;
        }
        watchdog_cv_.wait_until(lock, earliest);
        if (stopped_) {
            return;
        }
        const TimePoint now = Clock::now();
        if (now < earliest) {
            continue;   // spurious or re-armed by a new job: recompute
        }
        std::vector<std::shared_ptr<ArtifactResult>> expired;
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            if (it->second.deadline > now) {
                ++it;
                continue;
            }
            auto result = std::make_shared<ArtifactResult>();
            result->seq = it->first;
            result->request = it->second.request;
            result->status = MDE_ERR_TIMEOUT;
            result->reason = "artifact_download_timeout";
            result->timed_out = true;
            result->load_ms = static_cast<double>(timeout_ms_);
            active_keys_.erase(it->second.request.key());
            it = jobs_.erase(it);
            expired.push_back(std::move(result));
        }
        lock.unlock();
        for (const auto& result : expired) {
            deliver_(result);   // no loader lock held
        }
        lock.lock();
    }
}

// One attempt: local disk copy first, then (only when need_download allows it) the remote source.
mde_status_t ArtifactLoader::fetch_once(const ArtifactRequest& request, std::string* script, std::string* reason) {
    const bool remote_allowed = request.need_download && !request.url.empty();
    if (!request.local_path.empty()) {
        std::string bytes;
        if (read_file_bytes(request.local_path, bytes)) {
            if (verify_bytes(request, bytes) == MDE_OK) {
                *script = bytes;
                reason->clear();
                return MDE_OK;
            }
            if (!remote_allowed) {
                *reason = "artifact_md5_mismatch";
                return MDE_ERR_MALFORMED_JSON;
            }
            engine_->emit_obs_event(MDE_OBS_WARN, "artifact.local_miss",
                                    mde::obs_fields({{"module_key", mini_json::Value(request.module_key)},
                                                     {"reason", mini_json::Value(std::string("local_md5_mismatch"))}}));
        } else if (!remote_allowed) {
            *reason = "artifact_local_unreadable";
            return MDE_ERR_NOT_READY;
        } else {
            engine_->emit_obs_event(MDE_OBS_WARN, "artifact.local_miss",
                                    mde::obs_fields({{"module_key", mini_json::Value(request.module_key)},
                                                     {"reason", mini_json::Value(std::string("local_unreadable"))}}));
        }
    }
    if (!remote_allowed && !request.local_path.empty()) {
        *reason = "artifact_local_incomplete";
        return MDE_ERR_NOT_READY;
    }
    if (request.url.empty()) {
        *reason = "artifact_unavailable";
        return MDE_ERR_NOT_READY;
    }
    std::string error;
    const mde_status_t status = load_remote_artifact(engine_, request.url, request.md5, script, &error);
    if (status != MDE_OK) {
        script->clear();
        *reason = status == MDE_ERR_TIMEOUT ? "artifact_download_timeout" : "artifact_download_failed:" + error;
        return status;
    }
    if (script->empty()) {
        *reason = "artifact_empty_script";
        return MDE_ERR_NOT_READY;
    }
    if (verify_bytes(request, *script) != MDE_OK) {
        script->clear();
        *reason = "artifact_md5_mismatch";
        return MDE_ERR_MALFORMED_JSON;
    }
    reason->clear();
    return MDE_OK;
}

void ArtifactLoader::mark_stopped() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopped_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    watchdog_cv_.notify_all();
}

bool ArtifactLoader::on_worker_thread() const {
    const std::thread::id self = std::this_thread::get_id();
    std::lock_guard<std::mutex> lock(mu_);
    return std::find(worker_ids_.begin(), worker_ids_.end(), self) != worker_ids_.end();
}

// Idempotent and safe to race: the destroy path and the Actor's own shutdown() may both call it, so the joins
// are serialized by join_mu_ (a thread that is joinable under that lock is joined exactly once).
void ArtifactLoader::stop_and_join() {
    mark_stopped();
    std::lock_guard<std::mutex> join_lock(join_mu_);
    if (watchdog_.joinable()) {
        if (watchdog_.get_id() == std::this_thread::get_id()) {
            watchdog_.detach();
        } else {
            watchdog_.join();
        }
    }
    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            if (worker.get_id() == std::this_thread::get_id()) {
                worker.detach();
            } else {
                worker.join();
            }
        }
    }
}

}  // namespace mde
