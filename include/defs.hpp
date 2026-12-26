#ifndef __DEFS_HPP__
#define __DEFS_HPP__

#include <cstddef>
#include <cstdint>

constexpr size_t MAX_BUFFER_SIZE = 65536;              // 单次 I/O 缓冲区大小 (64KB)
constexpr size_t MAX_HEADER_SIZE = 16 * 1024;          // HTTP 请求头最大长度 (16KB)
constexpr size_t MAX_BODY_SIZE = 16 * 1024 * 1024;     // HTTP 请求体最大长度 (16MB)
constexpr size_t MAX_URI_LENGTH = 4096;                // 请求 URI 最大长度 (4KB)
constexpr int MAX_CLIENT_NUM = 1024;                   // 最大并发客户端连接数
constexpr int LISTEN_BACKLOG = 1024;                   // listen 全连接队列长度
constexpr int MAX_EPOLL_EVENTS = 1024;                 // 单次 epoll_wait 最大事件数
constexpr int TIMEOUT = 200;                           // epoll_wait 轮询超时 (ms)
constexpr int IDLE_TIMEOUT_SEC = 15;                   // Keep-Alive 空闲/慢连接超时 (s)
constexpr int SEND_TIMEOUT_MS = 5000;                  // 同步 Sender 单次可写等待超时 (ms)

#define SERVER_ADDR INADDR_ANY  // 服务器默认监听地址：所有可用网络接口
#define SERVER_PORT 6025        // 服务器默认监听端口
#define USERNAME "admin"        // 默认登录用户名占位符（可通过环境变量 LWS_USERNAME 覆盖）
#define PASSWORD "changeme"     // 默认登录密码占位符（可通过环境变量 LWS_PASSWORD 覆盖）

#define cast_sockaddr_in(addr) reinterpret_cast<sockaddr *>(&(addr))

#endif
