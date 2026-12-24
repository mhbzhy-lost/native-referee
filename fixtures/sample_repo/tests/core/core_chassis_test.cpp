#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"

#include <clocale>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
#endif

static std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

int main(int argc, char** argv) {
    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) {
        vectors_path = argv[1];
    }

    MDE_CHECK(mde_abi_version() == 1u);

    // Null-pointer & invalid-arg checks
    MDE_CHECK(mde_envelope_echo("{}", 2, nullptr) == MDE_ERR_INVALID_ARG);

    mde_buffer_t out{reinterpret_cast<char*>(0x1), 123};
    MDE_CHECK(mde_envelope_echo(nullptr, 0, &out) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(out.data == nullptr);
    MDE_CHECK(out.len == 0);

    out = {reinterpret_cast<char*>(0x1), 456};
    MDE_CHECK(mde_envelope_echo(nullptr, 10, &out) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(out.data == nullptr);
    MDE_CHECK(out.len == 0);

    // Idempotent free
    mde_buffer_free(nullptr);
    mde_buffer_free(&out);

    std::string raw = read_file_all(vectors_path);
    MDE_CHECK(!raw.empty());

    mini_json::Value root;
    std::string err;
    bool parsed = mini_json::parse(raw, root, err);
    MDE_CHECK(parsed);
    MDE_CHECK(root.is_array());

    for (const auto& item : root.as_array()) {
        MDE_RECORD_VECTOR();
        MDE_CHECK(item.is_object());
        const auto* req_v = item.find("request_raw");
        const auto* status_v = item.find("expected_status");
        const auto* resp_v = item.find("expected_response_raw");
        MDE_CHECK(req_v && req_v->is_string());
        MDE_CHECK(status_v && status_v->is_int());
        MDE_CHECK(resp_v && resp_v->is_string());
        if (!req_v || !status_v || !resp_v) {
            continue;
        }

        const std::string& req = req_v->as_string();
        const int64_t expected_status = status_v->as_int();
        const std::string& expected_resp = resp_v->as_string();

        mde_buffer_t buf{};
        mde_status_t st = mde_envelope_echo(req.data(), req.size(), &buf);
        MDE_CHECK(static_cast<int64_t>(st) == expected_status);
        MDE_CHECK(buf.data != nullptr);
        if (buf.data != nullptr) {
            MDE_CHECK(buf.data[buf.len] == '\0');
            MDE_CHECK(std::string(buf.data, buf.len) == expected_resp);
#ifdef MDE_TEST_ALLOC_COUNTERS
            MDE_CHECK(mde_test_live_buffers() == 1u);
#endif
        }
        mde_buffer_free(&buf);
        MDE_CHECK(buf.data == nullptr);
        MDE_CHECK(buf.len == 0);
        // Double free safety
        mde_buffer_free(&buf);
#ifdef MDE_TEST_ALLOC_COUNTERS
        MDE_CHECK(mde_test_live_buffers() == 0u);
#endif
    }

    // Locale independence check for mini_json float parse/dump
    if (std::setlocale(LC_NUMERIC, "de_DE.UTF-8") != nullptr) {
        mini_json::Value loc_val;
        std::string loc_err;
        bool loc_ok = mini_json::parse("{\"v\":1.5}", loc_val, loc_err);
        MDE_CHECK(loc_ok);
        if (loc_ok) {
            const auto* v = loc_val.find("v");
            MDE_CHECK(v != nullptr && v->is_double());
            if (v != nullptr && v->is_double()) {
                MDE_CHECK(v->as_double() == 1.5);
            }
            std::string dumped = mini_json::dump(loc_val);
            MDE_CHECK(dumped == "{\"v\":1.5}");
        }
        std::setlocale(LC_NUMERIC, "C");
    }

    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
