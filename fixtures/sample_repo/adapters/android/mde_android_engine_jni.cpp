// Android JNI engine glue (Spec §4.6): stateless exports over core-managed uint64_t handles cast to jlong,
// so forged / stale handles resolve to INVALID_ARG / JNI_FALSE instead of dereferencing raw pointers.
#include <jni.h>

#include "mde_android_utf16.hpp"
#include "mde/mde_c_api.h"

#include <cstdint>
#include <string>

namespace {

using mde_android::jstring_to_utf8;
using mde_android::utf8_to_jstring;

constexpr jint k_invalid = static_cast<jint>(MDE_ERR_INVALID_ARG);

// Forged / stale / zero ids become 0, which every handle entry rejects with INVALID_ARG (nothing is retained).
uint64_t handle_of(jlong handle) {
    return (handle > 0 && static_cast<uint64_t>(handle) < (1ull << 53)) ? static_cast<uint64_t>(handle) : 0;
}

// Writes the status only when the caller provided a non-empty array (0-length arrays must stay untouched).
void set_status(JNIEnv* env, jintArray out_status, jint status) {
    if (env == nullptr || out_status == nullptr || env->GetArrayLength(out_status) < 1) return;
    env->SetIntArrayRegion(out_status, 0, 1, &status);
}

} // namespace

extern "C" JNIEXPORT jlong JNICALL Java_mde_NativeEngine_create(JNIEnv* env, jclass, jstring config_json) {
    if (config_json == nullptr) return 0; /* no engine without a config */
    const std::string config = jstring_to_utf8(env, config_json);
    return static_cast<jlong>(mde_engine_handle_create_json(config.data(), config.size()));
}

extern "C" JNIEXPORT void JNICALL Java_mde_NativeEngine_destroy(JNIEnv*, jclass, jlong handle) {
    (void)mde_engine_handle_try_destroy(handle_of(handle));
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_applyCatalogJson(JNIEnv* env, jclass, jlong handle,
                                                                        jstring catalog_json) {
    if (catalog_json == nullptr) return k_invalid;
    const std::string catalog = jstring_to_utf8(env, catalog_json);
    return static_cast<jint>(mde_engine_handle_apply_catalog_json(handle_of(handle), catalog.data(), catalog.size()));
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_clearCatalog(JNIEnv*, jclass, jlong handle) {
    return static_cast<jint>(mde_engine_handle_clear_catalog(handle_of(handle)));
}

extern "C" JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_isReady(JNIEnv*, jclass, jlong handle) {
    return (mde_engine_handle_is_ready(handle_of(handle)) != 0) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_hasAbility(JNIEnv* env, jclass, jlong handle,
                                                                      jstring ability) {
    if (ability == nullptr) return JNI_FALSE;
    const std::string name = jstring_to_utf8(env, ability);
    return (mde_engine_handle_has_ability(handle_of(handle), name.c_str()) != 0) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_invokeSync(JNIEnv* env, jclass, jlong handle,
                                                                    jstring request_json, jint timeout_ms,
                                                                    jintArray out_status) {
    if (request_json == nullptr) {
        set_status(env, out_status, k_invalid);
        return nullptr;
    }
    const std::string request = jstring_to_utf8(env, request_json);
    const uint32_t timeout = (timeout_ms > 0) ? static_cast<uint32_t>(timeout_ms) : 0u;
    mde_buffer_t response{};
    const mde_status_t status =
        mde_engine_handle_invoke_sync(handle_of(handle), request.data(), request.size(), timeout, &response);
    set_status(env, out_status, static_cast<jint>(status));
    jstring result = nullptr;
    if (response.data != nullptr) {
        result = utf8_to_jstring(env, response.data, response.len);
        mde_buffer_free(&response);
    }
    return result;
}
