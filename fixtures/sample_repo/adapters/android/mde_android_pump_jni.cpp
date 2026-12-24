// Stateless JNI for the Core Duplex Pump plus the async handle wrappers (Phase 2B). The Java side owns
// the engine; the thread that calls pumpPoll services HOST_* / CATALOG_FETCH / ARTIFACT_LOAD requests.
#include <jni.h>

#include "mde/mde_c_api.h"
#include "mde_android_utf16.hpp"

#include <cstdint>
#include <string>

namespace {

using mde_android::jstring_to_utf8;
using mde_android::utf8_to_jstring;

constexpr jint k_pump_invalid = MDE_ERR_INVALID_ARG;

uint64_t pump_handle_of(jlong handle) {
    return handle > 0 && static_cast<uint64_t>(handle) < (uint64_t{1} << 53) ? static_cast<uint64_t>(handle) : 0;
}

uint64_t req_id_of(jlong req_id) { return req_id > 0 ? static_cast<uint64_t>(req_id) : 0; }

// Timeouts arrive as signed jint milliseconds; a negative value is rejected instead of cast to uint32.
// (mde_android_handle_jni.cpp keeps its own copy: the JNI parity check compiles both TUs together.)
bool pump_timeout_of(jint timeout_ms, uint32_t* out) {
    if (timeout_ms < 0) return false;
    *out = static_cast<uint32_t>(timeout_ms);
    return true;
}

void set_pump_status(JNIEnv* env, jintArray out, jint status) {
    if (out != nullptr && env->GetArrayLength(out) >= 1) env->SetIntArrayRegion(out, 0, 1, &status);
}

void set_outcome(JNIEnv* env, jintArray out, jint outcome, jint fallback) {
    if (out == nullptr || env->GetArrayLength(out) < 2) return;
    const jint values[2] = {outcome, fallback};
    env->SetIntArrayRegion(out, 0, 2, values);
}

// out_info = {status, kind, req_id}: the pump side channel next to the returned payload string.
void set_info(JNIEnv* env, jlongArray out, jint status, jint kind, uint64_t req_id) {
    if (out == nullptr || env->GetArrayLength(out) < 3) return;
    const jlong values[3] = {status, kind, static_cast<jlong>(req_id)};
    env->SetLongArrayRegion(out, 0, 3, values);
}

jstring take_pump_string(JNIEnv* env, mde_buffer_t* buffer) {
    jstring text = nullptr;
    if (buffer->data != nullptr && buffer->len > 0) text = utf8_to_jstring(env, buffer->data, buffer->len);
    mde_buffer_free(buffer);
    return text;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_invokeAsync(JNIEnv* env, jclass, jlong handle,
                                                                       jstring request, jintArray out_status) {
    if (request == nullptr) {
        set_pump_status(env, out_status, k_pump_invalid);
        return nullptr;
    }
    const std::string text = jstring_to_utf8(env, request);
    mde_buffer_t call_id{};
    // No emit callback: events are published as MDE_PUMP_CALL_EVENT for the pump thread.
    const mde_status_t status =
        mde_engine_handle_invoke_async(pump_handle_of(handle), text.data(), text.size(), nullptr, nullptr, &call_id);
    set_pump_status(env, out_status, status);
    return take_pump_string(env, &call_id);
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_cancelCall(JNIEnv* env, jclass, jlong handle, jstring call_id) {
    if (call_id == nullptr) return k_pump_invalid;
    const std::string id = jstring_to_utf8(env, call_id);
    return mde_engine_handle_cancel_call(pump_handle_of(handle), id.c_str());
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_evalScript(JNIEnv* env, jclass, jlong handle,
                                                                     jstring module_key, jstring source,
                                                                     jint timeout_ms, jintArray out_status) {
    if (module_key == nullptr || source == nullptr) {
        set_pump_status(env, out_status, k_pump_invalid);
        return nullptr;
    }
    uint32_t timeout = 0;
    if (!pump_timeout_of(timeout_ms, &timeout)) {
        set_pump_status(env, out_status, k_pump_invalid);
        return nullptr;
    }
    const std::string key = jstring_to_utf8(env, module_key);
    const std::string script = jstring_to_utf8(env, source);
    mde_buffer_t error{};
    const mde_status_t status = mde_engine_handle_eval_script(pump_handle_of(handle), key.c_str(), script.data(),
                                                              script.size(), timeout, &error);
    set_pump_status(env, out_status, status);
    return take_pump_string(env, &error);
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_syncCatalog(JNIEnv* env, jclass, jlong handle, jint timeout_ms,
                                                                   jintArray out_outcome) {
    uint32_t timeout = 0;
    if (!pump_timeout_of(timeout_ms, &timeout)) {
        set_outcome(env, out_outcome, MDE_SYNC_NOT_READY, 0);
        return k_pump_invalid;
    }
    mde_sync_outcome_t outcome = MDE_SYNC_NOT_READY;
    int32_t fallback = 0;
    // Per-call fallback: captured under the same engine reference, never a racy last_fallback_code() re-read.
    const mde_status_t status = mde_engine_handle_sync_catalog_ex(pump_handle_of(handle), timeout, &outcome, &fallback);
    set_outcome(env, out_outcome, outcome, fallback);
    return status;
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpEnable(JNIEnv*, jclass, jlong handle, jboolean host,
                                                                  jboolean catalog) {
    return mde_engine_handle_pump_enable(pump_handle_of(handle), host == JNI_TRUE ? 1 : 0, catalog == JNI_TRUE ? 1 : 0);
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpEnableObservability(JNIEnv*, jclass, jlong handle,
                                                                               jboolean enable) {
    return mde_engine_handle_pump_enable_observability(pump_handle_of(handle), enable == JNI_TRUE ? 1 : 0);
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeEngine_pumpPoll(JNIEnv* env, jclass, jlong handle, jint timeout_ms,
                                                                   jlongArray out_info) {
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    mde_buffer_t payload{};
    uint32_t timeout = 0;
    if (!pump_timeout_of(timeout_ms, &timeout)) {
        set_info(env, out_info, k_pump_invalid, MDE_PUMP_NONE, 0);
        return nullptr;
    }
    const mde_status_t status = mde_engine_handle_pump_poll(pump_handle_of(handle), timeout, &kind, &req_id, &payload);
    set_info(env, out_info, status, kind, req_id);
    return take_pump_string(env, &payload);
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpReplyHost(JNIEnv* env, jclass, jlong handle, jlong req_id,
                                                                     jint status, jstring envelope) {
    if (req_id_of(req_id) == 0) return k_pump_invalid;
    const bool ok = status == MDE_OK;
    if (ok && envelope == nullptr) return k_pump_invalid;
    const std::string text = ok ? jstring_to_utf8(env, envelope) : std::string();
    return mde_engine_handle_pump_reply_host(pump_handle_of(handle), req_id_of(req_id), static_cast<mde_status_t>(status),
                                             ok ? text.data() : nullptr, ok ? text.size() : 0);
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpReplyCatalog(JNIEnv* env, jclass, jlong handle,
                                                                        jlong req_id, jint outcome, jint fallback_code,
                                                                        jstring catalog) {
    const std::string text = catalog != nullptr ? jstring_to_utf8(env, catalog) : std::string();
    return mde_engine_handle_pump_reply_catalog(pump_handle_of(handle), req_id_of(req_id),
                                                static_cast<mde_sync_outcome_t>(outcome), fallback_code, text.data(),
                                                text.size());
}

extern "C" JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpReplyArtifact(JNIEnv* env, jclass, jlong handle,
                                                                         jlong req_id, jint status, jstring script) {
    const bool ok = status == MDE_OK;
    const std::string text = ok && script != nullptr ? jstring_to_utf8(env, script) : std::string();
    return mde_engine_handle_pump_reply_artifact(pump_handle_of(handle), req_id_of(req_id),
                                                 static_cast<mde_status_t>(status), ok ? text.data() : nullptr,
                                                 ok ? text.size() : 0);
}
