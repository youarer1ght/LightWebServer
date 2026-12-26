#include "Server.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/tcp.h>
#include <sstream>
#include <stdexcept>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#include <sys/stat.h>

namespace {
std::string format_peer_addr(const sockaddr_in &addr) {
    char ip_buf[INET_ADDRSTRLEN] = {0};
    if (::inet_ntop(AF_INET, &addr.sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) {
        return "unknown:0";
    }
    return std::string(ip_buf) + ":" + std::to_string(ntohs(addr.sin_port));
}

std::string get_env_or_default(const char *env_name, const char *fallback) {
    const char *val = std::getenv(env_name);
    if (val != nullptr && val[0] != '\0') {
        return std::string(val);
    }
    return std::string(fallback);
}

int get_env_int_or_default(const char *env_name, int fallback) {
    const char *val = std::getenv(env_name);
    if (val == nullptr || val[0] == '\0') {
        return fallback;
    }
    try {
        int parsed = std::stoi(val);
        return parsed > 0 ? parsed : fallback;
    } catch (const std::exception &) {
        return fallback;
    }
}

std::unordered_map<std::string, std::string> parse_form_urlencoded(const std::string &body) {
    std::unordered_map<std::string, std::string> params;
    std::stringstream ss(body);
    std::string pair;
    while (std::getline(ss, pair, '&')) {
        if (pair.empty()) {
            continue;
        }
        size_t delim_pos = pair.find('=');
        if (delim_pos != std::string::npos) {
            std::string key = url_decode(pair.substr(0, delim_pos));
            std::string value = url_decode(pair.substr(delim_pos + 1));
            params[key] = value;
        }
    }
    return params;
}
} // namespace

std::string get_file_type(FileTypes type) {
    static const std::unordered_map<FileTypes, std::string> type_map = {
        {FileTypes::HTML, "text/html; charset=utf-8"},
        {FileTypes::JPG, "image/jpeg"},
        {FileTypes::TXT, "text/plain; charset=utf-8"}
    };

    auto it = type_map.find(type);
    if (it != type_map.end()) {
        return it->second;
    }
    throw std::invalid_argument("Invalid file type");
}

Server::Server(
    std::string name,
    in_addr_t addr,
    int port,
    std::unordered_map<std::string, File> route,
    size_t worker_threads
) : server_name_(std::move(name)),
    server_addr_{},
    running_(true),
    route_(std::move(route)),
    auth_username_(get_env_or_default("LWS_USERNAME", USERNAME)),
    auth_password_(get_env_or_default("LWS_PASSWORD", PASSWORD)),
    idle_timeout_sec_(get_env_int_or_default("LWS_IDLE_TIMEOUT", IDLE_TIMEOUT_SEC)),
    next_conn_id_(1),
    read_buf_(MAX_BUFFER_SIZE) {

    std::memset(&server_addr_, 0, sizeof(server_addr_));
    server_addr_.sin_family = AF_INET;
    server_addr_.sin_port = htons(static_cast<uint16_t>(port));
    server_addr_.sin_addr.s_addr = addr;

    listen_fd_.reset(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!listen_fd_.valid()) {
        throw std::runtime_error(std::string("Failed to create socket: ") + strerror(errno));
    }

    int opt = 1;
    if (::setsockopt(listen_fd_.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        throw std::runtime_error(std::string("Failed to set SO_REUSEADDR: ") + strerror(errno));
    }

    if (::bind(listen_fd_.get(), cast_sockaddr_in(server_addr_), sizeof(server_addr_)) < 0) {
        throw std::runtime_error(std::string("Failed to bind socket: ") + strerror(errno));
    }

    if (::listen(listen_fd_.get(), LISTEN_BACKLOG) < 0) {
        throw std::runtime_error(std::string("Failed to listen on socket: ") + strerror(errno));
    }

    epoll_fd_.reset(::epoll_create1(EPOLL_CLOEXEC));
    if (!epoll_fd_.valid()) {
        throw std::runtime_error(std::string("Failed to create epoll instance: ") + strerror(errno));
    }

    wakeup_fd_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!wakeup_fd_.valid()) {
        throw std::runtime_error(std::string("Failed to create eventfd: ") + strerror(errno));
    }

    struct epoll_event listen_ev;
    std::memset(&listen_ev, 0, sizeof(listen_ev));
    listen_ev.events = EPOLLIN | EPOLLET;
    listen_ev.data.fd = listen_fd_.get();
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, listen_fd_.get(), &listen_ev) < 0) {
        throw std::runtime_error(std::string("Failed to register listen_fd to epoll: ") + strerror(errno));
    }

    struct epoll_event wake_ev;
    std::memset(&wake_ev, 0, sizeof(wake_ev));
    wake_ev.events = EPOLLIN;
    wake_ev.data.fd = wakeup_fd_.get();
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, wakeup_fd_.get(), &wake_ev) < 0) {
        throw std::runtime_error(std::string("Failed to register wakeup_fd to epoll: ") + strerror(errno));
    }

    thread_pool_ = std::make_unique<ThreadPool>(worker_threads);
    completed_queue_ = std::make_unique<Queue<WorkResult>>();
    output_queue_ = std::make_unique<Queue<std::string>>();

    output_queue_->push(
        "[" + server_name_ + "] Reactor server initialized on port " +
        std::to_string(port) + " (workers=" + std::to_string(thread_pool_->size()) +
        ", idle_timeout=" + std::to_string(idle_timeout_sec_) + "s)"
    );
}

Server::~Server() {
    stop();
    if (thread_pool_) {
        thread_pool_->shutdown();
    }
    connections_.clear();
    if (output_queue_) {
        output_queue_->push("[INFO] Server released successfully.");
        output_message();
    }
}

void Server::notify_reactor() {
    if (wakeup_fd_.valid()) {
        uint64_t one = 1;
        ssize_t ret = ::write(wakeup_fd_.get(), &one, sizeof(one));
        (void)ret;
    }
}

void Server::drain_wakeup_fd() {
    uint64_t val = 0;
    while (::read(wakeup_fd_.get(), &val, sizeof(val)) > 0) {
        // 排空 eventfd 计数器
    }
}

bool Server::update_epoll_events(Connection &conn, uint32_t events) {
    if (conn.current_events == events) {
        return true;
    }
    struct epoll_event ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.fd = conn.sockfd.get();
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_MOD, conn.sockfd.get(), &ev) < 0) {
        return false;
    }
    conn.current_events = events;
    return true;
}

void Server::close_connection(int fd) {
    auto it = connections_.find(fd);
    if (it == connections_.end()) {
        return;
    }
    ::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_DEL, fd, nullptr);
    connections_.erase(it);
}

void Server::accept_connections() {
    while (running_.load(std::memory_order_acquire)) {
        sockaddr_in client_addr;
        std::memset(&client_addr, 0, sizeof(client_addr));
        socklen_t addr_len = sizeof(client_addr);

        int client_fd = ::accept4(
            listen_fd_.get(),
            cast_sockaddr_in(client_addr),
            &addr_len,
            SOCK_NONBLOCK | SOCK_CLOEXEC
        );

        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            output_queue_->push(std::string("[ERR] accept4 failed: ") + strerror(errno));
            break;
        }

        ScopedFd scoped_client(client_fd);

        if (connections_.size() >= static_cast<size_t>(MAX_CLIENT_NUM)) {
            output_queue_->push("[WARN] Max connections reached, rejecting new client");
            continue;
        }

        int nodelay = 1;
        ::setsockopt(scoped_client.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        auto conn = std::make_unique<Connection>();
        conn->id = next_conn_id_++;
        conn->sockfd = std::move(scoped_client);
        conn->peer_addr = format_peer_addr(client_addr);
        conn->last_active = std::chrono::steady_clock::now();
        conn->current_events = EPOLLIN | EPOLLET | EPOLLRDHUP;

        struct epoll_event ev;
        std::memset(&ev, 0, sizeof(ev));
        ev.events = conn->current_events;
        ev.data.fd = conn->sockfd.get();

        if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, conn->sockfd.get(), &ev) < 0) {
            output_queue_->push(std::string("[ERR] epoll_ctl ADD client failed: ") + strerror(errno));
            continue;
        }

        int fd = conn->sockfd.get();
        std::string peer = conn->peer_addr;
        uint64_t cid = conn->id;
        connections_[fd] = std::move(conn);

        output_queue_->push("[INFO] Client #" + std::to_string(cid) + " connected from " + peer);
    }
}

Response Server::make_error_response(
    StatusCodes code,
    const std::string &version,
    bool keep_alive,
    const std::string &allow_header
) {
    std::string status_str = status_code_to_string(code);
    std::string body = "<html><body><h1>" + status_str + "</h1></body></html>";
    std::unordered_map<std::string, std::string> headers = {
        {"Server", "LightWebServer/2.0"},
        {"Content-Type", "text/html; charset=utf-8"},
        {"Content-Length", std::to_string(body.size())},
        {"Connection", keep_alive ? "keep-alive" : "close"}
    };
    if (!allow_header.empty()) {
        headers["Allow"] = allow_header;
    }
    return Response(code, version.empty() ? "HTTP/1.1" : version, headers, body);
}

bool Server::try_parse_and_dispatch(Connection &conn) {
    Request request;
    HttpParser::Result res = conn.parser.parse(request);

    if (res == HttpParser::Result::NEED_MORE) {
        if (conn.peer_half_closed) {
            return false;
        }
        return true;
    }

    if (res == HttpParser::Result::ERROR) {
        StatusCodes err_code = conn.parser.get_error_status();
        Response err_resp = make_error_response(err_code, "HTTP/1.1", false);
        conn.write_buf = err_resp.to_string();
        conn.write_offset = 0;
        conn.close_after_send = true;
        output_queue_->push(
            "[WARN] " + status_code_to_string(err_code) + " (malformed request) to " + conn.peer_addr
        );
        return handle_write(conn);
    }

    // 完整请求已解析，投递给线程池处理业务与文件打开
    output_queue_->push(
        "[INFO] " + request.get_method_string() + " " + request.get_url() +
        " " + request.get_version() + " from " + conn.peer_addr
    );

    conn.in_flight = true;
    conn.last_active = std::chrono::steady_clock::now();

    // 暂停该连接读事件，待响应发送完毕后再恢复（保证 HTTP/1.1 响应顺序）
    if (!update_epoll_events(conn, EPOLLRDHUP)) {
        return false;
    }

    int fd = conn.sockfd.get();
    uint64_t cid = conn.id;
    std::string peer = conn.peer_addr;

    bool queued = thread_pool_->enqueue(
        [this, fd, cid, peer = std::move(peer), req = std::move(request)]() {
            WorkResult result = process_request(fd, cid, peer, req);
            completed_queue_->push(std::move(result));
            notify_reactor();
        }
    );

    return queued;
}

bool Server::handle_read(Connection &conn) {
    if (conn.in_flight || conn.has_pending_write()) {
        return true;
    }

    // EPOLLET 模式下必须循环读取直到 EAGAIN / EWOULDBLOCK
    while (true) {
        ssize_t n = ::recv(conn.sockfd.get(), read_buf_.data(), read_buf_.size(), 0);
        if (n > 0) {
            conn.parser.feed(read_buf_.data(), static_cast<size_t>(n));
            conn.last_active = std::chrono::steady_clock::now();
            if (conn.parser.buffered_size() > MAX_HEADER_SIZE + MAX_BODY_SIZE) {
                break;
            }
        } else if (n == 0) {
            conn.peer_half_closed = true;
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

    return try_parse_and_dispatch(conn);
}

bool Server::handle_write(Connection &conn) {
    // 第 1 阶段：发送内存中的响应头（及动态响应体）
    while (conn.write_offset < conn.write_buf.size()) {
        const char *ptr = conn.write_buf.data() + conn.write_offset;
        size_t remaining = conn.write_buf.size() - conn.write_offset;
        size_t chunk = std::min(remaining, MAX_BUFFER_SIZE);

        ssize_t sent = ::send(conn.sockfd.get(), ptr, chunk, MSG_NOSIGNAL);
        if (sent > 0) {
            conn.write_offset += static_cast<size_t>(sent);
            conn.last_active = std::chrono::steady_clock::now();
        } else if (sent == 0) {
            return false;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return update_epoll_events(conn, EPOLLOUT | EPOLLET | EPOLLRDHUP);
            }
            return false;
        }
    }

    // 第 2 阶段：若存在静态文件，使用 Linux sendfile() 零拷贝发送正文
    while (conn.file_fd.valid() && conn.file_remaining > 0) {
        size_t chunk = std::min(conn.file_remaining, static_cast<size_t>(256 * 1024));
        ssize_t sent = ::sendfile(conn.sockfd.get(), conn.file_fd.get(), &conn.file_offset, chunk);
        if (sent > 0) {
            conn.file_remaining -= static_cast<size_t>(sent);
            conn.last_active = std::chrono::steady_clock::now();
        } else if (sent == 0) {
            return false;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return update_epoll_events(conn, EPOLLOUT | EPOLLET | EPOLLRDHUP);
            }
            return false;
        }
    }

    // 全部响应字节已发送完毕，释放写状态
    conn.write_buf.clear();
    conn.write_offset = 0;
    conn.file_fd.reset();
    conn.file_offset = 0;
    conn.file_remaining = 0;

    if (conn.close_after_send) {
        return false;
    }

    // Keep-Alive 复用：恢复读监听并立即检查是否有流水线/已到达的下一条请求
    conn.last_active = std::chrono::steady_clock::now();
    if (!update_epoll_events(conn, EPOLLIN | EPOLLET | EPOLLRDHUP)) {
        return false;
    }

    if (conn.parser.has_buffered_data()) {
        return try_parse_and_dispatch(conn);
    }

    if (conn.peer_half_closed) {
        return false;
    }

    return handle_read(conn);
}

void Server::handle_completed_work() {
    WorkResult result;
    while (completed_queue_->try_pop(result)) {
        auto it = connections_.find(result.fd);
        if (it == connections_.end() || it->second->id != result.conn_id) {
            // 客户端在业务处理期间已断连，ScopedFd 自动关闭 file_fd 并丢弃结果
            continue;
        }

        Connection &conn = *it->second;
        conn.in_flight = false;
        conn.write_buf = std::move(result.serialized_data);
        conn.write_offset = 0;
        conn.file_fd = std::move(result.file_fd);
        conn.file_offset = 0;
        conn.file_remaining = result.file_size;
        conn.close_after_send = result.close_after_send;

        if (!result.response_log.empty()) {
            output_queue_->push(std::move(result.response_log));
        }

        if (!handle_write(conn)) {
            close_connection(result.fd);
        }
    }
}

Server::WorkResult Server::process_request(
    int fd,
    uint64_t conn_id,
    const std::string &peer_addr,
    const Request &request
) {
    WorkResult result;
    result.fd = fd;
    result.conn_id = conn_id;

    std::string version = request.get_version().empty() ? "HTTP/1.1" : request.get_version();
    bool keep_alive = request.should_keep_alive();
    result.close_after_send = !keep_alive;

    auto [path, query] = split_url_query(request.get_url());
    (void)query;

    StatusCodes status_code = StatusCodes::OK;
    std::unordered_map<std::string, std::string> headers;
    headers["Server"] = "LightWebServer/2.0";
    headers["Connection"] = keep_alive ? "keep-alive" : "close";
    if (keep_alive) {
        headers["Keep-Alive"] = "timeout=" + std::to_string(idle_timeout_sec_);
    }

    std::string body;
    bool use_sendfile = false;

    MethodTypes method = request.get_method_type();
    if (method == MethodTypes::GET || method == MethodTypes::HEAD) {
        auto route_it = route_.find(path);
        if (route_it == route_.end()) {
            status_code = StatusCodes::NOT_FOUND;
            body = "<html><body><h1>404 Not Found</h1></body></html>";
            headers["Content-Type"] = "text/html; charset=utf-8";
        } else if (route_it->second.is_post) {
            status_code = StatusCodes::METHOD_NOT_ALLOWED;
            body = "<html><body><h1>405 Method Not Allowed</h1></body></html>";
            headers["Content-Type"] = "text/html; charset=utf-8";
            headers["Allow"] = "POST";
        } else {
            const File &file_cfg = route_it->second;
            int open_fd = ::open(file_cfg.path.c_str(), O_RDONLY | O_CLOEXEC);
            if (open_fd < 0) {
                status_code = (errno == EACCES) ? StatusCodes::FORBIDDEN : StatusCodes::INTERNAL_SERVER_ERROR;
                body = "<html><body><h1>" + status_code_to_string(status_code) + "</h1></body></html>";
                headers["Content-Type"] = "text/html; charset=utf-8";
            } else {
                ScopedFd scoped_file(open_fd);
                struct stat st;
                if (::fstat(scoped_file.get(), &st) < 0 || !S_ISREG(st.st_mode)) {
                    status_code = StatusCodes::INTERNAL_SERVER_ERROR;
                    body = "<html><body><h1>500 Internal Server Error</h1></body></html>";
                    headers["Content-Type"] = "text/html; charset=utf-8";
                } else {
                    status_code = StatusCodes::OK;
                    size_t fsize = static_cast<size_t>(st.st_size);
                    headers["Content-Type"] = get_file_type(file_cfg.type);
                    headers["Content-Length"] = std::to_string(fsize);

                    if (method == MethodTypes::GET && fsize > 0) {
                        use_sendfile = true;
                        result.file_fd = std::move(scoped_file);
                        result.file_size = fsize;
                    }
                    // HEAD 请求或空文件只发响应头
                }
            }
        }
    } else if (method == MethodTypes::POST) {
        auto route_it = route_.find(path);
        if (route_it == route_.end()) {
            status_code = StatusCodes::NOT_FOUND;
            body = "<html><body><h1>404 Not Found</h1></body></html>";
            headers["Content-Type"] = "text/html; charset=utf-8";
        } else if (!route_it->second.is_post) {
            status_code = StatusCodes::METHOD_NOT_ALLOWED;
            body = "<html><body><h1>405 Method Not Allowed</h1></body></html>";
            headers["Content-Type"] = "text/html; charset=utf-8";
            headers["Allow"] = "GET, HEAD";
        } else {
            auto params = parse_form_urlencoded(request.get_body());
            auto login_it = params.find("login");
            auto pass_it = params.find("pass");

            if (login_it != params.end() && pass_it != params.end()) {
                if (login_it->second == auth_username_ && pass_it->second == auth_password_) {
                    status_code = StatusCodes::OK;
                    body = "<html><body><h1>Login Success</h1></body></html>";
                } else {
                    status_code = StatusCodes::FORBIDDEN;
                    body = "<html><body><h1>Login Failed</h1></body></html>";
                }
            } else {
                status_code = StatusCodes::BAD_REQUEST;
                body = "<html><body><h1>400 Bad Request</h1></body></html>";
            }
            headers["Content-Type"] = "text/html; charset=utf-8";
        }
    } else {
        status_code = StatusCodes::METHOD_NOT_ALLOWED;
        body = "<html><body><h1>405 Method Not Allowed</h1></body></html>";
        headers["Content-Type"] = "text/html; charset=utf-8";
        headers["Allow"] = "GET, HEAD, POST";
    }

    if (!use_sendfile && headers.find("Content-Length") == headers.end()) {
        headers["Content-Length"] = std::to_string(body.size());
    }

    if (method == MethodTypes::HEAD) {
        // HEAD 响应不携带响应体，但保留正确的 Content-Length
        Response response(status_code, version, headers, "");
        result.serialized_data = response.serialize_headers();
    } else if (use_sendfile) {
        Response response(status_code, version, headers, "");
        result.serialized_data = response.serialize_headers();
    } else {
        Response response(status_code, version, headers, body);
        result.serialized_data = response.to_string();
    }

    result.response_log =
        "[INFO] " + status_code_to_string(status_code) +
        " " + request.get_url() + " to " + peer_addr +
        (use_sendfile ? " (sendfile)" : "");

    return result;
}

void Server::sweep_idle_connections() {
    auto now = std::chrono::steady_clock::now();
    std::vector<int> to_close;

    for (auto &kv : connections_) {
        Connection &conn = *kv.second;
        if (conn.in_flight) {
            continue;
        }
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - conn.last_active).count();
        if (elapsed < idle_timeout_sec_) {
            continue;
        }

        // 若处于半包请求接收状态（如 Slowloris），尝试回复 408 后关闭
        if (!conn.has_pending_write() && conn.parser.is_request_in_progress()) {
            Response timeout_resp = make_error_response(StatusCodes::REQUEST_TIMEOUT, "HTTP/1.1", false);
            std::string raw = timeout_resp.to_string();
            ssize_t ret = ::send(conn.sockfd.get(), raw.data(), raw.size(), MSG_NOSIGNAL);
            (void)ret;
            output_queue_->push("[WARN] 408 Request Timeout to " + conn.peer_addr);
        }
        to_close.push_back(kv.first);
    }

    for (int fd : to_close) {
        close_connection(fd);
    }
}

void Server::run() {
    output_queue_->push("[INFO] Reactor event loop started and listening for connections");

    std::vector<struct epoll_event> events(MAX_EPOLL_EVENTS);
    auto last_sweep = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        int num_events = ::epoll_wait(epoll_fd_.get(), events.data(), MAX_EPOLL_EVENTS, TIMEOUT);

        if (num_events < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (running_.load(std::memory_order_acquire)) {
                output_queue_->push(std::string("[ERR] epoll_wait failed: ") + strerror(errno));
            }
            break;
        }

        for (int i = 0; i < num_events; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == wakeup_fd_.get()) {
                drain_wakeup_fd();
                handle_completed_work();
                continue;
            }

            if (fd == listen_fd_.get()) {
                accept_connections();
                continue;
            }

            auto it = connections_.find(fd);
            if (it == connections_.end()) {
                continue;
            }
            Connection &conn = *it->second;

            if (ev & (EPOLLERR | EPOLLHUP)) {
                close_connection(fd);
                continue;
            }

            if (ev & EPOLLRDHUP) {
                conn.peer_half_closed = true;
            }

            bool alive = true;
            if ((ev & EPOLLOUT) && conn.has_pending_write()) {
                alive = handle_write(conn);
            }
            if (alive && ((ev & EPOLLIN) || (ev & EPOLLRDHUP))) {
                alive = handle_read(conn);
            }

            if (!alive) {
                close_connection(fd);
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_sweep).count() >= 1) {
            sweep_idle_connections();
            last_sweep = now;
        }
    }

    // 优雅停机：等待线程池处理完在途任务并安全清理所有连接与 fd
    if (thread_pool_) {
        thread_pool_->shutdown();
    }
    WorkResult leftover;
    while (completed_queue_->try_pop(leftover)) {
        // ScopedFd 自动释放残留 file_fd
    }
    connections_.clear();

    output_queue_->push("[INFO] Reactor event loop terminated");
}

void Server::stop() {
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        return;
    }

    if (output_queue_) {
        output_queue_->push("[INFO] Stopping server...");
    }
    // 通过 eventfd 立即唤醒 epoll_wait，毫秒级无死锁退出
    notify_reactor();
}

bool Server::output_message() {
    if (!output_queue_) {
        return false;
    }

    bool had_output = false;
    std::string msg;
    while (output_queue_->try_pop(msg)) {
        std::cout << msg << std::endl;
        had_output = true;
    }

    return had_output;
}
