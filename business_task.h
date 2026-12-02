#ifndef BUSINESS_TASK_H
#define BUSINESS_TASK_H

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "protocol.h"

// 线程池执行单元：从网络层剥离出来的纯数据任务。
// 只持有处理任务所需的数据，不持有 Connection / MessageParser / socket fd / 引用。
// payload 长度直接用 payload.size() 获取，不额外保存长度字段。
struct BusinessTask
{
    uint32_t device_id;           // 设备 ID
    MessageType type;             // 消息类型
    std::vector<uint8_t> payload; // 独立持有的消息数据
    uint64_t registration_id = 0;
    std::chrono::system_clock::time_point received_at{};
    std::string first_seen{};
};

#endif
