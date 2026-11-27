// thread_pool_integration_test.cpp
// 线程池接入后的集成测试客户端。服务端无 ACK，本客户端只负责“可靠地发出数据”，
// 服务端是否处理由服务端日志断言（见交付报告中的测试脚本）。
// - 默认模式：多设备并发上报、断开后已提交任务仍执行、非法身份不进入线程池。
// - flood 模式：向单个已注册设备快速灌入大量 DATA_REPORT，用于配合小队列验证“队列满拒绝”。

#include "protocol.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace std;

namespace {
const char *SERVER_IP = "127.0.0.1";
const int SERVER_PORT = 6000;

int Connect()
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1)
    {
        cerr << "socket 失败: " << strerror(errno) << endl;
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    addr.sin_addr.s_addr = inet_addr(SERVER_IP);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        cerr << "connect 失败: " << strerror(errno) << endl;
        close(fd);
        return -1;
    }
    return fd;
}

bool SendMessage(int fd, MessageType type, uint32_t device_id, const vector<uint8_t> &payload)
{
    MessageHeader header;
    header.magic = PROTOCOL_MAGIC;
    header.version = PROTOCOL_VERSION;
    header.type = type;
    header.device_id = device_id;
    header.length = static_cast<uint32_t>(payload.size());

    vector<uint8_t> msg = EncodeMessage(header, payload);
    if (msg.empty())
    {
        cerr << "EncodeMessage 失败" << endl;
        return false;
    }
    size_t total = msg.size();
    size_t sent = 0;
    while (sent < total)
    {
        ssize_t n = send(fd, msg.data() + sent, total - sent, 0);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void PhaseMultiDeviceConcurrent()
{
    cout << "[CLIENT] 阶段1: 多设备并发上报开始" << endl;
    const int device_count = 8;
    const int per_device = 8; // 8x8=64 < 队列容量 128，保证全部被接受、无队列满丢弃
    vector<thread> threads;
    for (int d = 0; d < device_count; ++d)
    {
        threads.emplace_back([d] {
            int fd = Connect();
            if (fd == -1)
            {
                cerr << "[CLIENT] 设备连接失败" << endl;
                return;
            }
            uint32_t device_id = 1001 + static_cast<uint32_t>(d);
            if (!SendMessage(fd, MessageType::DEVICE_REGISTER, device_id, {}))
            {
                cerr << "[CLIENT] 注册失败 device " << device_id << endl;
                close(fd);
                return;
            }
            for (int i = 0; i < per_device; ++i)
            {
                vector<uint8_t> payload = {static_cast<uint8_t>(d), static_cast<uint8_t>(i)};
                if (!SendMessage(fd, MessageType::DATA_REPORT, device_id, payload))
                {
                    cerr << "[CLIENT] DATA_REPORT 发送失败 device " << device_id << endl;
                    break;
                }
            }
            close(fd);
        });
    }
    for (auto &t : threads) t.join();
    cout << "[CLIENT] 阶段1 完成: " << device_count << " 设备 x " << per_device
         << " = " << (device_count * per_device) << " 条 DATA_REPORT 已发出" << endl;
}

void PhaseDisconnectAfterSubmit()
{
    cout << "[CLIENT] 阶段2: 断开后任务仍执行开始" << endl;
    int fd = Connect();
    if (fd == -1)
    {
        cerr << "[CLIENT] 连接失败" << endl;
        return;
    }
    const uint32_t device_id = 2001;
    SendMessage(fd, MessageType::DEVICE_REGISTER, device_id, {});
    vector<uint8_t> payload = {0xDE, 0xAD, 0xBE, 0xEF};
    SendMessage(fd, MessageType::DATA_REPORT, device_id, payload);
    close(fd); // 数据发出后立即断开
    cout << "[CLIENT] 阶段2 完成: device 2001 已上报并立即断开" << endl;
}

void PhaseIllegalIdentity()
{
    cout << "[CLIENT] 阶段3: 非法身份不进入线程池开始" << endl;
    // 3a 未注册连接直接上报
    {
        int fd = Connect();
        if (fd != -1)
        {
            SendMessage(fd, MessageType::DATA_REPORT, 3001, {0x01});
            close(fd);
        }
    }
    // 3b 已注册 A，上报 device_id=B
    {
        int fd = Connect();
        if (fd != -1)
        {
            SendMessage(fd, MessageType::DEVICE_REGISTER, 3002, {});
            SendMessage(fd, MessageType::DATA_REPORT, 3003, {0x02});
            close(fd);
        }
    }
    cout << "[CLIENT] 阶段3 完成: 未注册/身份不一致已发出（服务端应拒绝）" << endl;
}

void PhaseFlood()
{
    cout << "[CLIENT] flood: 灌入大量 DATA_REPORT 开始" << endl;
    int fd = Connect();
    if (fd == -1)
    {
        cerr << "[CLIENT] flood 连接失败" << endl;
        return;
    }
    const uint32_t device_id = 4001;
    if (!SendMessage(fd, MessageType::DEVICE_REGISTER, device_id, {}))
    {
        cerr << "[CLIENT] flood 注册失败" << endl;
        close(fd);
        return;
    }
    const int total = 5000;
    vector<uint8_t> payload = {0xAA};
    int sent_count = 0;
    for (int i = 0; i < total; ++i)
    {
        if (!SendMessage(fd, MessageType::DATA_REPORT, device_id, payload))
        {
            cerr << "[CLIENT] flood 发送中断于第 " << i << " 条" << endl;
            break;
        }
        ++sent_count;
    }
    // 关键：灌入结束后连接仍应存活（服务端队列满只拒绝任务，不关闭连接）。
    bool alive = SendMessage(fd, MessageType::HEARTBEAT, device_id, {});
    cout << "[CLIENT] flood 完成: 已灌入 " << sent_count << " 条，连接"
         << (alive ? "仍存活" : "已关闭") << endl;
    close(fd);
}
} // namespace

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    bool flood = (argc > 1 && string(argv[1]) == "flood");
    if (flood)
    {
        PhaseFlood();
    }
    else
    {
        PhaseMultiDeviceConcurrent();
        PhaseDisconnectAfterSubmit();
        PhaseIllegalIdentity();
    }
    cout << "[CLIENT] 全部阶段执行完毕" << endl;
    return 0;
}
