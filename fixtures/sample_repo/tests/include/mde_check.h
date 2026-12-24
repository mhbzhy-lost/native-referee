#ifndef MDE_CHECK_H
#define MDE_CHECK_H

#include <cstdio>

static int mde_test_vectors_run_ = 0;
static int mde_test_checks_run_ = 0;
static int mde_test_failures_ = 0;
static const char* mde_test_vector_file_ = nullptr;

#define MDE_CHECK(expr)                                                                 \
    do {                                                                                \
        ++mde_test_checks_run_;                                                         \
        if (!(expr)) {                                                                  \
            ++mde_test_failures_;                                                       \
            std::fprintf(stderr, "%s:%d:1: error: MDE_CHECK failed: %s\n",              \
                         __FILE__, __LINE__, #expr);                                    \
        }                                                                               \
    } while (0)

#define MDE_RECORD_VECTOR()                                                             \
    do {                                                                                \
        ++mde_test_vectors_run_;                                                        \
    } while (0)

/*
 * Declares the golden vector file this test consumes (repo-relative, must live under
 * spec/vectors/). cxx_runner cross-checks vectors_run == len(json file) instead of the
 * default chassis_smoke_vectors.json count. Call it once before MDE_PRINT_STATS().
 */
#define MDE_SET_VECTOR_FILE(path)                                                        \
    do {                                                                                \
        mde_test_vector_file_ = (path);                                                 \
    } while (0)

#define MDE_PRINT_STATS()                                                               \
    do {                                                                                \
        if (mde_test_vector_file_ != nullptr) {                                         \
            std::printf("[MDE_VECTOR_FILE] %s\n", mde_test_vector_file_);               \
        }                                                                               \
        std::printf("[MDE_TEST_STATS] vectors_run=%d checks_run=%d failures=%d\n",      \
                    mde_test_vectors_run_, mde_test_checks_run_, mde_test_failures_);   \
    } while (0)

#define MDE_TEST_EXIT_CODE() (mde_test_failures_ == 0 ? 0 : 1)

#endif /* MDE_CHECK_H */
