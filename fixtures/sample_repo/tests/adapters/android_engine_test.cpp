// Phase 2A Task 5: Android JNI engine glue. Replays the 12 frozen engine vectors through the
// Java_mde_NativeEngine_* exports (UTF-16 only, core-managed jlong handles) and pins Review Focus #5.
#include <jni.h>

#include "../shims/phase2a_ffi_replay.hpp"
#include "../../adapters/android/mde_android_utf16.hpp"
#include "mde_check.h"

#include <cstdint>
#include <string>
#include <vector>

extern "C" {
JNIEXPORT jlong JNICALL Java_mde_NativeEngine_create(JNIEnv*, jclass, jstring config_json);
JNIEXPORT void JNICALL Java_mde_NativeEngine_destroy(JNIEnv*, jclass, jlong handle);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_applyCatalogJson(JNIEnv*, jclass, jlong handle, jstring catalog_json);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_clearCatalog(JNIEnv*, jclass, jlong handle);
JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_isReady(JNIEnv*, jclass, jlong handle);
JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_hasAbility(JNIEnv*, jclass, jlong handle, jstring ability);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_invokeSync(JNIEnv*, jclass, jlong handle, jstring request_json,
                                                          jint timeout_ms, jintArray out_status);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_lastFallbackReason(JNIEnv*, jclass, jlong handle, jintArray out_status);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_triggerBackgroundRefresh(JNIEnv*, jclass, jlong handle, jboolean force);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpEnableObservability(JNIEnv*, jclass, jlong handle, jboolean enable);
}

namespace {

std::string jstring_to_utf8(JNIEnv* env, jstring s) {
    if (s == nullptr) return std::string();
    const jsize len = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    std::string out = (chars != nullptr) ? mde_android::utf16_to_utf8(chars, len) : std::string();
    env->ReleaseStringChars(s, chars);
    return out;
}

jstring utf8_to_jstring(JNIEnv* env, const std::string& utf8) {
    const std::vector<jchar> u16 = mde_android::utf8_to_utf16(utf8.data(), utf8.size());
    return env->NewString(u16.data(), static_cast<jsize>(u16.size()));
}

// Drives the vector replay through the JNI exports only (every jstring is UTF-16 code units).
struct Transport {
    JNIEnv* env;
    jintArray status_arr;

    bool create(const std::string& config_json, jlong& h) {
        jstring cfg = utf8_to_jstring(env, config_json);
        h = Java_mde_NativeEngine_create(env, nullptr, cfg);
        env->DeleteLocalRef(cfg);
        return h > 0;
    }
    int32_t set_host_port(jlong h, const mde_host_capability_port_t* port) {
        return mde_engine_handle_set_host_port(static_cast<uint64_t>(h), port);
    }
    int32_t apply(jlong h, const std::string& catalog) {
        jstring js = utf8_to_jstring(env, catalog);
        const int32_t st = Java_mde_NativeEngine_applyCatalogJson(env, nullptr, h, js);
        env->DeleteLocalRef(js);
        return st;
    }
    int32_t clear(jlong h) { return Java_mde_NativeEngine_clearCatalog(env, nullptr, h); }
    int32_t is_ready(jlong h) { return Java_mde_NativeEngine_isReady(env, nullptr, h) == JNI_TRUE ? 1 : 0; }
    int32_t has_ability(jlong h, const std::string& ability) {
        jstring js = utf8_to_jstring(env, ability);
        const int32_t r = Java_mde_NativeEngine_hasAbility(env, nullptr, h, js) == JNI_TRUE ? 1 : 0;
        env->DeleteLocalRef(js);
        return r;
    }
    int32_t invoke(jlong h, const std::string& request, uint32_t timeout, std::string* out) {
        jstring req = utf8_to_jstring(env, request);
        jstring resp = Java_mde_NativeEngine_invokeSync(env, nullptr, h, req, static_cast<jint>(timeout), status_arr);
        env->DeleteLocalRef(req);
        jint status = -1;
        env->GetIntArrayRegion(status_arr, 0, 1, &status);
        if (resp != nullptr) {
            *out = jstring_to_utf8(env, resp);
            env->DeleteLocalRef(resp);
        }
        return status;
    }
    void destroy(jlong h) { Java_mde_NativeEngine_destroy(env, nullptr, h); }
};

bool has_adjacent_pair(JNIEnv* env, jstring s, jchar first, jchar second) {
    const jsize len = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    bool found = false;
    for (jsize i = 0; chars != nullptr && i + 1 < len; ++i) {
        if (chars[i] == first && chars[i + 1] == second) found = true;
    }
    env->ReleaseStringChars(s, chars);
    return found;
}

} // namespace

int main(int, char** argv) {
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json");
    JNIEnv* env = mde_jni_test_create_env();
    Transport t{env, env->NewIntArray(1)};

    // Review Focus #5: forged / stale / zero jlong handles never crash; they map to INVALID_ARG / JNI_FALSE.
    MDE_CHECK(Java_mde_NativeEngine_isReady(env, nullptr, 0) == JNI_FALSE);
    MDE_CHECK(Java_mde_NativeEngine_isReady(env, nullptr, 999999) == JNI_FALSE);
    MDE_CHECK(Java_mde_NativeEngine_isReady(env, nullptr, -1) == JNI_FALSE);
    MDE_CHECK(Java_mde_NativeEngine_hasAbility(env, nullptr, 999999, nullptr) == JNI_FALSE);
    MDE_CHECK(Java_mde_NativeEngine_clearCatalog(env, nullptr, 999999) == MDE_ERR_INVALID_ARG);
    Java_mde_NativeEngine_destroy(env, nullptr, 999999);
    {
        jstring req = utf8_to_jstring(env, "{\"call_id\":\"forged\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{}}");
        MDE_CHECK(Java_mde_NativeEngine_invokeSync(env, nullptr, 999999, req, 200, t.status_arr) == nullptr);
        jint status = -1;
        env->GetIntArrayRegion(t.status_arr, 0, 1, &status);
        MDE_CHECK(status == MDE_ERR_INVALID_ARG);
        // 0-length out_status array: no write and no pending JNI exception.
        jintArray empty = env->NewIntArray(0);
        MDE_CHECK(Java_mde_NativeEngine_invokeSync(env, nullptr, 999999, req, 200, empty) == nullptr);
        MDE_CHECK(env->ExceptionCheck() == JNI_FALSE);
        env->DeleteLocalRef(empty);
        env->DeleteLocalRef(req);
        MDE_CHECK(Java_mde_NativeEngine_invokeSync(env, nullptr, 0, nullptr, 200, t.status_arr) == nullptr);
    }
    MDE_CHECK(env->ExceptionCheck() == JNI_FALSE);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 1); /* only the shared status array remains */
    MDE_CHECK(mde_jni_test_live_global_refs(env) == 0);

    // Shared transcoding helpers: a 4-byte UTF-8 sequence becomes a UTF-16 surrogate pair and back.
    const std::vector<jchar> rocket = mde_android::utf8_to_utf16("\xF0\x9F\x9A\x80", 4);
    MDE_CHECK(rocket.size() == 2 && rocket[0] == 0xD83D && rocket[1] == 0xDE80);
    MDE_CHECK(mde_android::utf16_to_utf8(rocket.data(), 2) == "\xF0\x9F\x9A\x80");

    const std::string vectors_path = "spec/vectors/phase2a_engine_vectors.json";
    mini_json::Value vectors;
    MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(vectors_path), vectors) && vectors.is_array());
    if (vectors.is_array()) {
        // Review Focus #5: raw 4-byte UTF-8 emoji survives the UTF-16 round trip through the engine.
        const std::string catalog = vectors.as_array()[0].find("setup_catalogs")->as_array()[0].as_string();
        const std::string emoji_request =
            "{\"call_id\":\"emoji\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{\"text\":\"hello 🚀 引擎\"}}";
        jlong h = 0;
        MDE_CHECK(t.create(mini_json::dump(*vectors.as_array()[0].find("config")), h));
        MDE_CHECK(t.apply(h, catalog) == 0);
        jstring req = utf8_to_jstring(env, emoji_request);
        const std::vector<jchar> rocket_pair = mde_android::utf8_to_utf16("🚀", 4);
        const std::vector<jchar> yinqing = mde_android::utf8_to_utf16("引擎", 6);
        MDE_CHECK(rocket_pair.size() == 2 && has_adjacent_pair(env, req, rocket_pair[0], rocket_pair[1]));
        MDE_CHECK(yinqing.size() == 2 && has_adjacent_pair(env, req, yinqing[0], yinqing[1])); /* BMP pair */
        jstring resp = Java_mde_NativeEngine_invokeSync(env, nullptr, h, req, 200, t.status_arr);
        MDE_CHECK(resp != nullptr);
        mini_json::Value envelope;
        MDE_CHECK(resp != nullptr && mde_replay::parse_json(jstring_to_utf8(env, resp), envelope));
        const mini_json::Value expected = mde_replay::parse_json("{\"echo\":{\"text\":\"hello 🚀 引擎\"}}");
        MDE_CHECK(envelope.find("data") != nullptr && mde_replay::json_equal(*envelope.find("data"), expected));
        if (resp != nullptr) env->DeleteLocalRef(resp);
        env->DeleteLocalRef(req);
        t.destroy(h);
        MDE_CHECK(Java_mde_NativeEngine_isReady(env, nullptr, h) == JNI_FALSE); /* destroyed handle */
        MDE_CHECK(mde_test_live_engines() == 0u);
    }

    // Phase 2C-1 parity: reason + background refresh through the handle only.
    {
        const std::string cfg = mini_json::dump(*vectors.as_array()[0].find("config"));
        jlong h = 0;
        MDE_CHECK(t.create(cfg, h));
        jintArray status_arr = env->NewIntArray(1);
        MDE_CHECK(Java_mde_NativeEngine_lastFallbackReason(env, nullptr, 0, status_arr) == nullptr);
        jint status = -1;
        env->GetIntArrayRegion(status_arr, 0, 1, &status);
        MDE_CHECK(status == MDE_ERR_INVALID_ARG);
        MDE_CHECK(Java_mde_NativeEngine_triggerBackgroundRefresh(env, nullptr, 0, JNI_TRUE) == MDE_ERR_INVALID_ARG);
        jstring reason = Java_mde_NativeEngine_lastFallbackReason(env, nullptr, h, status_arr);
        env->GetIntArrayRegion(status_arr, 0, 1, &status);
        MDE_CHECK(status == MDE_OK && reason != nullptr && env->GetStringLength(reason) == 0);
        MDE_CHECK(Java_mde_NativeEngine_triggerBackgroundRefresh(env, nullptr, h, JNI_TRUE) == MDE_ERR_NOT_READY);
        MDE_CHECK(Java_mde_NativeEngine_pumpEnableObservability(env, nullptr, 0, JNI_TRUE) == MDE_ERR_INVALID_ARG);
        MDE_CHECK(Java_mde_NativeEngine_pumpEnableObservability(env, nullptr, h, JNI_TRUE) == MDE_OK);
        MDE_CHECK(Java_mde_NativeEngine_pumpEnableObservability(env, nullptr, h, JNI_FALSE) == MDE_OK);
        if (reason != nullptr) env->DeleteLocalRef(reason);
        env->DeleteLocalRef(status_arr);
        t.destroy(h);
        MDE_CHECK(Java_mde_NativeEngine_pumpEnableObservability(env, nullptr, h, JNI_TRUE) == MDE_ERR_INVALID_ARG);
        MDE_CHECK(mde_test_live_engines() == 0u);
    }

    mde_ffi::replay_file<Transport, jlong>(vectors_path, t);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 1);
    MDE_CHECK(mde_jni_test_live_global_refs(env) == 0);
    env->DeleteLocalRef(t.status_arr);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 0);
    mde_jni_test_destroy_env(env);
    MDE_CHECK(mde_test_live_buffers() == 0u);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
