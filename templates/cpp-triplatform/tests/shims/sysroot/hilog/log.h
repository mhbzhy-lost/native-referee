#ifndef MDE_HOST_SYSROOT_HILOG_LOG_H
#define MDE_HOST_SYSROOT_HILOG_LOG_H

#include <stdarg.h>

typedef enum LogType {
    LOG_APP = 0,
    LOG_INIT = 1,
    LOG_CORE = 3,
    LOG_KMSG = 4,
    LOG_ONLY_PRERELEASE = 5
} LogType;

typedef enum LogLevel {
    LOG_DEBUG = 3,
    LOG_INFO = 4,
    LOG_WARN = 5,
    LOG_ERROR = 6,
    LOG_FATAL = 7
} LogLevel;

#ifdef __cplusplus
extern "C" {
#endif

static inline int OH_LOG_Print(LogType, LogLevel, unsigned int, const char*, const char*, ...) {
    return 0;
}

#ifdef __cplusplus
}
#endif

#ifndef LOG_DOMAIN
#define LOG_DOMAIN 0x0000
#endif

#ifndef LOG_TAG
#define LOG_TAG "app"
#endif

#define OH_LOG_DEBUG(type, ...) ((void)OH_LOG_Print((type), LOG_DEBUG, LOG_DOMAIN, LOG_TAG, __VA_ARGS__))
#define OH_LOG_INFO(type, ...) ((void)OH_LOG_Print((type), LOG_INFO, LOG_DOMAIN, LOG_TAG, __VA_ARGS__))
#define OH_LOG_WARN(type, ...) ((void)OH_LOG_Print((type), LOG_WARN, LOG_DOMAIN, LOG_TAG, __VA_ARGS__))
#define OH_LOG_ERROR(type, ...) ((void)OH_LOG_Print((type), LOG_ERROR, LOG_DOMAIN, LOG_TAG, __VA_ARGS__))
#define OH_LOG_FATAL(type, ...) ((void)OH_LOG_Print((type), LOG_FATAL, LOG_DOMAIN, LOG_TAG, __VA_ARGS__))

#endif /* MDE_HOST_SYSROOT_HILOG_LOG_H */
