#include "Server.hpp"
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
volatile sig_atomic_t g_signal_stop = 0;

void handle_shutdown_signal(int) {
    g_signal_stop = 1;
}
} // namespace

int main(int argc, char *argv[]) {
    // 忽略 SIGPIPE，防止客户端中途断开连接导致整个服务端进程被内核杀死
    std::signal(SIGPIPE, SIG_IGN);

    // 注册 SIGINT / SIGTERM 实现优雅停机
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_shutdown_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    char hostname[128] = {0};
    if (::gethostname(hostname, sizeof(hostname) - 1) != 0) {
        std::strncpy(hostname, "LightWebServer", sizeof(hostname) - 1);
    }
    std::string name(hostname);

    in_addr_t addr = htonl(SERVER_ADDR);
    int port = SERVER_PORT;
    size_t worker_threads = 0;

    if (argc > 1) {
        name = argv[1];
    }
    if (argc > 2) {
        in_addr parsed_addr;
        if (::inet_pton(AF_INET, argv[2], &parsed_addr) != 1) {
            std::cerr << "[ERR] Invalid IPv4 address: " << argv[2] << std::endl;
            return 1;
        }
        addr = parsed_addr.s_addr;
    }
    if (argc > 3) {
        try {
            port = std::stoi(argv[3]);
        } catch (const std::exception &) {
            std::cerr << "[ERR] Invalid port: " << argv[3] << std::endl;
            return 1;
        }
        if (port <= 0 || port > 65535) {
            std::cerr << "[ERR] Port out of range (1-65535): " << port << std::endl;
            return 1;
        }
    }
    if (argc > 4) {
        try {
            int parsed_workers = std::stoi(argv[4]);
            if (parsed_workers > 0) {
                worker_threads = static_cast<size_t>(parsed_workers);
            }
        } catch (const std::exception &) {
            std::cerr << "[ERR] Invalid worker thread count: " << argv[4] << std::endl;
            return 1;
        }
    }

    // 统一路由表：GET/HEAD 静态文件 + POST /dopost 表单端点（不再硬编码）
    std::unordered_map<std::string, File> route = {
        {"/", {FileTypes::HTML, "assets/html/test.html", false}},
        {"/index.html", {FileTypes::HTML, "assets/html/test.html", false}},
        {"/index_noimg.html", {FileTypes::HTML, "assets/html/noimg.html", false}},
        {"/info/server", {FileTypes::TXT, "assets/txt/test.txt", false}},
        {"/assets/logo.jpg", {FileTypes::JPG, "assets/img/logo.jpg", false}},
        {"/dopost", {FileTypes::HTML, "", true}}
    };

    char addr_str[INET_ADDRSTRLEN] = {0};
    in_addr display_addr;
    display_addr.s_addr = addr;
    ::inet_ntop(AF_INET, &display_addr, addr_str, sizeof(addr_str));

    std::cout << "[INFO] Server host name: " << name << std::endl;
    std::cout << "[INFO] Server address: " << addr_str << std::endl;
    std::cout << "[INFO] Server port: " << port << std::endl;

    std::unique_ptr<Server> server;
    try {
        server = std::make_unique<Server>(name, addr, port, std::move(route), worker_threads);
    } catch (const std::exception &e) {
        std::cerr << "[ERR] " << e.what() << std::endl;
        return 1;
    }

    std::thread runner(&Server::run, server.get());

    bool should_exit = false;
    bool stdin_closed = false;

    while (!should_exit && !g_signal_stop) {
        server->output_message();

        if (!stdin_closed) {
            // 使用 poll 监听 STDIN_FILENO，彻底修复 libstdc++ 下 cin.rdbuf()->in_avail() 失灵问题
            struct pollfd pfd;
            pfd.fd = STDIN_FILENO;
            pfd.events = POLLIN;
            pfd.revents = 0;

            int pret = ::poll(&pfd, 1, 100);
            if (pret > 0) {
                if (pfd.revents & POLLIN) {
                    std::string command;
                    if (std::getline(std::cin, command)) {
                        if (!command.empty() && command.back() == '\r') {
                            command.pop_back();
                        }
                        if (command == "exit") {
                            should_exit = true;
                        } else if (!command.empty()) {
                            std::cout << "[INFO] Please enter \"exit\" to close the server." << std::endl;
                        }
                    } else {
                        stdin_closed = true;
                    }
                } else if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    stdin_closed = true;
                }
            }
        } else {
            // stdin 已关闭（例如后台守护运行），仅定期刷新日志并等待 SIGINT/SIGTERM
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    try {
        server->stop();
        if (runner.joinable()) {
            runner.join();
        }
        server->output_message();
    } catch (const std::exception &e) {
        std::cerr << "[ERR] " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
