#include <jni.h>

#include "mde_check.h"
#include "mini_json.hpp"

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

extern "C" size_t mde_test_live_buffers(void);
extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeBridge_envelopeEcho(
    JNIEnv* env, jclass clazz, jstring request_json, jintArray out_status);
extern jstring mde_jni_envelope_echo(JNIEnv* env, jstring request_json, int32_t* out_status);

static std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

static std::vector<jchar> utf8_to_utf16(const std::string& utf8) {
    std::vector<jchar> out;
    size_t i = 0;
    while (i < utf8.size()) {
        uint32_t cp = 0;
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
            i += 3;
        } else {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 3]) & 0x3F);
            i += 4;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<jchar>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<jchar>(0xD800 | (cp >> 10)));
            out.push_back(static_cast<jchar>(0xDC00 | (cp & 0x3FF)));
        }
    }
    return out;
}

static std::string jstring_to_utf8(JNIEnv* env, jstring s) {
    jsize len = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    std::string out;
    for (jsize i = 0; i < len; ++i) {
        uint32_t cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t low = chars[++i];
            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    env->ReleaseStringChars(s, chars);
    return out;
}

int main(int argc, char** argv) {
    JNIEnv* env = mde_jni_test_create_env();

    // Negative self-check: NewLocalRef without DeleteLocalRef must raise live_local_refs to 1.
    std::vector<jchar> probe_u16 = utf8_to_utf16("ok");
    jstring probe_s = env->NewString(probe_u16.data(), static_cast<jsize>(probe_u16.size()));
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 1);
    jobject leaked_ref = env->NewLocalRef(probe_s);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 2);
    env->DeleteLocalRef(leaked_ref);
    env->DeleteLocalRef(probe_s);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 0);
    MDE_CHECK(mde_jni_test_live_global_refs(env) == 0);

    // Negative self-check: CheckJNI guard rejects 4-byte UTF-8 in NewStringUTF.
    jstring bad_utf = env->NewStringUTF("emoji:\xF0\x9F\x9A\x80");
    MDE_CHECK(bad_utf == nullptr);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 0);

    // Negative self-check: SetIntArrayRegion out-of-bounds must raise pending exception.
    jintArray empty_arr = env->NewIntArray(0);
    jint probe_val = 42;
    env->SetIntArrayRegion(empty_arr, 0, 1, &probe_val);
    MDE_CHECK(env->ExceptionCheck() == JNI_TRUE);
    env->ExceptionClear();
    MDE_CHECK(env->ExceptionCheck() == JNI_FALSE);

    // Boundary check: 0-length out_status array returns normally without pending exception.
    jstring zero_req = env->NewString(probe_u16.data(), static_cast<jsize>(probe_u16.size()));
    jstring zero_resp = Java_mde_NativeBridge_envelopeEcho(env, nullptr, zero_req, empty_arr);
    MDE_CHECK(env->ExceptionCheck() == JNI_FALSE);
    if (zero_resp != nullptr) {
        env->DeleteLocalRef(zero_resp);
    }
    env->DeleteLocalRef(zero_req);
    env->DeleteLocalRef(empty_arr);
    MDE_CHECK(mde_jni_test_live_local_refs(env) == 0);
    MDE_CHECK(mde_test_live_buffers() == 0u);

    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) vectors_path = argv[1];

    std::string raw = read_file_all(vectors_path);
    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());

    for (const auto& item : root.as_array()) {
        MDE_RECORD_VECTOR();
        const std::string& req = item.find("request_raw")->as_string();
        const int32_t expected_status = static_cast<int32_t>(item.find("expected_status")->as_int());
        const std::string& expected_resp = item.find("expected_response_raw")->as_string();

        std::vector<jchar> req_u16 = utf8_to_utf16(req);
        jstring req_js = env->NewString(req_u16.data(), static_cast<jsize>(req_u16.size()));

        int32_t status = -1;
        jstring resp_js = mde_jni_envelope_echo(env, req_js, &status);
        MDE_CHECK(status == expected_status);
        MDE_CHECK(resp_js != nullptr);
        if (resp_js != nullptr) {
            MDE_CHECK(jstring_to_utf8(env, resp_js) == expected_resp);
            env->DeleteLocalRef(resp_js);
        }

        jintArray status_arr = env->NewIntArray(1);
        jstring resp_jni = Java_mde_NativeBridge_envelopeEcho(env, nullptr, req_js, status_arr);
        jint status_val = -1;
        env->GetIntArrayRegion(status_arr, 0, 1, &status_val);
        MDE_CHECK(status_val == expected_status);
        MDE_CHECK(resp_jni != nullptr);
        if (resp_jni != nullptr) {
            MDE_CHECK(jstring_to_utf8(env, resp_jni) == expected_resp);
            env->DeleteLocalRef(resp_jni);
        }
        env->DeleteLocalRef(status_arr);
        env->DeleteLocalRef(req_js);

        MDE_CHECK(mde_jni_test_live_local_refs(env) == 0);
        MDE_CHECK(mde_jni_test_live_global_refs(env) == 0);
        MDE_CHECK(mde_test_live_buffers() == 0u);
    }

    mde_jni_test_destroy_env(env);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
