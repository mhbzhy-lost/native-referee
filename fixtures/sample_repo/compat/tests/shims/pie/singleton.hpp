#pragma once

namespace pie {

template <typename T>
class Singleton {
public:
    static T& instance() {
        static T s;
        return s;
    }
    static T* get_instance() { return &instance(); }

protected:
    Singleton() = default;
    ~Singleton() = default;
    Singleton(const Singleton&) = delete;
    Singleton& operator=(const Singleton&) = delete;
};

} // namespace pie
