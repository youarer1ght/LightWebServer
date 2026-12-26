#include "Receiver.hpp"
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

Receiver::Receiver(int sockfd)
    : sockfd_(sockfd),
      running_(true),
      epoll_fd_(-1),
      wakeup_fd_(-1),
      last_error_status_(StatusCodes::OK) {
    if (sockfd_ < 0) {
        throw std::invalid_argument("Receiver: invalid sockfd");
    }

    buffer_.resize(MAX_BUFFER_SIZE);

    epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ == -1) {
        throw std::runtime_error(std::string("Failed to create epoll instance: ") + strerror(errno));
    }

    wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ == -1) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
        throw std::runtime_error(std::string("Failed to create wakeup eventfd: ") + strerror(errno));
    }

    int flags = fcntl(sockfd_, F_GETFL, 0);
    if (flags != -1) {
        fcntl(sockfd_, F_SETFL, flags | O_NONBLOCK);
    }

    struct epoll_event ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
    ev.data.fd = sockfd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, sockfd_, &ev) == -1) {
        ::close(wakeup_fd_);
        ::close(epoll_fd_);
        wakeup_fd_ = -1;
        epoll_fd_ = -1;
        throw std::runtime_error(std::string("Failed to add socket to epoll: ") + strerror(errno));
    }

    struct epoll_event wake_ev;
    std::memset(&wake_ev, 0, sizeof(wake_ev));
    wake_ev.events = EPOLLIN;
    wake_ev.data.fd = wakeup_fd_;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &wake_ev) == -1) {
        ::close(wakeup_fd_);
        ::close(epoll_fd_);
        wakeup_fd_ = -1;
        epoll_fd_ = -1;
        throw std::runtime_error(std::string("Failed to add wakeup_fd to epoll: ") + strerror(errno));
    }
}

Receiver::~Receiver() {
    close();
    std::lock_guard<std::mutex> lock(mutex_);
    if (epoll_fd_ != -1) {
        if (sockfd_ != -1) {
            epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, sockfd_, nullptr);
        }
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
    if (wakeup_fd_ != -1) {
        ::close(wakeup_fd_);
        wakeup_fd_ = -1;
    }
    // 注意：sockfd_ 不在此处 ::close()，由上层唯一持有者负责关闭，杜绝 Double-Close
}

void Receiver::close() {
    // 关键修复：先原子置 running_ = false 并通过 eventfd 唤醒 epoll_wait，
    // 不抢占 mutex_，彻底消除与 get_request() 之间的死锁。
    running_.store(false, std::memory_order_release);
    if (wakeup_fd_ != -1) {
        uint64_t one = 1;
        ssize_t ret = ::write(wakeup_fd_, &one, sizeof(one));
        (void)ret;
    }
}

StatusCodes Receiver::get_last_error_status() const {
    return last_error_status_;
}

bool Receiver::get_request(Request &request) {
    std::unique_lock<std::mutex> lock(mutex_);
    last_error_status_ = StatusCodes::OK;

    if (!running_.load(std::memory_order_acquire) || sockfd_ < 0 || epoll_fd_ < 0) {
        return false;
    }

    // 先检查缓冲区中是否已有上一轮留下的完整请求（Keep-Alive / Pipelining）
    if (parser_.has_buffered_data()) {
        HttpParser::Result r = parser_.parse(request);
        if (r == HttpParser::Result::COMPLETE) {
            return true;
        }
        if (r == HttpParser::Result::ERROR) {
            last_error_status_ = parser_.get_error_status();
            return false;
        }
    }

    struct epoll_event events[8];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(IDLE_TIMEOUT_SEC);

    while (running_.load(std::memory_order_acquire)) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            last_error_status_ = StatusCodes::REQUEST_TIMEOUT;
            return false;
        }

        int remaining_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
        );
        int wait_ms = std::min(remaining_ms, TIMEOUT);
        if (wait_ms <= 0) {
            wait_ms = 1;
        }

        int num_events = epoll_wait(epoll_fd_, events, 8, wait_ms);
        if (num_events == -1) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (num_events == 0) {
            continue;
        }

        bool sock_ready = false;
        for (int i = 0; i < num_events; ++i) {
            if (events[i].data.fd == wakeup_fd_) {
                uint64_t val = 0;
                ssize_t ret = ::read(wakeup_fd_, &val, sizeof(val));
                (void)ret;
                if (!running_.load(std::memory_order_acquire)) {
                    return false;
                }
            } else if (events[i].data.fd == sockfd_) {
                sock_ready = true;
            }
        }

        if (!sock_ready) {
            continue;
        }

        // EPOLLET 必须循环排空内核读缓冲区直至 EAGAIN/EWOULDBLOCK
        bool peer_closed = false;
        while (running_.load(std::memory_order_acquire)) {
            ssize_t n = ::recv(sockfd_, buffer_.data(), buffer_.size(), 0);
            if (n > 0) {
                parser_.feed(reinterpret_cast<const char *>(buffer_.data()), static_cast<size_t>(n));
                deadline = std::chrono::steady_clock::now() + std::chrono::seconds(IDLE_TIMEOUT_SEC);
                HttpParser::Result r = parser_.parse(request);
                if (r == HttpParser::Result::COMPLETE) {
                    return true;
                }
                if (r == HttpParser::Result::ERROR) {
                    last_error_status_ = parser_.get_error_status();
                    return false;
                }
            } else if (n == 0) {
                peer_closed = true;
                break;
            } else {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                return false;
            }
        }

        if (peer_closed) {
            return false;
        }
    }

    return false;
}
