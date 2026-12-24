// Stateless UTF-8 <-> UTF-16 transcoding shared by the Android JNI glue (Phase 1 bridge + Phase 2A engine).
// Android's Modified UTF-8 entry points (NewStringUTF / GetStringUTFChars) are forbidden: every jstring crosses
// the FFI boundary as UTF-16 code units, so 4-byte UTF-8 sequences (emoji) become surrogate pairs.
#ifndef MDE_ANDROID_UTF16_HPP
#define MDE_ANDROID_UTF16_HPP

#include <jni.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mde_android {

inline std::string utf16_to_utf8(const jchar* chars, jsize len) {
    std::string out;
    out.reserve(static_cast<size_t>(len));
    for (jsize i = 0; chars != nullptr && i < len; ++i) {
        uint32_t cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t low = chars[i + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                ++i;
            }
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
    return out;
}

inline std::vector<jchar> utf8_to_utf16(const char* data, size_t len) {
    std::vector<jchar> out;
    out.reserve(len);
    size_t i = 0;
    while (data != nullptr && i < len) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        uint32_t cp = 0;
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(data[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<unsigned char>(data[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(data[i + 2]) & 0x3F);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<unsigned char>(data[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(data[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(data[i + 3]) & 0x3F);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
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

// Reads a jstring as UTF-8; empty for null references. Never touches GetStringUTFChars.
inline std::string jstring_to_utf8(JNIEnv* env, jstring s) {
    if (env == nullptr || s == nullptr) return std::string();
    const jsize len = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    std::string out = (chars != nullptr) ? utf16_to_utf8(chars, len) : std::string();
    if (chars != nullptr) env->ReleaseStringChars(s, chars);
    return out;
}

// Creates a local jstring reference (owned by the caller) from UTF-8 bytes; null input yields nullptr.
inline jstring utf8_to_jstring(JNIEnv* env, const char* data, size_t len) {
    if (env == nullptr || data == nullptr) return nullptr;
    const std::vector<jchar> u16 = utf8_to_utf16(data, len);
    static const jchar kEmpty = 0;
    return env->NewString(u16.empty() ? &kEmpty : u16.data(), static_cast<jsize>(u16.size()));
}

} // namespace mde_android

#endif /* MDE_ANDROID_UTF16_HPP */
