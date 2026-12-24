#include <serial_queue.hpp>

#include <exception>
#include <future>
#include <memory>
#include <utility>

namespace compat {

#if defined(__APPLE__)

namespace {

/// 队列专属上下文的 key：dispatch_get_specific(key) 只在本队列的执行线程上返回非空
char kQueueThreadKey = 0;

/// dispatch_sync_f 的 block 不能让异常穿越：先在队列线程上捕获，回到调用线程再重抛
struct SyncCallState {
    std::function<void()> task;
    std::exception_ptr exception;
};

void run_sync_call(void* context) {
    auto* state = static_cast<SyncCallState*>(context);
    try {
        state->task();
    } catch (...) {
        state->exception = std::current_exception();
    }
}

}  // namespace

SerialQueue::SerialQueue(const std::string& label, ThreadScope)
    : queue_(dispatch_queue_create(label.c_str(), DISPATCH_QUEUE_SERIAL)) {
    // 队列专属标记：队列线程上据此识别「当前就在本队列的执行线程上」
    dispatch_queue_set_specific(queue_, &kQueueThreadKey, this, nullptr);
}

SerialQueue::~SerialQueue() {
    if (queue_) {
        dispatch_release(queue_);
    }
}

bool SerialQueue::dispatch(std::function<void()> task) {
    if (queue_ == nullptr) {
        return false;
    }
    auto* fn = new std::function<void()>(std::move(task));
    dispatch_async_f(queue_, fn, [](void* context) {
        auto task_ptr = std::unique_ptr<std::function<void()>>(
            static_cast<std::function<void()>*>(context));
        (*task_ptr)();
    });
    return true;
}

bool SerialQueue::is_on_queue_thread() const {
    // dispatch_get_specific(key) 只在「当前线程正在执行本队列的任务」时返回本队列的上下文
    return queue_ != nullptr && dispatch_get_specific(&kQueueThreadKey) == this;
}

bool SerialQueue::dispatch_sync(std::function<void()> task) {
    if (is_on_queue_thread()) {
        // 已在队列线程上：再分派给自己会自死锁，直接内联执行
        task();
        return true;
    }
    if (queue_ == nullptr) {
        return false;
    }
    SyncCallState state;
    state.task = std::move(task);
    dispatch_sync_f(queue_, &state, [](void* context) { run_sync_call(context); });
    if (state.exception) {
        std::rethrow_exception(state.exception);
    }
    return true;
}

#else  // Android / Linux

namespace {

/// 当前线程正在为哪个 SerialQueue 服务（thread_local，只由队列线程自己读写）。
/// 构造线程启动 std::thread 后才完成 thread_ 的移动赋值：队列线程此刻调用 is_on_queue_thread()
/// 绝不能去读 thread_（数据竞争，且会读到未赋值的 id 把自己判成非队列线程）
thread_local SerialQueue* t_current_queue = nullptr;

/// 队列线程身份守卫：线程函数期间标识本线程归属的队列，退出时清空
struct CurrentQueueScope {
    explicit CurrentQueueScope(SerialQueue* queue) : previous(t_current_queue) {
        t_current_queue = queue;
    }
    ~CurrentQueueScope() { t_current_queue = previous; }
    SerialQueue* previous;
};

/// 作用域退出守卫：线程函数无论从哪条路径返回（含线程作用域提前退出）都执行清理
template <typename F>
struct ScopeExit {
    explicit ScopeExit(F fn) : fn(std::move(fn)) {}
    ~ScopeExit() { fn(); }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    F fn;
};

}  // namespace

SerialQueue::SerialQueue(const std::string& label, ThreadScope thread_scope)
    : thread_scope_(std::move(thread_scope)) {
    thread_ = std::thread([this] {
        CurrentQueueScope queue_scope(this);
        // 线程退出即队列停止（run_loop 可能从未运行，如 JNI attach 失败）：唤醒 / 放弃排队中的同步任务，
        // 否则 dispatch_sync 会永久阻塞在 finished.get()
        const auto exit_scope = ScopeExit([this] { stop_and_abandon_pending_tasks(); });
        (void)exit_scope;
        if (thread_scope_) {
            thread_scope_([this] { run_loop(); });
            return;
        }
        run_loop();
    });
    pthread_setname_np(thread_.native_handle(), label.substr(0, 15).c_str());
}

SerialQueue::~SerialQueue() {
    stop_and_abandon_pending_tasks();
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void SerialQueue::stop_and_abandon_pending_tasks() {
    std::lock_guard<std::mutex> lock(mutex_);
    shutdown_ = true;
    abandon_pending_tasks_locked();
}

void SerialQueue::abandon_pending_tasks_locked() {
    // 未执行的任务直接丢弃；同步任务必须唤醒其等待方（dispatch_sync 返回 false）
    while (!tasks_.empty()) {
        Task task = std::move(tasks_.front());
        tasks_.pop();
        if (task.abandon) {
            task.abandon();
        }
    }
}

bool SerialQueue::dispatch(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 队列已停止（线程退出 / 析构）：拒绝入队，否则任务永远不会被执行，
        // 等待其回调的调用方只能等到超时
        if (shutdown_) {
            return false;
        }
        tasks_.push(Task{std::move(task), nullptr});
    }
    cv_.notify_one();
    return true;
}

bool SerialQueue::is_on_queue_thread() const {
    // 只看当前线程自己的标识：线程作用域一启动（早于 run_loop）就是队列线程，不读 thread_（无数据竞争）
    return t_current_queue == this;
}

bool SerialQueue::dispatch_sync(std::function<void()> task) {
    if (is_on_queue_thread()) {
        // 已在队列线程上：再入队等待会自死锁，直接内联执行（异常直接传给调用方）
        task();
        return true;
    }
    // promise 的值即「是否真的执行」：被队列析构放弃时为 false
    auto done = std::make_shared<std::promise<bool>>();
    auto finished = done->get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return false;
        }
        tasks_.push(Task{
            [task = std::move(task), done]() mutable {
                try {
                    task();
                    done->set_value(true);
                } catch (...) {
                    done->set_exception(std::current_exception());
                }
            },
            [done] { done->set_value(false); },
        });
    }
    cv_.notify_one();
    return finished.get();
}

void SerialQueue::run_loop() {
    while (true) {
        Task task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return shutdown_ || !tasks_.empty(); });
            if (shutdown_ && tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop();
        }
        task.run();
    }
}

#endif

}  // namespace compat
