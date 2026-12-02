#include "mysql_connection_pool.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <utility>

namespace
{
constexpr std::chrono::seconds retry_delays[] = {
    std::chrono::seconds{1}, std::chrono::seconds{2}, std::chrono::seconds{4},
    std::chrono::seconds{8}, std::chrono::seconds{16}, std::chrono::seconds{30}
};
constexpr std::size_t last_retry_index = 5;
}

ConnectionLease::ConnectionLease(MySQLConnectionPool& pool,
                                 std::unique_ptr<MySQLConnection> connection) noexcept
    : pool_(&pool), connection_(std::move(connection))
{
}

ConnectionLease::~ConnectionLease() noexcept
{
    Reset();
}

ConnectionLease::ConnectionLease(ConnectionLease&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)), connection_(std::move(other.connection_))
{
}

ConnectionLease& ConnectionLease::operator=(ConnectionLease&& other) noexcept
{
    if (this != &other)
    {
        Reset();
        pool_ = std::exchange(other.pool_, nullptr);
        connection_ = std::move(other.connection_);
    }
    return *this;
}

void ConnectionLease::Reset() noexcept
{
    if (auto* pool = std::exchange(pool_, nullptr))
        pool->Release(std::move(connection_));
}

MySQLConnectionPool::MySQLConnectionPool(MySQLConfig config, std::size_t max_connections)
    : config_(std::move(config)), max_connections_(max_connections)
{
    if (max_connections_ == 0)
        throw std::invalid_argument("MySQLConnectionPool requires positive capacity");
    idle_.reserve(max_connections_);
}

MySQLConnectionPool::~MySQLConnectionPool() noexcept
{
    Stop();
    assert(total_connections_ == 0 && !creating_connection_);
}

ConnectionLease MySQLConnectionPool::Acquire(std::chrono::milliseconds timeout)
{
    if (timeout <= std::chrono::milliseconds::zero())
        return {};

    const auto start = Clock::now();
    const auto max_timeout =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - start);
    const auto deadline = start + std::min(timeout, max_timeout);
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;)
    {
        const auto now = Clock::now();
        if (stopped_ || now >= deadline)
            return {};

        if (!idle_.empty())
        {
            auto connection = std::move(idle_.back());
            idle_.pop_back();
            return ConnectionLease(*this, std::move(connection));
        }

        auto wake_at = deadline;
        if (total_connections_ < max_connections_ && !creating_connection_)
        {
            if (now >= retry_at_)
            {
                ++total_connections_;
                creating_connection_ = true;
                lock.unlock();

                std::unique_ptr<MySQLConnection> connection;
                try
                {
                    connection = std::make_unique<MySQLConnection>(config_);
                }
                catch (...)
                {
                    // A failed constructor has already cleaned up any MYSQL handle.
                }

                lock.lock();
                creating_connection_ = false;
                if (!connection)
                {
                    --total_connections_;
                    retry_at_ = Clock::now() + retry_delays[consecutive_failures_];
                    consecutive_failures_ = std::min(consecutive_failures_ + 1, last_retry_index);
                }
                else
                {
                    consecutive_failures_ = 0;
                    retry_at_ = Clock::time_point::min();
                    if (stopped_)
                    {
                        lock.unlock();
                        Release(std::move(connection));
                        return {};
                    }
                    // Publish even if this caller's deadline expired. A waiter
                    // with time remaining can acquire the new connection.
                    assert(idle_.size() < idle_.capacity());
                    idle_.push_back(std::move(connection));
                }
                changed_.notify_all();
                continue;
            }
            wake_at = std::min(deadline, retry_at_);
        }
        changed_.wait_until(lock, wake_at);
    }
}

void MySQLConnectionPool::Release(std::unique_ptr<MySQLConnection> connection) noexcept
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopped_ && connection->IsReusable())
        {
            // This connection owns a slot, so idle_.size() < max_connections_.
            // The reserved vector has space and moving a unique_ptr cannot throw.
            assert(idle_.size() < idle_.capacity());
            idle_.push_back(std::move(connection));
        }
    }
    if (connection)
    {
        connection.reset();
        std::lock_guard<std::mutex> lock(mutex_);
        --total_connections_;
    }
    changed_.notify_all();
}

void MySQLConnectionPool::Stop()
{
    std::vector<std::unique_ptr<MySQLConnection>> retired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_)
            return;

        stopped_ = true;
        total_connections_ -= idle_.size();
        retired.swap(idle_);
    }
    changed_.notify_all();
}
