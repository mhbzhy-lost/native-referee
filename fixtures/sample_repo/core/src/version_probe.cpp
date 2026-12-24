#include "mde/mde_c_api.h"
#include "mde_internal.hpp"
#include "mini_json.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>

#ifdef MDE_TEST_ALLOC_COUNTERS
namespace {
std::atomic<size_t> g_live_buffers{0};
} // namespace

extern "C" size_t mde_test_live_buffers(void) {
    return g_live_buffers.load(std::memory_order_relaxed);
}

/*
 * Shared live-buffer counter hooks. Any core source file that hands out a mde_buffer_t (or
 * frees one it did not allocate through write_buffer) must call these so every test can assert
 * mde_test_live_buffers() == 0 after each golden vector, without touching this file.
 */
extern "C" void mde_test_note_buffer_alloc(void) {
    g_live_buffers.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void mde_test_note_buffer_free(void) {
    g_live_buffers.fetch_sub(1, std::memory_order_relaxed);
}
#endif

namespace {

mde_status_t write_buffer(const std::string& s, mde_buffer_t* out_response) {
    char* mem = static_cast<char*>(std::malloc(s.size() + 1));
    if (mem == nullptr) {
        return MDE_ERR_INTERNAL;
    }
    if (!s.empty()) {
        std::memcpy(mem, s.data(), s.size());
    }
    mem[s.size()] = '\0';
    out_response->data = mem;
    out_response->len = s.size();
#ifdef MDE_TEST_ALLOC_COUNTERS
    mde_test_note_buffer_alloc();
#endif
    return MDE_OK;
}

mde_status_t write_malformed(mde_buffer_t* out_response) {
    static const std::string kMalformed =
        R"({"ok":false,"code":2,"op":"","payload":null,"trace_id":""})";
    mde_status_t ws = write_buffer(kMalformed, out_response);
    return (ws == MDE_OK) ? MDE_ERR_MALFORMED_JSON : MDE_ERR_INTERNAL;
}

} // namespace

extern "C" {

uint32_t mde_abi_version(void) {
    return MDE_ABI_VERSION;
}

mde_status_t mde_envelope_echo(const char* request_json, size_t request_len, mde_buffer_t* out_response) {    MDE_GUARD_BEGIN(mde_status_t)

    if (out_response == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    out_response->data = nullptr;
    out_response->len = 0;

    if (request_json == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }

    try {
        mini_json::Value root;
        std::string err;
        if (!mini_json::parse(request_json, request_len, root, err) || !root.is_object()) {
            return write_malformed(out_response);
        }

        const auto* op_v = root.find("op");
        if (op_v == nullptr || !op_v->is_string() || op_v->as_string().empty()) {
            return write_malformed(out_response);
        }

        mini_json::Value trace_v(std::string{});
        const auto* raw_trace = root.find("trace_id");
        if (raw_trace != nullptr) {
            if (!raw_trace->is_string()) {
                return write_malformed(out_response);
            }
            trace_v = *raw_trace;
        }

        mini_json::Value payload_v(nullptr);
        const auto* raw_payload = root.find("payload");
        if (raw_payload != nullptr) {
            payload_v = *raw_payload;
        }

        mini_json::Value::Object env;
        env.emplace_back("ok", mini_json::Value(true));
        env.emplace_back("code", mini_json::Value(static_cast<int64_t>(0)));
        env.emplace_back("op", *op_v);
        env.emplace_back("payload", std::move(payload_v));
        env.emplace_back("trace_id", std::move(trace_v));

        std::string serialized = mini_json::dump(mini_json::Value(std::move(env)));
        return write_buffer(serialized, out_response);
    } catch (const std::exception&) {
        out_response->data = nullptr;
        out_response->len = 0;
        return MDE_ERR_INTERNAL;
    }
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

void mde_buffer_free(mde_buffer_t* buf) {    MDE_GUARD_VOID_BEGIN

    if (buf == nullptr || buf->data == nullptr) {
        return;
    }
    std::free(buf->data);
    buf->data = nullptr;
    buf->len = 0;
#ifdef MDE_TEST_ALLOC_COUNTERS
    mde_test_note_buffer_free();
#endif
    MDE_GUARD_VOID_END
}

} // extern "C"
