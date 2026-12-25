#include "__PREFIX__/__PREFIX___c_api.h"

extern "C" int __PREFIX___abi_version(void) {
  return __PREFIX_UPPER___ABI_VERSION;
}

#ifdef MDE_TEST_ALLOC_COUNTERS
#include <atomic>
#include <cstddef>

namespace {
std::atomic<size_t> g_live_buffers{0};
}  // namespace

extern "C" void mde_test_note_buffer_alloc(void) {
  g_live_buffers.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void mde_test_note_buffer_free(void) {
  size_t cur = g_live_buffers.load(std::memory_order_relaxed);
  while (cur > 0 && !g_live_buffers.compare_exchange_weak(
                        cur, cur - 1, std::memory_order_relaxed)) {
  }
}

extern "C" size_t mde_test_live_buffers(void) {
  return g_live_buffers.load(std::memory_order_relaxed);
}
#endif
