// 8-seed deterministic stateful fuzz for the engine actor state machine.
//
// Every seed runs a different (but fully reproducible) interleaving of the
// operations the phase 2A fix hardened: catalog apply / clear / port swap /
// sync_catalog with late or malformed replies, invoke_sync / invoke_async /
// cancel_call colliding on shared call ids, a raw-pointer destroy racing only
// against sync_catalog, and the handle table racing try_destroy against every
// handle_* accessor. The RNG is a fixed xorshift seeded per vector and every
// wait is bounded, so the file stays well under 0.5s under ASan.
#include "mde_check.h"
#include "mini_json.hpp"
#include "../shims/phase2a_replay.hpp"
#include "../../core/src/engine_internal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

constexpr int kDefaultTimeoutMs = 20;  // engine default: every bounded wait stays short
constexpr int kOpsPerSeed = 120;
const uint64_t kSeeds[8] = {0x1ULL, 0x2aULL, 0x7f3aULL, 0x12345ULL, 0xdeadbeefULL, 0x9e3779b9ULL, 0xcafebabeULL, 0xfeedfaceULL};
const char* const kCallIds[3] = {"c0", "c1", "c2"};
const char* const kApis[2] = {"run", "watch"};
const char* const kScript =
    "{\"kind\":\"ability\",\"ability\":\"alpha\",\"handlers\":{"
    "\"run\":{\"mode\":\"sync_result\",\"result\":{\"alpha\":true}},"
    "\"watch\":{\"mode\":\"reverse_async\",\"target_ability\":\"net\",\"target_api\":\"watch\"}}}";

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// 固定种子的 xorshift64：操作序列只由 seed 决定，与线程时序无关。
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

// 延迟回调执行器：单 worker 线程按到期时间执行排队的 on_done，用来制造“引擎已超时取消、回复才晚到”的时序。
class Responder {
public:
    Responder() : worker_([this] { run(); }) {}
    Responder(const Responder&) = delete;
    Responder& operator=(const Responder&) = delete;
    ~Responder() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        worker_.join();
    }
    void schedule(unsigned delay_ms, std::function<void()> fn) {
        const auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
        std::lock_guard<std::mutex> lock(mu_);
        queue_.push_back(Entry{due, std::move(fn)});
        cv_.notify_all();
    }
    // 等待所有已排队回调执行完毕（引擎销毁后调用，确保没有回调会留到下一个种子）。
    void flush() {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this] { return queue_.empty() && !running_; });
    }

private:
    struct Entry {
        std::chrono::steady_clock::time_point due;
        std::function<void()> fn;
    };
    void run() {
        std::unique_lock<std::mutex> lock(mu_);
        while (!stop_) {
            const auto now = std::chrono::steady_clock::now();
            auto it = std::min_element(queue_.begin(), queue_.end(),
                                       [](const Entry& a, const Entry& b) { return a.due < b.due; });
            if (it != queue_.end() && it->due <= now) {
                Entry entry = std::move(*it);
                queue_.erase(it);
                running_ = true;
                lock.unlock();
                entry.fn();
                lock.lock();
                running_ = false;
                cv_.notify_all();
                continue;
            }
            cv_.wait_for(lock, std::chrono::milliseconds(1));
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Entry> queue_;
    bool running_ = false;
    bool stop_ = false;
    std::thread worker_;
};

// 目录 provider：两种合法目录（base 1.0.0 / 2.0.0）各一个实例，回复模式按 fetch 序号轮转，
// 以 1/4 概率返回截断的畸形正文。
struct FuzzCatalog {
    mde_catalog_port_t port{};
    std::string body;
    std::string malformed;
    Responder* responder = nullptr;
    std::atomic<uint32_t> tick{0};
    std::atomic<int> fetches{0};
    std::atomic<int> cancels{0};

    void init(const std::string& catalog, Responder* res, uint32_t phase) {
        body = catalog;
        malformed = catalog.substr(0, catalog.size() / 2);  // 截断 → parse 失败
        responder = res;
        tick.store(phase);
        port = mde_catalog_port_t{this, &FuzzCatalog::fetch, &FuzzCatalog::cancel, nullptr};
    }
    static uint64_t fetch(void* ctx, mde_catalog_done_fn on_done, void* user) {
        auto* self = static_cast<FuzzCatalog*>(ctx);
        ++self->fetches;
        const uint32_t n = self->tick.fetch_add(1);
        const uint64_t request_id = static_cast<uint64_t>(n) + 1;
        const bool bad = (n % 4u) == 0;
        const char* text = bad ? self->malformed.c_str() : self->body.c_str();
        const size_t len = bad ? self->malformed.size() : self->body.size();
        switch ((n / 4u) % 5u) {
            case 0:
            case 1:  // 调用线程同步回复
                on_done(MDE_SYNC_OK, 0, text, len, user);
                return 0;
            case 2: {  // 门控：回复在工作线程上晚到，可能已越过引擎的超时取消
                auto* res = self->responder;
                res->schedule(1 + n % 3, [text, len, on_done, user] { on_done(MDE_SYNC_OK, 0, text, len, user); });
                return request_id;
            }
            case 3:  // 永不回复：引擎必须超时并 cancel
                return request_id;
            default:  // 无投递
                on_done(MDE_SYNC_NO_DELIVERY, 0, nullptr, 0, user);
                return 0;
        }
    }
    static void cancel(void* ctx, uint64_t request_id) {
        (void)request_id;
        ++static_cast<FuzzCatalog*>(ctx)->cancels;
    }
};

struct Events {
    std::mutex mu;
    int results = 0;
    int errors = 0;
};

void collect(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload,
             size_t payload_len, mde_status_t status, void* user_data) {
    (void)call_id;
    (void)event_name;
    (void)payload;
    (void)payload_len;
    (void)status;
    auto* out = static_cast<Events*>(user_data);
    std::lock_guard<std::mutex> lock(out->mu);
    if (kind == MDE_EVENT_RESULT) {
        ++out->results;
    } else {
        ++out->errors;
    }
}

std::string request(Rng& rng) {
    return std::string("{\"call_id\":\"") + kCallIds[rng.pick(3)] + "\",\"ability\":\"alpha\",\"api\":\"" +
           kApis[rng.pick(2)] + "\",\"params\":{}}";
}

// Phase A/C 允许的状态码：所有操作参数都合法且引擎存活（Phase C 只与 destroy 竞态），
// 因此 MDE_ERR_INVALID_ARG / MDE_ERR_REENTRANT 一旦出现即为缺陷。
bool status_allowed_alive(mde_status_t status) {
    switch (status) {
        case MDE_OK:
        case MDE_ERR_TIMEOUT:
        case MDE_ERR_NOT_FOUND:
        case MDE_ERR_NOT_READY:
        case MDE_ERR_MALFORMED_JSON:
        case MDE_ERR_ENGINE_STOPPED:
        case MDE_ERR_CANCELLED:
        case MDE_ERR_SUPERSEDED:
        case MDE_ERR_JS_EXCEPTION:
        case MDE_ERR_HOST_BRIDGE:
        case MDE_ERR_INTERNAL:
            return true;
        default:
            return false;
    }
}

struct Shared {
    mde_engine_t* engine = nullptr;
    FuzzCatalog* p0 = nullptr;
    FuzzCatalog* p1 = nullptr;
    std::string catalogs[2];
    std::string malformed;
    Events* events = nullptr;
};

std::mutex g_check_mu;

void check_status(mde_status_t status, const char* what) {
    if (!status_allowed_alive(status)) {
        std::fprintf(stderr, "fuzz: unexpected status %d from %s\n", static_cast<int>(status), what);
    }
    std::lock_guard<std::mutex> lock(g_check_mu);
    MDE_CHECK(status_allowed_alive(status));
}

// Phase A：4–6 个线程共享 120 次混合操作；call_id 刻意碰撞，目录来源刻意交替。
void phase_a(Shared& sh, uint64_t seed) {
    const int threads = 4 + static_cast<int>(seed % 3);
    const int per_thread = kOpsPerSeed / threads;
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            Rng local(seed ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(t + 1)));
            for (int i = 0; i < per_thread; ++i) {
                mde_engine_t* engine = sh.engine;
                mde_buffer_t out{};
                mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
                switch (local.pick(16)) {
                    case 0:
                    case 1:
                    case 2: {
                        const char* text = local.pick(4) == 0 ? sh.malformed.c_str() : sh.catalogs[local.pick(2)].c_str();
                        check_status(mde_engine_apply_catalog_json(engine, text, std::strlen(text)), "apply_catalog_json");
                        break;
                    }
                    case 3:
                        check_status(mde_engine_clear_catalog(engine), "clear_catalog");
                        break;
                    case 4:
                    case 5: {
                        const mde_catalog_port_t* port = local.pick(3) == 0 ? nullptr
                                                          : (local.pick(2) == 0 ? &sh.p0->port : &sh.p1->port);
                        check_status(mde_engine_set_catalog_port(engine, port), "set_catalog_port");
                        break;
                    }
                    case 6:
                    case 7:
                        check_status(mde_engine_sync_catalog(engine, 1 + local.pick(3), &outcome), "sync_catalog");
                        {
                            std::lock_guard<std::mutex> lock(g_check_mu);
                            MDE_CHECK(outcome == MDE_SYNC_OK || outcome == MDE_SYNC_NO_DELIVERY ||
                                      outcome == MDE_SYNC_NOT_READY || outcome == MDE_SYNC_DOWNLOAD_FAILED);
                        }
                        break;
                    case 8:
                    case 9: {
                        const std::string req = request(local);
                        check_status(mde_engine_invoke_sync(engine, req.data(), req.size(), 1 + local.pick(3), &out),
                                     "invoke_sync");
                        mde_replay::free_buf(out);
                        break;
                    }
                    case 10:
                    case 11: {
                        const std::string req = request(local);
                        const mde_status_t status =
                            mde_engine_invoke_async(engine, req.data(), req.size(), &collect, sh.events, &out);
                        check_status(status, "invoke_async");
                        if (status == MDE_OK && local.pick(2) == 0) {
                            check_status(mde_engine_cancel_call(engine, static_cast<const char*>(out.data)), "cancel_call");
                        }
                        mde_replay::free_buf(out);
                        break;
                    }
                    case 12:
                        check_status(mde_engine_cancel_call(engine, kCallIds[local.pick(3)]), "cancel_call");
                        break;
                    case 13:
                        (void)mde_engine_is_ready(engine);
                        break;
                    case 14:
                        (void)mde_engine_has_ability(engine, "alpha");
                        break;
                    default:
                        (void)mde_engine_last_fallback_code(engine);
                        break;
                }
            }
        });
    }
    for (auto& w : workers) w.join();
}

// Phase C：Phase A 的全部裸指针线程 join 之后，mde_engine_destroy 严格只与 sync_catalog 竞态。
void phase_c(Shared& sh, Rng& rng) {
    std::atomic<bool> parked{false};
    std::vector<std::thread> syncers;
    for (int t = 0; t < 3; ++t) {
        syncers.emplace_back([&] {
            for (int i = 0; i < 64 && !parked.load(); ++i) {
                mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
                const mde_status_t status = mde_engine_sync_catalog(sh.engine, 2, &outcome);
                check_status(status, "sync_catalog racing destroy");
                if (status == MDE_ERR_ENGINE_STOPPED) {
                    {
                        std::lock_guard<std::mutex> lock(g_check_mu);
                        MDE_CHECK(outcome == MDE_SYNC_NOT_READY);
                    }
                    return;
                }
            }
        });
    }
    sleep_ms(static_cast<int>(rng.pick(4)));
    mde_engine_destroy(sh.engine);
    parked.store(true);
    for (auto& w : syncers) w.join();
}

// Phase B：handle 表上 try_destroy 与所有 handle_* 访问器并发。
void check_handle(mde_status_t status, const char* what) {
    const bool ok = status == MDE_OK || status == MDE_ERR_TIMEOUT || status == MDE_ERR_NOT_FOUND ||
                    status == MDE_ERR_NOT_READY || status == MDE_ERR_ENGINE_STOPPED || status == MDE_ERR_INVALID_ARG ||
                    status == MDE_ERR_CANCELLED || status == MDE_ERR_SUPERSEDED || status == MDE_ERR_JS_EXCEPTION ||
                    status == MDE_ERR_HOST_BRIDGE || status == MDE_ERR_INTERNAL;
    if (!ok) std::fprintf(stderr, "fuzz: unexpected handle status %d from %s\n", static_cast<int>(status), what);
    std::lock_guard<std::mutex> lock(g_check_mu);
    MDE_CHECK(ok);
}

void phase_b(const Shared& sh, Rng& rng, const std::string& config) {
    const uint64_t handle = mde_engine_handle_create_json(config.data(), config.size());
    MDE_CHECK(handle != 0);
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        const uint64_t worker_seed = rng.next() ^ static_cast<uint64_t>(t * 7919 + 17);
        workers.emplace_back([&, worker_seed] {
            Rng local(worker_seed);
            for (int i = 0; i < 24; ++i) {
                mde_buffer_t out{};
                switch (local.pick(6)) {
                    case 0:
                        (void)mde_engine_handle_is_ready(handle);
                        break;
                    case 1:
                        (void)mde_engine_handle_has_ability(handle, "alpha");
                        break;
                    case 2: {
                        const std::string req = request(local);
                        const mde_status_t status =
                            mde_engine_handle_invoke_sync(handle, req.data(), req.size(), 1 + local.pick(3), &out);
                        check_handle(status, "handle_invoke_sync");
                        mde_replay::free_buf(out);
                        break;
                    }
                    case 3: {
                        const std::string& catalog = sh.catalogs[local.pick(2)];
                        check_handle(mde_engine_handle_apply_catalog_json(handle, catalog.data(), catalog.size()),
                                     "handle_apply_catalog_json");
                        break;
                    }
                    case 4: {
                        check_handle(mde_engine_handle_clear_catalog(handle), "handle_clear_catalog");
                        break;
                    }
                    default:
                        // 只读句柄指针、不解引用：与 try_destroy 的竞态必须仍然返回稳定值。
                        (void)mde_engine_handle_get(handle);
                        break;
                }
            }
        });
    }
    sleep_ms(static_cast<int>(rng.pick(3)));
    const mde_status_t d1 = mde_engine_handle_try_destroy(handle);
    const mde_status_t d2 = mde_engine_handle_try_destroy(handle);
    mde_engine_t* after = mde_engine_handle_get(handle);
    for (auto& w : workers) w.join();
    MDE_CHECK(d1 == MDE_OK);
    MDE_CHECK(d2 == MDE_ERR_INVALID_ARG);
    MDE_CHECK(after == nullptr);
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
}

void run_seed(uint64_t seed, const std::string& catalog0, const std::string& catalog1) {
    Rng rng(seed);
    Responder responder;  // 先于引擎构造、晚于引擎析构：晚到的 on_done 不会落到已释放的 provider 上
    FuzzCatalog p0;
    FuzzCatalog p1;
    p0.init(catalog0, &responder, seed & 0xfu);
    p1.init(catalog1, &responder, (seed >> 4) & 0xfu);
    Events events;

    mde_replay::MockHost host;
    host.async_replies.push_back("{\"status_code\":99,\"type\":\"result\",\"data\":{\"won\":true}}");
    const mde_host_capability_port_t host_port = host.port();
    const mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    raw.app_version = "1";
    raw.os_version = "1";
    raw.default_timeout_ms = static_cast<uint32_t>(kDefaultTimeoutMs);
    raw.js_runtime = &vm;
    raw.catalog_port = &p0.port;
    raw.host_port = &host_port;
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);

    Shared sh;
    sh.engine = engine;
    sh.p0 = &p0;
    sh.p1 = &p1;
    sh.catalogs[0] = catalog0;
    sh.catalogs[1] = catalog1;
    sh.malformed = p1.malformed;
    sh.events = &events;

    phase_a(sh, seed);
    phase_c(sh, rng);
    responder.flush();

    const std::string config =
        "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\",\"app_version\":\"1\",\"os_version\":\"1\","
        "\"default_timeout_ms\":20,\"runtime\":\"test_vm\"}";
    phase_b(sh, rng, config);
    responder.flush();
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
}

}  // namespace

int main(int argc, char** argv) {
    const char* vector_file = argc > 1 ? argv[1] : "spec/vectors/chassis_smoke_vectors.json";
    const std::string text = mde_replay::read_file_all(vector_file);
    MDE_CHECK(!text.empty());
    mini_json::Value vectors = mde_replay::parse_json(text);
    const size_t count = vectors.is_array() ? vectors.as_array().size() : 0;
    MDE_CHECK(count == 8);

    const std::string catalog0 = mde_replay::make_catalog("1.0.0", "d3b07384d9ed0972c9e2e2a5f1e0b1e0", "alpha", kScript,
                                                          "run,watch");
    const std::string catalog1 = mde_replay::make_catalog("2.0.0", "c157a79031e1c40f85931829bc5fc552", "alpha", kScript,
                                                          "run,watch");

    for (size_t i = 0; i < count; ++i) {
        run_seed(kSeeds[i], catalog0, catalog1);
        MDE_RECORD_VECTOR();
    }
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
