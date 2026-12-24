#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"

#include <fstream>
#include <sstream>
#include <string>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" void mde_test_note_buffer_alloc(void);
extern "C" void mde_test_note_buffer_free(void);
#endif

static std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// Guards the shared live-buffer counter: any core/src/*.cpp that allocates a mde_buffer_t must
// register it through mde_test_note_buffer_alloc()/mde_test_note_buffer_free() (or mde_buffer_free),
// so the counter returns to zero after every golden vector regardless of the translation unit.
int main(int argc, char** argv) {
    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) {
        vectors_path = argv[1];
    }

#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0u);
    mde_test_note_buffer_alloc();
    MDE_CHECK(mde_test_live_buffers() == 1u);
    mde_test_note_buffer_free();
    MDE_CHECK(mde_test_live_buffers() == 0u);
#endif

    std::string raw = read_file_all(vectors_path);
    MDE_CHECK(!raw.empty());

    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());
    if (root.is_array()) {
        for (const auto& item : root.as_array()) {
            MDE_RECORD_VECTOR();
            MDE_CHECK(item.is_object());
            const auto* req_v = item.find("request_raw");
            const auto* status_v = item.find("expected_status");
            if (!req_v || !status_v || !req_v->is_string() || !status_v->is_int()) {
                continue;
            }

            const std::string& req = req_v->as_string();
            mde_buffer_t buf{};
            mde_status_t st = mde_envelope_echo(req.data(), req.size(), &buf);
            MDE_CHECK(static_cast<int64_t>(st) == status_v->as_int());
#ifdef MDE_TEST_ALLOC_COUNTERS
            // Every vector hands out exactly one tracked buffer (success or malformed-response) ...
            MDE_CHECK(mde_test_live_buffers() == (buf.data != nullptr ? 1u : 0u));
#endif
            mde_buffer_free(&buf);
            MDE_CHECK(buf.data == nullptr);
            MDE_CHECK(buf.len == 0);
#ifdef MDE_TEST_ALLOC_COUNTERS
            // ... and the shared free path returns the counter to zero.
            MDE_CHECK(mde_test_live_buffers() == 0u);
#endif
        }
    }

    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
