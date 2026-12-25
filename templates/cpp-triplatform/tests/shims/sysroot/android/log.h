#ifndef MDE_HOST_SYSROOT_ANDROID_LOG_H
#define MDE_HOST_SYSROOT_ANDROID_LOG_H

#include <cstdarg>

typedef enum android_LogPriority {
    ANDROID_LOG_UNKNOWN = 0,
    ANDROID_LOG_DEFAULT = 1,
    ANDROID_LOG_VERBOSE = 2,
    ANDROID_LOG_DEBUG = 3,
    ANDROID_LOG_INFO = 4,
    ANDROID_LOG_WARN = 5,
    ANDROID_LOG_ERROR = 6,
    ANDROID_LOG_FATAL = 7
} android_LogPriority;

inline int __android_log_print(int, const char*, const char*, ...) {
    return 0;
}

#endif /* MDE_HOST_SYSROOT_ANDROID_LOG_H */
