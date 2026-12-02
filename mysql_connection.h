#ifndef SMART_DEVICE_MYSQL_CONNECTION_H
#define SMART_DEVICE_MYSQL_CONNECTION_H

#include <cstdint>
#include <memory>
#include <string>

struct MYSQL;
struct MYSQL_BIND;

struct MySQLConfig
{
    std::string host;
    std::string user;
    std::string password;
    std::string database;
    unsigned int port = 3306;
    unsigned int connect_timeout = 3;
    unsigned int read_timeout = 5;
    unsigned int write_timeout = 5;
};

// The application owns mysql_library_init/end and per-thread initialization.
// Serialize all access, including status queries and destruction.
class MySQLConnection
{
public:
    struct Error
    {
        const char* operation = "";
        unsigned int code = 0;
        bool commit_outcome_unknown = false;
        bool rollback_failed = false;
        unsigned int rollback_code = 0;
        bool statement_close_failed = false;
        unsigned int statement_close_code = 0;
    };

    explicit MySQLConnection(const MySQLConfig& config);
    ~MySQLConnection() = default;

    MySQLConnection(const MySQLConnection&) = delete;
    MySQLConnection& operator=(const MySQLConnection&) = delete;
    MySQLConnection(MySQLConnection&&) = delete;
    MySQLConnection& operator=(MySQLConnection&&) = delete;

    // Supply UTC timestamps formatted as YYYY-MM-DD HH:MM:SS.mmm.
    // False alone is insufficient to decide whether to retry. In autocommit
    // mode a successful write can already be committed when statement close fails.
    // This module provides no message-level idempotency.
    // Inserts a first registration or reads an existing one. The output is
    // updated only after the transaction commits successfully.
    bool RegisterDevice(uint32_t device_id, const std::string& registered_at,
                        std::string& first_seen);
    bool UpsertDevice(uint32_t device_id, const std::string& first_seen,
                      const std::string& last_seen);
    bool SaveDeviceReport(uint32_t device_id, const std::string& first_seen,
                          const std::string& payload, const std::string& report_time);
    // Checks the current connection only. A later operation can still fail.
    bool Ping();
    Error LastError() const noexcept { return error_; }
    // Indicates whether this connection can continue to be used.
    bool IsReusable() const noexcept { return reusable_; }

private:
    struct ConnectionCloser
    {
        void operator()(MYSQL* connection) const noexcept;
    };

    bool InsertDeviceReport(uint32_t device_id, const std::string& payload,
                            const std::string& report_time);
    bool BeginTransaction();
    bool Commit();
    void Rollback() noexcept;
    bool Execute(const char* sql, MYSQL_BIND* parameters, std::string* first_seen = nullptr);
    bool RecordError(const char* operation, unsigned int code) noexcept;

    std::unique_ptr<MYSQL, ConnectionCloser> connection_;
    Error error_;
    bool reusable_ = true;
};

#endif
