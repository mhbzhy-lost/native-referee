// Phase 2B Task 4: replays the 12 QuickJS vectors through the stateless Android handle + pump JNI
// (adapters/android/mde_android_handle_jni.cpp, mde_android_pump_jni.cpp) on the sysroot JNI shim.
#include <jni.h>

#include <cstdint>
#include <string>
#include <vector>

#include "../shims/phase2b_ffi_replay.hpp"
#include "../../adapters/android/mde_android_utf16.hpp"

// Mirrors platforms/android/java/mde/NativeEngine.java.
extern "C" {
JNIEXPORT jlong JNICALL Java_mde_NativeEngine_createEngineHandle(JNIEnv*, jclass, jstring);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_destroyEngineHandle(JNIEnv*, jclass, jlong);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_applyCatalogJsonHandle(JNIEnv*, jclass, jlong, jstring);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_clearCatalogHandle(JNIEnv*, jclass, jlong);
JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_isReadyHandle(JNIEnv*, jclass, jlong);
JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_hasAbilityHandle(JNIEnv*, jclass, jlong, jstring);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_invokeSyncHandle(JNIEnv*, jclass, jlong, jstring, jint, jintArray);
JNIEXPORT jboolean JNICALL Java_mde_NativeEngine_isAbilityCallable(JNIEnv*, jclass, jlong, jstring, jstring);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_loadedVersion(JNIEnv*, jclass, jlong, jstring, jintArray);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_lastFallbackCode(JNIEnv*, jclass, jlong);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_invokeAsync(JNIEnv*, jclass, jlong, jstring, jintArray);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_cancelCall(JNIEnv*, jclass, jlong, jstring);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_evalScript(JNIEnv*, jclass, jlong, jstring, jstring, jint, jintArray);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_syncCatalog(JNIEnv*, jclass, jlong, jint, jintArray);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpEnable(JNIEnv*, jclass, jlong, jboolean, jboolean);
JNIEXPORT jstring JNICALL Java_mde_NativeEngine_pumpPoll(JNIEnv*, jclass, jlong, jint, jlongArray);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpReplyHost(JNIEnv*, jclass, jlong, jlong, jint, jstring);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpReplyCatalog(JNIEnv*, jclass, jlong, jlong, jint, jint, jstring);
JNIEXPORT jint JNICALL Java_mde_NativeEngine_pumpReplyArtifact(JNIEnv*, jclass, jlong, jlong, jint, jstring);
}

namespace {

using mde_android::jstring_to_utf8;
using mde_android::utf8_to_utf16;
using mde_pump_ffi::Message;

jstring to_jstring(JNIEnv* env, const std::string& text) {
    const std::vector<jchar> u16 = utf8_to_utf16(text.data(), text.size());
    return env->NewString(u16.data(), static_cast<jsize>(u16.size()));
}

std::string take(JNIEnv* env, jstring text) {
    if (text == nullptr) return std::string();
    const std::string out = jstring_to_utf8(env, text);
    env->DeleteLocalRef(text);
    return out;
}

struct Transport {
    JNIEnv* env = nullptr;
    jintArray status_arr = nullptr;   // shared scratch: out_status[0]
    jintArray outcome_arr = nullptr;  // shared scratch: out_outcome[0..1]
    jlongArray info_arr = nullptr;    // shared scratch: out_info[0..2]

    jint status() const {
        jint out = -1;
        env->GetIntArrayRegion(status_arr, 0, 1, &out);
        return out;
    }

    bool create(const std::string& config, jlong& out) {
        jstring js = to_jstring(env, config);
        out = Java_mde_NativeEngine_createEngineHandle(env, nullptr, js);
        env->DeleteLocalRef(js);
        return out != 0;
    }
    int32_t apply(jlong h, const std::string& catalog) {
        jstring js = to_jstring(env, catalog);
        const jint out = Java_mde_NativeEngine_applyCatalogJsonHandle(env, nullptr, h, js);
        env->DeleteLocalRef(js);
        return out;
    }
    int32_t clear(jlong h) { return Java_mde_NativeEngine_clearCatalogHandle(env, nullptr, h); }
    int32_t is_ready(jlong h) { return Java_mde_NativeEngine_isReadyHandle(env, nullptr, h) == JNI_TRUE ? 1 : 0; }
    int32_t has_ability(jlong h, const std::string& ability) {
        jstring js = to_jstring(env, ability);
        const jboolean out = Java_mde_NativeEngine_hasAbilityHandle(env, nullptr, h, js);
        env->DeleteLocalRef(js);
        return out == JNI_TRUE ? 1 : 0;
    }
    int32_t is_ability_callable(jlong h, const std::string& ability, const std::string& api) {
        jstring a = to_jstring(env, ability);
        jstring b = to_jstring(env, api);
        const jboolean out = Java_mde_NativeEngine_isAbilityCallable(env, nullptr, h, a, b);
        env->DeleteLocalRef(a);
        env->DeleteLocalRef(b);
        return out == JNI_TRUE ? 1 : 0;
    }
    int32_t last_fallback_code(jlong h) { return Java_mde_NativeEngine_lastFallbackCode(env, nullptr, h); }
    int32_t loaded_version(jlong h, const std::string& ability, std::string* out) {
        jstring js = to_jstring(env, ability);
        *out = take(env, Java_mde_NativeEngine_loadedVersion(env, nullptr, h, js, status_arr));
        env->DeleteLocalRef(js);
        return status();
    }
    int32_t eval_script(jlong h, const std::string& key, const std::string& source, uint32_t timeout, std::string* out) {
        jstring k = to_jstring(env, key);
        jstring s = to_jstring(env, source);
        *out = take(env, Java_mde_NativeEngine_evalScript(env, nullptr, h, k, s, static_cast<jint>(timeout), status_arr));
        env->DeleteLocalRef(k);
        env->DeleteLocalRef(s);
        return status();
    }
    int32_t invoke_sync(jlong h, const std::string& request, uint32_t timeout, std::string* out) {
        jstring js = to_jstring(env, request);
        *out = take(env, Java_mde_NativeEngine_invokeSyncHandle(env, nullptr, h, js, static_cast<jint>(timeout), status_arr));
        env->DeleteLocalRef(js);
        return status();
    }
    int32_t invoke_async(jlong h, const std::string& request, std::string* out) {
        jstring js = to_jstring(env, request);
        *out = take(env, Java_mde_NativeEngine_invokeAsync(env, nullptr, h, js, status_arr));
        env->DeleteLocalRef(js);
        return status();
    }
    int32_t cancel_call(jlong h, const std::string& call_id) {
        jstring js = to_jstring(env, call_id);
        const jint out = Java_mde_NativeEngine_cancelCall(env, nullptr, h, js);
        env->DeleteLocalRef(js);
        return out;
    }
    int32_t sync_catalog(jlong h, uint32_t timeout, int32_t* outcome, int32_t* fallback) {
        const jint status =
            Java_mde_NativeEngine_syncCatalog(env, nullptr, h, static_cast<jint>(timeout), outcome_arr);
        jint values[2] = {-1, -1};
        env->GetIntArrayRegion(outcome_arr, 0, 2, values);
        *outcome = values[0];
        *fallback = values[1];
        return status;
    }
    int32_t pump_enable(jlong h, bool host, bool catalog) {
        return Java_mde_NativeEngine_pumpEnable(env, nullptr, h, host ? JNI_TRUE : JNI_FALSE,
                                                catalog ? JNI_TRUE : JNI_FALSE);
    }
    Message pump_poll(jlong h, uint32_t timeout) {
        Message m;
        jstring payload = Java_mde_NativeEngine_pumpPoll(env, nullptr, h, static_cast<jint>(timeout), info_arr);
        jlong info[3] = {};
        env->GetLongArrayRegion(info_arr, 0, 3, info);
        m.status = static_cast<int32_t>(info[0]);
        m.kind = static_cast<int32_t>(info[1]);
        m.req_id = static_cast<uint64_t>(info[2]);
        m.payload = take(env, payload);
        return m;
    }
    int32_t pump_reply_host(jlong h, uint64_t req_id, int32_t status, const std::string& envelope) {
        jstring js = to_jstring(env, envelope);
        const jint out = Java_mde_NativeEngine_pumpReplyHost(env, nullptr, h, static_cast<jlong>(req_id), status, js);
        env->DeleteLocalRef(js);
        return out;
    }
    int32_t pump_reply_catalog(jlong h, uint64_t req_id, int32_t outcome, int32_t fallback, const std::string& json) {
        jstring js = to_jstring(env, json);
        const jint out = Java_mde_NativeEngine_pumpReplyCatalog(env, nullptr, h, static_cast<jlong>(req_id), outcome,
                                                                fallback, js);
        env->DeleteLocalRef(js);
        return out;
    }
    int32_t pump_reply_artifact(jlong h, uint64_t req_id, int32_t status, const std::string& script) {
        jstring js = to_jstring(env, script);
        const jint out =
            Java_mde_NativeEngine_pumpReplyArtifact(env, nullptr, h, static_cast<jlong>(req_id), status, js);
        env->DeleteLocalRef(js);
        return out;
    }
    int32_t destroy(jlong h) { return Java_mde_NativeEngine_destroyEngineHandle(env, nullptr, h); }
};

}  // namespace

int main(int, char** argv) {
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2b_quickjs_vectors.json");
    const std::string vectors_path = "spec/vectors/phase2b_quickjs_vectors.json";
    JNIEnv* env = mde_jni_test_create_env();
    JNIEnv* worker_env = mde_jni_test_create_env();
    Transport t{env, env->NewIntArray(1), env->NewIntArray(2), env->NewLongArray(3)};
    Transport worker{worker_env, worker_env->NewIntArray(1), worker_env->NewIntArray(2), nullptr};
    mde_pump_ffi::replay_file<Transport, jlong>(vectors_path, t);
    mde_pump_ffi::check_extras<Transport, jlong>(vectors_path, t, worker);
    mde_pump_ffi::check_destroy_reports_stale<Transport, jlong>(vectors_path, t);
    mde_pump_ffi::check_negative_timeouts<Transport, jlong>(vectors_path, t);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 3);  // only the shared scratch arrays remain
    MDE_CHECK(mde_jni_test_live_global_refs(env) == 0);
    MDE_CHECK(mde_jni_test_live_local_refs(worker_env) == 2);
    MDE_CHECK(mde_jni_test_live_global_refs(worker_env) == 0);
    mde_jni_test_destroy_env(worker_env);
    mde_jni_test_destroy_env(env);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
