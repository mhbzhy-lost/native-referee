#include "mde_internal.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" void mde_test_note_buffer_alloc(void);
extern "C" void mde_test_note_buffer_free(void);
#endif

namespace {
std::atomic<size_t> g_live_engines{0};
}  // namespace

namespace mde {

mde_status_t write_buffer(const std::string& text, mde_buffer_t* out) {
    if (out == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    out->data = nullptr;
    out->len = 0;
    char* mem = static_cast<char*>(std::malloc(text.size() + 1));
    if (mem == nullptr) {
        return MDE_ERR_INTERNAL;
    }
    if (!text.empty()) {
        std::memcpy(mem, text.data(), text.size());
    }
    mem[text.size()] = '\0';
    out->data = mem;
    out->len = text.size();
#ifdef MDE_TEST_ALLOC_COUNTERS
    mde_test_note_buffer_alloc();
#endif
    return MDE_OK;
}

void note_engine_alloc() {
    g_live_engines.fetch_add(1, std::memory_order_acq_rel);
}

void note_engine_free() {
    g_live_engines.fetch_sub(1, std::memory_order_acq_rel);
}

const CatalogEntry* CatalogSnapshot::find_ability(const std::string& name) const {
    for (const auto& entry : abilities) {
        if (entry.ability_name == name) {
            return &entry;
        }
    }
    return nullptr;
}

bool CatalogSnapshot::is_callable(const std::string& ability, const std::string& api) const {
    const CatalogEntry* entry = find_ability(ability);
    if (entry == nullptr || entry->apis.empty()) {
        return false;
    }
    for (const auto& declared : entry->apis) {
        if (declared == api) {
            return true;
        }
    }
    return false;
}

}  // namespace mde

extern "C" size_t mde_test_live_engines(void) {
    return g_live_engines.load();
}

extern "C" mde_status_t mde_buffer_copy_bytes(const char* src, size_t len, mde_buffer_t* out) {
    if (out == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (src == nullptr) {
        out->data = nullptr;
        out->len = 0;
        return MDE_ERR_INVALID_ARG;
    }
    return mde::write_buffer(std::string(src, len), out);
}
