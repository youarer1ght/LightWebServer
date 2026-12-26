#include "Sender.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

Sender::Sender(int sockfd) : sockfd_(sockfd) {
    buffer_.reserve(MAX_BUFFER_SIZE);
}

Sender::~Sender() {
    std::vector<uint8_t>().swap(buffer_);
}

bool Sender::send_response(Response &response) {
    std::unique_lock<std::mutex> lock(mutex_);

    if (sockfd_ < 0) {
        std::cerr << "[ERROR] Sender: Invalid socket descriptor" << std::endl;
        return false;
    }

    ssize_t total_size = response.serialize(buffer_);
    if (total_size <= 0) {
        std::cerr << "[ERROR] Sender: Failed to serialize response" << std::endl;
        return false;
    }

    const uint8_t *data_ptr = buffer_.data();
    size_t remaining_bytes = static_cast<size_t>(total_size);
    size_t total_sent = 0;

    while (remaining_bytes > 0) {
        size_t chunk_size = std::min(remaining_bytes, MAX_BUFFER_SIZE);

        // 传入 MSG_NOSIGNAL 防止对端断连触发 SIGPIPE 直接杀死进程
        ssize_t sent_bytes = ::send(sockfd_, data_ptr + total_sent, chunk_size, MSG_NOSIGNAL);

        if (sent_bytes == -1) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // 使用 poll 等待套接字可写，避免非阻塞模式下 100% CPU 忙等
                struct pollfd pfd;
                pfd.fd = sockfd_;
                pfd.events = POLLOUT;
                pfd.revents = 0;

                int pret = ::poll(&pfd, 1, SEND_TIMEOUT_MS);
                if (pret > 0 && (pfd.revents & POLLOUT)) {
                    continue;
                }
                if (pret == -1 && errno == EINTR) {
                    continue;
                }
                return false;
            }
            return false;
        }

        if (sent_bytes == 0) {
            return false;
        }

        total_sent += static_cast<size_t>(sent_bytes);
        remaining_bytes -= static_cast<size_t>(sent_bytes);
    }

    return total_sent == static_cast<size_t>(total_size);
}
