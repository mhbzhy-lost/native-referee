#ifndef MDE_MINI_JSON_HPP
#define MDE_MINI_JSON_HPP

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// Floating-point std::from_chars / std::to_chars are missing from the OpenHarmony libc++ (clang 15) and
// from the iOS SDK's libc++ before the 26.0 deployment target. On those targets (or on explicit request)
// the portable strtod / "%g" fallback below is used instead of the <charconv> overloads.
#ifndef MDE_MINI_JSON_NO_FLOAT_CHARCONV
#if defined(__OHOS__) \
    || (defined(__APPLE__) && defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) \
        && __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ < 260000)
#define MDE_MINI_JSON_NO_FLOAT_CHARCONV 1
#else
#define MDE_MINI_JSON_NO_FLOAT_CHARCONV 0
#endif
#endif
#if MDE_MINI_JSON_NO_FLOAT_CHARCONV
#include <cerrno>
#endif

namespace mini_json {

namespace detail {

// strtod / snprintf follow LC_NUMERIC, so the locale's decimal point is probed and mapped to/from '.'
// around them; JSON numbers are dot-only regardless of the host locale (core_chassis_test pins this).
inline char locale_decimal_point() {
    char probe[8] = {0};
    if (std::snprintf(probe, sizeof(probe), "%.1f", 1.5) <= 0) return '.';
    return probe[1] != '\0' ? probe[1] : '.';
}

#if MDE_MINI_JSON_NO_FLOAT_CHARCONV
// Parses a complete JSON number token (no sign handled here) through strtod on a NUL-terminated copy.
// Hex, "inf" and "nan" never match because the token was already validated by the scanner.
inline bool parse_double(const char* begin, const char* end, double* out) {
    const size_t len = static_cast<size_t>(end - begin);
    if (len == 0) return false;
    std::string copy(begin, len);
    const char dp = locale_decimal_point();
    if (dp != '.') {
        for (char& ch : copy) {
            if (ch == '.') ch = dp;
        }
    }
    char* stop = nullptr;
    const int saved = errno;
    errno = 0;
    const double val = std::strtod(copy.c_str(), &stop);
    const int err = errno;
    errno = saved;
    // Overflow lands on a non-finite value; an underflow to exactly 0 is the only ERANGE worth rejecting
    // (subnormal results such as 5e-324 are legitimate doubles).
    if (stop != copy.c_str() + len || !std::isfinite(val) || (err == ERANGE && val == 0.0)) return false;
    *out = val;
    return true;
}

// Same format as std::to_chars(general, 17) on libc++ (printf "%.17g" keeps 2-digit exponents like e-05).
// The token scanner already rejected hex, "inf" and "nan" spellings.
inline size_t format_double(double v, char* buf, size_t cap) {
    const int n = std::snprintf(buf, cap, "%.17g", v);
    if (n <= 0 || static_cast<size_t>(n) >= cap) return 0;
    const char dp = locale_decimal_point();
    if (dp != '.') {
        for (int i = 0; i < n; ++i) {
            if (buf[i] == dp) buf[i] = '.';
        }
    }
    return static_cast<size_t>(n);
}
#else
inline bool parse_double(const char* begin, const char* end, double* out) {
    auto [ptr, ec] = std::from_chars(begin, end, *out);
    return ec == std::errc{} && ptr == end && std::isfinite(*out);
}

inline size_t format_double(double v, char* buf, size_t cap) {
    auto [ptr, ec] = std::to_chars(buf, buf + cap, v, std::chars_format::general, 17);
    return ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
}
#endif

}  // namespace detail

class Value {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::string, Value>>;

    Value() : type_(Type::Null) {}
    explicit Value(std::nullptr_t) : type_(Type::Null) {}
    explicit Value(bool b) : type_(Type::Bool), bool_val_(b) {}
    explicit Value(int64_t i) : type_(Type::Int), int_val_(i) {}
    explicit Value(double d) : type_(Type::Double), double_val_(d) {}
    explicit Value(std::string s) : type_(Type::String), str_val_(std::move(s)) {}
    explicit Value(Array a) : type_(Type::Array), arr_val_(std::move(a)) {}
    explicit Value(Object o) : type_(Type::Object), obj_val_(std::move(o)) {}

    static Value make_array() { return Value(Array{}); }
    static Value make_object() { return Value(Object{}); }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_int() const { return type_ == Type::Int; }
    bool is_double() const { return type_ == Type::Double; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool() const { return bool_val_; }
    int64_t as_int() const { return int_val_; }
    double as_double() const { return double_val_; }
    const std::string& as_string() const { return str_val_; }
    const Array& as_array() const { return arr_val_; }
    Array& as_array() { return arr_val_; }
    const Object& as_object() const { return obj_val_; }
    Object& as_object() { return obj_val_; }

    const Value* find(const std::string& key) const {
        if (type_ != Type::Object) return nullptr;
        for (const auto& kv : obj_val_) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    void set(const std::string& key, Value val) {
        for (auto& kv : obj_val_) {
            if (kv.first == key) {
                kv.second = std::move(val);
                return;
            }
        }
        obj_val_.emplace_back(key, std::move(val));
    }

private:
    Type type_ = Type::Null;
    bool bool_val_ = false;
    int64_t int_val_ = 0;
    double double_val_ = 0.0;
    std::string str_val_;
    Array arr_val_;
    Object obj_val_;
};

namespace detail {

inline bool validate_utf8(const char* data, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c < 0x80) {
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len) return false;
            unsigned char c1 = static_cast<unsigned char>(data[i + 1]);
            if ((c1 & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x1F) << 6) | (c1 & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len) return false;
            unsigned char c1 = static_cast<unsigned char>(data[i + 1]);
            unsigned char c2 = static_cast<unsigned char>(data[i + 2]);
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len) return false;
            unsigned char c1 = static_cast<unsigned char>(data[i + 1]);
            unsigned char c2 = static_cast<unsigned char>(data[i + 2]);
            unsigned char c3 = static_cast<unsigned char>(data[i + 3]);
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

inline void append_utf8(std::string& out, uint32_t cp) {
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

class Parser {
public:
    static constexpr int kMaxDepth = 64;

    Parser(const char* data, size_t len) : data_(data), len_(len) {}

    bool parse(Value& out, std::string& err) {
        if (!validate_utf8(data_, len_)) {
            err = "invalid UTF-8 input";
            return false;
        }
        skip_ws();
        if (pos_ >= len_) {
            err = "empty JSON input";
            return false;
        }
        if (!parse_value(out, 0, err)) {
            return false;
        }
        skip_ws();
        if (pos_ != len_) {
            err = "trailing non-whitespace tokens after root value";
            return false;
        }
        return true;
    }

private:
    const char* data_;
    size_t len_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < len_) {
            char c = data_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parse_value(Value& out, int depth, std::string& err) {
        if (depth > kMaxDepth) {
            err = "nesting depth exceeded 64";
            return false;
        }
        skip_ws();
        if (pos_ >= len_) {
            err = "unexpected end of input";
            return false;
        }
        char c = data_[pos_];
        if (c == '{') return parse_object(out, depth + 1, err);
        if (c == '[') return parse_array(out, depth + 1, err);
        if (c == '"') {
            std::string s;
            if (!parse_string(s, err)) return false;
            out = Value(std::move(s));
            return true;
        }
        if (c == 't') return parse_literal("true", Value(true), out, err);
        if (c == 'f') return parse_literal("false", Value(false), out, err);
        if (c == 'n') return parse_literal("null", Value(nullptr), out, err);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);
        err = "unexpected character in JSON";
        return false;
    }

    bool parse_literal(const char* lit, Value val, Value& out, std::string& err) {
        size_t n = std::strlen(lit);
        if (pos_ + n > len_ || std::memcmp(data_ + pos_, lit, n) != 0) {
            err = std::string("expected literal ") + lit;
            return false;
        }
        pos_ += n;
        out = std::move(val);
        return true;
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > len_) return false;
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = data_[pos_ + i];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        pos_ += 4;
        out = val;
        return true;
    }

    bool parse_string(std::string& out, std::string& err) {
        if (pos_ >= len_ || data_[pos_] != '"') {
            err = "expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < len_) {
            unsigned char c = static_cast<unsigned char>(data_[pos_++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20) {
                err = "unescaped control character in string";
                return false;
            }
            if (c == '\\') {
                if (pos_ >= len_) {
                    err = "truncated escape sequence";
                    return false;
                }
                char esc = data_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t u1 = 0;
                        if (!parse_hex4(u1)) {
                            err = "invalid \\uXXXX escape";
                            return false;
                        }
                        if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                            err = "lone low UTF-16 surrogate";
                            return false;
                        }
                        if (u1 >= 0xD800 && u1 <= 0xDBFF) {
                            if (pos_ + 2 > len_ || data_[pos_] != '\\' || data_[pos_ + 1] != 'u') {
                                err = "lone high UTF-16 surrogate";
                                return false;
                            }
                            pos_ += 2;
                            uint32_t u2 = 0;
                            if (!parse_hex4(u2) || u2 < 0xDC00 || u2 > 0xDFFF) {
                                err = "invalid low UTF-16 surrogate pair";
                                return false;
                            }
                            uint32_t cp = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                            append_utf8(out, cp);
                        } else {
                            append_utf8(out, u1);
                        }
                        break;
                    }
                    default:
                        err = "invalid escape character";
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        err = "unterminated string";
        return false;
    }

    bool parse_number(Value& out, std::string& err) {
        size_t start = pos_;
        if (data_[pos_] == '-') ++pos_;
        if (pos_ >= len_) {
            err = "invalid number";
            return false;
        }
        if (data_[pos_] == '0') {
            ++pos_;
        } else if (data_[pos_] >= '1' && data_[pos_] <= '9') {
            while (pos_ < len_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
        } else {
            err = "invalid number digits";
            return false;
        }

        bool is_float = false;
        if (pos_ < len_ && data_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= len_ || data_[pos_] < '0' || data_[pos_] > '9') {
                err = "invalid fraction in number";
                return false;
            }
            while (pos_ < len_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
        }
        if (pos_ < len_ && (data_[pos_] == 'e' || data_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < len_ && (data_[pos_] == '+' || data_[pos_] == '-')) ++pos_;
            if (pos_ >= len_ || data_[pos_] < '0' || data_[pos_] > '9') {
                err = "invalid exponent in number";
                return false;
            }
            while (pos_ < len_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
        }

        const char* tok_begin = data_ + start;
        const char* tok_end = data_ + pos_;
        if (!is_float) {
            int64_t val = 0;
            auto [ptr, ec] = std::from_chars(tok_begin, tok_end, val, 10);
            if (ec == std::errc{} && ptr == tok_end) {
                out = Value(val);
                return true;
            }
        }
        double dval = 0.0;
        if (!detail::parse_double(tok_begin, tok_end, &dval)) {
            err = "number out of range";
            return false;
        }
        out = Value(dval);
        return true;
    }

    bool parse_array(Value& out, int depth, std::string& err) {
        if (depth > kMaxDepth) {
            err = "nesting depth exceeded 64";
            return false;
        }
        ++pos_; // skip '['
        Value::Array arr;
        skip_ws();
        if (pos_ < len_ && data_[pos_] == ']') {
            ++pos_;
            out = Value(std::move(arr));
            return true;
        }
        while (true) {
            Value elem;
            if (!parse_value(elem, depth, err)) return false;
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= len_) {
                err = "unterminated array";
                return false;
            }
            if (data_[pos_] == ']') {
                ++pos_;
                out = Value(std::move(arr));
                return true;
            }
            if (data_[pos_] != ',') {
                err = "expected ',' or ']' in array";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_object(Value& out, int depth, std::string& err) {
        if (depth > kMaxDepth) {
            err = "nesting depth exceeded 64";
            return false;
        }
        ++pos_; // skip '{'
        Value::Object obj;
        skip_ws();
        if (pos_ < len_ && data_[pos_] == '}') {
            ++pos_;
            out = Value(std::move(obj));
            return true;
        }
        while (true) {
            skip_ws();
            std::string key;
            if (!parse_string(key, err)) return false;
            for (const auto& kv : obj) {
                if (kv.first == key) {
                    err = "duplicate object key: " + key;
                    return false;
                }
            }
            skip_ws();
            if (pos_ >= len_ || data_[pos_] != ':') {
                err = "expected ':' after object key";
                return false;
            }
            ++pos_;
            Value val;
            if (!parse_value(val, depth, err)) return false;
            obj.emplace_back(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= len_) {
                err = "unterminated object";
                return false;
            }
            if (data_[pos_] == '}') {
                ++pos_;
                out = Value(std::move(obj));
                return true;
            }
            if (data_[pos_] != ',') {
                err = "expected ',' or '}' in object";
                return false;
            }
            ++pos_;
        }
    }
};

inline void dump_string(const std::string& s, std::string& out) {
    static const char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    out.append("\\u00");
                    out.push_back(kHex[(c >> 4) & 0xF]);
                    out.push_back(kHex[c & 0xF]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

inline void dump_value(const Value& v, std::string& out) {
    switch (v.type()) {
        case Value::Type::Null:
            out.append("null");
            break;
        case Value::Type::Bool:
            out.append(v.as_bool() ? "true" : "false");
            break;
        case Value::Type::Int:
            out.append(std::to_string(v.as_int()));
            break;
        case Value::Type::Double: {
            char buf[64];
            const size_t n = detail::format_double(v.as_double(), buf, sizeof(buf));
            if (n > 0) {
                out.append(buf, n);
            } else {
                out.append("null");
            }
            break;
        }
        case Value::Type::String:
            dump_string(v.as_string(), out);
            break;
        case Value::Type::Array: {
            out.push_back('[');
            const auto& arr = v.as_array();
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                dump_value(arr[i], out);
            }
            out.push_back(']');
            break;
        }
        case Value::Type::Object: {
            out.push_back('{');
            const auto& obj = v.as_object();
            for (size_t i = 0; i < obj.size(); ++i) {
                if (i > 0) out.push_back(',');
                dump_string(obj[i].first, out);
                out.push_back(':');
                dump_value(obj[i].second, out);
            }
            out.push_back('}');
            break;
        }
    }
}

} // namespace detail

inline bool parse(const char* data, size_t len, Value& out, std::string& err) {
    detail::Parser parser(data, len);
    return parser.parse(out, err);
}

inline bool parse(const std::string& s, Value& out, std::string& err) {
    return parse(s.data(), s.size(), out, err);
}

inline std::string dump(const Value& v) {
    std::string out;
    detail::dump_value(v, out);
    return out;
}

} // namespace mini_json

#endif // MDE_MINI_JSON_HPP
