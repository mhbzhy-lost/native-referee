#include <jni.h>

#include "mde_android_utf16.hpp"
#include "mde/mde_c_api.h"

#include <cstdint>
#include <string>
#include <vector>

namespace {

using mde_android::utf16_to_utf8;
using mde_android::utf8_to_utf16;

} // namespace

jstring mde_jni_envelope_echo(JNIEnv* env, jstring request_json, int32_t* out_status) {
    if (env == nullptr || request_json == nullptr) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nullptr;
    }

    jsize u16_len = env->GetStringLength(request_json);
    const jchar* u16_chars = env->GetStringChars(request_json, nullptr);
    std::string req_utf8 = (u16_chars != nullptr) ? utf16_to_utf8(u16_chars, u16_len) : std::string{};
    if (u16_chars != nullptr) {
        env->ReleaseStringChars(request_json, u16_chars);
    }

    mde_buffer_t out{};
    mde_status_t st = mde_envelope_echo(req_utf8.data(), req_utf8.size(), &out);
    if (out_status != nullptr) {
        *out_status = static_cast<int32_t>(st);
    }

    jstring result = nullptr;
    if (out.data != nullptr) {
        std::vector<jchar> resp_u16 = utf8_to_utf16(out.data, out.len);
        result = env->NewString(resp_u16.data(), static_cast<jsize>(resp_u16.size()));
        mde_buffer_free(&out);
    }
    return result;
}

extern "C" JNIEXPORT jstring JNICALL Java_mde_NativeBridge_envelopeEcho(
    JNIEnv* env, jclass, jstring request_json, jintArray out_status) {
    int32_t status = static_cast<int32_t>(MDE_ERR_INTERNAL);
    jstring resp = mde_jni_envelope_echo(env, request_json, &status);
    if (env != nullptr && out_status != nullptr && env->GetArrayLength(out_status) >= 1) {
        jint val = static_cast<jint>(status);
        env->SetIntArrayRegion(out_status, 0, 1, &val);
    }
    return resp;
}
