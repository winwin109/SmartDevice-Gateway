#include "mysql_connection.h"

#include <mysql.h>
#include <mysqld_error.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <type_traits>

static_assert(!std::is_copy_constructible_v<MySQLConnection>);
static_assert(!std::is_copy_assignable_v<MySQLConnection>);
static_assert(!std::is_move_constructible_v<MySQLConnection>);
static_assert(!std::is_move_assignable_v<MySQLConnection>);

namespace
{
void Check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void Pass(int number, const char* message)
{
    std::cout << "[PASS " << number << "] " << message << '\n';
}

class ClientLibrary
{
public:
    ClientLibrary()
    {
        Check(mysql_library_init(0, nullptr, nullptr) == 0, "mysql_library_init failed");
    }

    ~ClientLibrary()
    {
        mysql_thread_end();
        mysql_library_end();
    }
};

std::string Query(MYSQL* connection, const std::string& sql, unsigned int value_column = 0)
{
    Check(mysql_real_query(connection, sql.data(), sql.size()) == 0, "observer query failed");
    if (mysql_field_count(connection) == 0)
        return {};

    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> result(
        mysql_store_result(connection), mysql_free_result);
    Check(result && mysql_num_rows(result.get()) == 1 && mysql_num_fields(result.get()) == value_column + 1,
          "unexpected observer result shape");
    MYSQL_ROW row = mysql_fetch_row(result.get());
    Check(row && row[value_column], "unexpected observer result value");
    const auto* lengths = mysql_fetch_lengths(result.get());
    Check(lengths != nullptr, "missing observer result length");
    return std::string(row[value_column], lengths[value_column]);
}

std::string SessionCount(MYSQL* observer)
{
    return Query(observer, "SELECT COUNT(*) FROM information_schema.PROCESSLIST "
                           "WHERE DB = DATABASE() AND ID <> CONNECTION_ID()");
}

void WaitForSessions(MYSQL* observer, const char* expected)
{
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        if (SessionCount(observer) == expected)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    Check(false, "unexpected number of test sessions");
}

std::string TargetSessionId(MYSQL* observer)
{
    const std::string id = Query(observer, "SELECT ID FROM information_schema.PROCESSLIST "
                                           "WHERE DB = DATABASE() AND ID <> CONNECTION_ID()");
    Check(!id.empty() && id.find_first_not_of("0123456789") == std::string::npos,
          "invalid test session id");
    return id;
}

void Run(const MySQLConfig& config, const std::string& completion_type)
{
    constexpr uint32_t device = 4294967295U;
    constexpr uint32_t reported_device = 42;
    constexpr uint32_t rejected_device = 43;
    const std::string early = "2026-01-01 00:00:00.123";
    const std::string middle = "2026-01-02 00:00:00.456";
    const std::string late = "2026-01-03 00:00:00.789";
    const std::string later = "2026-01-04 00:00:00.999";
    const std::string payload = R"({"text":"单引号 ' 双引号 \" 反斜杠 \\ 换行\n"})";
    const std::string expected_text = "单引号 ' 双引号 \" 反斜杠 \\ 换行\n";

    std::unique_ptr<MYSQL, decltype(&mysql_close)> observer(mysql_init(nullptr), mysql_close);
    Check(observer != nullptr, "observer mysql_init failed");
    Check(mysql_real_connect(observer.get(), config.host.c_str(), config.user.c_str(),
                             config.password.c_str(), config.database.c_str(),
                             config.port, nullptr, 0) != nullptr, "observer connect failed");
    MYSQL* db = observer.get();
    Check(mysql_set_character_set(db, "utf8mb4") == 0, "observer charset setup failed");
    Check(Query(db, "SELECT (SELECT COUNT(*) FROM devices) + "
                    "(SELECT COUNT(*) FROM device_reports)") == "0", "test tables must be empty");
    Check(SessionCount(db) == "0", "test schema must have no other sessions");
    const auto statement_count = [&] {
        return Query(db, "SHOW GLOBAL STATUS LIKE 'Prepared_stmt_count'", 1);
    };
    const std::string initial_statements = statement_count();

    {
        MySQLConnection connection(config);
        Check(connection.IsReusable(), "new connection is unusable");
        WaitForSessions(db, "1");
        Pass(1, "connection established");

        std::string target_thread;
        if (!completion_type.empty())
        {
            target_thread = Query(db, "SELECT THREAD_ID FROM performance_schema.threads "
                                      "WHERE INSTRUMENTED = 'YES' AND PROCESSLIST_ID = " +
                                      TargetSessionId(db));
            Check(!target_thread.empty() &&
                  target_thread.find_first_not_of("0123456789") == std::string::npos,
                  "invalid Performance Schema thread id");
            const auto actual = Query(db, "SELECT VARIABLE_VALUE "
                                          "FROM performance_schema.variables_by_thread "
                                          "WHERE VARIABLE_NAME = 'completion_type' AND THREAD_ID = " +
                                          target_thread);
            std::cout << "[TRANSACTION] target THREAD_ID=" << target_thread
                      << " completion_type=" << actual << '\n';
            Check(actual == completion_type, "target session inherited wrong completion_type");
        }
        const auto check_completed = [&](const char* stage, const char* expected) {
            if (target_thread.empty())
                return;
            const auto state = Query(db, "SELECT CONCAT(STATE, '/', "
                                         "IF(END_EVENT_ID IS NULL, 'OPEN', 'ENDED')) "
                                         "FROM performance_schema.events_transactions_current "
                                         "WHERE THREAD_ID = " + target_thread);
            std::cout << "[TRANSACTION] " << completion_type << ' ' << stage
                      << ": " << state << '\n';
            Check(state == expected, "target transaction did not end in the expected state");
            Check(connection.IsReusable() && connection.Ping(), "target connection unusable");
        };

        MySQLConfig incorrect = config;
        incorrect.password += "-smdv-invalid";
        bool rejected = false;
        try
        {
            MySQLConnection invalid(incorrect);
        }
        catch (const std::runtime_error& error)
        {
            rejected = std::string(error.what()) == "mysql_real_connect failed (MySQL error " +
                       std::to_string(ER_ACCESS_DENIED_ERROR) + ")";
        }
        Check(rejected, "expected access denied");
        WaitForSessions(db, "1");
        Pass(2, "invalid credentials rejected");

        Check(connection.Ping(), "normal Ping failed");
        Pass(3, "normal Ping");

        const auto times = [&] {
            return Query(db, "SELECT CONCAT(first_seen, '|', last_seen) "
                             "FROM devices WHERE device_id = 4294967295");
        };
        Check(connection.UpsertDevice(device, middle, middle) && times() == middle + "|" + middle,
              "new device upsert failed");
        Pass(4, "new device with UINT32_MAX");

        Check(connection.UpsertDevice(device, middle, late) && times() == middle + "|" + late,
              "repeated upsert failed");
        Pass(5, "existing device upsert");

        Check(connection.UpsertDevice(device, early, middle) && times() == early + "|" + late &&
              connection.UpsertDevice(device, middle, middle) && times() == early + "|" + late,
              "out-of-order timestamps changed incorrectly");
        Pass(6, "out-of-order first_seen and last_seen");

        Check(connection.SaveDeviceReport(device, early, "{}", late), "valid JSON report failed");
        Check(Query(db, "SELECT COUNT(*) FROM device_reports WHERE device_id = 4294967295 "
                        "AND report_time = '2026-01-03 00:00:00.789' AND JSON_LENGTH(payload) = 0")
                  == "1", "valid JSON report was not committed");
        check_completed("commit", "COMMITTED/ENDED");
        Pass(7, "valid JSON report committed");

        Check(connection.SaveDeviceReport(reported_device, early, payload, late),
              "report for absent device failed");
        Check(Query(db, "SELECT CONCAT(first_seen, '|', last_seen) FROM devices WHERE device_id = 42")
                  == early + "|" + late, "automatic device upsert was not committed");
        Pass(8, "report automatically upserts absent device");

        Check(Query(db, "SELECT JSON_UNQUOTE(JSON_EXTRACT(payload, '$.text')) "
                        "FROM device_reports WHERE device_id = 42") == expected_text,
              "bound payload did not round-trip");
        Pass(9, "quotes, Chinese and escape characters round-tripped");

        Check(!connection.SaveDeviceReport(rejected_device, early, "{", later) &&
              connection.LastError().code == ER_INVALID_JSON_TEXT && connection.IsReusable(),
              "invalid JSON did not produce a recoverable SQL error");
        Check(Query(db, "SELECT COUNT(*) FROM devices WHERE device_id = 43") == "0" &&
              Query(db, "SELECT COUNT(*) FROM device_reports WHERE device_id = 43") == "0",
              "first report rollback left rows");
        check_completed("rollback of new device", "ROLLED BACK/ENDED");
        Pass(10, "invalid JSON rolls back newly inserted device");

        Check(!connection.SaveDeviceReport(device, "2025-12-31 23:59:59.000", "{", later) &&
              connection.LastError().code == ER_INVALID_JSON_TEXT && times() == early + "|" + late &&
              Query(db, "SELECT COUNT(*) FROM device_reports WHERE device_id = 4294967295") == "1",
              "failed report did not roll back existing device changes");
        check_completed("rollback of existing device", "ROLLED BACK/ENDED");
        Pass(11, "failed report rolls back existing device timestamps");

        Check(connection.IsReusable() && connection.SaveDeviceReport(device, early, "[]", later) &&
              times() == early + "|" + later &&
              Query(db, "SELECT COUNT(*) FROM device_reports WHERE device_id = 4294967295") == "2",
              "next legal report failed");
        check_completed("commit after rollback", "COMMITTED/ENDED");
        Pass(12, "successful report after rollback, with valid JSON array");
        Check(statement_count() == initial_statements,
              "prepared statements survived their operations");
    }
    WaitForSessions(db, "0");

    {
        MySQLConnection connection(config);
        Query(db, "KILL CONNECTION " + TargetSessionId(db));
        WaitForSessions(db, "0");
        Check(!connection.UpsertDevice(device, early, late) &&
              connection.LastError().code != 0 && !connection.IsReusable() &&
              !connection.Ping() && !connection.IsReusable(), "lost connection still usable");
    }
    Pass(13, "killed session rejected and marked non-reusable");
    Pass(14, "compile-time copy and move checks");
    WaitForSessions(db, "0");
    Pass(15, "failed authentication and destruction left no test sessions, statements released");

    {
        MySQLConnection connection(config);
        std::string first_seen;
        Check(connection.RegisterDevice(44, middle, first_seen) && first_seen == middle,
              "first registration failed or returned the wrong first_seen");
        Pass(16, "first registration inserted the device");

        Check(connection.RegisterDevice(44, late, first_seen) && first_seen == middle &&
              connection.RegisterDevice(44, early, first_seen) && first_seen == middle,
              "duplicate registration changed the first_seen");
        Pass(17, "duplicate registration preserved first_seen with later and earlier timestamps");

        Check(first_seen == Query(db, "SELECT first_seen FROM devices WHERE device_id = 44"),
              "returned first_seen differs from the stored first_seen");
        Check(statement_count() == initial_statements, "registration left prepared statements open");
        Pass(18, "returned first_seen matches the database");
    }
}
}

int main()
{
    const char* database = std::getenv("SMDV_MYSQL_TEST_DATABASE");
    const char* user = std::getenv("SMDV_MYSQL_TEST_USER");
    const char* password = std::getenv("SMDV_MYSQL_TEST_PASSWORD");
    if (!database || std::string(database) != "smart_device_test" || !user || !*user || !password)
    {
        std::cerr << "Set SMDV_MYSQL_TEST_DATABASE=smart_device_test and provide "
                     "SMDV_MYSQL_TEST_USER and SMDV_MYSQL_TEST_PASSWORD for an isolated instance.\n";
        return 2;
    }
    // Optional checks require Performance Schema transaction instrumentation and
    // SELECT on threads, variables_by_thread and events_transactions_current.
    // Set the isolated server's GLOBAL completion_type before running this test.
    const char* mode = std::getenv("SMDV_MYSQL_TEST_COMPLETION_TYPE");
    const std::string completion_type = mode ? mode : "";
    if (!completion_type.empty() && completion_type != "NO_CHAIN" &&
        completion_type != "CHAIN" && completion_type != "RELEASE")
    {
        std::cerr << "SMDV_MYSQL_TEST_COMPLETION_TYPE must be NO_CHAIN, CHAIN or RELEASE.\n";
        return 2;
    }

    try
    {
        ClientLibrary library;
        // localhost uses a Unix socket. MYSQL_UNIX_PORT can select the isolated socket.
        Run(MySQLConfig{"localhost", user, password, database}, completion_type);
    }
    catch (const std::exception& error)
    {
        std::cerr << "[FAIL] " << error.what() << '\n';
        return 1;
    }
}
