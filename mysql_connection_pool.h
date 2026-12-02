#ifndef SMART_DEVICE_MYSQL_CONNECTION_POOL_H
#define SMART_DEVICE_MYSQL_CONNECTION_POOL_H

#include "mysql_connection.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

class MySQLConnectionPool;

class ConnectionLease
{
public:
    ConnectionLease() noexcept = default;
    ~ConnectionLease() noexcept;

    ConnectionLease(const ConnectionLease&) = delete;
    ConnectionLease& operator=(const ConnectionLease&) = delete;
    ConnectionLease(ConnectionLease&& other) noexcept;
    ConnectionLease& operator=(ConnectionLease&& other) noexcept;

    explicit operator bool() const noexcept { return connection_ != nullptr; }
    MySQLConnection& operator*() const noexcept { return *connection_; }
    MySQLConnection* operator->() const noexcept { return connection_.get(); }

private:
    friend class MySQLConnectionPool;
    ConnectionLease(MySQLConnectionPool& pool, std::unique_ptr<MySQLConnection> connection) noexcept;
    void Reset() noexcept;

    MySQLConnectionPool* pool_ = nullptr;
    std::unique_ptr<MySQLConnection> connection_;
};

// The caller owns MySQL library initialization and the MySQL thread environment
// on threads that acquire, use or release leases, or close idle connections.
// A lease and access to its connection must be serialized by its owner.
class MySQLConnectionPool
{
public:
    MySQLConnectionPool(MySQLConfig config, std::size_t max_connections);
    // Before destruction, stop new calls, wait for all in-flight pool calls
    // (including connection creation) to finish, and return all leases.
    ~MySQLConnectionPool() noexcept;

    MySQLConnectionPool(const MySQLConnectionPool&) = delete;
    MySQLConnectionPool& operator=(const MySQLConnectionPool&) = delete;

    // Non-positive timeouts return an empty lease. The deadline bounds waiting
    // and lease delivery. Synchronous connection setup can outlast the deadline.
    ConnectionLease Acquire(std::chrono::milliseconds timeout);

    // Rejects new acquisitions, wakes waiters and closes idle connections.
    // Returns without waiting for outstanding leases or connection creation.
    void Stop();

private:
    friend class ConnectionLease;
    friend struct MySQLConnectionPoolTestAccess;
    using Clock = std::chrono::steady_clock;
    void Release(std::unique_ptr<MySQLConnection> connection) noexcept;

    const MySQLConfig config_;
    const std::size_t max_connections_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::unique_ptr<MySQLConnection>> idle_;
    // Checked-out connections being discarded keep their slot until closed.
    std::size_t total_connections_ = 0;
    bool creating_connection_ = false;
    bool stopped_ = false;
    std::size_t consecutive_failures_ = 0;
    Clock::time_point retry_at_ = Clock::time_point::min();
};

#endif
