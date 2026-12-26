# LightWebServer v2.0 - 轻量化高性能 HTTP/1.1 服务器

## 项目介绍

本项目是一个基于 Linux `epoll` 的轻量化 C++17 HTTP/1.1 服务器，采用 **单 Reactor 事件循环 + 固定大小线程池 + `sendfile()` 零拷贝** 架构，支持静态资源服务（HTML / JPEG / TXT）、`GET` / `HEAD` / `POST` 方法、HTTP/1.1 Keep-Alive 与 Pipelining 连接复用，以及 Slowloris 慢连接超时防护与毫秒级优雅停机。

完整的问题审计、架构升级细节与 15 项回归压测数据请参阅 [REPORT.md](REPORT.md)。

## 技术特性

- **单 Reactor + 固定线程池**：主线程单一 `epoll`（`EPOLLET`）统一调度监听套接字、`eventfd` 唤醒通道与所有客户端连接（突破 255 连接限制）；业务逻辑与文件打开由固定大小线程池并发执行，连接表由 Reactor 独占访问实现零锁竞争。
- **零拷贝静态文件发送**：静态资源采用 `open()` + `fstat()` + Linux `sendfile()` 配合 `EPOLLOUT` 非阻塞事件驱动发送，避免大文件用户态内存拷贝与 CPU 空转。
- **增量式 HTTP/1.1 状态机（`HttpParser`）**：分离请求头与请求体解析阶段，支持任意 TCP 分包/粘包、大小写不敏感 Header、URL 查询参数剥离与表单 URL 解码、Keep-Alive 连接复用及 HTTP/1.1 Pipelining。
- **健壮性与安全防护**：RAII `ScopedFd` 杜绝 fd 泄漏与 Double-Close；全局屏蔽 `SIGPIPE` + `MSG_NOSIGNAL`；严格限制请求头（16KB）、请求体（16MB）与 URI（4KB）大小；支持空闲连接与 Slowloris（`408 Request Timeout`）超时清扫；支持 `exit` 控制台命令及 `SIGINT` / `SIGTERM` 优雅停机。

## 平台兼容性

- **运行环境**：Linux / WSL2（Ubuntu 22.04+），GCC/G++（支持 C++17），Python 3（运行集成测试）
- **不支持**：原生 Windows / macOS（依赖 Linux `epoll`、`eventfd`、`sendfile`）

## 项目结构

```text
LightWebServer/
├── .github/workflows/ci.yml        # GitHub Actions 自动编译与集成测试
├── assets/                         # 静态资源
│   ├── html/
│   │   ├── noimg.html              # 无图片测试页面
│   │   └── test.html               # 默认首页与登录表单
│   ├── img/
│   │   └── logo.jpg                # 网站 Logo
│   └── txt/
│       └── test.txt                # 服务器信息文本
├── include/                        # 公共库头文件
│   ├── defs.hpp                    # 全局常量与安全阈值定义
│   ├── HttpParser.hpp              # 增量式 HTTP/1.1 请求解析状态机
│   ├── Map.hpp                     # 外部加锁线程安全 Map 模板
│   ├── Message.hpp                 # HTTP Message / Request / Response 模型
│   ├── Queue.hpp                   # 线程安全队列模板（支持移动语义与 try_pop）
│   ├── Receiver.hpp                # 单连接接收器（委托 HttpParser + eventfd）
│   ├── Sender.hpp                  # 线程安全发送器（MSG_NOSIGNAL + poll）
│   └── ThreadPool.hpp              # 固定大小工作线程池
├── lib/                            # 公共库实现与 Makefile
│   ├── HttpParser.cpp
│   ├── Makefile
│   ├── Message.cpp
│   ├── Receiver.cpp
│   ├── Sender.cpp
│   └── ThreadPool.cpp
├── src/
│   ├── include/Server.hpp          # Reactor Server 与 ScopedFd 声明
│   ├── Makefile
│   └── server/
│       ├── main.cpp                # 入口、参数校验、信号与 poll 控制台循环
│       ├── Makefile
│       └── Server.cpp              # Reactor 事件循环、sendfile 与路由处理
├── test/
│   └── integration_test.py         # 15 项端到端功能/安全/并发集成测试套件
├── Makefile                        # 顶层递归 Makefile（含自动头文件依赖）
├── README.md
└── REPORT.md                       # 问题审计与架构升级详细报告
```

## 构建、测试与运行

### 编译

```bash
make
```

使用 `g++ -O2 -std=c++17 -pthread -Wall -Wextra -Wshadow -MMD -MP` 编译，在根目录生成可执行文件 `server`。清理构建产物：

```bash
make clean
```

### 运行全量集成测试

```bash
make test
```

自动编译并运行 [test/integration_test.py](test/integration_test.py)，覆盖静态文件 `sendfile`、路由与 `405`、`POST` 分包、大小写 Header 与 URL 解码、Keep-Alive、Pipelining、`SIGPIPE` 抗性、300 并发连接、500 请求吞吐、Slowloris `408` 超时，以及 `exit` / `SIGTERM` 优雅停机共 15 项验证。

### 启动服务器

```bash
./server [服务器名称] [监听IP] [端口号] [工作线程数]
# 示例：监听 127.0.0.1:6025，使用 4 个工作线程
./server myserver 127.0.0.1 6025 4
```

可选环境变量：
- `LWS_USERNAME` / `LWS_PASSWORD`：覆盖 `/dopost` 登录鉴权凭据
- `LWS_IDLE_TIMEOUT`：覆盖 Keep-Alive / 慢连接超时秒数（默认 `15`）

在控制台输入 `exit` 回车，或按 `Ctrl+C`（`SIGINT`）/ 发送 `SIGTERM` 均可优雅退出服务器。
