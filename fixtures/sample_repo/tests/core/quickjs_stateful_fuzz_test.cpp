// 8-seed deterministic stateful fuzz for the Phase 2B QuickJS runtime state machine.
//
// Every seed replays a different (but fully reproducible) interleaving of concurrent invoke_async / invoke_sync /
// cancel_call / eval_script / apply_catalog (ability md5 change -> evict_module + JS_RunGC, base change ->
// context reload that cancels in-flight calls) / sync_catalog against a host that holds every reverse asyncCall so
// the answerer thread decides when intermediate (1..98), terminal (99), dropped (0) and late replies land. Each
// seed then pins a reverse callback and destroys the engine while only sync_catalog (the destroy-safe API) races
// it. The per-call ledger asserts the three invariants the runtime owes the engine: zero false cancels (every
// CANCELLED terminal is explained by a cancel_call or a context reload that was in flight), zero stale
// resurrections (exactly one terminal per call, no named event and no JS callback after it, late replies are
// dropped) and zero live buffers / pinned callbacks. The RNG is a fixed xorshift per seed and every wait is
// bounded, so the file stays well under 1.5s under ASan.
#include "mde_check.h"
#include "mini_json.hpp"

#include "../shims/phase2a_replay.hpp"
#include "../shims/phase2b_replay.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

using mde_replay::int_or_zero;
using mde_replay::str_or_empty;
using mde_replay::ThreadSafeHost;
using mini_json::Value;

constexpr int kWorkers = 3;
constexpr int kOpsPerWorker = 16;
constexpr int kSeedCount = 8;
constexpr uint32_t kEngineDefaultTimeoutMs = 3000;  // async calls must never hit the engine's own timeout
constexpr uint32_t kSyncCallTimeoutMs = 5;          // sync calls race the actor on purpose
constexpr uint32_t kLongCallTimeoutMs = 500;
constexpr int kQuiesceTimeoutMs = 1000;
const char* const kApis[5] = {"run", "tick", "rasync", "mixed", "probe"};
const char* const kSyncApis[3] = {"run", "tick", "probe"};
const char* const kEvalGood =
    "globalThis.__mdeProbe = (globalThis.__mdeProbe || 0) + 1; (function () { var a = []; for (var i = 0; i < 1500; i++) "
    "a.push({i: i, s: 'x' + i}); return a.length; })();";
const char* const kEvalBad = "throw new Error('fuzz eval');";

// Re-evaluable ability module (evict_module may load it again): `st` lives on globalThis so it survives
// evictions + JS_RunGC (a context reload resets it), and every reverse callback remembers whether its call
// already settled so a callback running after the terminal event is counted, not hidden.
const char* const kAbilityScript = R"JS((function () {
  var st = globalThis.__stats = globalThis.__stats || {callbacks: 0, releases: 0, afterTerminal: 0, progress: 0};
  globalThis.__mdeModules["alpha"] = {
    run: function (params, events) {
      return {ok: true, n: (params.n | 0)};
    },
    tick: async function (params, events) {
      events.emit("step", 1);
      await Promise.resolve();
      events.emit("step", 2);
      await Promise.resolve();
      return {tick: true, n: (params.n | 0)};
    },
    rasync: function (params, events) {
      var closed = false;
      events.defer();
      __mdeHost.asyncCall("net", "read", {id: params.id}, function (reply) {
        st.callbacks++;
        if (closed) { st.afterTerminal++; return; }
        if (reply.status_code === 8) { st.releases++; closed = true; return; }
        if (reply.status_code === 99) { closed = true; events.result({id: params.id, status: 99}); return; }
        st.progress++;
        events.emit("progress", reply.status_code);
      });
      return {ignored: true};
    },
    mixed: function (params, events) {
      var closed = false;
      var first = __mdeHost.syncCall("store", "get", {k: params.k});
      events.emit("synced", first.ok === true);
      events.defer();
      __mdeHost.asyncCall("net", "read", {k: params.k}, function (reply) {
        if (closed) { st.afterTerminal++; return; }
        if (reply.status_code === 8) { closed = true; return; }
        if (reply.status_code === 99) {
          closed = true;
          var inner = __mdeHost.syncCall("store", "get", {k: "after"});
          events.result({first: first, inner: inner});
          return;
        }
        events.emit("progress", reply.status_code);
      });
      return {ignored: true};
    },
    probe: function (params, events) {
      return {stats: st, host: typeof __mdeHost};
    }
  };
})())JS";

void sleep_1ms() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }

// 固定种子的 xorshift64：每个线程的操作序列只由 seed 决定，与线程时序无关。
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint32_t pick(uint32_t n) { return static_cast<uint32_t>(next() % n); }
};

// mde_check.h 的计数器不是线程安全的：工作线程只记录到这里，join 之后由主线程折算成 MDE_CHECK。
struct ThreadChecks {
    std::atomic<int> run{0};
    std::atomic<int> failures{0};
    std::mutex mu;
    std::vector<std::string> messages;

    void fail(const char* file, int line, const std::string& expr) {
        ++failures;
        std::lock_guard<std::mutex> lock(mu);
        if (messages.size() < 8) {
            messages.push_back(std::string(file) + ":" + std::to_string(line) + ": " + expr);
        }
    }
};

#define TCHECK(ctx, expr)                                                                                                 \
    do {                                                                                                                  \
        ++(ctx).checks.run;                                                                                               \
        if (!(expr)) {                                                                                                    \
            (ctx).checks.fail(__FILE__, __LINE__, #expr);                                                                 \
        }                                                                                                                 \
    } while (0)

struct CallRec {
    int terminals = 0;
    int named_after_terminal = 0;
    int last_status = -1;  // 0 for RESULT, the emit status for ERROR
    bool issued_async = false;
    bool cancel_ok = false;
    uint64_t reload_at_issue = 0;
    uint64_t reload_at_terminal = 0;
    bool issued_in_reload_window = false;
    bool destroy_phase = false;  // issued while the engine was being destroyed: ENGINE_STOPPED is the expected terminal
};

struct Context {
    int seed = 0;
    mde_js_runtime_port_t vm{};
    ThreadSafeHost host;
    mde_engine_t* engine = nullptr;
    std::string catalogs[3];  // A: base 1.0.0 + ability md5 A, B: same base + ability md5 B (evict + GC), C: base 2.0.0 (reload)
    ThreadChecks checks;
    std::atomic<uint64_t> reload_started{0};
    std::atomic<uint64_t> reload_finished{0};
    std::atomic<uint64_t> next_id{0};
    std::atomic<int> async_issued{0};
    std::atomic<int> sync_issued{0};
    std::atomic<int> cancels_ok{0};
    std::atomic<int> quiesce_cancels{0};
    std::atomic<int> reloads{0};

    std::mutex apply_mu;  // serializes catalog applies so `current_base` tracks real reloads
    int current_base = 0;
    std::mutex mu;  // guards recs, issued, reverse_issued
    std::map<std::string, CallRec> recs;
    std::vector<std::string> issued;
    std::vector<std::string> reverse_issued;

    std::string new_id() { return "s" + std::to_string(seed) + "-" + std::to_string(next_id.fetch_add(1)); }

    static void emit(const char* call_id, mde_event_kind_t kind, const char*, const char*, size_t, mde_status_t status,
                     void* user) {
        static_cast<Context*>(user)->on_event(call_id != nullptr ? call_id : "", kind, status);
    }

    void on_event(const std::string& call_id, mde_event_kind_t kind, mde_status_t status) {
        std::lock_guard<std::mutex> lock(mu);
        CallRec& rec = recs[call_id];
        if (kind == MDE_EVENT_NAMED) {
            if (rec.terminals > 0) {
                rec.named_after_terminal++;
            }
            return;
        }
        record_terminal_locked(rec, kind == MDE_EVENT_RESULT ? 0 : static_cast<int>(status));
    }

    void record_terminal_locked(CallRec& rec, int status) {
        rec.terminals++;
        rec.last_status = status;
        rec.reload_at_terminal = reload_started.load();
    }

    void record_terminal(const std::string& id, int status) {
        std::lock_guard<std::mutex> lock(mu);
        record_terminal_locked(recs[id], status);
    }

    // Registers a call before it is issued so a terminal that lands before the API returns is still attributed.
    void register_issue(const std::string& id, bool async, bool reverse, bool destroy_phase = false) {
        std::lock_guard<std::mutex> lock(mu);
        CallRec& rec = recs[id];
        rec.issued_async = async;
        rec.destroy_phase = destroy_phase;
        rec.reload_at_issue = reload_started.load();
        rec.issued_in_reload_window = reload_finished.load() < reload_started.load();
        issued.push_back(id);
        if (reverse) {
            reverse_issued.push_back(id);
        }
    }

    void mark_cancel_ok(const std::string& id) {
        std::lock_guard<std::mutex> lock(mu);
        recs[id].cancel_ok = true;
    }

    bool has_terminal(const std::string& id) {
        std::lock_guard<std::mutex> lock(mu);
        const auto it = recs.find(id);
        return it != recs.end() && it->second.terminals > 0;
    }

    bool all_settled() {
        std::lock_guard<std::mutex> lock(mu);
        for (const std::string& id : issued) {
            if (recs[id].terminals == 0) {
                return false;
            }
        }
        return true;
    }

    std::string pick_issued(uint64_t pick, bool reverse) {
        std::lock_guard<std::mutex> lock(mu);
        const std::vector<std::string>& pool = reverse ? reverse_issued : issued;
        return pool.empty() ? std::string() : pool[static_cast<size_t>(pick) % pool.size()];
    }
};

std::string request_json(const std::string& id, const char* api, uint64_t pick, bool explicit_events) {
    Value req = Value::make_object();
    req.set("call_id", Value(id));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string(api)));
    Value params = Value::make_object();
    params.set("id", Value(static_cast<int64_t>(pick % 1000)));
    params.set("k", Value("k" + std::to_string(pick % 7)));
    params.set("n", Value(static_cast<int64_t>(pick % 100000)));
    req.set("params", params);
    if (explicit_events) {
        Value events = Value::make_array();
        events.as_array().push_back(Value(std::string("step")));
        events.as_array().push_back(Value(std::string("progress")));
        req.set("events", events);
    }
    return mini_json::dump(req);
}

// Raw host envelopes exactly as a platform bridge would hand them to the reverse reply fn.
std::string host_envelope(int status_code, uint64_t pick) {
    Value env = Value::make_object();
    env.set("status_code", Value(static_cast<int64_t>(status_code)));
    env.set("type", Value(std::string(status_code == 99 || status_code == 0 ? "ok" : "progress")));
    Value data = Value::make_object();
    data.set(status_code == 99 ? "bytes" : "chunk", Value(static_cast<int64_t>(pick % 4096)));
    env.set("data", data);
    return mini_json::dump(env);
}

bool is_reverse_api(const char* api) { return std::strcmp(api, "rasync") == 0 || std::strcmp(api, "mixed") == 0; }

void issue_async(Context& c, const char* api, uint64_t pick, bool explicit_events) {
    const std::string id = c.new_id();
    const std::string json = request_json(id, api, pick, explicit_events);
    c.register_issue(id, true, is_reverse_api(api));
    mde_buffer_t out{};
    const mde_status_t st = mde_engine_invoke_async(c.engine, json.data(), json.size(), &Context::emit, &c, &out);
    TCHECK(c, st == MDE_OK);
    TCHECK(c, out.data != nullptr && std::string(out.data, out.len) == id);
    ++c.async_issued;
    mde_replay::free_buf(out);
}

// Sync calls record their own terminal (the invoke_sync status / envelope code) exactly like the sink would.
void issue_sync(Context& c, const char* api, uint64_t pick, uint32_t timeout_ms) {
    const std::string id = c.new_id();
    const std::string json = request_json(id, api, pick, false);
    c.register_issue(id, false, false);
    ++c.sync_issued;
    mde_buffer_t out{};
    const mde_status_t st = mde_engine_invoke_sync(c.engine, json.data(), json.size(), timeout_ms, &out);
    int terminal = -1;
    if (st == MDE_OK) {
        Value env;
        if (out.data != nullptr && mde_replay::parse_json(std::string(out.data, out.len), env) && env.is_object()) {
            terminal = static_cast<int>(int_or_zero(env.find("code")));
            const Value* ok = env.find("ok");
            TCHECK(c, ok != nullptr && ok->is_bool() && ok->as_bool() == (terminal == 0));
            if (terminal == 0 && std::strcmp(api, "probe") == 0) {
                const Value* data = env.find("data");
                const Value* stats = data != nullptr ? data->find("stats") : nullptr;
                TCHECK(c, stats != nullptr && int_or_zero(stats->find("afterTerminal")) == 0);
                TCHECK(c, data != nullptr && str_or_empty(data->find("host")) == "object");
            }
        }
    } else if (st == MDE_ERR_TIMEOUT) {
        terminal = 6;
    } else if (st == MDE_ERR_CANCELLED) {
        terminal = 8;
    }
    TCHECK(c, terminal >= 0);
    if (terminal >= 0) {
        c.record_terminal(id, terminal);
    }
    mde_replay::free_buf(out);
}

void cancel_random(Context& c, uint64_t pick, bool prefer_reverse) {
    std::string id = c.pick_issued(pick, prefer_reverse);
    if (id.empty()) {
        id = c.pick_issued(pick, false);
    }
    if (id.empty()) {
        return;
    }
    const mde_status_t st = mde_engine_cancel_call(c.engine, id.c_str());
    TCHECK(c, st == MDE_OK || st == MDE_ERR_NOT_FOUND);
    if (st == MDE_OK) {
        c.mark_cancel_ok(id);
        ++c.cancels_ok;
    }
}

void eval_random(Context& c, bool good) {
    const char* script = good ? kEvalGood : kEvalBad;
    mde_buffer_t err{};
    const mde_status_t st =
        mde_engine_eval_script(c.engine, "fuzz:eval", script, std::strlen(script), kLongCallTimeoutMs, &err);
    if (good) {
        TCHECK(c, st == MDE_OK);
    } else if (st == MDE_ERR_JS_EXCEPTION) {
        Value detail;
        TCHECK(c, err.data != nullptr && mde_replay::parse_json(std::string(err.data, err.len), detail) &&
                        detail.is_object() && str_or_empty(detail.find("name")) == "Error" &&
                        str_or_empty(detail.find("message")) == "fuzz eval" &&
                        str_or_empty(detail.find("stack")).find("fuzz:eval") != std::string::npos);
    } else {
        TCHECK(c, st == MDE_OK);  // only an exception or success is acceptable: never a crash-status
    }
    mde_replay::free_buf(err);
}

// Applies catalog A / B (same base: ability md5 change -> evict_module + JS_RunGC) or C (base change -> the whole
// context reloads and in-flight calls are cancelled with MDE_ERR_CANCELLED). `reload_started` is bumped before the
// apply and `reload_finished` after it, so a call issued inside that window may legitimately be cancelled.
void apply_random(Context& c, uint32_t roll) {
    const int which = roll < 4 ? 0 : (roll < 8 ? 1 : 2);
    const std::string& catalog = c.catalogs[which];
    std::lock_guard<std::mutex> apply_lock(c.apply_mu);
    if ((which == 2) != (c.current_base == 2)) {
        ++c.reload_started;
    }
    const mde_status_t st = mde_engine_apply_catalog_json(c.engine, catalog.data(), catalog.size());
    if ((which == 2) != (c.current_base == 2)) {
        ++c.reload_finished;
        ++c.reloads;
    }
    c.current_base = which == 2 ? 2 : 1;
    TCHECK(c, st == MDE_OK);
}

void sync_catalog(Context& c, uint32_t roll) {
    mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
    const mde_status_t st = mde_engine_sync_catalog(c.engine, 1 + roll % 3, &outcome);
    TCHECK(c, st == MDE_ERR_NOT_READY || st == MDE_OK || st == MDE_ERR_TIMEOUT);
}

// Replies held reverse calls: mostly intermediate progress, sometimes the terminal envelope, sometimes a status 0
// envelope that the engine drops (the ticket then stays pinned until cancel / reload / destroy releases it).
void answerer_loop(Context& c, const std::atomic<bool>& stop) {
    Rng rng(static_cast<uint64_t>(c.seed) * 7919ULL + 17ULL);
    uint64_t picks = 0;
    while (!stop.load()) {
        const size_t pending = c.host.pending_count();
        if (pending == 0) {
            std::this_thread::yield();
            continue;
        }
        const size_t index = rng.pick(static_cast<uint32_t>(pending));
        const uint32_t roll = rng.pick(100);
        if (roll < 60) {
            c.host.reply_intermediate(host_envelope(1 + static_cast<int>(rng.pick(98)), picks++), index);
        } else if (roll < 90) {
            c.host.reply_later(host_envelope(99, picks++), index);
        } else {
            c.host.reply_later(host_envelope(0, picks++), index);
        }
        std::this_thread::yield();
    }
}

void worker(Context& c, int thread_index) {
    Rng rng(static_cast<uint64_t>(c.seed) * 1000003ULL + static_cast<uint64_t>(thread_index) * 7919ULL + 12345ULL);
    for (int i = 0; i < kOpsPerWorker; ++i) {
        const uint32_t op = rng.pick(100);
        if (op < 30) {
            issue_async(c, kApis[rng.pick(5)], rng.next(), rng.pick(2) == 0);
        } else if (op < 55) {
            issue_sync(c, kSyncApis[rng.pick(3)], rng.next(), kSyncCallTimeoutMs);
        } else if (op < 70) {
            cancel_random(c, rng.next(), rng.pick(10) < 7);
        } else if (op < 80) {
            eval_random(c, rng.pick(2) == 0);
        } else if (op < 93) {
            apply_random(c, rng.pick(10));
        } else {
            sync_catalog(c, rng.pick(3));
        }
    }
}

// Settles whatever the workers left behind: terminal replies for every still-held reverse call, then cancel_call for
// every call without a terminal (FIFO mailbox: the cancels land after the invokes they target). Both are idempotent.
void quiesce(Context& c) {
    const std::string terminal = host_envelope(99, 0);
    (void)c.host.reply_all(terminal);
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(c.mu);
        ids = c.issued;
    }
    for (const std::string& id : ids) {
        if (!c.has_terminal(id)) {
            const mde_status_t st = mde_engine_cancel_call(c.engine, id.c_str());
            TCHECK(c, st == MDE_OK || st == MDE_ERR_NOT_FOUND);
            if (st == MDE_OK) {
                c.mark_cancel_ok(id);  // an explicit test-driven cancel: not a false cancel
                ++c.quiesce_cancels;
            }
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kQuiesceTimeoutMs);
    while (!c.all_settled() && std::chrono::steady_clock::now() < deadline) {
        sleep_1ms();
    }
    /* Late replies: every ticket was released, so the host may still hold calls that nobody waits for anymore. */
    (void)c.host.reply_all(terminal);
    TCHECK(c, c.all_settled());
}

struct Verdict {
    int false_cancels = 0;
    int resurrections = 0;
    int unexpected = 0;
    std::string first_offenders;
    void offend(const std::string& what) {
        if (first_offenders.size() < 512) {
            first_offenders += what + " ";
        }
    }
};

Verdict audit(Context& c) {
    Verdict v;
    std::lock_guard<std::mutex> lock(c.mu);
    for (const std::string& id : c.issued) {
        const CallRec& rec = c.recs[id];
        if (rec.terminals != 1) {
            ++v.resurrections;
            v.offend(id + ":terminals=" + std::to_string(rec.terminals));
        }
        if (rec.named_after_terminal != 0) {
            ++v.resurrections;
            v.offend(id + ":named_after_terminal=" + std::to_string(rec.named_after_terminal));
        }
        if (rec.last_status <= 0) {
            continue;
        }
        const bool own_timeout = rec.last_status == 6 && !rec.issued_async;
        const bool cancelled = rec.last_status == 8;
        const bool stopped_by_destroy = rec.last_status == MDE_ERR_ENGINE_STOPPED && rec.destroy_phase;
        const bool legit_cancel = rec.cancel_ok || rec.reload_at_terminal > rec.reload_at_issue || rec.issued_in_reload_window;
        if (cancelled && !legit_cancel) {
            ++v.false_cancels;
            v.offend(id + ":unexplained-cancel(async=" + (rec.issued_async ? "1" : "0") + ",cancel_ok=" +
                      (rec.cancel_ok ? "1" : "0") + ",reload_at_issue=" + std::to_string(rec.reload_at_issue) +
                      ",reload_at_terminal=" + std::to_string(rec.reload_at_terminal) + ",in_reload_window=" +
                      (rec.issued_in_reload_window ? "1" : "0") + ")");
        } else if (!cancelled && !own_timeout && !stopped_by_destroy) {
            ++v.unexpected;
            v.offend(id + ":status=" + std::to_string(rec.last_status));
        }
    }
    return v;
}

void fold_checks(Context& c) {
    for (const std::string& message : c.checks.messages) {
        std::fprintf(stderr, "%s\n", message.c_str());
    }
    mde_test_checks_run_ += c.checks.run.load();
    MDE_CHECK(c.checks.failures.load() == 0);
}

// Destroys the engine while a reverse callback is pinned and only sync_catalog (the one destroy-safe API) races it:
// the in-flight call must settle exactly once with ENGINE_STOPPED, the pinned callback must be released, and the
// held host reply that lands afterwards must not reach anything.
void destroy_with_pinned_callback(Context& c) {
    const std::string id = c.new_id();
    const std::string json = request_json(id, "rasync", 4242, false);
    c.register_issue(id, true, true, true);
    mde_buffer_t out{};
    const mde_status_t st = mde_engine_invoke_async(c.engine, json.data(), json.size(), &Context::emit, &c, &out);
    MDE_CHECK(st == MDE_OK);
    mde_replay::free_buf(out);
    MDE_CHECK(c.host.wait_pending(1, kLongCallTimeoutMs));
    MDE_CHECK(c.vm.live_callbacks != nullptr && c.vm.live_callbacks(c.vm.ctx) == 1);

    // The syncers capture the pointer by value: a thread that the scheduler starts after destroy() returned may
    // still enter the destroy-safe API, which must then answer ENGINE_STOPPED instead of touching the freed engine.
    mde_engine_t* const engine = c.engine;
    std::atomic<bool> go{false};
    std::atomic<int> ready{0};
    std::atomic<int> statuses[3];
    std::vector<std::thread> syncers;
    for (int t = 0; t < 3; ++t) {
        statuses[t].store(-1);
        syncers.emplace_back([&go, &ready, &statuses, engine, t] {
            ++ready;
            while (!go.load()) {
                std::this_thread::yield();
            }
            mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
            statuses[t].store(static_cast<int>(mde_engine_sync_catalog(engine, 2, &outcome)));
        });
    }
    while (ready.load() < 3) {
        std::this_thread::yield();
    }
    go.store(true);
    mde_engine_destroy(c.engine);
    c.engine = nullptr;
    for (std::thread& t : syncers) {
        t.join();
    }
    for (int t = 0; t < 3; ++t) {
        const auto st = static_cast<mde_status_t>(statuses[t].load());
        if (!(st == MDE_OK || st == MDE_ERR_NOT_READY || st == MDE_ERR_TIMEOUT || st == MDE_ERR_ENGINE_STOPPED)) {
            fprintf(stderr, "[fuzz] sync_catalog racing destroy returned status=%d (thread %d)\n", static_cast<int>(st), t);
        }
        MDE_CHECK(st == MDE_OK || st == MDE_ERR_NOT_READY || st == MDE_ERR_TIMEOUT || st == MDE_ERR_ENGINE_STOPPED);
    }

    Verdict v = audit(c);  // the destroy call is in `issued`, so audit covers it
    {
        std::lock_guard<std::mutex> lock(c.mu);
        const CallRec& rec = c.recs[id];
        MDE_CHECK(rec.terminals == 1 && rec.last_status == MDE_ERR_ENGINE_STOPPED);
        MDE_CHECK(rec.named_after_terminal == 0);
    }
    MDE_CHECK(c.host.reply_all(host_envelope(99, 1)) == 1);
    v = audit(c);
    MDE_CHECK(v.false_cancels == 0 && v.resurrections == 0 && v.unexpected == 0);
    MDE_CHECK(c.host.pending_count() == 0);
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
}

void run_seed(int index) {
    Context c;
    c.seed = index;
    c.host.set_hold_async(true);
    c.host.set_sync_reply(host_envelope(0, 7));

    Value config = Value::make_object();
    config.set("env", Value(std::string("prod")));
    config.set("app_id", Value(std::string("app.mde")));
    config.set("platform", Value(std::string("ios")));
    config.set("default_timeout_ms", Value(static_cast<int64_t>(kEngineDefaultTimeoutMs)));
    config.set("max_microtasks", Value(static_cast<int64_t>(256)));
    MDE_CHECK(mde_replay::make_quickjs_port(config, &c.vm));
    const mde_replay::EngineConfig engine_config = mde_replay::EngineConfig::from(config);
    const mde_host_capability_port_t host_port = c.host.port();
    const mde_engine_config_t raw = engine_config.apply(&c.vm, &host_port);
    c.engine = mde_engine_create(&raw);
    MDE_CHECK(c.engine != nullptr);

    const std::string base_md5 = "0f3e2c1d4b5a69788796a5b4c3d2e1f0";
    const std::string base_md5_2 = "1a2b3c4d5e6f708192a3b4c5d6e7f809";
    const std::string ability_md5_a = "a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1";
    const std::string ability_md5_b = "b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2";
    const std::string apis = "run,tick,rasync,mixed,probe";
    c.catalogs[0] = mde_replay::make_catalog_ex("1.0.0", base_md5, "alpha", kAbilityScript, apis, ability_md5_a, "1.0.0");
    c.catalogs[1] = mde_replay::make_catalog_ex("1.0.0", base_md5, "alpha", kAbilityScript, apis, ability_md5_b, "1.0.0");
    c.catalogs[2] = mde_replay::make_catalog_ex("2.0.0", base_md5_2, "alpha", kAbilityScript, apis, ability_md5_a, "1.0.0");
    MDE_CHECK(mde_engine_apply_catalog_json(c.engine, c.catalogs[0].data(), c.catalogs[0].size()) == MDE_OK);
    MDE_CHECK(mde_engine_is_ready(c.engine) == 1);
    c.current_base = 1;

    std::atomic<bool> stop{false};
    std::thread answerer(answerer_loop, std::ref(c), std::cref(stop));
    std::vector<std::thread> workers;
    for (int t = 0; t < kWorkers; ++t) {
        workers.emplace_back([&c, t] { worker(c, t); });
    }
    for (std::thread& w : workers) {
        w.join();
    }
    stop.store(true);
    answerer.join();

    quiesce(c);
    MDE_CHECK(c.vm.live_callbacks != nullptr && c.vm.live_callbacks(c.vm.ctx) == 0);
    MDE_CHECK(c.host.pending_count() == 0);
    issue_sync(c, "probe", 0, kLongCallTimeoutMs);  // JS-side witness: no callback ran after its call settled

    const Verdict v = audit(c);
    MDE_CHECK(v.false_cancels == 0);
    MDE_CHECK(v.resurrections == 0);
    MDE_CHECK(v.unexpected == 0);
    if (v.false_cancels + v.resurrections + v.unexpected > 0) {
        std::fprintf(stderr, "[fuzz] seed=%d offenders: %s\n", index, v.first_offenders.c_str());
    }
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
#endif
    std::printf("[fuzz] seed=%d async=%d sync=%d cancels_ok=%d quiesce_cancels=%d reloads=%d calls=%zu false_cancels=%d "
                "resurrections=%d unexpected=%d\n",
                index, c.async_issued.load(), c.sync_issued.load(), c.cancels_ok.load(), c.quiesce_cancels.load(),
                c.reloads.load(), c.issued.size(), v.false_cancels, v.resurrections, v.unexpected);

    destroy_with_pinned_callback(c);
    fold_checks(c);
    MDE_RECORD_VECTOR();
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    for (int seed = 0; seed < kSeedCount; ++seed) {
        run_seed(seed);
    }
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
