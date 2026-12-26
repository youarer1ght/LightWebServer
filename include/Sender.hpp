#ifndef __SENDER_HPP__
#define __SENDER_HPP__

#include "defs.hpp"
#include "Message.hpp"
#include <mutex>
#include <vector>

/**
 * HTTP 响应发送器类（已修复 SIGPIPE 崩溃与非阻塞 EAGAIN 100% CPU 空转问题）
 */
class Sender {
private:
    int sockfd_;
    std::mutex mutex_;
    std::vector<uint8_t> buffer_;

public:
    Sender() = delete;

    explicit Sender(int sockfd);
    ~Sender();

    bool send_response(Response &response);
};

#endif
