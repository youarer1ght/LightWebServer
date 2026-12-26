#ifndef __RECEIVER_HPP__
#define __RECEIVER_HPP__

#include "defs.hpp"
#include "HttpParser.hpp"
#include "Message.hpp"
#include <atomic>
#include <mutex>
#include <sys/epoll.h>
#include <vector>

/**
 * HTTP 请求接收器类（单连接独立封装，已修复原有全部死锁与协议 Bug）
 *
 * 约定：sockfd_ 由上层调用方唯一持有并关闭，Receiver 不负责 close(sockfd_)，
 * 仅管理内部 epoll_fd_ 与 wakeup_fd_，彻底消除 Double-Close 风险。
 */
class Receiver {
private:
    std::mutex mutex_;
    int sockfd_;
    std::atomic<bool> running_;
    std::vector<uint8_t> buffer_;
    HttpParser parser_;
    int epoll_fd_;
    int wakeup_fd_;
    StatusCodes last_error_status_;

public:
    Receiver() = delete;

    explicit Receiver(int sockfd);
    ~Receiver();

    /**
     * 无锁安全唤醒并停止等待，不会与 get_request() 产生死锁
     */
    void close();

    /**
     * 接收并解析一个完整 HTTP 请求（支持 EPOLLET 完整排空、TCP 分包与 Keep-Alive）
     */
    bool get_request(Request &request);

    /**
     * 获取最近一次解析失败对应的 HTTP 错误状态码
     */
    StatusCodes get_last_error_status() const;
};

#endif
