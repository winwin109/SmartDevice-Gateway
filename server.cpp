// 启用 GNU 扩展：accept4 / epoll_create1 / SOCK_NONBLOCK / SOCK_CLOEXEC / EPOLLRDHUP
// 必须在任何系统头文件之前定义（若编译器已定义则跳过，避免重定义警告）。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "server.h"
#include <signal.h>
#include <sys/eventfd.h>

#include <atomic>
#include <cstddef>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace
{
    // A process signal can be delivered to a Worker.
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::atomic<bool> g_stop{false};

    // Worker 线程数：第一版固定为 4，不随配置变化。
    constexpr std::size_t kThreadPoolWorkerCount = 4;

    void HandleSignal(int /*signo*/)
    {
        g_stop.store(true, std::memory_order_relaxed);
    }

    class MySQLThread
    {
    public:
        MySQLThread() : ready_(mysql_thread_init() == 0) {}
        ~MySQLThread()
        {
            if (ready_)
                mysql_thread_end();
        }
        bool Ready() const { return ready_; }

    private:
        bool ready_;
    };

    struct MySQLLibrary
    {
        MySQLLibrary()
        {
            if (mysql_library_init(0, nullptr, nullptr) != 0)
                throw std::runtime_error("mysql_library_init failed");
        }
        ~MySQLLibrary() { mysql_library_end(); }
    };

    void ReadDatabaseConfig(SerConf &conf)
    {
        const char *host = std::getenv("SMDV_MYSQL_HOST");
        const char *user = std::getenv("SMDV_MYSQL_USER");
        const char *database = std::getenv("SMDV_MYSQL_DATABASE");
        const char *password = std::getenv("SMDV_MYSQL_PASSWORD");
        if (!host || !*host || !user || !*user || !database || !*database || !password)
            throw std::invalid_argument("Set SMDV_MYSQL_HOST, SMDV_MYSQL_USER, "
                                        "SMDV_MYSQL_DATABASE and SMDV_MYSQL_PASSWORD");
        conf.database.host = host;
        conf.database.user = user;
        conf.database.database = database;
        conf.database.password = password;

        const auto positive_option = [](const char *name, unsigned long fallback, unsigned long max)
        {
            const char *value = std::getenv(name);
            if (!value)
                return fallback;
            char *end = nullptr;
            errno = 0;
            const auto parsed = std::strtoul(value, &end, 10);
            if (*value < '0' || *value > '9' || *end || errno == ERANGE || parsed == 0 || parsed > max)
                throw std::invalid_argument(std::string("Invalid value for ") + name);
            return parsed;
        };
        conf.database.port = positive_option("SMDV_MYSQL_PORT", conf.database.port, 65535);
        conf.db_max_connections =
            positive_option("SMDV_MYSQL_MAX_CONNECTIONS", conf.db_max_connections, SIZE_MAX);
    }

    std::string UtcTimestamp(std::chrono::system_clock::time_point received_at)
    {
        const auto seconds = std::chrono::floor<std::chrono::seconds>(received_at);
        const auto time = std::chrono::system_clock::to_time_t(seconds);
        std::tm utc{};
        char text[20];
        if (!gmtime_r(&time, &utc) || std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &utc) != 19)
            throw std::runtime_error("registration timestamp conversion failed");
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(received_at - seconds);
        std::ostringstream formatted;
        formatted << text << '.' << std::setfill('0') << std::setw(3) << millis.count();
        return formatted.str();
    }

    std::string EncodeReportPayload(const std::vector<uint8_t> &payload)
    {
        constexpr char hex[] = "0123456789abcdef";
        std::string json = R"({"encoding":"hex","data":")";
        json.reserve(json.size() + payload.size() * 2 + 2);
        for (const uint8_t byte : payload)
        {
            json.push_back(hex[byte >> 4]);
            json.push_back(hex[byte & 0x0f]);
        }
        json += "\"}";
        return json;
    }
} // namespace

bool SerConf::ReadConf(string filename) // 读取配置文件
{
    FILE *fp = fopen(filename.c_str(), "r");
    if (fp == NULL)
    {
        cout << "open file: " << filename << " err!" << endl;
        return false;
    }

    char buff[128] = {0};
    int num = 1; // 第几行
    while (fgets(buff, 127, fp))
    {
        if (strncmp(buff, "#", 1) == 0 || strncmp(buff, "\n", 1) == 0)
        {
            num++;
            continue;
        }

        char *k = strtok(buff, " \t\r\n"); // 支持空格/Tab/回车/换行作为分隔符
        char *v = strtok(NULL, " \t\r\n");
        if (k == NULL || v == NULL)
        {
            cout << "配置文件my.cnf第: " << num++ << "行无法解析:" << buff << endl;
            continue;
        }

        if (strcmp(k, "ip") == 0)
        {
            ips = v;
        }
        else if (strcmp(k, "port") == 0)
        {
            char *end = NULL;
            long p = strtol(v, &end, 10);
            if (end == v || *end != '\0') // 非纯数字（含空串、带字母等）
            {
                cout << "配置文件第 " << num << " 行 port 不合法(非数字): " << v << endl;
                fclose(fp);
                return false;
            }
            if (p < 1 || p > 65535) // 端口合法范围 1~65535
            {
                cout << "配置文件第 " << num << " 行 port 超出合法范围(1-65535): " << v << endl;
                fclose(fp);
                return false;
            }
            port = (int)p;
        }
        else if (strcmp(k, "lismax") == 0)
        {
            lismax = atoi(v);
        }
        else if (strcmp(k, "taskmax") == 0)
        {
            taskmax = atoi(v);
        }

        else
        {
            cout << "配置文件第：" << num << "行,无法解析的k: " << k << endl;
        }

        num++;
    }
    fclose(fp); // 读取结束，关闭文件
    return true;
}
void SerConf::PrintInfo() // 打印读取的配置信息
{
    cout << "----SerConf----" << endl;
    cout << "ip: " << ips << endl;
    cout << "port: " << port << endl;
    cout << "lismax: " << lismax << endl;
    cout << "taskmax: " << taskmax << endl;

    cout << "----end----" << endl;
}
// tcpser类
bool TcpSer::Ser_Init()
{
    if (!create_socket()) // 创建监听套接子（非阻塞）
    {
        return false;
    }

    m_epfd = epoll_create1(EPOLL_CLOEXEC); // 创建 epoll 实例
    if (m_epfd == -1)
    {
        cout << "epoll_create1 失败: " << strerror(errno) << endl;
        close(m_sockfd); // 释放已创建的监听 socket
        m_sockfd = -1;
        return false;
    }

    // 将监听 socket 注册到 epoll（ET 模式）
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = m_sockfd;
    if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, m_sockfd, &ev) == -1)
    {
        cout << "epoll_ctl 注册监听 socket 失败: " << strerror(errno) << endl;
        close(m_epfd);
        close(m_sockfd);
        m_epfd = -1;
        m_sockfd = -1;
        return false;
    }

    m_registration_event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_registration_event == -1)
    {
        std::cerr << "eventfd 创建失败: " << strerror(errno) << '\n';
        return false;
    }
    ev.events = EPOLLIN;
    ev.data.fd = m_registration_event;
    if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, m_registration_event, &ev) == -1)
    {
        std::cerr << "epoll_ctl 注册 eventfd 失败: " << strerror(errno) << '\n';
        return false;
    }

    m_db_pool = std::make_unique<MySQLConnectionPool>(m_conf.database, m_conf.db_max_connections);
    m_thread_pool = std::make_unique<ThreadPool>(
        kThreadPoolWorkerCount, m_task_capacity, [this](const BusinessTask &task)
        {
            if (task.type == MessageType::DEVICE_REGISTER)
                HandleRegisterTask(task);
            else
                HandleDataReportTask(task); });
    return true;
}
bool TcpSer::create_socket()
{
    m_sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (-1 == m_sockfd)
    {
        cout << "socket 创建失败: " << strerror(errno) << endl;
        return false;
    }

    // 让服务器在重启时能立即重新绑定仍处于 TIME_WAIT 状态的端口，避免服务器重启时因 TIME_WAIT 报 "Address already in use"
    int opt = 1;
    if (setsockopt(m_sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1)
    {
        cout << "setsockopt 失败: " << strerror(errno) << endl;
        close(m_sockfd); // 释放已创建的套接字
        m_sockfd = -1;
        return false;
    }

    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(m_conf.port);
    saddr.sin_addr.s_addr = inet_addr(m_conf.ips.c_str());
    if (bind(m_sockfd, (struct sockaddr *)&saddr, sizeof(saddr)) == -1)
    {
        cout << "bind 失败: " << strerror(errno) << endl;
        close(m_sockfd); // 释放已创建的套接字
        m_sockfd = -1;
        return false;
    }

    if (listen(m_sockfd, m_conf.lismax) == -1)
    {
        cout << "listen 失败: " << strerror(errno) << endl;
        close(m_sockfd); // 释放已创建的套接字
        m_sockfd = -1;
        return false;
    }

    // ET 模式下监听 socket 必须非阻塞：否则 accept 在就绪连接耗尽后会阻塞整个事件循环
    int flags = fcntl(m_sockfd, F_GETFL, 0);
    if (flags == -1 || fcntl(m_sockfd, F_SETFL, flags | O_NONBLOCK) == -1)
    {
        cout << "设置监听 socket 非阻塞失败: " << strerror(errno) << endl;
        close(m_sockfd);
        m_sockfd = -1;
        return false;
    }

    return true;
}

TcpSer::TcpSer(const SerConf &sc)
    : m_sockfd(-1), m_epfd(-1), m_conf(sc),
      m_task_capacity(sc.taskmax > 0 ? static_cast<std::size_t>(sc.taskmax) : 128)
{
}

TcpSer::~TcpSer()
{
    // 1. 先停止并销毁线程池：拒绝新任务、排空已接受任务并 join 所有 Worker。
    //    此时 Run() 已返回，epoll 主循环不会再提交新任务；reset() 内部触发
    //    ThreadPool 析构（Stop + join），join 完成后下面的资源清理才是安全的，
    //    避免 Worker 回调访问到已销毁的对象。
    m_thread_pool.reset();
    DrainRegistrationResults(true);
    if (m_db_pool)
    {
        m_db_pool->Stop();
        m_db_pool.reset();
    }
    if (m_registration_event != -1)
        close(m_registration_event);

    // 2. 关闭所有仍存活的客户端连接。
    // CloseConnection 内部会注销 epoll、按需下线设备、close 并 erase，
    // 因此这里循环取 m_connections.begin() 直到容器为空，避免遍历中 erase 引发迭代器失效。
    while (!m_connections.empty())
    {
        CloseConnection(m_connections.begin()->first);
    }

    // 3. 关闭 epoll 实例与监听 socket（客户端 fd 已在上方循环中关闭）
    if (m_epfd != -1)
    {
        close(m_epfd);
        m_epfd = -1;
    }
    if (m_sockfd != -1)
    {
        close(m_sockfd);
        m_sockfd = -1;
    }
}

void TcpSer::Run()
{
    const int MAX_EVENTS = 128; // 事件数组大小（可用 m_conf.taskmax，但需保证 >= 1）
    struct epoll_event events[MAX_EVENTS];

    while (!g_stop.load(std::memory_order_relaxed))
    {
        // 1000ms 有限超时：避免信号落在「while 条件检查」与「epoll_wait 进入内核」之间的
        // TOCTOU 竞态窗口时，无限等待 -1 导致退出标志被漏掉。
        int nfds = epoll_wait(m_epfd, events, MAX_EVENTS, 1000);
        if (nfds == -1)
        {
            if (errno == EINTR)
            {
                continue; // 被信号中断：回到 while 条件重新检查 g_stop
            }
            cout << "epoll_wait 失败: " << strerror(errno) << endl;
            break; // 出错退出事件循环
        }
        if (g_stop.load(std::memory_order_relaxed))
            break;
        // The timeout also picks up queued results after an unexpected notification error.
        if (nfds == 0)
            DrainRegistrationResults(false);

        for (int i = 0; i < nfds && !g_stop.load(std::memory_order_relaxed); ++i)
        {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == m_sockfd)
            {
                AcceptConnections(); // 监听 socket 就绪，接受所有新连接
            }
            else if (fd == m_registration_event)
            {
                DrainRegistrationResults(false);
            }
            else
            {
                // 客户端连接事件；HandleClient 返回 true 时由 Run 统一清理
                if (HandleClient(fd, ev))
                {
                    CloseConnection(fd);
                }
            }
        }
    }
}

void TcpSer::AcceptConnections()
{
    // ET 模式必须循环 accept，直到 EAGAIN/EWOULDBLOCK 表示就绪连接已全部接受
    while (true)
    {
        struct sockaddr_in caddr;
        socklen_t len = sizeof(caddr);
        int c = accept4(m_sockfd, (struct sockaddr *)&caddr, &len,
                        SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (c == -1)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break; // 已接受完所有就绪连接
            }
            if (errno == EINTR)
            {
                continue; // 被信号中断，重试
            }
            // EMFILE/ENFILE 等：记录后退出本轮，避免忙循环
            cout << "accept4 失败: " << strerror(errno) << endl;
            break;
        }

        // 为每个连接创建独立 Connection（含独立 MessageParser）
        Connection conn;
        conn.fd = c;
        m_connections.emplace(c, conn);

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
        ev.data.fd = c;
        if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, c, &ev) == -1)
        {
            cout << "epoll_ctl 注册客户端连接失败: " << strerror(errno) << endl;
            CloseConnection(c); // 注册失败，清理该连接
            continue;
        }

        cout << "客户端已连接, fd: " << c << endl;
    }
}

bool TcpSer::HandleClient(int fd, uint32_t events)
{
    auto it = m_connections.find(fd);
    if (it == m_connections.end())
    {
        // 本批事件中该连接可能已被清理（如 fd 复用），跳过，不访问无效对象
        return false;
    }
    Connection &conn = it->second;

    // 1. EPOLLERR：检查实际 socket 错误，不能与普通可读事件混为一谈
    if (events & EPOLLERR)
    {
        int sock_err = 0;
        socklen_t len = sizeof(sock_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &sock_err, &len) != 0)
        {
            // getsockopt 失败：无法获取错误码，输出失败原因并按错误处理，
            // 交由现有连接清理流程关闭，避免真实错误事件被静默吞掉。
            cout << "getsockopt(SO_ERROR) 失败, fd: " << fd
                 << ": " << strerror(errno) << endl;
            return true;
        }
        if (sock_err != 0)
        {
            // 存在不可恢复错误，标记需要关闭
            cout << "连接发生错误, fd: " << fd
                 << ", errno: " << sock_err << " (" << strerror(sock_err) << ")" << endl;
            return true;
        }
        // SO_ERROR == 0：无实际错误，不因 EPOLLERR 标志直接关闭，继续后续处理流程
    }

    // 2. 可读 / 半关闭 / 挂起事件：优先读取已到达的数据，ET 下必须读到 EAGAIN
    if (events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP))
    {
        uint8_t buff[1024];
        while (true)
        {
            ssize_t n = recv(fd, buff, sizeof(buff), 0);
            if (n > 0)
            {
                // 数据追加到该连接自己的 MessageParser
                conn.parser.Append(buff, static_cast<size_t>(n));

                // 解析循环：直到没有完整消息
                MessageHeader header;
                vector<uint8_t> payload;
                while (true)
                {
                    DecodeStatus status = conn.parser.Parse(header, payload);
                    if (status == DecodeStatus::COMPLETE)
                    {
                        // 交给业务分发；返回 true 表示需要关闭连接（本批业务不触发）
                        if (ProcessMessage(conn, header, payload))
                        {
                            return true;
                        }
                        continue; // 继续解析同一批次中的下一条
                    }
                    else if (status == DecodeStatus::INCOMPLETE)
                    {
                        break; // 数据不足，等待更多数据
                    }
                    else // DecodeStatus::INVALID
                    {
                        cout << "协议错误, fd: " << fd << "，关闭连接" << endl;
                        return true; // 标记需要关闭
                    }
                }
                continue; // 继续 recv，直到 EAGAIN
            }
            else if (n == 0)
            {
                // 对端关闭发送方向(EOF)：已读尽，标记需要关闭
                cout << "对端关闭连接(EOF), fd: " << fd << endl;
                return true;
            }
            else // n < 0
            {
                if (errno == EINTR)
                {
                    continue; // 被信号中断，重试
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    break; // 本轮数据已读尽，保留连接
                }
                // 其他错误：ECONNRESET 等，标记需要关闭
                cout << "recv 失败, fd: " << fd << ": " << strerror(errno) << endl;
                return true;
            }
        }
    }

    return false; // 保留连接
}

bool TcpSer::ProcessMessage(Connection &conn, const MessageHeader &header, const std::vector<uint8_t> &payload)
{
    switch (header.type)
    {
    case MessageType::DEVICE_REGISTER:
        HandleRegister(conn, header);
        break;
    case MessageType::DATA_REPORT:
        HandleDataReport(conn, header, payload);
        break;
    case MessageType::HEARTBEAT:
        HandleHeartbeat(conn, header);
        break;
    case MessageType::CONTROL_CMD:
    case MessageType::CONTROL_ACK:
        // 合法但暂不支持的消息类型：仅日志，不误判为协议错误，也不断开
        cout << "暂不处理该消息类型: " << static_cast<int>(header.type) << endl;
        break;
    default:
        cout << "未知消息类型: " << static_cast<int>(header.type) << endl;
        break;
    }
    return false; // 本批业务不触发关闭
}

void TcpSer::HandleRegister(Connection &conn, const MessageHeader &header)
{
    if (conn.registered || conn.registration_id != 0)
    {
        cout << "当前连接已注册或等待确认，拒绝重复注册" << endl;
        return;
    }
    const auto *device = m_device_manager.GetDevice(header.device_id);
    if ((device && device->online) || m_pending_registrations.count(header.device_id))
    {
        cout << "设备已在线或等待确认，拒绝重复注册，Device ID: " << header.device_id << endl;
        return;
    }

    BusinessTask task{};
    task.device_id = header.device_id;
    task.type = MessageType::DEVICE_REGISTER;
    task.registration_id = ++m_next_registration_id;
    task.received_at = std::chrono::system_clock::now();
    m_pending_registrations.emplace(task.device_id, conn.fd);
    conn.registered_device_id = task.device_id;
    conn.registration_id = task.registration_id;

    try
    {
        if (m_thread_pool->SubmitTask(std::move(task)))
            return;
    }
    catch (const std::exception &)
    {
        // The task queue can also reject insertion by throwing.
    }
    ClearPendingRegistration(conn);
    cout << "REGISTER 提交失败，Device ID: " << header.device_id << endl;
}

void TcpSer::HandleRegisterTask(const BusinessTask &task)
{
    RegistrationResult result{task.registration_id, task.device_id, {}};
    try
    {
        MySQLThread mysql;
        if (!mysql.Ready())
            result.failure = "mysql_thread_init";
        else
        {
            auto lease = m_db_pool->Acquire(std::chrono::seconds{2});
            if (!lease)
                result.failure = "获取数据库连接失败";
            else if (!lease->RegisterDevice(task.device_id, UtcTimestamp(task.received_at), result.first_seen))
            {
                const auto error = lease->LastError();
                result.failure = error.operation[0] ? error.operation : "RegisterDevice";
                result.error_code = error.code;
                result.commit_outcome_unknown = error.commit_outcome_unknown;
            }
        }
    }
    catch (const std::exception &)
    {
        result.failure = "注册任务异常";
    }

    {
        std::lock_guard<std::mutex> lock(m_registration_mutex);
        m_registration_results.push_back(std::move(result));
    }

    const uint64_t increment = 1;
    ssize_t written;
    do
    {
        written = write(m_registration_event, &increment, sizeof(increment));
    } while (written == -1 && errno == EINTR);
    // EAGAIN means a notification is already readable.
    if (written == -1 && errno != EAGAIN)
        std::cerr << "注册 eventfd 写入失败，errno=" << errno << '\n';
}

void TcpSer::DrainRegistrationResults(bool shutting_down)
{
    if (m_registration_event != -1)
    {
        uint64_t notifications;
        ssize_t bytes;
        do
        {
            bytes = read(m_registration_event, &notifications, sizeof(notifications));
        } while (bytes == -1 && errno == EINTR);
        if (bytes == -1 && errno != EAGAIN)
            std::cerr << "注册 eventfd 读取失败，errno=" << errno << '\n';
    }

    std::vector<RegistrationResult> results;
    {
        std::lock_guard<std::mutex> lock(m_registration_mutex);
        results.swap(m_registration_results);
    }

    for (const auto &result : results)
    {
        if (result.failure)
        {
            cout << "数据库注册失败，Device ID: " << result.device_id
                 << "，操作: " << result.failure << "，MySQL 错误码: " << result.error_code;
            if (result.commit_outcome_unknown)
                cout << "，提交结果不确定";
            cout << endl;
        }

        auto pending = m_pending_registrations.find(result.device_id);
        auto entry = pending == m_pending_registrations.end() ? m_connections.end()
                                                              : m_connections.find(pending->second);
        if (entry == m_connections.end() || entry->second.registration_id != result.registration_id)
        {
            cout << "忽略已失效的注册结果，Device ID: " << result.device_id << endl;
            continue;
        }

        Connection &conn = entry->second;
        if (!result.failure && m_device_manager.RegisterDevice(result.device_id, conn.fd, result.first_seen))
        {
            conn.registered = true;
            cout << "设备注册成功，Device ID: " << result.device_id
                 << "，first_seen: " << result.first_seen << endl;
            m_device_manager.PrintDevices();
            if (!shutting_down)
            {
                for (auto &report : conn.pending_reports)
                {
                    report.first_seen = result.first_seen;
                    SubmitDataReport(std::move(report));
                }
            }
            else if (!conn.pending_reports.empty())
                cout << "Gateway 停止，丢弃待确认上报，数量: " << conn.pending_reports.size() << endl;
        }
        else
        {
            if (!result.failure)
                cout << "设备在线确认失败，Device ID: " << result.device_id << endl;
            if (!conn.pending_reports.empty())
                cout << "注册未确认，丢弃待确认上报，数量: " << conn.pending_reports.size() << endl;
        }
        ClearPendingRegistration(conn);
    }
}

void TcpSer::ClearPendingRegistration(Connection &conn)
{
    if (conn.registration_id == 0)
        return;
    m_pending_registrations.erase(conn.registered_device_id);
    conn.registration_id = 0;
    m_pending_report_count -= conn.pending_reports.size();
    // Release staging storage after confirmation, including its reserved capacity.
    std::vector<BusinessTask>().swap(conn.pending_reports);
}

void TcpSer::HandleDataReport(Connection &conn, const MessageHeader &header, const std::vector<uint8_t> &payload)
{
    const auto received_at = std::chrono::system_clock::now();
    const bool pending = conn.registration_id != 0;
    if (!conn.registered && !pending)
    {
        cout << "当前连接未注册设备，拒绝处理 DATA_REPORT" << endl;
        return;
    }
    if (header.device_id != conn.registered_device_id)
    {
        cout << "消息 Device ID 与当前连接注册的设备不一致，拒绝处理 DATA_REPORT" << endl;
        return;
    }
    if (pending && m_pending_report_count >= m_task_capacity)
    {
        cout << "待确认上报暂存已满，丢弃 DATA_REPORT，设备ID: " << header.device_id << endl;
        return;
    }
    BusinessTask task{header.device_id, header.type, payload};
    task.received_at = received_at;
    if (pending)
    {
        conn.pending_reports.push_back(std::move(task));
        ++m_pending_report_count;
        return;
    }
    const auto *device = m_device_manager.GetDevice(header.device_id);
    if (!device || !device->online || device->sockfd != conn.fd)
    {
        cout << "设备状态校验失败，拒绝处理 DATA_REPORT" << endl;
        return;
    }
    task.first_seen = device->first_seen;
    SubmitDataReport(std::move(task));
}

void TcpSer::SubmitDataReport(BusinessTask task)
{
    const auto device_id = task.device_id;
    try
    {
        if (m_thread_pool->SubmitTask(std::move(task)))
            return;
    }
    catch (const std::exception &)
    {
        cout << "DATA_REPORT 入队异常，丢弃该任务，设备ID: " << device_id << endl;
        return;
    }
    cout << "DATA_REPORT 提交失败（线程池队列已满或已停止），丢弃该任务，设备ID: "
         << device_id << endl;
}

void TcpSer::HandleDataReportTask(const BusinessTask &task)
{
    std::ostringstream log;
    log << "[Worker] DATA_REPORT，设备ID: " << task.device_id;
    try
    {
        MySQLThread mysql;
        if (!mysql.Ready())
            log << "，mysql_thread_init 失败";
        else
        {
            const auto report_time = UtcTimestamp(task.received_at);
            const auto payload = EncodeReportPayload(task.payload);
            auto lease = m_db_pool->Acquire(std::chrono::seconds{2});
            if (!lease)
                log << "，获取数据库连接失败";
            else if (lease->SaveDeviceReport(task.device_id, task.first_seen, payload, report_time))
                log << "，持久化成功";
            else
            {
                const auto error = lease->LastError();
                log << "，持久化失败，操作: " << error.operation
                    << "，MySQL 错误码: " << error.code;
                if (error.commit_outcome_unknown)
                    log << "，提交结果不确定";
            }
        }
    }
    catch (const std::exception &)
    {
        log << "，持久化任务异常";
    }

    log << '\n';
    static std::mutex log_mutex;
    std::lock_guard<std::mutex> lock(log_mutex);
    std::cout << log.str() << std::flush;
}

void TcpSer::HandleHeartbeat(Connection &conn, const MessageHeader &header)
{
    // 与 DATA_REPORT 做相同的身份/状态校验，暂不实现超时机制
    if (!conn.registered || header.device_id != conn.registered_device_id)
    {
        cout << "心跳身份校验失败，拒绝处理 HEARTBEAT" << endl;
        return;
    }
    DeviceInfo *dev = m_device_manager.GetDevice(conn.registered_device_id);
    if (dev == nullptr || !dev->online || dev->sockfd != conn.fd)
    {
        cout << "心跳设备状态校验失败，拒绝处理 HEARTBEAT" << endl;
        return;
    }
    cout << "收到 HEARTBEAT，设备ID: " << header.device_id << endl;
}

void TcpSer::CloseConnection(int fd)
{
    auto it = m_connections.find(fd);
    if (it == m_connections.end())
    {
        return; // 已清理，幂等返回
    }
    Connection &conn = it->second;

    // 1. 从 epoll 注销（先于 close，避免 fd 复用后残留旧事件）
    epoll_ctl(m_epfd, EPOLL_CTL_DEL, fd, nullptr);

    // 2. 若该连接已注册设备，标记离线（复用 DeviceManager 现有逻辑）
    if (conn.registered)
    {
        m_device_manager.MarkOffline(conn.registered_device_id, fd);
    }

    if (!conn.pending_reports.empty())
        cout << "连接关闭，丢弃待确认上报，数量: " << conn.pending_reports.size() << endl;
    ClearPendingRegistration(conn);

    // 3. 关闭 socket
    close(fd);

    // 4. 从容器移除。注意：erase 之后 conn 引用失效，此后不得再访问 conn。
    m_connections.erase(it);

    cout << "连接关闭, fd: " << fd << endl;
}

int main()
{
    // 注册 SIGINT / SIGTERM 优雅退出信号（不设置 SA_RESTART）。
    // 必须在创建 TcpSer 与进入 Run() 之前完成，使运行期间信号能被捕获。
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = HandleSignal; // 仅置位 g_stop，不设 SA_RESTART
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, nullptr) == -1)
    {
        cout << "注册 SIGINT 处理失败: " << strerror(errno) << endl;
        return 1;
    }
    if (sigaction(SIGTERM, &sa, nullptr) == -1)
    {
        cout << "注册 SIGTERM 处理失败: " << strerror(errno) << endl;
        return 1;
    }

    SerConf conf;
    if (!conf.ReadConf("my.cnf"))
    {
        return 1; // 尚未创建 TcpSer，直接返回
    }

    conf.PrintInfo();

    try
    {
        ReadDatabaseConfig(conf);
        MySQLLibrary library;
        MySQLThread mysql;
        if (!mysql.Ready())
            throw std::runtime_error("main mysql_thread_init failed");

        TcpSer ser(conf);
        if (!ser.Ser_Init())
        {
            cout << "服务器初始化失败" << endl;
            return 1;
        }

        cout << "服务器启动成功，正在监听 " << conf.ips << ":" << conf.port << " ..." << endl;
        ser.Run();
    }
    catch (const std::exception &error)
    {
        std::cerr << "Gateway 失败: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
