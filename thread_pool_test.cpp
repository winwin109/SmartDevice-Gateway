#include "thread_pool.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char *msg)
{
    if (cond)
    {
        std::cout << "    [PASS] " << msg << std::endl;
    }
    else
    {
        std::cout << "    [FAIL] " << msg << std::endl;
        ++g_failures;
    }
}

BusinessTask MakeTask(uint32_t device_id, MessageType type, std::size_t payload_len = 0)
{
    BusinessTask task;
    task.device_id = device_id;
    task.type = type;
    task.payload.assign(payload_len, 0xAB);
    return task;
}

// 用于统计执行次数，并让主线程安全地等待计数达到目标值。
class ExecutionCounter
{
public:
    void Increment()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++count_;
        }
        cv_.notify_all();
    }

    bool WaitUntil(int target, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [this, target] { return count_ >= target; });
    }

    int Count()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return count_;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int count_ = 0;
};

// 进程级 CPU 时间（秒）。忙轮询的线程会消耗大量 CPU，正确阻塞在条件变量上的线程几乎不消耗。
double ProcessCpuSeconds()
{
    return static_cast<double>(std::clock()) / CLOCKS_PER_SEC;
}

// 测试1：正常提交一个任务，任务能够被 Worker 执行。
void TestSubmitOneTask()
{
    std::cout << "测试1：正常提交一个任务 ...\n";

    ExecutionCounter counter;
    ThreadPool pool(2, 4, [&counter](const BusinessTask &) { counter.Increment(); });

    bool ok = pool.SubmitTask(MakeTask(1, MessageType::DATA_REPORT, 8));
    Check(ok, "任务提交返回 true");
    Check(counter.WaitUntil(1, std::chrono::milliseconds(2000)), "任务被 Worker 执行（计数达到 1）");
}

// 测试2：连续提交多个任务，所有被接受的任务均执行。
void TestSubmitManyTasks()
{
    std::cout << "测试2：连续提交多个任务 ...\n";

    ExecutionCounter counter;
    ThreadPool pool(2, 8, [&counter](const BusinessTask &) { counter.Increment(); });

    const int total = 6;
    int accepted = 0;
    for (int i = 0; i < total; ++i)
    {
        if (pool.SubmitTask(MakeTask(100 + i, MessageType::HEARTBEAT)))
        {
            ++accepted;
        }
    }

    Check(accepted == total, "全部 6 个任务被接受");
    Check(counter.WaitUntil(total, std::chrono::milliseconds(2000)), "全部 6 个任务执行完毕");
}

// 测试3：多线程并发提交任务，验证线程安全。
void TestConcurrentSubmit()
{
    std::cout << "测试3：多线程并发提交任务 ...\n";

    ExecutionCounter counter;
    ThreadPool pool(4, 256, [&counter](const BusinessTask &) { counter.Increment(); });

    const int producer_count = 4;
    const int per_producer = 100;
    const int total = producer_count * per_producer;

    std::atomic<int> accepted{0};
    std::vector<std::thread> producers;
    producers.reserve(producer_count);

    for (int p = 0; p < producer_count; ++p)
    {
        producers.emplace_back([&pool, &accepted, p] {
            for (int i = 0; i < per_producer; ++i)
            {
                if (pool.SubmitTask(MakeTask(1000 + p * 1000 + i, MessageType::DATA_REPORT, 16)))
                {
                    ++accepted;
                }
            }
        });
    }

    for (auto &t : producers)
    {
        t.join();
    }

    Check(accepted.load() == total, "并发提交的 400 个任务全部被接受");
    Check(counter.WaitUntil(total, std::chrono::milliseconds(5000)), "并发提交的 400 个任务全部执行完毕");
}

// 测试4：队列满时提交任务，立即返回 false。
void TestQueueFull()
{
    std::cout << "测试4：队列满时提交任务 ...\n";

    const uint32_t kBlockId = 0xDEAD;
    std::promise<void> blocked_promise;
    std::promise<void> release_promise;
    std::future<void> blocked_future = blocked_promise.get_future();
    std::future<void> release_future = release_promise.get_future();

    auto handler = [&](const BusinessTask &task) {
        if (task.device_id == kBlockId)
        {
            blocked_promise.set_value(); // 通知测试：Worker 已进入阻塞任务
            release_future.wait();       // 阻塞 Worker 直到测试释放
        }
    };

    // 1 个 Worker、队列容量 2：让 Worker 卡在阻塞任务上，从而让队列真正填满。
    ThreadPool pool(1, 2, handler);

    bool ok_block = pool.SubmitTask(MakeTask(kBlockId, MessageType::CONTROL_CMD));
    Check(ok_block, "阻塞任务提交成功");

    bool blocked = blocked_future.wait_for(std::chrono::milliseconds(2000)) == std::future_status::ready;
    Check(blocked, "Worker 已进入阻塞任务");

    bool a = pool.SubmitTask(MakeTask(1, MessageType::HEARTBEAT));
    bool b = pool.SubmitTask(MakeTask(2, MessageType::HEARTBEAT));
    bool c = pool.SubmitTask(MakeTask(3, MessageType::HEARTBEAT));

    Check(a, "队列未满时第 1 个任务提交成功");
    Check(b, "队列未满时第 2 个任务提交成功");
    Check(!c, "队列已满时第 3 个任务立即返回 false");

    release_promise.set_value(); // 释放 Worker，让其继续排空剩余任务，避免析构挂起
}

// 测试5：线程池停止后提交任务，返回 false。
void TestStopRejects()
{
    std::cout << "测试5：线程池停止后提交任务 ...\n";

    ExecutionCounter counter;
    ThreadPool pool(2, 4, [&counter](const BusinessTask &) { counter.Increment(); });

    bool ok_before = pool.SubmitTask(MakeTask(1, MessageType::HEARTBEAT));
    Check(ok_before, "停止前提交任务成功");

    pool.Stop();

    bool ok_after = pool.SubmitTask(MakeTask(2, MessageType::HEARTBEAT));
    Check(!ok_after, "停止后提交任务返回 false");

    Check(counter.WaitUntil(1, std::chrono::milliseconds(2000)), "停止前已接受的任务仍被排空执行");
}

// 测试6：析构时队列中仍有任务，验证已接受的任务全部执行完毕。
void TestDestructorDrains()
{
    std::cout << "测试6：析构时队列中仍有任务 ...\n";

    ExecutionCounter counter;
    {
        ThreadPool pool(1, 8, [&counter](const BusinessTask &) { counter.Increment(); });

        const int total = 5;
        for (int i = 0; i < total; ++i)
        {
            bool ok = pool.SubmitTask(MakeTask(10 + i, MessageType::DATA_REPORT, 4));
            Check(ok, "任务提交成功");
        }
        // 不显式 Stop，直接离开作用域触发析构排空。
    }

    Check(counter.Count() == 5, "析构后队列中的 5 个任务全部执行完毕");
}

// 测试7：多个 Worker 可以并行执行不同任务。
void TestParallelExecution()
{
    std::cout << "测试7：多个 Worker 并行执行 ...\n";

    const std::size_t worker_count = 4;
    std::atomic<int> active{0};
    std::atomic<int> max_active{0};

    auto handler = [&](const BusinessTask &) {
        int cur = active.fetch_add(1) + 1;
        int prev = max_active.load();
        while (cur > prev && !max_active.compare_exchange_weak(prev, cur))
        {
        }
        // 让任务保持短暂“在途”状态，使多个 Worker 能真正重叠执行。
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        active.fetch_sub(1);
    };

    {
        ThreadPool pool(worker_count, 16, handler);
        for (std::size_t i = 0; i < worker_count; ++i)
        {
            bool ok = pool.SubmitTask(MakeTask(static_cast<uint32_t>(i), MessageType::DATA_REPORT, 2));
            Check(ok, "任务提交成功");
        }
        // 析构会等待所有 Worker 完成，之后 max_active 即峰值并发数。
    }

    Check(max_active.load() >= 2, "多个 Worker 并行执行不同任务（峰值并发 >= 2）");
}

// 测试8：空闲 Worker 能正常等待新任务，不发生忙轮询。
void TestIdleWorkers()
{
    std::cout << "测试8：空闲 Worker 等待新任务 ...\n";

    ExecutionCounter counter;
    ThreadPool pool(4, 8, [&counter](const BusinessTask &) { counter.Increment(); });

    // 让 Worker 进入空闲等待状态。
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // 测量一段空闲窗口内的进程 CPU 时间：若忙轮询，4 个 Worker 会大量消耗 CPU；
    // 若正确阻塞在条件变量上，CPU 时间几乎为 0。
    double cpu_start = ProcessCpuSeconds();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    double cpu_end = ProcessCpuSeconds();
    double cpu_delta = cpu_end - cpu_start;

    // 忙轮询时 4 个 Worker 在 200ms 内约消耗 0.8s CPU；正常阻塞时远小于 0.3s。
    bool no_busy_wait = cpu_delta < 0.3;
    Check(no_busy_wait, "空闲 Worker 未发生忙轮询（CPU 时间增量远小于忙轮询）");

    // 额外验证：空闲 Worker 之后仍能被唤醒处理新任务。
    bool ok = pool.SubmitTask(MakeTask(1, MessageType::HEARTBEAT));
    Check(ok, "向空闲线程池提交任务成功");
    Check(counter.WaitUntil(1, std::chrono::milliseconds(2000)), "空闲 Worker 被唤醒并执行新任务");
}

// 测试9：构造参数非法时抛出异常（不创建线程池）。
void TestInvalidConstructorArgs()
{
    std::cout << "测试9：非法构造参数 ...\n";

    bool threw_zero_workers = false;
    try
    {
        ThreadPool pool(0, 4);
    }
    catch (const std::invalid_argument &)
    {
        threw_zero_workers = true;
    }
    Check(threw_zero_workers, "worker_count = 0 抛出 std::invalid_argument");

    bool threw_zero_tasks = false;
    try
    {
        ThreadPool pool(2, 0);
    }
    catch (const std::invalid_argument &)
    {
        threw_zero_tasks = true;
    }
    Check(threw_zero_tasks, "max_tasks = 0 抛出 std::invalid_argument");
}

// 测试10：单个任务抛出异常被捕获，Worker 不退出，后续任务仍执行。
void TestExceptionIsolation()
{
    std::cout << "测试10：任务异常隔离 ...\n";

    const uint32_t kExceptionId = 0xBADC0DE;

    // 异常任务进入 handler 后先通过 promise 通知主线程“确实执行到了抛异常的分支”，
    // 再抛出异常；正常任务则通过计数器的条件变量通知执行结果。
    std::promise<void> exception_thrown;
    std::future<void> exception_thrown_future = exception_thrown.get_future();

    ExecutionCounter counter; // 统计正常任务执行次数

    auto handler = [&](const BusinessTask &task) {
        if (task.device_id == kExceptionId)
        {
            exception_thrown.set_value();
            throw std::runtime_error("injected test exception");
        }
        counter.Increment();
    };

    // 单 Worker 线程池：确保异常任务与后续正常任务由同一个 Worker 顺序处理。
    ThreadPool pool(1, 4, handler);

    bool ok_exc = pool.SubmitTask(MakeTask(kExceptionId, MessageType::DATA_REPORT));
    Check(ok_exc, "异常任务提交成功");

    bool ok_normal = pool.SubmitTask(MakeTask(1, MessageType::HEARTBEAT));
    Check(ok_normal, "正常任务提交成功");

    // 等待异常任务确实被 Worker 执行并抛出了异常。
    bool threw = exception_thrown_future.wait_for(std::chrono::milliseconds(2000)) == std::future_status::ready;
    Check(threw, "异常任务被 Worker 执行并抛出异常");

    // 后续正常任务仍被同一 Worker 执行，说明异常被捕获、Worker 未因异常退出。
    Check(counter.WaitUntil(1, std::chrono::milliseconds(2000)), "异常后后续正常任务仍被 Worker 执行");
}

} // namespace

int main()
{
    TestSubmitOneTask();
    TestSubmitManyTasks();
    TestConcurrentSubmit();
    TestQueueFull();
    TestStopRejects();
    TestDestructorDrains();
    TestParallelExecution();
    TestIdleWorkers();
    TestInvalidConstructorArgs();
    TestExceptionIsolation();

    std::cout << "\n";
    if (g_failures == 0)
    {
        std::cout << "全部测试通过" << std::endl;
        return 0;
    }

    std::cout << "存在 " << g_failures << " 个失败检查" << std::endl;
    return 1;
}
