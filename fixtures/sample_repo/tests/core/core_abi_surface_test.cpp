#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"

#include "../../core/src/mde_internal.hpp"

#include <fstream>
#include <memory>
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

// Freezes the public C99 ABI surface: status codes, outcome / event kinds, the buffer helpers that
// every mde_buffer_t flows through, and the two concurrency primitives shared by catalog + actor.
int main(int argc, char** argv) {
    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) {
        vectors_path = argv[1];
    }

    /* ---- frozen numeric status surface ---- */
    MDE_CHECK(mde_abi_version() == 1u);
    MDE_CHECK(MDE_OK == 0);
    MDE_CHECK(MDE_ERR_INVALID_ARG == 1);
    MDE_CHECK(MDE_ERR_MALFORMED_JSON == 2);
    MDE_CHECK(MDE_ERR_INTERNAL == 3);
    MDE_CHECK(MDE_ERR_NOT_READY == 4);
    MDE_CHECK(MDE_ERR_NOT_FOUND == 5);
    MDE_CHECK(MDE_ERR_TIMEOUT == 6);
    MDE_CHECK(MDE_ERR_REENTRANT == 7);
    MDE_CHECK(MDE_ERR_CANCELLED == 8);
    MDE_CHECK(MDE_ERR_SUPERSEDED == 9);
    MDE_CHECK(MDE_ERR_JS_EXCEPTION == 10);
    MDE_CHECK(MDE_ERR_ENGINE_STOPPED == 11);
    MDE_CHECK(MDE_ERR_HOST_BRIDGE == 12);
    MDE_CHECK(MDE_SYNC_OK == 0);
    MDE_CHECK(MDE_SYNC_NO_DELIVERY == 1);
    MDE_CHECK(MDE_SYNC_NOT_READY == 2);
    MDE_CHECK(MDE_SYNC_DOWNLOAD_FAILED == 3);
    MDE_CHECK(MDE_EVENT_NAMED == 0);
    MDE_CHECK(MDE_EVENT_RESULT == 1);
    MDE_CHECK(MDE_EVENT_ERROR == 2);
    MDE_CHECK(sizeof(mde_buffer_t) == sizeof(char*) + sizeof(size_t));

    /* ---- buffer helpers: every handed-out mde_buffer_t is registered exactly once ---- */
    mde_buffer_t bad{};
    MDE_CHECK(mde_buffer_copy_bytes(nullptr, 0, &bad) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(bad.data == nullptr && bad.len == 0);
    MDE_CHECK(mde_buffer_copy_bytes("abc", 3, nullptr) == MDE_ERR_INVALID_ARG);

    mde_buffer_t buf{};
    MDE_CHECK(mde_buffer_copy_bytes("ab\0c", 4, &buf) == MDE_OK);
    MDE_CHECK(buf.data != nullptr && buf.len == 4 && buf.data[4] == '\0');
    mde_buffer_t buf2{};
    MDE_CHECK(mde::write_buffer(std::string("xyz", 3), &buf2) == MDE_OK);
    MDE_CHECK(buf2.data != nullptr && buf2.len == 3);
    MDE_CHECK(mde::write_buffer(std::string("q"), nullptr) == MDE_ERR_INVALID_ARG);
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 2u);
#endif
    mde_buffer_free(&buf);
    mde_buffer_free(&buf2);
    MDE_CHECK(buf.data == nullptr && buf.len == 0);
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0u);
#endif

    /* ---- engine counter hooks ---- */
    MDE_CHECK(mde_test_live_engines() == 0u);
    mde::note_engine_alloc();
    MDE_CHECK(mde_test_live_engines() == 1u);
    mde::note_engine_free();
    MDE_CHECK(mde_test_live_engines() == 0u);

    /* ---- SnapshotCell: lock-free readers vs. one writer ---- */
    mde::SnapshotCell<mde::CatalogSnapshot> cell;
    MDE_CHECK(cell.load() == nullptr);
    auto snap = std::make_shared<mde::CatalogSnapshot>();
    snap->accepted = true;
    snap->has_base = true;
    snap->base.semver = "1.2.3";
    cell.store(snap);
    MDE_CHECK(cell.load() != nullptr && cell.load()->base.semver == "1.2.3");
    auto other = std::make_shared<mde::CatalogSnapshot>();
    other->accepted = true;
    cell.store(other);
    MDE_CHECK(cell.load() != nullptr && cell.load()->has_base == false);
    MDE_CHECK(snap->base.semver == "1.2.3"); /* the old generation stays alive for its holder */
    cell.store(nullptr);
    MDE_CHECK(cell.load() == nullptr);

    /* ---- TicketRegistry: register -> lookup -> expiry -> unregister, once per smoke vector ---- */
    mde::TicketRegistry<int> reg;
    MDE_CHECK(reg.lock(0) == nullptr);
    MDE_CHECK(reg.lock(1) == nullptr);
    MDE_CHECK(reg.size() == 0u);

    std::string raw = read_file_all(vectors_path);
    MDE_CHECK(!raw.empty());
    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());
    uint64_t prev_id = 0;
    if (root.is_array()) {
        int index = 0;
        for (const auto& item : root.as_array()) {
            (void)item;
            MDE_RECORD_VECTOR();
            auto ticket = std::make_shared<int>(index);
            ++index;
            const uint64_t id = reg.add(ticket);
            MDE_CHECK(id != 0u);
            MDE_CHECK(id > prev_id); /* ids are monotonic and never reused */
            prev_id = id;
            MDE_CHECK(reg.size() == 1u);
            MDE_CHECK(reg.lock(id) == ticket);
            ticket.reset(); /* holder drops its shared_ptr: the weak entry expires */
            MDE_CHECK(reg.lock(id) == nullptr);
            MDE_CHECK(reg.size() == 0u);
            reg.remove(id); /* removing an expired / unknown id is a no-op */
            reg.remove(id);
            MDE_CHECK(reg.lock(id) == nullptr);

            auto again = std::make_shared<int>(7);
            const uint64_t id2 = reg.add(again);
            MDE_CHECK(id2 > id);
            auto relock = reg.lock(id2);
            MDE_CHECK(relock != nullptr && *relock == 7); /* the holder keeps the ticket lockable ... */
            auto relock2 = reg.lock(id2);
            MDE_CHECK(relock2 != nullptr && relock2 == relock);
            relock.reset();
            relock2.reset();
            reg.remove(id2); /* ... until it is unregistered */
            MDE_CHECK(reg.lock(id2) == nullptr);
            MDE_CHECK(reg.size() == 0u);
            const uint64_t id3 = reg.add(again);
            again.reset(); /* registry holds only weak refs: expiry purges the entry */
            MDE_CHECK(reg.size() == 0u);
            MDE_CHECK(reg.lock(id3) == nullptr);
        }
    }

#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0u);
#endif
    MDE_CHECK(mde_test_live_engines() == 0u);

    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
