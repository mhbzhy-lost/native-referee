//
//  uuid.hpp
//  MegaDynamicAbilitiesEngine
//
//  Created by dev on 2026/1/19.
//

#ifdef __cplusplus

#pragma once

#include <iostream>
#include <chrono>
#include <thread>
#include <mutex>
#include <sstream>
#include <iomanip>
#include <random>
#include <unistd.h>

// 获取当前时间戳（毫秒）
inline std::uint64_t get_current_timestamp() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

// 获取进程ID
inline pid_t get_process_id() {
    return getpid();
}

// 获取线程ID（跨平台兼容性较弱）
inline std::thread::id get_thread_id() {
    return std::this_thread::get_id();
}

// 生成随机数（用于增加唯一性）
inline std::string generate_random_suffix(size_t length = 8) {
    static std::mutex mt;
    std::lock_guard<std::mutex> lock(mt);

    static std::mt19937 rng(std::random_device{}());
    static const char charset[] =
        "0123456789"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz";

    std::uniform_int_distribution<> dist(0, sizeof(charset) - 2);
    std::string result;
    for (size_t i = 0; i < length; ++i) {
        result += charset[dist(rng)];
    }
    return result;
}

// 生成一个类 UUID 字符串
inline std::string generate_uuid_like_string() {
    std::ostringstream oss;

    // 时间戳（毫秒）
    oss << get_current_timestamp();

    // 进程 ID
    oss << "-" << get_process_id();

    // 线程 ID hash（可选）
    oss << "-" << std::hash<std::thread::id>{}(get_thread_id());

    // 随机后缀
    oss << "-" << generate_random_suffix();

    return oss.str();
}

#endif
