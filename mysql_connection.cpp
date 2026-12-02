#include "mysql_connection.h"

#include <errmsg.h>
#include <mysql.h>
#include <mysqld_error.h>

#include <limits>
#include <stdexcept>

namespace
{
void CheckSetup(bool success, MYSQL* connection, const char* operation)
{
    if (!success)
    {
        // Client/server error text may contain configuration or input data.
        throw std::runtime_error(std::string(operation) + " failed (MySQL error " +
                                 std::to_string(mysql_errno(connection)) + ")");
    }
}

MYSQL_BIND BindDeviceId(uint32_t& device_id)
{
    MYSQL_BIND bind{};
    bind.buffer_type = MYSQL_TYPE_LONG;
    bind.buffer = &device_id;
    bind.is_unsigned = true;
    return bind;
}

MYSQL_BIND BindString(const std::string& value, unsigned long& length)
{
    static_assert(std::numeric_limits<unsigned long>::max() >=
                  std::numeric_limits<std::size_t>::max());
    MYSQL_BIND bind{};
    bind.buffer_type = MYSQL_TYPE_STRING;
    bind.buffer = const_cast<char*>(value.data()); // The input buffer is read-only to MySQL.
    length = static_cast<unsigned long>(value.size());
    bind.buffer_length = length;
    bind.length = &length;
    return bind;
}

struct StatementCloser
{
    MYSQL* connection;
    MySQLConnection::Error& error;
    bool& reusable;

    void operator()(MYSQL_STMT* statement) const noexcept
    {
        if (mysql_stmt_close(statement) != 0)
        {
            reusable = false;
            error.statement_close_failed = true;
            error.statement_close_code = mysql_errno(connection);
            if (*error.operation == '\0')
            {
                error.operation = "mysql_stmt_close";
                error.code = error.statement_close_code;
            }
        }
    }
};
}

void MySQLConnection::ConnectionCloser::operator()(MYSQL* connection) const noexcept
{
    mysql_close(connection);
}

MySQLConnection::MySQLConnection(const MySQLConfig& config)
    : connection_(mysql_init(nullptr))
{
    if (!connection_)
        throw std::runtime_error("mysql_init failed");

    MYSQL* connection = connection_.get();
    CheckSetup(mysql_options(connection, MYSQL_OPT_CONNECT_TIMEOUT, &config.connect_timeout) == 0,
               connection, "MYSQL_OPT_CONNECT_TIMEOUT");
    CheckSetup(mysql_options(connection, MYSQL_OPT_READ_TIMEOUT, &config.read_timeout) == 0,
               connection, "MYSQL_OPT_READ_TIMEOUT");
    CheckSetup(mysql_options(connection, MYSQL_OPT_WRITE_TIMEOUT, &config.write_timeout) == 0,
               connection, "MYSQL_OPT_WRITE_TIMEOUT");

    // MySQL 8.0 defaults to reconnect disabled. Leave the deprecated option untouched.
    CheckSetup(mysql_real_connect(connection, config.host.c_str(), config.user.c_str(),
                                  config.password.c_str(), config.database.c_str(),
                                  config.port, nullptr, 0) != nullptr,
               connection, "mysql_real_connect");
    CheckSetup(mysql_set_character_set(connection, "utf8mb4") == 0,
               connection, "mysql_set_character_set");
    CheckSetup(mysql_autocommit(connection, true) == 0, connection, "mysql_autocommit");
}

bool MySQLConnection::RecordError(const char* operation, unsigned int code) noexcept
{
    error_.operation = operation;
    error_.code = code;
    switch (code)
    {
    case CR_SERVER_GONE_ERROR:
    case CR_SERVER_LOST:
    case CR_SERVER_LOST_EXTENDED:
    case CR_CONNECTION_ERROR:
    case CR_COMMANDS_OUT_OF_SYNC:
    case CR_MALFORMED_PACKET:
    case CR_NET_PACKET_TOO_LARGE:
    case CR_SSL_CONNECTION_ERROR:
    case ER_SERVER_SHUTDOWN:
    case ER_CLIENT_INTERACTION_TIMEOUT:
    case ER_NET_READ_ERROR:
    case ER_NET_ERROR_ON_WRITE:
    case ER_NET_PACKETS_OUT_OF_ORDER:
    case ER_NET_PACKET_TOO_LARGE:
        reusable_ = false;
        break;
    }
    return false;
}

bool MySQLConnection::Execute(const char* sql, MYSQL_BIND* parameters, std::string* first_seen)
{
    // DATETIME(3) as YYYY-MM-DD HH:MM:SS.mmm, with room for the terminator.
    char timestamp[24]{};
    unsigned long length = 0;
    MYSQL* connection = connection_.get();
    std::unique_ptr<MYSQL_STMT, StatementCloser> statement(
        mysql_stmt_init(connection), StatementCloser{connection, error_, reusable_});
    if (!statement)
        return RecordError("mysql_stmt_init", mysql_errno(connection));

    const auto fail = [&](const char* operation) {
        // Use the numeric diagnostic. mysql_stmt_error may echo input data.
        const char* message = mysql_stmt_error(statement.get());
        if (!message || *message == '\0')
            operation = "prepared statement (no diagnostic text)";
        return RecordError(operation, mysql_stmt_errno(statement.get()));
    };
    if (mysql_stmt_prepare(statement.get(), sql, std::char_traits<char>::length(sql)) != 0)
        return fail("mysql_stmt_prepare");
    if (mysql_stmt_bind_param(statement.get(), parameters) != 0)
        return fail("mysql_stmt_bind_param");
    if (mysql_stmt_execute(statement.get()) != 0)
        return fail("mysql_stmt_execute");

    if (first_seen)
    {
        MYSQL_BIND result{};
        result.buffer_type = MYSQL_TYPE_STRING;
        result.buffer = timestamp;
        result.buffer_length = sizeof(timestamp);
        result.length = &length;
        if (mysql_stmt_bind_result(statement.get(), &result) != 0)
            return fail("mysql_stmt_bind_result");
        const int status = mysql_stmt_fetch(statement.get());
        if (status == MYSQL_NO_DATA)
            return RecordError("registration first_seen missing", 0);
        if (status != 0)
            return fail("mysql_stmt_fetch");
        if (length != sizeof(timestamp) - 1)
            return RecordError("registration first_seen has unexpected length", 0);
    }

    statement.reset();
    if (reusable_ && first_seen)
        first_seen->assign(timestamp, length);
    return reusable_;
}

bool MySQLConnection::RegisterDevice(uint32_t device_id, const std::string& registered_at,
                                    std::string& first_seen)
{
    if (!reusable_)
        return false;
    error_ = {};

    static constexpr char insert[] =
        "INSERT INTO devices (device_id, first_seen, last_seen) VALUES (?, ?, ?) "
        "ON DUPLICATE KEY UPDATE first_seen = devices.first_seen";
    static constexpr char select[] =
        "SELECT CAST(first_seen AS CHAR) FROM devices WHERE device_id = ?";
    unsigned long first_length = 0;
    unsigned long last_length = 0;
    MYSQL_BIND insert_parameters[] = {BindDeviceId(device_id),
                                     BindString(registered_at, first_length),
                                     BindString(registered_at, last_length)};
    MYSQL_BIND select_parameters[] = {BindDeviceId(device_id)};
    std::string stored_first_seen;

    try
    {
        if (BeginTransaction() && Execute(insert, insert_parameters) &&
            Execute(select, select_parameters, &stored_first_seen) && Commit())
        {
            first_seen.swap(stored_first_seen);
            return true;
        }
    }
    catch (...)
    {
        Rollback();
        throw;
    }
    Rollback();
    return false;
}

bool MySQLConnection::UpsertDevice(uint32_t device_id, const std::string& first_seen,
                                   const std::string& last_seen)
{
    if (!reusable_)
        return false;
    error_ = {};

    static constexpr char sql[] =
        "INSERT INTO devices (device_id, first_seen, last_seen) VALUES (?, ?, ?) AS incoming "
        "ON DUPLICATE KEY UPDATE first_seen = LEAST(devices.first_seen, incoming.first_seen), "
        "last_seen = GREATEST(devices.last_seen, incoming.last_seen)";
    unsigned long first_length = 0;
    unsigned long last_length = 0;
    MYSQL_BIND parameters[] = {BindDeviceId(device_id), BindString(first_seen, first_length),
                               BindString(last_seen, last_length)};
    return Execute(sql, parameters);
}

bool MySQLConnection::InsertDeviceReport(uint32_t device_id, const std::string& payload,
                                         const std::string& report_time)
{
    static constexpr char sql[] =
        "INSERT INTO device_reports (device_id, payload, report_time) VALUES (?, ?, ?)";
    unsigned long payload_length = 0;
    unsigned long time_length = 0;
    MYSQL_BIND parameters[] = {BindDeviceId(device_id), BindString(payload, payload_length),
                               BindString(report_time, time_length)};
    return Execute(sql, parameters);
}

bool MySQLConnection::BeginTransaction()
{
    if (mysql_query(connection_.get(), "START TRANSACTION") == 0)
        return true;
    return RecordError("START TRANSACTION", mysql_errno(connection_.get()));
}

bool MySQLConnection::Commit()
{
    if (mysql_query(connection_.get(), "COMMIT AND NO CHAIN NO RELEASE") == 0)
        return true;
    reusable_ = false;
    error_.commit_outcome_unknown = true;
    return RecordError("COMMIT", mysql_errno(connection_.get()));
}

void MySQLConnection::Rollback() noexcept
{
    if (mysql_query(connection_.get(), "ROLLBACK AND NO CHAIN NO RELEASE") != 0)
    {
        error_.rollback_failed = true;
        error_.rollback_code = mysql_errno(connection_.get());
        reusable_ = false;
        connection_.reset();
    }
}

bool MySQLConnection::SaveDeviceReport(uint32_t device_id, const std::string& first_seen,
                                       const std::string& payload, const std::string& report_time)
{
    if (!reusable_)
        return false;
    error_ = {};

    try
    {
        if (BeginTransaction() && UpsertDevice(device_id, first_seen, report_time) &&
            InsertDeviceReport(device_id, payload, report_time) && Commit())
            return true;
    }
    catch (...)
    {
        Rollback();
        throw;
    }
    Rollback();
    return false;
}

bool MySQLConnection::Ping()
{
    if (!reusable_)
        return false;
    error_ = {};
    if (mysql_ping(connection_.get()) == 0)
        return true;
    reusable_ = false;
    return RecordError("mysql_ping", mysql_errno(connection_.get()));
}
