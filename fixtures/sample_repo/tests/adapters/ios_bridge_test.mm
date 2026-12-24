#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>

#include "mde_check.h"
#include "mini_json.hpp"

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

extern "C" size_t mde_test_live_buffers(void);
extern NSString* mde_ios_envelope_echo_json(NSString* requestJson, int32_t* outStatus);
extern NSDictionary* mde_ios_envelope_echo_dict(NSDictionary* requestDict, int32_t* outStatus);

static bool is_cf_boolean(id obj) {
    if (![obj isKindOfClass:[NSNumber class]]) return false;
    return CFGetTypeID((__bridge CFTypeRef)obj) == CFBooleanGetTypeID();
}

static bool deep_equal_typed(id a, id b) {
    if (a == nil || b == nil) return a == b;
    if ([a isKindOfClass:[NSNull class]] || [b isKindOfClass:[NSNull class]]) {
        return [a isKindOfClass:[NSNull class]] && [b isKindOfClass:[NSNull class]];
    }
    if ([a isKindOfClass:[NSNumber class]] || [b isKindOfClass:[NSNumber class]]) {
        if (!([a isKindOfClass:[NSNumber class]] && [b isKindOfClass:[NSNumber class]])) {
            return false;
        }
        bool a_bool = is_cf_boolean(a);
        bool b_bool = is_cf_boolean(b);
        if (a_bool != b_bool) {
            return false;
        }
        if (a_bool) {
            return [(NSNumber*)a boolValue] == [(NSNumber*)b boolValue];
        }
        return [(NSNumber*)a isEqualToNumber:(NSNumber*)b];
    }
    if ([a isKindOfClass:[NSString class]] || [b isKindOfClass:[NSString class]]) {
        return [a isKindOfClass:[NSString class]] && [b isKindOfClass:[NSString class]] &&
               [(NSString*)a isEqualToString:(NSString*)b];
    }
    if ([a isKindOfClass:[NSArray class]] || [b isKindOfClass:[NSArray class]]) {
        if (!([a isKindOfClass:[NSArray class]] && [b isKindOfClass:[NSArray class]])) {
            return false;
        }
        NSArray* aa = (NSArray*)a;
        NSArray* ba = (NSArray*)b;
        if (aa.count != ba.count) return false;
        for (NSUInteger i = 0; i < aa.count; ++i) {
            if (!deep_equal_typed(aa[i], ba[i])) return false;
        }
        return true;
    }
    if ([a isKindOfClass:[NSDictionary class]] || [b isKindOfClass:[NSDictionary class]]) {
        if (!([a isKindOfClass:[NSDictionary class]] && [b isKindOfClass:[NSDictionary class]])) {
            return false;
        }
        NSDictionary* ad = (NSDictionary*)a;
        NSDictionary* bd = (NSDictionary*)b;
        if (ad.count != bd.count) return false;
        for (id key in ad) {
            id bv = bd[key];
            if (bv == nil || !deep_equal_typed(ad[key], bv)) return false;
        }
        return true;
    }
    return false;
}

static std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

int main(int argc, char** argv) {
    @autoreleasepool {
        // Negative self-check: NSNumber @YES isEqual:@1 is YES, but deep_equal_typed MUST reject it.
        MDE_CHECK([@YES isEqual:@1]);
        MDE_CHECK(!deep_equal_typed(@YES, @1));
        MDE_CHECK(!deep_equal_typed(@[@YES, @1], @[@1, @1]));
        MDE_CHECK(deep_equal_typed(@[@YES, @1, [NSNull null], @"ok"], @[@YES, @1, [NSNull null], @"ok"]));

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

            NSString* req_ns = [[NSString alloc] initWithBytes:req.data()
                                                        length:req.size()
                                                      encoding:NSUTF8StringEncoding];
            int32_t status = -1;
            NSString* resp_ns = mde_ios_envelope_echo_json(req_ns, &status);
            MDE_CHECK(status == expected_status);
            MDE_CHECK(resp_ns != nil);
            if (resp_ns != nil) {
                std::string actual(resp_ns.UTF8String);
                MDE_CHECK(actual == expected_resp);
            }
            MDE_CHECK(mde_test_live_buffers() == 0u);

            // Dict round-trip for valid JSON object vectors
            if (expected_status == 0) {
                NSData* req_data = [NSData dataWithBytes:req.data() length:req.size()];
                NSError* json_err = nil;
                id req_obj = [NSJSONSerialization JSONObjectWithData:req_data options:0 error:&json_err];
                MDE_CHECK(json_err == nil && [req_obj isKindOfClass:[NSDictionary class]]);

                NSData* exp_data = [NSData dataWithBytes:expected_resp.data() length:expected_resp.size()];
                id exp_obj = [NSJSONSerialization JSONObjectWithData:exp_data options:0 error:&json_err];
                MDE_CHECK(json_err == nil && [exp_obj isKindOfClass:[NSDictionary class]]);

                int32_t dstatus = -1;
                NSDictionary* resp_dict = mde_ios_envelope_echo_dict((NSDictionary*)req_obj, &dstatus);
                MDE_CHECK(dstatus == 0);
                MDE_CHECK(resp_dict != nil);
                MDE_CHECK(deep_equal_typed(resp_dict, exp_obj));
                MDE_CHECK(mde_test_live_buffers() == 0u);
            }
        }

        MDE_PRINT_STATS();
        return MDE_TEST_EXIT_CODE();
    }
}
