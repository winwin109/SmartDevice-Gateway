#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

#include "business_task.h"

// 固定 Worker 数量 + 有界任务队列的 C++17 线程池。
// - SubmitTask：非阻塞，队列满或已停止时立即返回 false。
// - Stop / 析构：停止后拒绝新任务，同时排空已接受的任务再退出。
class ThreadPool
{
public:
    // 任务执行回调：默认打印任务摘要；测试可注入自定义回调以统计执行次数。
    //
    // 线程安全约定：
    // - 同一个 ThreadPool 的多个 Worker 会并发调用同一个 handler 实例。
    // - handler 访问共享数据（如计数器、容器、std::cout 等）时，必须自行加锁或使用
    //   原子操作等同步手段保证线程安全；线程池不会为 handler 提供额外的互斥保护。
    using TaskHandler = std::function<void(const BusinessTask &)>;

    // worker_count / max_tasks 必须大于 0，否则抛出 std::invalid_argument。
    // handler 为空时使用默认打印行为。
    explicit ThreadPool(std::size_t worker_count, std::size_t max_tasks, TaskHandler handler = nullptr);
    ~ThreadPool();

    // 停止接收新任务；已入队任务仍会被 Worker 处理完毕。幂等。
    void Stop();

    // 非阻塞提交：任务通过值传递，线程池独立拥有任务数据。
    bool SubmitTask(BusinessTask task);

    ThreadPool(const ThreadPool &) = delete;
    ThreadPool &operator=(const ThreadPool &) = delete;

private:
    void WorkerLoop();
    void ExecuteTask(const BusinessTask &task);

    std::vector<std::thread> workers_;
    std::queue<BusinessTask> tasks_;

    std::mutex mutex_;                  // 保护 tasks_ 与 stop_
    std::condition_variable not_empty_; // Worker 等待新任务

    bool stop_;
    std::size_t max_tasks_;

    TaskHandler handler_; // 构造后不再修改，Worker 只读，无需加锁
};

#endif
