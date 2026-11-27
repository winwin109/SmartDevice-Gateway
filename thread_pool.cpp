#include "thread_pool.h"

#include <iostream>
#include <stdexcept>
#include <utility>

ThreadPool::ThreadPool(std::size_t worker_count, std::size_t max_tasks, TaskHandler handler)
    : stop_(false), max_tasks_(max_tasks), handler_(std::move(handler))
{
    if (worker_count == 0)
    {
        throw std::invalid_argument("ThreadPool: worker_count must be greater than 0");
    }
    if (max_tasks == 0)
    {
        throw std::invalid_argument("ThreadPool: max_tasks must be greater than 0");
    }

    try
    {
        workers_.reserve(worker_count);
        for (std::size_t i = 0; i < worker_count; ++i)
        {
            workers_.emplace_back(&ThreadPool::WorkerLoop, this);
        }
    }
    catch (...)
    {
        // 线程创建过程中发生异常：停止已创建的线程并 join，避免 std::terminate。
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        not_empty_.notify_all();

        for (auto &worker : workers_)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
        throw;
    }
}

ThreadPool::~ThreadPool()
{
    Stop();

    // 必须 join 所有 Worker，确保线程全部退出后再销毁成员资源。
    for (auto &worker : workers_)
    {
        if (worker.joinable())
        {
            worker.join();
        }
    }
}

void ThreadPool::Stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_)
        {
            return;
        }
        stop_ = true;
    }
    not_empty_.notify_all();
}

bool ThreadPool::SubmitTask(BusinessTask task)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // 已停止：拒绝新任务。
        if (stop_)
        {
            return false;
        }

        // 队列已满：非阻塞，立即返回 false。
        if (tasks_.size() >= max_tasks_)
        {
            return false;
        }

        tasks_.push(std::move(task));
    }

    not_empty_.notify_one();
    return true;
}

void ThreadPool::WorkerLoop()
{
    for (;;)
    {
        BusinessTask task;

        {
            std::unique_lock<std::mutex> lock(mutex_);

            // 带谓词的等待：只有停止或队列非空时才返回。
            // 使用条件变量睡眠，禁止忙轮询。
            not_empty_.wait(lock, [this]
                            { return stop_ || !tasks_.empty(); });

            // 停止且队列为空时退出；停止但队列仍有任务则继续排空。
            if (stop_ && tasks_.empty())
            {
                return;
            }

            // 取出任务后立即释放队列锁。
            task = std::move(tasks_.front());
            tasks_.pop();
        }

        // 在锁外执行任务，避免耗时任务阻塞其他 Worker 与任务提交。
        try
        {
            ExecuteTask(task);
        }
        catch (const std::exception &e)
        {
            std::cerr << "任务执行异常: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "任务执行发生未知异常" << std::endl;
        }
    }
}

void ThreadPool::ExecuteTask(const BusinessTask &task)
{
    if (handler_)
    {
        handler_(task);
        return;
    }

    // 最小任务执行入口：打印摘要，证明任务被 Worker 执行。
    std::cout << "[ThreadPool] execute task: device_id=" << task.device_id
              << ", type=" << static_cast<int>(task.type)
              << ", payload_len=" << task.payload.size() << std::endl;
}
