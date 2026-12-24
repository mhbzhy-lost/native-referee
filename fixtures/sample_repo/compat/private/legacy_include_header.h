#ifdef __cplusplus

#ifndef COMPAT_DYNAMIC_ENGINE_LEGACY_INCLUDE_HEADER_H
#define COMPAT_DYNAMIC_ENGINE_LEGACY_INCLUDE_HEADER_H

#if defined(HOST_OS_IOS) || (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)
#if __has_include(<Legacy/quickjs.h>)
#include <Legacy/quickjs.h>
#else
#include "quickjs.h"
#endif
#elif defined(HOST_OS_ANDROID)
#if __has_include(<Legacy/quickjs-export.h>)
#include <Legacy/quickjs-export.h>
#elif __has_include(<quickjs-export.h>)
#include <quickjs-export.h>
#else
#include "quickjs.h"
#endif
#elif defined(HOST_OS_OHOS)
#if __has_include(<Legacy/quickjs-export.h>)
#include <Legacy/quickjs-export.h>
#else
#include "quickjs.h"
#endif
#else
#if __has_include(<Legacy/quickjs.h>)
#include <Legacy/quickjs.h>
#else
#include "quickjs.h"
#endif
#endif

#endif // COMPAT_DYNAMIC_ENGINE_LEGACY_INCLUDE_HEADER_H

#endif // __cplusplus
