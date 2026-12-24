#import <Foundation/Foundation.h>

#include "mde/mde_c_api.h"

#include <cstdint>

NSString* mde_ios_envelope_echo_json(NSString* requestJson, int32_t* outStatus) {
    mde_buffer_t out{};
    mde_status_t st = MDE_ERR_INVALID_ARG;
    if (requestJson != nil) {
        NSData* data = [requestJson dataUsingEncoding:NSUTF8StringEncoding];
        const char* bytes = (data != nil) ? static_cast<const char*>(data.bytes) : "";
        size_t len = (data != nil) ? static_cast<size_t>(data.length) : 0;
        st = mde_envelope_echo(bytes, len, &out);
    }
    if (outStatus != nullptr) {
        *outStatus = static_cast<int32_t>(st);
    }
    NSString* result = nil;
    if (out.data != nullptr) {
        result = [[NSString alloc] initWithBytes:out.data
                                          length:out.len
                                        encoding:NSUTF8StringEncoding];
        mde_buffer_free(&out);
    }
    return result;
}

NSDictionary* mde_ios_envelope_echo_dict(NSDictionary* requestDict, int32_t* outStatus) {
    if (requestDict == nil) {
        if (outStatus != nullptr) *outStatus = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nil;
    }
    NSError* err = nil;
    NSData* jsonData = [NSJSONSerialization dataWithJSONObject:requestDict options:0 error:&err];
    if (err != nil || jsonData == nil) {
        if (outStatus != nullptr) *outStatus = static_cast<int32_t>(MDE_ERR_MALFORMED_JSON);
        return nil;
    }
    NSString* reqStr = [[NSString alloc] initWithData:jsonData encoding:NSUTF8StringEncoding];
    int32_t st = -1;
    NSString* respStr = mde_ios_envelope_echo_json(reqStr, &st);
    if (outStatus != nullptr) *outStatus = st;
    if (respStr == nil) return nil;

    NSData* respData = [respStr dataUsingEncoding:NSUTF8StringEncoding];
    id obj = [NSJSONSerialization JSONObjectWithData:respData options:0 error:&err];
    if (err != nil || ![obj isKindOfClass:[NSDictionary class]]) {
        return nil;
    }
    return (NSDictionary*)obj;
}
