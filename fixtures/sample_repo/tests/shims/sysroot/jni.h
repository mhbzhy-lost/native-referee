#ifndef MDE_HOST_SYSROOT_JNI_H
#define MDE_HOST_SYSROOT_JNI_H

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#ifndef JNIEXPORT
#define JNIEXPORT
#endif
#ifndef JNICALL
#define JNICALL
#endif

typedef uint8_t jboolean;
typedef int32_t jint;
typedef int32_t jsize;
typedef uint16_t jchar;
typedef int64_t jlong;

#define JNI_FALSE 0
#define JNI_TRUE 1
#define JNI_OK 0

struct _jobject {
    enum class Kind { String, IntArray, LongArray };
    Kind kind;
    std::vector<jchar> u16;
    std::vector<jint> ints;
    std::vector<jlong> longs;
    bool is_global = false;
};

typedef _jobject* jobject;
typedef _jobject* jclass;
typedef _jobject* jstring;
typedef _jobject* jintArray;
typedef _jobject* jlongArray;

struct JNIEnv {
    std::unordered_set<_jobject*> local_refs;
    std::unordered_set<_jobject*> global_refs;
    bool pending_exception = false;

    jboolean ExceptionCheck() const {
        return pending_exception ? JNI_TRUE : JNI_FALSE;
    }

    void ExceptionClear() {
        pending_exception = false;
    }

    jstring NewString(const jchar* unicode_chars, jsize len) {
        auto* obj = new _jobject{};
        obj->kind = _jobject::Kind::String;
        if (unicode_chars != nullptr && len > 0) {
            obj->u16.assign(unicode_chars, unicode_chars + len);
        }
        local_refs.insert(obj);
        return obj;
    }

    // Mimics Android CheckJNI rejecting raw 4-byte UTF-8 sequences in Modified UTF-8 APIs.
    jstring NewStringUTF(const char* bytes) {
        if (bytes == nullptr) return nullptr;
        const unsigned char* p = reinterpret_cast<const unsigned char*>(bytes);
        std::vector<jchar> u16;
        while (*p != 0) {
            if ((*p & 0xF8) == 0xF0) {
                return nullptr;
            }
            if (*p < 0x80) {
                u16.push_back(static_cast<jchar>(*p++));
            } else if ((*p & 0xE0) == 0xC0) {
                if ((p[1] & 0xC0) != 0x80) return nullptr;
                u16.push_back(static_cast<jchar>(((*p & 0x1F) << 6) | (p[1] & 0x3F)));
                p += 2;
            } else if ((*p & 0xF0) == 0xE0) {
                if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return nullptr;
                u16.push_back(static_cast<jchar>(((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F)));
                p += 3;
            } else {
                return nullptr;
            }
        }
        return NewString(u16.data(), static_cast<jsize>(u16.size()));
    }

    jsize GetStringLength(jstring str) {
        if (str == nullptr || str->kind != _jobject::Kind::String) return 0;
        return static_cast<jsize>(str->u16.size());
    }

    const jchar* GetStringChars(jstring str, jboolean* is_copy) {
        if (is_copy != nullptr) *is_copy = JNI_FALSE;
        if (str == nullptr || str->kind != _jobject::Kind::String) return nullptr;
        return str->u16.data();
    }

    void ReleaseStringChars(jstring, const jchar*) {}

    jintArray NewIntArray(jsize length) {
        auto* obj = new _jobject{};
        obj->kind = _jobject::Kind::IntArray;
        obj->ints.assign(static_cast<size_t>(length > 0 ? length : 0), 0);
        local_refs.insert(obj);
        return obj;
    }

    jsize GetArrayLength(jintArray arr) {
        // jintArray and jlongArray are both _jobject*: the kind decides which payload counts.
        if (arr == nullptr) return 0;
        if (arr->kind == _jobject::Kind::IntArray) return static_cast<jsize>(arr->ints.size());
        if (arr->kind == _jobject::Kind::LongArray) return static_cast<jsize>(arr->longs.size());
        return 0;
    }

    void SetIntArrayRegion(jintArray arr, jsize start, jsize len, const jint* buf) {
        if (arr == nullptr || arr->kind != _jobject::Kind::IntArray || buf == nullptr) return;
        if (start < 0 || len < 0 ||
            static_cast<size_t>(start) > arr->ints.size() ||
            static_cast<size_t>(len) > arr->ints.size() - static_cast<size_t>(start)) {
            pending_exception = true;
            return;
        }
        for (jsize i = 0; i < len; ++i) {
            arr->ints[static_cast<size_t>(start + i)] = buf[i];
        }
    }

    void GetIntArrayRegion(jintArray arr, jsize start, jsize len, jint* buf) {
        if (arr == nullptr || arr->kind != _jobject::Kind::IntArray || buf == nullptr) return;
        if (start < 0 || len < 0 ||
            static_cast<size_t>(start) > arr->ints.size() ||
            static_cast<size_t>(len) > arr->ints.size() - static_cast<size_t>(start)) {
            pending_exception = true;
            return;
        }
        for (jsize i = 0; i < len; ++i) {
            buf[i] = arr->ints[static_cast<size_t>(start + i)];
        }
    }

    // Phase 2B: long arrays carry the pump_poll side channel {status, kind, req_id}.
    jlongArray NewLongArray(jsize length) {
        auto* obj = new _jobject{};
        obj->kind = _jobject::Kind::LongArray;
        obj->longs.assign(static_cast<size_t>(length > 0 ? length : 0), 0);
        local_refs.insert(obj);
        return obj;
    }

    void SetLongArrayRegion(jlongArray arr, jsize start, jsize len, const jlong* buf) {
        if (arr == nullptr || arr->kind != _jobject::Kind::LongArray || buf == nullptr) return;
        if (start < 0 || len < 0 ||
            static_cast<size_t>(start) > arr->longs.size() ||
            static_cast<size_t>(len) > arr->longs.size() - static_cast<size_t>(start)) {
            pending_exception = true;
            return;
        }
        for (jsize i = 0; i < len; ++i) {
            arr->longs[static_cast<size_t>(start + i)] = buf[i];
        }
    }

    void GetLongArrayRegion(jlongArray arr, jsize start, jsize len, jlong* buf) {
        if (arr == nullptr || arr->kind != _jobject::Kind::LongArray || buf == nullptr) return;
        if (start < 0 || len < 0 ||
            static_cast<size_t>(start) > arr->longs.size() ||
            static_cast<size_t>(len) > arr->longs.size() - static_cast<size_t>(start)) {
            pending_exception = true;
            return;
        }
        for (jsize i = 0; i < len; ++i) {
            buf[i] = arr->longs[static_cast<size_t>(start + i)];
        }
    }

    jobject NewLocalRef(jobject ref) {
        if (ref == nullptr) return nullptr;
        auto* copy = new _jobject(*ref);
        copy->is_global = false;
        local_refs.insert(copy);
        return copy;
    }

    void DeleteLocalRef(jobject ref) {
        if (ref == nullptr) return;
        auto it = local_refs.find(ref);
        if (it != local_refs.end()) {
            local_refs.erase(it);
            delete ref;
        }
    }

    jobject NewGlobalRef(jobject ref) {
        if (ref == nullptr) return nullptr;
        auto* copy = new _jobject(*ref);
        copy->is_global = true;
        global_refs.insert(copy);
        return copy;
    }

    void DeleteGlobalRef(jobject ref) {
        if (ref == nullptr) return;
        auto it = global_refs.find(ref);
        if (it != global_refs.end()) {
            global_refs.erase(it);
            delete ref;
        }
    }
};

inline JNIEnv* mde_jni_test_create_env() {
    return new JNIEnv{};
}

inline void mde_jni_test_destroy_env(JNIEnv* env) {
    if (env == nullptr) return;
    for (auto* p : env->local_refs) delete p;
    for (auto* p : env->global_refs) delete p;
    delete env;
}

inline int mde_jni_test_live_local_refs(JNIEnv* env) {
    return env ? static_cast<int>(env->local_refs.size()) : 0;
}

inline int mde_jni_test_live_global_refs(JNIEnv* env) {
    return env ? static_cast<int>(env->global_refs.size()) : 0;
}

#endif /* MDE_HOST_SYSROOT_JNI_H */
