#ifndef __SERVER_HPP__
#define __SERVER_HPP__

#include "defs.hpp"
#include "HttpParser.hpp"
#include "Message.hpp"
#include "Queue.hpp"
#include "ThreadPool.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

/**
 * RAII 文件描述符封装（移动语义、唯一所有权，杜绝 fd 泄漏与 Double-Close）
 */
class ScopedFd {
private:
    int fd_;

public:
    ScopedFd() noexcept : fd_(-1) {}
    explicit ScopedFd(int fd) noexcept : fd_(fd) {}
    ~ScopedFd() { reset(); }

    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;

    ScopedFd(ScopedFd &&other) noexcept : fd_(other.fd_) {
        other.fd_ = -1;
    }

    ScopedFd &operator=(ScopedFd &&other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }

    int release() noexcept {
        int tmp = fd_;
        fd_ = -1;
        return tmp;
    }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }
};

/**
 * 文件类型枚举（MIME 映射）
 */
enum class FileTypes {
    HTML,
    JPG,
    TXT
};

/**
 * 路由配置结构体
 */
struct File {
    FileTypes type;
    std::string path;
    bool is_post = false;
};

std::string get_file_type(FileTypes type);

/**
 * 高性能单 Reactor + 固定线程池 HTTP/1.1 服务器
 *
 * 架构特性：
 * 1. 单主线程 epoll (EPOLLET) 监听 listen_fd、wakeup_fd(eventfd) 及所有客户端连接，
 *    彻底突破 uint8_t 255 连接上限并消除每连接一线程一 epoll 的开销；
 * 2. 所有 Connection 对象仅由 Reactor 主线程独占管理，实现零锁连接表与零 Double-Close；
 * 3. 解析完成的 Request 投递至固定大小 ThreadPool 处理路由/鉴权/打开静态文件，
 *    完成后通过 completed_queue_ + eventfd 唤醒 Reactor 异步发送；
 * 4. 静态文件采用 sendfile() 零拷贝发送 + EPOLLOUT 非阻塞写驱动，避免大文件内存峰值与忙等；
 * 5. 原生支持 HTTP/1.1 Keep-Alive、Pipelining、空闲超时与 Slowloris 防护、优雅即时停机。
 */
class Server {
private:
    struct Connection {
        uint64_t id = 0;
        ScopedFd sockfd;
        std::string peer_addr;
        HttpParser parser;

        std::string write_buf;
        size_t write_offset = 0;
        ScopedFd file_fd;
        off_t file_offset = 0;
        size_t file_remaining = 0;

        bool in_flight = false;
        bool close_after_send = false;
        bool peer_half_closed = false;
        uint32_t current_events = 0;
        std::chrono::steady_clock::time_point last_active;

        bool has_pending_write() const noexcept {
            return write_offset < write_buf.size() || file_remaining > 0;
        }
    };

    struct WorkResult {
        int fd = -1;
        uint64_t conn_id = 0;
        std::string serialized_data;
        ScopedFd file_fd;
        size_t file_size = 0;
        bool close_after_send = false;
        std::string response_log;
    };

    ScopedFd listen_fd_;
    ScopedFd epoll_fd_;
    ScopedFd wakeup_fd_;

    std::string server_name_;
    sockaddr_in server_addr_;
    std::atomic<bool> running_;
    const std::unordered_map<std::string, File> route_;

    std::string auth_username_;
    std::string auth_password_;
    int idle_timeout_sec_;
    uint64_t next_conn_id_;

    // 仅由 Reactor 线程访问的连接表（无锁、无 ABA、唯一所有权）
    std::unordered_map<int, std::unique_ptr<Connection>> connections_;
    std::vector<char> read_buf_;

    // 工作线程池与异步回传队列
    std::unique_ptr<ThreadPool> thread_pool_;
    std::unique_ptr<Queue<WorkResult>> completed_queue_;
    std::unique_ptr<Queue<std::string>> output_queue_;

    void notify_reactor();
    void drain_wakeup_fd();
    void accept_connections();
    void handle_completed_work();
    bool handle_read(Connection &conn);
    bool try_parse_and_dispatch(Connection &conn);
    bool handle_write(Connection &conn);
    bool update_epoll_events(Connection &conn, uint32_t events);
    void close_connection(int fd);
    void sweep_idle_connections();

    WorkResult process_request(int fd, uint64_t conn_id, const std::string &peer_addr, const Request &request);
    static Response make_error_response(
        StatusCodes code,
        const std::string &version,
        bool keep_alive,
        const std::string &allow_header = ""
    );

public:
    Server(
        std::string name,
        in_addr_t addr,
        int port,
        std::unordered_map<std::string, File> route,
        size_t worker_threads = 0
    );

    ~Server();

    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    void run();
    void stop();
    bool output_message();
};

#endif
