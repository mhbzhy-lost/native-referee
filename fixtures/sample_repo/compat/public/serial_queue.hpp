#ifdef __cplusplus
#pragma once

#include <functional>
#include <string>

#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#else
#include <thread>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <atomic>
#endif

namespace compat {

/// 串行队列：Apple 平台基于 GCD serial queue，其余平台（Android / OHOS / standalone 单测）
/// 基于独占线程。dispatch() 异步投递（队列已停止时拒绝入队并返回 false）；dispatch_sync() 供
/// 「必须回到队列线程执行」的调用方使用。
class SerialQueue {
public:
    using ThreadScope = std::function<void(std::function<void()>)>;

    explicit SerialQueue(const std::string& label, ThreadScope thread_scope = {});
    ~SerialQueue();

    SerialQueue(const SerialQueue&) = delete;
    SerialQueue& operator=(const SerialQueue&) = delete;

    /// 异步投递 task。
    /// 返回 false 表示 task 未入队且不会被执行：队列已停止（工作线程已退出 / 正在析构）。
    /// 之后依赖该 task 触发回调的等待方必须立即按失败落定，而不是继续等待超时。
    bool dispatch(std::function<void()> task);

    /// 当前线程是否即本队列的执行线程。
    /// 队列线程上不得再同步等待本队列（自死锁）：需要回到队列线程的代码必须先据此判断。
    bool is_on_queue_thread() const;

    /// 在队列线程上同步执行 task 并等待其完成：
    ///   - 已在队列线程上：直接内联执行（绝不分派给自己，避免自死锁）；
    ///   - 否则投递到队列并阻塞等待，task 抛出的异常在调用线程原样重抛；
    ///   - 返回 false 表示 task 未被执行（队列已停止，任务在执行前被丢弃）。
    bool dispatch_sync(std::function<void()> task);

#if defined(__APPLE__)
    dispatch_queue_t native_queue() const { return queue_; }
#endif

private:
#if defined(__APPLE__)
    dispatch_queue_t queue_;
#else
    /// 等待执行的队列任务；abandon 在任务未被执行就要被丢弃时调用（唤醒同步等待方）
    struct Task {
        std::function<void()> run;
        std::function<void()> abandon;
    };

    std::thread thread_;
    ThreadScope thread_scope_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<Task> tasks_;
    std::atomic<bool> shutdown_{false};

    void run_loop();
    /// 置停止态并放弃全部未执行任务：析构与工作线程退出（含线程作用域提前返回）共用
    void stop_and_abandon_pending_tasks();
    /// 丢弃全部排队任务并唤醒同步等待方（调用方须持有 mutex_）
    void abandon_pending_tasks_locked();
#endif
};

}  // namespace compat

#endif
