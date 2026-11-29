// 压测：50 个并发连接 -> 并发登录 -> 单聊收发 -> 统计 -> 关闭。
//
// 编译：
//   cmake --build build --target benchmark
//
// 运行（先启动 ChatServer）：
//   ./bin/benchmark 127.0.0.1 6000
//
// 前置条件：数据库里有 id 1..50、密码 123456、state='offline' 的账号。

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "json.hpp"

using json = nlohmann::json;

// 50 个客户端
static const int kClientCount = 50;

// 测试账号密码
static const char *kPassword = "123456";

// 每个发送方发多少条单聊消息
static const int kMessageCount = 100;

// 当前微秒时间，算延迟用
static long long nowMicroseconds()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 发送一帧：4 字节网络序长度头 + JSON body
static bool sendJson(int socket_fd, const json &message)
{
    const std::string body = message.dump();
    uint32_t network_length = htonl(static_cast<uint32_t>(body.size()));

    std::string frame(reinterpret_cast<const char *>(&network_length), 4);
    frame += body;

    size_t sent = 0;
    while (sent < frame.size())
    {
        ssize_t n = send(socket_fd, frame.data() + sent, frame.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
        {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

// 连接服务器，返回 socket
static int connectServer(const std::string &server_ip, int server_port)
{
    int socket_fd = socket(AF_INET, SOCK_STREAM, 0);

    sockaddr_in server_address{};
    server_address.sin_family = AF_INET;
    server_address.sin_port = htons(static_cast<uint16_t>(server_port));
    inet_pton(AF_INET, server_ip.c_str(), &server_address.sin_addr);

    connect(socket_fd,
            reinterpret_cast<sockaddr *>(&server_address),
            sizeof(server_address));

    return socket_fd;
}

// 排序后取第 ceil(percent% × 样本数) 个值，返回毫秒
static double percentileMs(const std::vector<long long> &sorted_latencies, int percent)
{
    size_t rank = (static_cast<size_t>(percent) * sorted_latencies.size() + 99) / 100;
    return sorted_latencies[rank - 1] / 1000.0;
}

int main(int argc, char **argv)
{
    const std::string server_ip = (argc > 1) ? argv[1] : "127.0.0.1";
    const int server_port = (argc > 2) ? std::atoi(argv[2]) : 6000;

    // sockets：50 个连接
    std::vector<int> sockets;
    for (int i = 0; i < kClientCount; ++i)
    {
        sockets.push_back(connectServer(server_ip, server_port));
    }

    std::cout << "已连接: " << sockets.size() << " / " << kClientCount << std::endl;

    // send_times_us：每个 socket 发出登录请求的时间
    std::vector<long long> send_times_us(static_cast<size_t>(kClientCount));

    // latencies：登录耗时，排序后算分位数
    std::vector<long long> latencies;

    // success_count：成功收到登录响应的数量
    long long success_count = 0;

    // 计时开始，发 50 个登录请求
    auto benchmark_start_time = std::chrono::steady_clock::now();

    for (int i = 0; i < kClientCount; ++i)
    {
        json login_request;
        login_request["msgid"] = 1;
        login_request["id"] = i + 1;
        login_request["password"] = kPassword;

        send_times_us[i] = nowMicroseconds();
        sendJson(sockets[i], login_request);
    }

    // poll_fds：每个 socket 一个 pollfd，下标和 sockets 一一对应
    std::vector<pollfd> poll_fds(static_cast<size_t>(kClientCount));
    for (int i = 0; i < kClientCount; ++i)
    {
        poll_fds[i].fd = sockets[i];
        poll_fds[i].events = POLLIN;
    }

    // remaining：还没收到登录响应的 socket 数量
    int remaining = kClientCount;

    // poll 收 50 个响应，收满为止
    while (remaining > 0)
    {
        poll(poll_fds.data(), poll_fds.size(), 1000);

        for (int i = 0; i < kClientCount; ++i)
        {
            if ((poll_fds[i].revents & POLLIN) == 0)
            {
                continue;
            }

            // 登录阶段服务端只会返回 ACK，读一次即可
            char response_buffer[4096] = {0};
            recv(sockets[i], response_buffer, sizeof(response_buffer) - 1, 0);

            // 前 4 字节是长度头，跳过它，解析后面的 JSON
            uint32_t network_length = 0;
            memcpy(&network_length, response_buffer, 4);
            uint32_t body_length = ntohl(network_length);

            json login_response = json::parse(response_buffer + 4,
                                              response_buffer + 4 + body_length);

            // 延迟 = 收到响应 - 发出请求
            latencies.push_back(nowMicroseconds() - send_times_us[i]);
            ++success_count;
            --remaining;

            // 这个 socket 已经收完，不再监听
            poll_fds[i].fd = -1;
        }
    }

    // 计时结束
    auto benchmark_end_time = std::chrono::steady_clock::now();

    // 总耗时（秒）
    double total_elapsed_seconds =
        std::chrono::duration_cast<std::chrono::microseconds>(
            benchmark_end_time - benchmark_start_time)
            .count() /
        1000000.0;

    // QPS = 成功数 / 总耗时
    double login_qps = success_count / total_elapsed_seconds;

    // 排序后算分位数
    std::sort(latencies.begin(), latencies.end());

    std::cout << "成功: " << success_count << " / " << kClientCount << std::endl;
    std::cout << "总耗时: " << total_elapsed_seconds * 1000.0 << " ms" << std::endl;
    std::cout << "登录 QPS: " << login_qps << std::endl;
    std::cout << "延迟(ms): 最小 " << latencies.front() / 1000.0
              << " / P50 " << percentileMs(latencies, 50)
              << " / P95 " << percentileMs(latencies, 95)
              << " / 最大 " << latencies.back() / 1000.0 << std::endl;

    // ==================== 单聊阶段 ====================
    // 前 25 个发送，后 25 个接收，一一配对
    int sender_count = kClientCount / 2;
    int receiver_count = kClientCount / 2;

    // receiver_poll_fds：只监听 25 个接收方
    std::vector<pollfd> receiver_poll_fds(static_cast<size_t>(receiver_count));
    for (int i = 0; i < receiver_count; ++i)
    {
        receiver_poll_fds[i].fd = sockets[sender_count + i];
        receiver_poll_fds[i].events = POLLIN;
    }

    // receiver_buffers：每个接收方的接收缓冲（多条消息可能粘在一起）
    std::vector<std::string> receiver_buffers(static_cast<size_t>(receiver_count));

    // received_per_receiver：每个接收方已经收到多少条
    std::vector<int> received_per_receiver(static_cast<size_t>(receiver_count), 0);

    // chat_latencies：每条消息的延迟
    std::vector<long long> chat_latencies;

    // received_messages / expected_messages：已收到 / 应收到的消息总数
    int received_messages = 0;
    int expected_messages = sender_count * kMessageCount;

    // 计时开始，25 个发送方各发 100 条
    auto chat_start_time = std::chrono::steady_clock::now();

    for (int sender = 0; sender < sender_count; ++sender)
    {
        for (int sequence = 1; sequence <= kMessageCount; ++sequence)
        {
            json chat_message;
            chat_message["msgid"] = 6;
            chat_message["id"] = sender + 1;
            chat_message["toid"] = sender_count + sender + 1;
            chat_message["name"] = "bench";
            chat_message["msg"] = "hello";
            chat_message["send_time_us"] = nowMicroseconds();

            sendJson(sockets[sender], chat_message);
        }
    }

    // poll 25 个接收方，把消息读完
    while (received_messages < expected_messages)
    {
        poll(receiver_poll_fds.data(), receiver_poll_fds.size(), 1000);

        for (int i = 0; i < receiver_count; ++i)
        {
            if ((receiver_poll_fds[i].revents & POLLIN) == 0)
            {
                continue;
            }

            char chunk[4096] = {0};
            ssize_t received_bytes = recv(sockets[sender_count + i],
                                           chunk,
                                           sizeof(chunk) - 1,
                                           0);

            receiver_buffers[i].append(chunk, static_cast<size_t>(received_bytes));

            size_t offset = 0;
            while (receiver_buffers[i].size() - offset >= 4)
            {
                uint32_t network_length = 0;
                memcpy(&network_length, receiver_buffers[i].data() + offset, 4);
                uint32_t body_length = ntohl(network_length);

                // 数据还没到齐，保留缓冲区等下一次读
                if (receiver_buffers[i].size() - offset - 4 < body_length)
                {
                    break;
                }

                std::string body = receiver_buffers[i].substr(offset + 4, body_length);
                offset += 4 + body_length;

                json chat_message = json::parse(body);

                // 延迟 = 现在 - 发送方写入的发送时间
                chat_latencies.push_back(nowMicroseconds() - chat_message.value("send_time_us", 0LL));
                ++received_messages;
                ++received_per_receiver[i];

                if (received_per_receiver[i] >= kMessageCount)
                {
                    receiver_poll_fds[i].fd = -1; // 这个接收方收满了
                    break;
                }
            }

            receiver_buffers[i].erase(0, offset);
        }
    }

    // 单聊计时结束
    auto chat_end_time = std::chrono::steady_clock::now();

    // 单聊总耗时（秒）
    double chat_elapsed_seconds =
        std::chrono::duration_cast<std::chrono::microseconds>(
            chat_end_time - chat_start_time)
            .count() /
        1000000.0;

    // 单聊 QPS = 收到消息数 / 总耗时
    double chat_qps = received_messages / chat_elapsed_seconds;

    // 排序后算分位数
    std::sort(chat_latencies.begin(), chat_latencies.end());

    std::cout << std::endl;
    std::cout << "单聊发送: " << expected_messages << std::endl;
    std::cout << "单聊接收: " << received_messages << std::endl;
    std::cout << "单聊 QPS: " << chat_qps << std::endl;
    std::cout << "单聊延迟(ms): 最小 " << chat_latencies.front() / 1000.0
              << " / P50 " << percentileMs(chat_latencies, 50)
              << " / P95 " << percentileMs(chat_latencies, 95)
              << " / P99 " << percentileMs(chat_latencies, 99)
              << " / 最大 " << chat_latencies.back() / 1000.0 << std::endl;

    // 关闭全部连接
    for (int socket_fd : sockets)
    {
        close(socket_fd);
    }

    return 0;
}
