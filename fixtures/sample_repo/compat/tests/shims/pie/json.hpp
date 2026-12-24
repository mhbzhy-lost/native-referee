#pragma once

#include <mini_json.hpp>

#include <initializer_list>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pie {

class JSON {
public:
    using value_type = JSON;
    using object_t = std::map<std::string, JSON>;

    JSON() : val_(nullptr) {}
    JSON(std::nullptr_t) : val_(nullptr) {}
    JSON(bool b) : val_(b) {}
    JSON(int i) : val_(static_cast<int64_t>(i)) {}
    JSON(int64_t i) : val_(i) {}
    JSON(double d) : val_(d) {}
    JSON(const char* s) : val_(std::string(s ? s : "")) {}
    JSON(std::string s) : val_(std::move(s)) {}
    explicit JSON(mini_json::Value v) : val_(std::move(v)) {}

    static JSON object() { return JSON(mini_json::Value::make_object()); }
    static JSON object(std::initializer_list<std::pair<std::string, JSON>> items) {
        JSON out = object();
        for (const auto& kv : items) {
            out.val_.set(kv.first, kv.second.val_);
        }
        return out;
    }
    static JSON array() { return JSON(mini_json::Value::make_array()); }

    static JSON parse(const std::string& text) {
        mini_json::Value out;
        std::string err;
        if (!mini_json::parse(text, out, err)) {
            throw std::runtime_error("JSON parse error: " + err);
        }
        return JSON(std::move(out));
    }

    std::string dump() const { return mini_json::dump(val_); }

    bool is_null() const { return val_.is_null(); }
    bool is_boolean() const { return val_.is_bool(); }
    bool is_number_integer() const { return val_.is_int(); }
    bool is_number() const { return val_.is_int() || val_.is_double(); }
    bool is_string() const { return val_.is_string(); }
    bool is_object() const { return val_.is_object(); }
    bool is_array() const { return val_.is_array(); }
    bool empty() const {
        if (val_.is_array()) return val_.as_array().empty();
        if (val_.is_object()) return val_.as_object().empty();
        if (val_.is_string()) return val_.as_string().empty();
        return val_.is_null();
    }
    JSON front() const {
        if (val_.is_array() && !val_.as_array().empty()) return JSON(val_.as_array().front());
        return JSON(nullptr);
    }

    bool contains(const std::string& key) const { return val_.find(key) != nullptr; }

    struct Proxy {
        mini_json::Value* parent = nullptr;
        std::string key;
        Proxy& operator=(const JSON& rhs) {
            if (parent != nullptr) {
                parent->set(key, rhs.val_);
            }
            return *this;
        }
        operator JSON() const {
            if (parent != nullptr) {
                if (const auto* v = parent->find(key)) {
                    return JSON(*v);
                }
            }
            return JSON(nullptr);
        }
        bool is_null() const { return JSON(*this).is_null(); }
        bool is_string() const { return JSON(*this).is_string(); }
        bool is_number_integer() const { return JSON(*this).is_number_integer(); }
        bool is_object() const { return JSON(*this).is_object(); }
        template <typename T> T get() const { return JSON(*this).get<T>(); }
    };

    Proxy operator[](const std::string& key) { return Proxy{&val_, key}; }
    Proxy operator[](const char* key) { return Proxy{&val_, std::string(key ? key : "")}; }
    JSON at(const std::string& key) const {
        const auto* v = val_.find(key);
        return v != nullptr ? JSON(*v) : JSON(nullptr);
    }

    struct Iter {
        std::vector<std::pair<std::string, JSON>> items;
        size_t idx = 0;
        bool operator==(const Iter& o) const { return idx == o.idx; }
        bool operator!=(const Iter& o) const { return idx != o.idx; }
        Iter& operator++() { ++idx; return *this; }
        const JSON* operator->() const { return &items[idx].second; }
        const JSON& operator*() const { return items[idx].second; }
        const std::string& key() const { return items[idx].first; }
        const JSON& value() const { return items[idx].second; }
    };

    mutable std::vector<std::pair<std::string, JSON>> iter_cache_;
    void build_iter_cache() const {
        iter_cache_.clear();
        if (val_.is_object()) {
            for (const auto& kv : val_.as_object()) {
                iter_cache_.emplace_back(kv.first, JSON(kv.second));
            }
        } else if (val_.is_array()) {
            for (size_t i = 0; i < val_.as_array().size(); ++i) {
                iter_cache_.emplace_back(std::to_string(i), JSON(val_.as_array()[i]));
            }
        }
    }
    Iter begin() const {
        build_iter_cache();
        return Iter{iter_cache_, 0};
    }
    Iter find(const std::string& key) const {
        build_iter_cache();
        for (size_t i = 0; i < iter_cache_.size(); ++i) {
            if (iter_cache_[i].first == key) {
                return Iter{iter_cache_, i};
            }
        }
        return Iter{iter_cache_, iter_cache_.size()};
    }
    Iter end() const {
        build_iter_cache();
        return Iter{iter_cache_, iter_cache_.size()};
    }

    const mini_json::Value& raw() const { return val_; }

    template <typename T> T get() const;

    template <typename T> T value(const std::string& key, const T& fallback) const {
        const auto* v = val_.find(key);
        if (v == nullptr) {
            return fallback;
        }
        return JSON(*v).get<T>();
    }

    size_t size() const {
        if (val_.is_array()) return val_.as_array().size();
        if (val_.is_object()) return val_.as_object().size();
        return 0;
    }

    void push_back(const JSON& item) { val_.as_array().push_back(item.val_); }

    std::map<std::string, JSON> items_map() const {
        std::map<std::string, JSON> m;
        if (val_.is_object()) {
            for (const auto& kv : val_.as_object()) {
                m.emplace(kv.first, JSON(kv.second));
            }
        }
        return m;
    }

private:
    mini_json::Value val_;
};

template <> inline std::string JSON::get<std::string>() const {
    return val_.is_string() ? val_.as_string() : std::string();
}
template <> inline int JSON::get<int>() const {
    return val_.is_int() ? static_cast<int>(val_.as_int()) : 0;
}
template <> inline int64_t JSON::get<int64_t>() const {
    return val_.is_int() ? val_.as_int() : 0;
}
template <> inline bool JSON::get<bool>() const {
    return val_.is_bool() ? val_.as_bool() : false;
}
template <> inline double JSON::get<double>() const {
    if (val_.is_double()) return val_.as_double();
    if (val_.is_int()) return static_cast<double>(val_.as_int());
    return 0.0;
}

} // namespace pie
