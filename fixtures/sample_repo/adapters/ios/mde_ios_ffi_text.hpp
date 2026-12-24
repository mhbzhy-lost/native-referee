// Shared text helpers for the stateless iOS FFI adapters (no engine state lives here).
#pragma once

#import <Foundation/Foundation.h>

#include "mde/mde_c_api.h"

#include <cstdint>
#include <string>

namespace mde_ios_text {

inline std::string utf8(NSString* text) {
    if (text == nullptr) return std::string();
    NSData* data = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (data == nullptr) return std::string();
    return std::string(static_cast<const char*>(data.bytes), data.length);
}

// ARC hands the +1 object back as a +0 return value; callers never release explicitly.
inline NSString* ns(const std::string& text) {
    return [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
}

// Consumes a core buffer (freeing it) and returns its text, or nil when the buffer is empty.
inline NSString* take_text(mde_buffer_t* buffer) {
    if (buffer == nullptr) return nil;
    NSString* text = nil;
    if (buffer->data != nullptr && buffer->len > 0) {
        text = [[NSString alloc] initWithBytes:buffer->data length:buffer->len encoding:NSUTF8StringEncoding];
    }
    mde_buffer_free(buffer);
    return text;
}

}  // namespace mde_ios_text
