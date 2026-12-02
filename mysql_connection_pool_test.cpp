#include "mysql_connection_pool.h"

#include <mysql.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>

using namespace std::chrono_literals;
using TestClock = std::chrono::steady_clock;

static_assert(!std::is_copy_constructible_v<ConnectionLease>);
static_assert(!std::is_copy_assignable_v<ConnectionLease>);
static_assert(std::is_nothrow_move_constructible_v<ConnectionLease>);
static_assert(std::is_nothrow_move_assignable_v<ConnectionLease>);
static_assert(std::is_nothrow_destructible_v<ConnectionLease>);

struct MySQLConnectionPoolTestAccess
{
    struct State
    {
        std::size_t total, idle, failures;
        bool creating, stopped;
        TestClock::time_point retry_at;
    };

    static State Read(MySQLConnectionPool& pool)
    {
        std::lock_guard<std::mutex> lock(pool.mutex_);
        return {pool.total_connections_, pool.idle_.size(), pool.consecutive_failures_,
                pool.creating_connection_, pool.stopped_, pool.retry_at_};
    }

    static pthread_cond_t* WaitCondition(MySQLConnectionPool& pool)
    {
        return pool.changed_.native_handle();
    }

    static void ExpireBackoff(MySQLConnectionPool& pool)
    {
        std::lock_guard<std::mutex> lock(pool.mutex_);
        pool.retry_at_ = TestClock::time_point::min();
        pool.changed_.notify_all();
    }
};

namespace
{
void Check(bool condition, const char* message)
{
    if (!condition)
    {
        std::cerr << "FAIL: " << message << std::endl;
        std::abort();
    }
}

class MySQLThread
{
public:
    MySQLThread() { Check(mysql_thread_init() == 0, "mysql_thread_init"); }
    ~MySQLThread() { mysql_thread_end(); }
};

struct Probe
{
    std::mutex mutex;
    std::condition_variable changed;
    unsigned attempts = 0;
    unsigned active = 0;
    unsigned peak_active = 0;
    unsigned acquired = 0;
    unsigned leased = 0;
    unsigned release_through = 0;
    unsigned allow_attempt = 0;
    unsigned peak_leased = 0;
    bool gate = false;
    bool reject = false;
    std::set<std::thread::id> waiters;
    std::unordered_map<MYSQL*, unsigned long> live;
    std::set<unsigned long> closed;
};

Probe probe;
const char* isolated_socket = nullptr;
thread_local pthread_cond_t* acquire_condition = nullptr;

template <typename Predicate>
void Await(Predicate ready, const char* message)
{
    std::unique_lock<std::mutex> lock(probe.mutex);
    Check(probe.changed.wait_for(lock, 10s, ready), message);
}

template <typename Change>
void ChangeProbe(Change change)
{
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        change();
    }
    probe.changed.notify_all();
}

unsigned AttemptCount()
{
    std::lock_guard<std::mutex> lock(probe.mutex);
    return probe.attempts;
}

unsigned long OnlyLiveSession()
{
    std::lock_guard<std::mutex> lock(probe.mutex);
    Check(probe.live.size() == 1, "expected one live pool session");
    return probe.live.begin()->second;
}

void CheckClosed(unsigned long id)
{
    std::lock_guard<std::mutex> lock(probe.mutex);
    Check(probe.closed.count(id) == 1 && probe.live.empty(), "session was closed");
}

void RecordWait(pthread_cond_t* condition)
{
    if (condition == acquire_condition)
        ChangeProbe([] { probe.waiters.insert(std::this_thread::get_id()); });
}

ConnectionLease ObservedAcquire(MySQLConnectionPool& pool)
{
    acquire_condition = MySQLConnectionPoolTestAccess::WaitCondition(pool);
    auto lease = pool.Acquire(30s);
    acquire_condition = nullptr;
    return lease;
}

void CheckState(MySQLConnectionPool& pool, std::size_t total, std::size_t idle,
                bool creating, bool stopped = false)
{
    const auto s = MySQLConnectionPoolTestAccess::Read(pool);
    Check(s.total == total && s.idle == idle && s.creating == creating &&
              s.stopped == stopped, "pool capacity ledger");
}
}

extern "C" MYSQL* __real_mysql_real_connect(MYSQL*, const char*, const char*, const char*,
                                           const char*, unsigned, const char*, unsigned long);
extern "C" void __real_mysql_close(MYSQL*);
extern "C" MYSQL* __wrap_mysql_real_connect(MYSQL* handle, const char*, const char* user,
                                           const char* password, const char* db, unsigned,
                                           const char*, unsigned long flags)
{
    bool reject;
    {
        std::unique_lock<std::mutex> lock(probe.mutex);
        const auto attempt = ++probe.attempts;
        ++probe.active;
        if (probe.active > probe.peak_active)
            probe.peak_active = probe.active;
        probe.changed.notify_all();
        Check(probe.changed.wait_for(lock, 10s, [&] {
            return !probe.gate || probe.allow_attempt >= attempt;
        }), "creator released by test");
        reject = probe.reject;
    }

    // Every connection is routed to the explicitly supplied private Unix socket.
    auto* connected = __real_mysql_real_connect(handle, "localhost",
        reject ? "smdv_pool_missing_user" : user, password, db, 0, isolated_socket, flags);
    ChangeProbe([&] {
        --probe.active;
        if (connected)
            probe.live.emplace(connected, mysql_thread_id(connected));
    });
    return connected;
}

extern "C" void __wrap_mysql_close(MYSQL* handle)
{
    unsigned long id = 0;
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        auto it = probe.live.find(handle);
        if (it != probe.live.end())
        {
            id = it->second;
            probe.live.erase(it);
        }
    }
    __real_mysql_close(handle);
    if (id)
        ChangeProbe([&] { Check(probe.closed.insert(id).second, "session closed once"); });
}

extern "C" int __real_pthread_cond_timedwait(pthread_cond_t*, pthread_mutex_t*, const timespec*);
extern "C" int __wrap_pthread_cond_timedwait(pthread_cond_t* condition, pthread_mutex_t* mutex,
                                            const timespec* timeout)
{
    RecordWait(condition);
    return __real_pthread_cond_timedwait(condition, mutex, timeout);
}

#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 30)
extern "C" int __real_pthread_cond_clockwait(pthread_cond_t*, pthread_mutex_t*, clockid_t,
                                            const timespec*);
extern "C" int __wrap_pthread_cond_clockwait(pthread_cond_t* condition, pthread_mutex_t* mutex,
                                             clockid_t clock, const timespec* timeout)
{
    RecordWait(condition);
    return __real_pthread_cond_clockwait(condition, mutex, clock, timeout);
}
#endif

namespace
{
void TestContention(const MySQLConfig& config)
{
    constexpr unsigned worker_count = 8;
    constexpr unsigned capacity = 3;
    MySQLConnectionPool pool(config, capacity);
    const auto base = AttemptCount();
    ChangeProbe([] { probe.gate = true; });

    std::vector<std::thread> workers;
    for (unsigned i = 0; i < worker_count; ++i)
    {
        workers.emplace_back([&] {
            MySQLThread mysql;
            auto lease = ObservedAcquire(pool);
            Check(lease && lease->Ping(), "contending worker obtained a live lease");
            std::unique_lock<std::mutex> lock(probe.mutex);
            const auto ticket = ++probe.acquired;
            ++probe.leased;
            if (probe.leased > probe.peak_leased)
                probe.peak_leased = probe.leased;
            probe.changed.notify_all();
            Check(probe.changed.wait_for(lock, 10s, [&] { return probe.release_through >= ticket; }),
                  "worker allowed to release lease");
            --probe.leased;
        });
    }
    Await([&] { return probe.attempts >= base + 1 && probe.waiters.size() >= worker_count - 1; },
          "one creator and seven waiting contenders");
    for (unsigned i = 1; i <= capacity; ++i)
    {
        Await([&] { return probe.attempts >= base + i; }, "next creation started");
        CheckState(pool, i, 0, true);
        ChangeProbe([&] {
            Check(probe.attempts == base + i && probe.active == 1 && probe.peak_active == 1,
                  "single creation in progress");
            probe.allow_attempt = base + i;
        });
    }
    Await([&] { return probe.acquired == capacity; }, "all capacity leased");
    CheckState(pool, capacity, 0, false);
    const auto start = TestClock::now();
    Check(!pool.Acquire(60ms) && TestClock::now() - start >= 60ms, "capacity wait timed out");
    ChangeProbe([&] {
        Check(probe.attempts == base + capacity && probe.live.size() == capacity,
              "no creation beyond capacity");
        probe.release_through = worker_count;
        probe.gate = false;
    });
    for (auto& worker : workers)
        worker.join();
    CheckState(pool, capacity, capacity, false);
    Check(AttemptCount() == base + capacity && probe.acquired == worker_count &&
              probe.peak_leased == capacity, "all workers reused capacity");
    std::cout << "PASS contention attempts=" << AttemptCount() - base
              << " peak_creating=" << probe.peak_active << " peak_leased=" << probe.peak_leased
              << " completed_leases=" << probe.acquired << '\n';
}

void TestStopDuringCreation(const MySQLConfig& config)
{
    MySQLConnectionPool pool(config, 2);
    const auto attempt = AttemptCount() + 1;
    ChangeProbe([] { probe.gate = true; });
    std::thread creator([&] {
        MySQLThread mysql;
        Check(!pool.Acquire(30s), "in-flight creator received empty lease after Stop");
    });
    Await([&] { return probe.attempts == attempt && probe.active == 1; }, "creator reached gate");
    CheckState(pool, 1, 0, true);
    bool stopped = false;
    std::thread stopper([&] {
        MySQLThread mysql;
        pool.Stop();
        ChangeProbe([&] { stopped = true; });
    });
    Await([&] { return stopped; }, "Stop returned while the creator was still gated");
    stopper.join();
    CheckState(pool, 1, 0, true, true);
    std::size_t closed_before;
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        closed_before = probe.closed.size();
    }
    ChangeProbe([&] { probe.allow_attempt = attempt; probe.gate = false; });
    creator.join();
    CheckState(pool, 0, 0, false, true);
    Check(probe.active == 0 && probe.live.empty() && probe.closed.size() == closed_before + 1,
          "late connection closed and its slot recovered");
    std::cout << "PASS stop during creation total=0 creating=0 closed=1\n";
}

void TestMoves(const MySQLConfig& config)
{
    MySQLConnectionPool pool(config, 2);
    auto first = pool.Acquire(5s);
    auto second = pool.Acquire(5s);
    Check(first && second, "two connections available for move test");
    auto* first_connection = first.operator->();
    auto* second_connection = second.operator->();
    ConnectionLease moved(std::move(first));
    Check(!first && moved.operator->() == first_connection, "move construction");
    moved = std::move(second);
    Check(!second && moved.operator->() == second_connection, "move assignment");
    CheckState(pool, 2, 1, false);
    first = pool.Acquire(5s);
    Check(first.operator->() == first_connection, "overwritten lease returned its old connection");
    std::cout << "PASS lease moves and compile-time ownership constraints\n";
}

void TestStopWaiters(const MySQLConfig& config)
{
    MySQLConnectionPool pool(config, 1);
    auto lease = pool.Acquire(5s);
    Check(static_cast<bool>(lease), "lease acquired before Stop");
    const auto session = OnlyLiveSession();
    ChangeProbe([] { probe.waiters.clear(); });
    std::atomic<unsigned> woken{0};
    std::vector<std::thread> waiters;
    for (unsigned i = 0; i < 5; ++i)
    {
        waiters.emplace_back([&] {
            MySQLThread mysql;
            Check(!ObservedAcquire(pool), "waiting worker received empty lease after Stop");
            ChangeProbe([&] { ++woken; });
        });
    }
    Await([] { return probe.waiters.size() == 5; }, "all five workers entered pool wait");
    pool.Stop();
    Await([&] { return woken == 5; }, "Stop woke all five waiting workers");
    for (auto& waiter : waiters)
        waiter.join();
    Check(!pool.Acquire(1s), "stopped pool rejects new acquisitions");
    CheckState(pool, 1, 0, false, true);
    Check(OnlyLiveSession() == session, "Stop leaves checked-out session alive");
    lease = {};
    CheckState(pool, 0, 0, false, true);
    CheckClosed(session);
    pool.Stop();
    std::cout << "PASS stop waiters woken=" << woken << " and post-stop lease destruction\n";
}

void KillSession(MYSQL* observer, unsigned long id)
{
    const auto kill = "KILL CONNECTION " + std::to_string(id);
    Check(mysql_query(observer, kill.c_str()) == 0, "kill test session");
}

void TestInvalidation(const MySQLConfig& config, MYSQL* observer)
{
    MySQLConnectionPool pool(config, 1);
    auto lease = pool.Acquire(5s);
    Check(static_cast<bool>(lease), "acquire session to invalidate");
    const auto old_id = OnlyLiveSession();
    KillSession(observer, old_id);
    Check(!lease->Ping() && !lease->IsReusable(), "dead session marked unusable");
    lease = {};
    CheckClosed(old_id);
    CheckState(pool, 0, 0, false);
    lease = pool.Acquire(5s);
    Check(lease && lease->Ping() && OnlyLiveSession() != old_id, "new session replaces dead one");
    std::cout << "PASS invalid connection evicted and replaced\n";
}

void TestBackoff(const MySQLConfig& config, MYSQL* observer)
{
    MySQLConnectionPool pool(config, 1);
    ChangeProbe([] { probe.reject = true; });
    constexpr std::chrono::seconds delays[] = {1s, 2s, 4s, 8s, 16s, 30s, 30s};
    for (const auto delay : delays)
    {
        const auto base = AttemptCount();
        const auto before = TestClock::now();
        Check(!pool.Acquire(100ms), "rejected authentication returns an empty lease");
        const auto after = TestClock::now();
        const auto state = MySQLConnectionPoolTestAccess::Read(pool);
        CheckState(pool, 0, 0, false);
        Check(AttemptCount() == base + 1, "exactly one creation attempt during each acquire");
        Check(state.retry_at >= before + delay && state.retry_at <= after + delay,
              "scheduled backoff matches expected duration");
        Check(!pool.Acquire(20ms) && AttemptCount() == base + 1, "no attempt before retry time");
        std::cout << "PASS scheduled backoff " << delay.count() << "s\n";
        MySQLConnectionPoolTestAccess::ExpireBackoff(pool);
    }

    ChangeProbe([] { probe.reject = false; });
    auto lease = pool.Acquire(5s);
    const auto reset = MySQLConnectionPoolTestAccess::Read(pool);
    Check(lease && reset.failures == 0 && reset.retry_at == TestClock::time_point::min(),
          "successful creation clears retry state");
    KillSession(observer, OnlyLiveSession());
    Check(!lease->Ping(), "invalidate recovered session");
    lease = {};

    ChangeProbe([] { probe.reject = true; });
    const auto before = TestClock::now();
    Check(!pool.Acquire(100ms), "first failure after success");
    const auto retry_at = MySQLConnectionPoolTestAccess::Read(pool).retry_at;
    Check(retry_at >= before + 1s && retry_at <= TestClock::now() + 1s, "backoff restarts at one second");
    ChangeProbe([] { probe.reject = false; });
    lease = pool.Acquire(5s);
    Check(lease && TestClock::now() >= retry_at, "acquire automatically retried at real deadline");
    std::cout << "PASS retry reset and automatic retry after real 1s deadline\n";
}
}

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        std::cerr << "Usage: " << argv[0] << " /absolute/path/to/private/mysql.sock\n";
        return 2;
    }
    isolated_socket = argv[1];
    struct stat path {};
    Check(isolated_socket[0] == '/' && stat(isolated_socket, &path) == 0 && S_ISSOCK(path.st_mode),
          "an explicit local test Unix socket is required");

    Check(mysql_library_init(0, nullptr, nullptr) == 0, "initialize MySQL library");
    {
        MySQLThread mysql;
        const MySQLConfig config{"localhost", "root", "", "smart_device_test"};
        std::unique_ptr<MYSQL, decltype(&__real_mysql_close)> observer(mysql_init(nullptr),
                                                                      __real_mysql_close);
        Check(observer && __real_mysql_real_connect(observer.get(), "localhost", config.user.c_str(),
              config.password.c_str(), config.database.c_str(), 0, isolated_socket, 0),
              "connect to private test schema");
        TestContention(config);
        TestStopDuringCreation(config);
        TestMoves(config);
        TestStopWaiters(config);
        TestInvalidation(config, observer.get());
        TestBackoff(config, observer.get());
    }
    mysql_library_end();
    std::cout << "PASS all connection pool tests\n";
}
