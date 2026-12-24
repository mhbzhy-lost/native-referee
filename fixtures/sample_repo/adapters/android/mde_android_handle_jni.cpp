// Stateless JNI over the uint64 engine handle (Task 1 wrappers). Every Java_mde_NativeEngine_* symbol
// below is declared by platforms/android/java/mde/NativeEngine.java (javac -h cross-checks both sides).
#include <jni.h>

#include "mde/mde_c_api.h"
#include "mde_android_utf16.hpp"

#include <cstdint>
#include <string>

namespace {

using mde_android::jstring_to_utf8;
using mde_android::utf8_to_jstring;

constexpr jint k_handle_invalid = MDE_ERR_INVALID_ARG;

uint64_t handle_id_of(jlong handle) {
    return handle > 0 && static_cast<uint64_t>(handle) < (uint64_t{1} << 53) ? static_cast<uint64_t>(handle) : 0;
}

// Timeouts arrive as signed jint milliseconds. A negative value is a caller bug and must not become a
// near-infinite uint32 wait through a naive cast.
bool timeout_of(jint timeout_ms, uint32_t* out) {
    if (timeout_ms < 0) return false;
    *out = static_cast<uint32_t>(timeout_ms);
    return true;
}

void set_handle_status(JNIEnv* env, jintArray out, jint status) {
    if (out != nullptr && env->GetArrayLength(out) >= 1) env->SetIntArrayRegion(out, 0, 1, &status);
}

// Consumes a core buffer and hands its text to Java as a local ref owned by the caller.
jstring take_handle_string(JNIEnv* env, mde_buffer_t* buffer) {
    jstring text = nullptr;
    if (buffer->data != nullptr && buffer->len > 0) text = utf8_to_jstring(env, buffer->data, buffer->len);
    mde_buffer_free(buffer);
    return text;
}

}  // namespace

extern "C" JNIEXPORT jlong JNICALL Java_mde_NativeEngine_createEngineHandle(JNIEnv* env, jclass, jstring config) {
    if (config == nullptr) return 0;
    const std::string text = jstring_to_utf8(env, config);
    return static_cast<jlong>(mde_engine_handle_create_json(text.data(), text.size()));
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_destroyEngineHandle(JNIEnv*, jclass, jlong handle) {
    // try_destroy reports a stale / unknown handle instead of silently reporting success (NativeEngine contract).
    return mde_engine_handle_try_destroy(handle_id_of(handle));
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_applyCatalogJsonHandle(JNIEnv* env, jclass, jlong handle,
                                                                                jstring catalog) {
    if (catalog == nullptr) return k_handle_invalid;
    const std::string text = jstring_to_utf8(env, catalog);
    return mde_engine_handle_apply_catalog_json(handle_id_of(handle), text.data(), text.size());
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_clearCatalogHandle(JNIEnv*, jclass, jlong handle) {
    return mde_engine_handle_clear_catalog(handle_id_of(handle));
}

extern "C" JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_isReadyHandle(JNIEnv*, jclass, jlong handle) {
    return mde_engine_handle_is_ready(handle_id_of(handle)) == 1 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_hasAbilityHandle(JNIEnv* env, jclass, jlong handle,
                                                                              jstring ability) {
    if (ability == nullptr) return JNI_FALSE;
    const std::string name = jstring_to_utf8(env, ability);
    return mde_engine_handle_has_ability(handle_id_of(handle), name.c_str()) == 1 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_invokeSyncHandle(JNIEnv* env, jclass, jlong handle,
                                                                            jstring request, jint timeout_ms,
                                                                            jintArray out_status) {
    if (request == nullptr) {
        set_handle_status(env, out_status, k_handle_invalid);
        return nullptr;
    }
    uint32_t timeout = 0;
    if (!timeout_of(timeout_ms, &timeout)) {
        set_handle_status(env, out_status, k_handle_invalid);
        return nullptr;
    }
    const std::string text = jstring_to_utf8(env, request);
    mde_buffer_t response{};
    const mde_status_t status = mde_engine_handle_invoke_sync(handle_id_of(handle), text.data(), text.size(),
                                                              timeout, &response);
    set_handle_status(env, out_status, status);
    return take_handle_string(env, &response);
}

extern "C" JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_isAbilityCallable(JNIEnv* env, jclass, jlong handle,
                                                                              jstring ability, jstring api) {
    if (ability == nullptr || api == nullptr) return JNI_FALSE;
    const std::string name = jstring_to_utf8(env, ability);
    const std::string method = jstring_to_utf8(env, api);
    return mde_engine_handle_is_ability_callable(handle_id_of(handle), name.c_str(), method.c_str()) == 1 ? JNI_TRUE
                                                                                                        : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_loadedVersion(JNIEnv* env, jclass, jlong handle,
                                                                         jstring ability, jintArray out_status) {
    if (ability == nullptr) {
        set_handle_status(env, out_status, k_handle_invalid);
        return nullptr;
    }
    const std::string name = jstring_to_utf8(env, ability);
    mde_buffer_t version{};
    const mde_status_t status = mde_engine_handle_loaded_version(handle_id_of(handle), name.c_str(), &version);
    set_handle_status(env, out_status, status);
    return take_handle_string(env, &version);
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_lastFallbackCode(JNIEnv*, jclass, jlong handle) {
    return mde_engine_handle_last_fallback_code(handle_id_of(handle));
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_lastFallbackReason(JNIEnv* env, jclass, jlong handle,
                                                                               jintArray out_status) {
    mde_buffer_t reason{};
    const mde_status_t status = mde_engine_handle_last_fallback_reason(handle_id_of(handle), &reason);
    set_handle_status(env, out_status, status);
    // An empty reason surfaces as "" so null uniquely means "stale handle".
    return status == MDE_OK ? (take_handle_string(env, &reason) ?: utf8_to_jstring(env, "", 0)) : nullptr;
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_triggerBackgroundRefresh(JNIEnv*, jclass, jlong handle,
                                                                                 jboolean force) {
    return mde_engine_handle_trigger_background_refresh(handle_id_of(handle), force == JNI_TRUE ? 1 : 0);
}
