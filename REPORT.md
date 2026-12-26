# LightWebServer 问题审计与架构升级报告

- **项目仓库**：[LightWebServer](https://github.com/youarer1ght/LightWebServer)
- **基线提交**：`4bce05d`（v1.0 每连接一线程一 epoll 版本）
- **升级版本**：v2.0（全量 P0/P1/P2 缺陷修复 + 单 Reactor 多路复用 + 固定线程池 + `sendfile()` 零拷贝 + HTTP/1.1 Keep-Alive/Pipelining）
- **验证环境**：WSL2 Ubuntu 22.04 / `g++ -O2 -std=c++17 -pthread -Wall -Wextra -Wshadow`

---

## 一、原有项目问题全景审计

通过对 v1.0 全量源码逐行审计、`g++ -Wall -Wextra -Wshadow` 静态检查，以及在隔离环境中对运行实例执行 8 组边界实测（`T1`–`T8b`），共定位 **11 类缺陷**（其中 **5 项 P0 级致命缺陷**、**4 项 P1 级重要缺陷**、**2 项 P2 级工程/安全隐患**）。

### 1.1 问题汇总表

| 编号 | 级别 | 所属模块 | 原有缺陷描述 | 实测现象 / 触发后果 | v2.0 修复与升级方案 |
| :--- | :---: | :--- | :--- | :--- | :--- |
| **B1** | **P0** | `Receiver.cpp` / `Server.cpp` | `get_request()` 持 `mutex_` 阻塞在 `epoll_wait`，而 `stop() -> Receiver::close()` 先锁同一 `mutex_` 再改 `running_` | 存在空闲连接时停机 **100% 死锁** | Reactor 采用无锁单线程连接表 + `eventfd` 毫秒级唤醒；`Receiver::close()` 改为先原子置位再 `eventfd` 唤醒 |
| **B2** | **P0** | `Receiver.cpp` | 找到 `\r\n\r\n` 即截断头部；若 POST Body 分包未收齐，下一轮重搜 `\r\n\r\n` 永远失败 | POST 头体分包（间隔 100ms）**永久超时卡死**（T6） | 抽离独立增量状态机 `HttpParser`（`HEADERS` → `BODY`），严格分离头/体阶段 |
| **B3** | **P0** | `Receiver.cpp` | 注册 `EPOLLIN \| EPOLLET` 但每次仅调用一次 `recv()`；`Content-Length` 大小写敏感且用有符号 `int` 无上限 | 小写 `content-length` 报 `400`（T5）；大数据残留内核缓冲；负数/超大值导致卡死或 OOM | `EPOLLET` 强制 `while(recv)` 排空至 `EAGAIN`；头部键名归一化小写；`size_t` 严格校验并限制 16MB（超限返 `413`） |
| **B4** | **P0** | `Server.cpp` / `Receiver.cpp` | 线程创建失败 `catch` 块在 `erase()` 销毁 `ClientInfo` 后仍手动 `delete`/`close`（Double-Free）；正常销毁时 `~ClientInfo` 与 `~Receiver` 两次 `close(sockfd)`（Double-Close） | 异常路径内存破坏崩溃；高并发下误杀刚复用的新连接 fd | 引入移动语义 RAII `ScopedFd` 确保 fd 唯一所有权；`Receiver` 不再关闭外部 `sockfd` |
| **B5** | **P0** | `Server.cpp` / `Sender.cpp` | `wait_for_client()` 持 `info_lock` 时 `join()` 旧线程（AB-BA 死锁）；无 `SIGPIPE` 屏蔽；非阻塞 `send()` 遇 `EAGAIN` 空转 | 客户端中途断连 `SIGPIPE` 直接杀进程；大文件慢客户端单核 **100% CPU 忙等** | 取消每连接线程模型彻底消除锁嵌套；进程级 `SIG_IGN(SIGPIPE)` + `MSG_NOSIGNAL`；Reactor 通过 `EPOLLOUT` 异步驱动写，`Sender` 通过 `poll(POLLOUT)` 等待 |
| **B6** | **P1** | `main.cpp` | `std::cin.rdbuf()->in_avail() > 0` 在 Linux `libstdc++` 下对标准输入常返回 0；无 `SIGINT`/`SIGTERM` 处理 | 控制台/管道输入 `exit` **完全失效挂死**（T8/T8b） | 改用 `poll(STDIN_FILENO, POLLIN, 100)` 检测输入，并注册 `SIGINT`/`SIGTERM` 信号优雅停机（3ms 退出） |
| **B7** | **P1** | `main.cpp` / `Server.cpp` | 路由表写 `/post`，但 `Server.cpp` 硬编码 `/dopost` 与 `/info/server` | `GET /post` 尝试打开空路径报 **500**（T3） | 统一完全由 `route_`（含 `is_post`）驱动分发，路由表修正为 `/dopost`，方法不匹配返回标准 `405` + `Allow` 头 |
| **B8** | **P1** | `Server.cpp` / `Message.cpp` | 每连接只处理 1 个请求即断开且不返回 `Connection: close`；未剥离 `?query`；表单未做 URL 解码；不支持 `HEAD` | Keep-Alive 第 2 个请求直接断连（T7）；带参 URL 404；含 `%XX`/`+` 表单解析错误 | 完整支持 HTTP/1.1 Keep-Alive 与 Pipelining、`HEAD`、`?query` 剥离、`url_decode`、标准 `Connection`/`Keep-Alive` 头 |
| **B9** | **P1** | `Server.hpp` / `Server.cpp` | 每连接新建 1 个线程 + 1 个 `epoll_fd`；`uint8_t client_id` 限制最大 255 连接；`inet_ntoa` 线程不安全；工作线程无 `try/catch` | 超过 255 并发即拒绝连接；多线程日志存在数据竞争；单请求异常可拖垮整个进程 | 升级为**单 Reactor + 固定线程池**；连接容量突破 255（实测 300 并发全通）；全面改用 `inet_ntop`；线程池内置异常兜底 |
| **B10** | **P2** | `Makefile` / `defs.hpp` / `README.md` | `Makefile` 缺少 `-pthread -Wall -Wextra -MMD -MP`；手写 `typedef unsigned char uint8_t`；`README` 误称使用 CMake 与 `def.hpp` | 改头文件不触发重编；编译隐藏 3 处警告；文档与实现不符 | 升级 `Makefile`（`-O2 -pthread -Wall -Wextra -Wshadow -MMD -MP` + `make test`）；改用 `<cstdint>`；同步更新 `README.md` |
| **B11** | **P2** | `defs.hpp` / `assets/txt/test.txt` | 公开仓库硬编码了个人真实姓名、学号与登录密码 | 公开仓库存在个人信息暴露风险 | 已将默认用户名/密码与 `test.txt` 脱敏为通用占位符（`admin` / `changeme`），并支持通过 `LWS_USERNAME` / `LWS_PASSWORD` 环境变量覆盖 |

### 1.2 关键缺陷根因剖析

1. **停机死锁链路（B1 + B6）**：
   - 原 `Receiver::get_request()` 在函数入口持有 `mutex_` 后，一直抱着锁在 `while (!request_complete && running_)` 中执行 `epoll_wait(..., 200)`；
   - 原 `Server::stop()` 遍历连接调用 `Receiver::close()`，而 `Receiver::close()` 第一行就尝试 `std::unique_lock<std::mutex> lock(mutex_)`，之后才将 `running_` 设为 `false`，构成经典循环等待死锁；
   - 叠加 `main.cpp` 使用 `std::cin.rdbuf()->in_avail()` 在 Linux 终端/管道下无法检测可读字节，导致即便没有空闲连接也无法通过 `exit` 退出。
2. **POST 分包丢失请求头（B2）**：
   - 原 `Receiver.cpp` 一旦在 `remaining_` 中匹配到 `\r\n\r\n`，立即截断并丢弃请求头；若紧接着发现 `remaining_.length() < content_length`（Body 尚未收齐），仅执行 `break` 返回外层继续 `recv()`。当下一包 Body 到达时，解析循环又重新从 `remaining_.find("\r\n\r\n")` 开始，由于头部早已被删，永远无法匹配成功。
3. **资源生命周期混乱（B4）**：
   - 原 `wait_for_client()` 先把裸指针 `receiver`/`sender` 移交 `ClientInfo` 的 `unique_ptr` 并存入 `clientinfo_list_`，若后续创建线程抛出异常，在 `catch` 中先 `clientinfo_list_->erase()` 析构了 `ClientInfo`（释放内存并关闭 socket），紧接着又手动 `delete receiver; delete sender; ::close(client_sockfd);`，触发 Double-Free 与 Double-Close。

---

## 二、架构升级详解（v1.0 → v2.0）

### 2.1 并发模型对比

```mermaid
flowchart LR
    subgraph V1["v1.0 Thread-per-Conn"]
        A1["Accept Loop"] --> C1["Thr1 + epoll1"]
        A1 --> C2["Thr2 + epoll2"]
        A1 --> CN["Max 255 Conns"]
    end

    subgraph V2["v2.0 Reactor + Pool"]
        R["Main Epoll"] --> P["HttpParser"]
        P --> Q["Task Queue"]
        Q --> W["Worker Pool"]
        W --> E["eventfd Wake"]
        E --> R
        R --> S["sendfile Out"]
    end
```

| 维度 | v1.0（原实现） | v2.0（升级后） | 核心收益 |
| :--- | :--- | :--- | :--- |
| **I/O 多路复用** | 每连接 1 个 `epoll_fd` + 1 个 `std::thread`（伪复用） | 全局 1 个 `epoll_fd` 同时监听 `listen_fd`、`wakeup_fd` 与全部客户端 fd | 消除每连接内核 `epoll` 实例与 MB 级线程栈开销 |
| **并发连接上限** | `uint8_t client_id` 硬上限 255 | 无 `uint8_t` 限制，默认 `MAX_CLIENT_NUM = 1024`（可扩展） | 突破 255 并发瓶颈（实测 300 并发连接 0.135s 全部完成） |
| **锁竞争与安全** | 双重 `Map` 互斥锁 + 持锁 `join()`（AB-BA 风险） | `connections_` 仅由 Reactor 单线程独占访问，配合 `uint64_t conn_id` 防 fd 复用 ABA | **零连接表锁竞争**、彻底杜绝 AB-BA 死锁与 Double-Close |
| **任务调度** | 每次连接动态创建/销毁线程，短连接线程滞留回收 | 固定大小 `ThreadPool`（默认 CPU 核数，范围 2–16），统一异常捕获 | 稳定 CPU/内存占用，单请求异常不影响进程存活 |
| **静态文件传输** | `std::ifstream` 读入 `std::stringstream` → `std::string` → `std::vector` 多次拷贝 | `open()` + `fstat()` + Linux **`sendfile()` 零拷贝** + `EPOLLOUT` 异步续传 | 避免大文件用户态内存拷贝与高并发 OOM |
| **HTTP 协议能力** | 仅单次 `GET`/`POST`，分包失效、无 Keep-Alive | 增量状态机 `HttpParser`，完整支持 Keep-Alive、Pipelining、`HEAD`、`?query`、URL 解码与 `400/405/408/413/414/431/505` | 协议合规，抗 TCP 拆包/粘包与 Slowloris 慢攻击 |
| **停机机制** | `in_avail()` 失灵 + `Receiver::close()` 死锁 | `poll(STDIN_FILENO)` + `SIGINT`/`SIGTERM` + `eventfd` 立即唤醒 | 存在活跃空闲连接时仍可在 **~3ms** 内无死锁优雅退出 |

### 2.2 新增与重构模块清单

| 文件 | 变更类型 | 核心职责 |
| :--- | :---: | :--- |
| [include/defs.hpp](include/defs.hpp) | 重构 | 改用 `<cstdint>`；新增请求头/体/URI 上限、`MAX_CLIENT_NUM=1024`、`IDLE_TIMEOUT_SEC=15` 等安全常量 |
| [include/HttpParser.hpp](include/HttpParser.hpp) / [lib/HttpParser.cpp](lib/HttpParser.cpp) | **新增** | 增量式 HTTP/1.1 请求解析状态机（`HEADERS`/`BODY` 分离、大小写不敏感头、严格无符号 `Content-Length`、Keep-Alive/Pipelining 余量保留） |
| [include/ThreadPool.hpp](include/ThreadPool.hpp) / [lib/ThreadPool.cpp](lib/ThreadPool.cpp) | **新增** | 固定大小工作线程池，支持任务队列、异常兜底与幂等优雅关闭 |
| [include/Message.hpp](include/Message.hpp) / [lib/Message.cpp](lib/Message.cpp) | 升级 | 扩充 `HEAD` 与标准状态码（`405/408/413/414/431/505`）；新增 `should_keep_alive()`、`serialize_headers()`、`url_decode()`、`split_url_query()`、大小写不敏感 `get_header()` |
| [include/Queue.hpp](include/Queue.hpp) | 升级 | 增加移动语义 `push(T&&)` 与原子 `try_pop(T&)`，消除 `empty()`+`pop()` 的 TOCTOU 竞态 |
| [include/Receiver.hpp](include/Receiver.hpp) / [lib/Receiver.cpp](lib/Receiver.cpp) | 修复 | 独立库组件保留并彻底修复：委托 `HttpParser`、`EPOLLET` 排空循环、`eventfd` 无锁唤醒、超时控制、不再重复关闭 `sockfd` |
| [include/Sender.hpp](include/Sender.hpp) / [lib/Sender.cpp](lib/Sender.cpp) | 修复 | `send()` 增加 `MSG_NOSIGNAL` 防 `SIGPIPE`，遇 `EAGAIN` 使用 `poll(POLLOUT)` 等待而非忙等 |
| [src/include/Server.hpp](src/include/Server.hpp) / [src/server/Server.cpp](src/server/Server.cpp) | **架构重构** | 引入 `ScopedFd` RAII 封装、单 Reactor 事件循环（`accept4` + `EPOLLET` + `EPOLLOUT` + `eventfd`）、`sendfile()` 零拷贝、线程池异步回传、定时空闲/Slowloris 超时清扫、`LWS_*` 环境变量配置 |
| [src/server/main.cpp](src/server/main.cpp) | 重构 | `SIGPIPE` 忽略、`SIGINT`/`SIGTERM` 优雅停机、`poll(STDIN_FILENO)` 控制台退出、`inet_pton`/`inet_ntop` 线程安全地址校验、修正 `/dopost` 路由表 |
| [Makefile](Makefile) / 子目录 `Makefile` | 升级 | 启用 `-O2 -std=c++17 -pthread -Wall -Wextra -Wshadow -MMD -MP` 自动头文件依赖、修正增量链接目标、新增 `make test` |
| [test/integration_test.py](test/integration_test.py) | **新增** | 15 项全自动端到端回归与并发压测套件 |
| [.github/workflows/ci.yml](.github/workflows/ci.yml) | **新增** | GitHub Actions 自动编译与 `make test` 回归流水线 |

---

## 三、升级前后实测对比结果

### 3.1 编译静态检查

- **v1.0**：`Makefile` 未开启 `-Wall -Wextra`，手动开启后报 3 处警告（有符号/无符号比较、结构体初始化不全），且缺少 `-pthread` 与 `.d` 头文件依赖。
- **v2.0**：执行 `make clean && make`（开启 `-O2 -std=c++17 -pthread -Wall -Wextra -Wshadow -MMD -MP`）**0 错误、0 警告**；二次 `make` 严格触发增量零重编（`Nothing to be done for 'all'`）。

### 3.2 端到端功能、异常与并发实测对比（`make test`）

| 编号 | 测试场景 | v1.0 实测结果 | v2.0 实测结果 | 状态 |
| :--- | :--- | :--- | :--- | :---: |
| **T1** | `GET /`（HTML 静态文件） | `200 OK`（用户态多次拷贝） | `200 OK`，`1068/1068 B` 字节一致（`sendfile` 零拷贝） | PASS |
| **T2** | `GET /assets/logo.jpg`（二进制图片） | `200 OK`（用户态多次拷贝） | `200 OK`，`45877/45877 B` 字节一致（`sendfile` 零拷贝） | PASS |
| **T3** | 路由一致性（`GET /post`、`GET /dopost`） | `GET /post` 返回 **500** | `/post` 返回 `404 Not Found`；`GET /dopost` 返回 `405` + `Allow: POST` | PASS |
| **T4** | `POST /dopost` 登录鉴权（正确/错误/缺参） | 单包正常 | 正确 `200 OK`、错密 `403 Forbidden`、缺参 `400 Bad Request` | PASS |
| **T5** | 小写 `content-length` + URL 编码表单 | **`400 Bad Request`** | `200 OK`（大小写不敏感 + `%XX` 正确解码） | PASS |
| **T6** | `POST /dopost` TCP 3 次分包（间隔 100ms/50ms） | **`TIMEOUT` 永久卡死** | `200 OK`（`Login Success`） | PASS |
| **T7** | HTTP/1.1 Keep-Alive 单连接 5 次复用 + `HEAD` + `?query` | 第 2 次即断连（`r2_len=0`） | 5/5 全部 `200 OK`，`HEAD` 正确返回 `Content-Length: 45877` 且无体 | PASS |
| **T8** | HTTP/1.1 Pipelining（单包连续发送 2 条请求） | 不支持 | 两条请求按序全部返回 `200 OK` | PASS |
| **T9** | 协议与安全边界（负/超大 CL、`PUT`、非法行） | 卡死/OOM/误记日志 | 负 CL `400`、超大 CL `413`、`PUT /` 与 `POST /index.html` 均 `405` | PASS |
| **T10** | `SIGPIPE` 抗性（20 次传输中强行 `TCP RST`） | 进程被 `SIGPIPE` 杀死 | 进程健在，后续 `GET /` 正常 `200 OK` | PASS |
| **T11** | **300 并发同时建连请求**（突破 `uint8_t` 255 上限） | 第 256 个连接直接失败 | **300/300 全部成功，耗时 0.135s** | PASS |
| **T12** | Keep-Alive 吞吐突刺（10 连接 × 50 请求 = 500 reqs） | 不支持 Keep-Alive | **500/500 成功，耗时 0.097s（约 5,164 req/s）** | PASS |
| **T13** | 挂接 5 个空闲客户端时 stdin 输入 `exit` | **死锁挂死** | `exit_code=0`，**停机耗时 0.003s** | PASS |
| **T14** | Slowloris 慢头攻击与空闲连接超时清理 | 永久占用线程与槽位 | 慢头收到 `408 Request Timeout`；空闲连接超时自动关闭 EOF | PASS |
| **T15** | 挂接 5 个空闲客户端时发送 `SIGTERM` | 未注册信号处理器 | `exit_code=0`，**停机耗时 0.003s** | PASS |

---

## 四、使用与安全建议

1. **自定义凭据与超时**：
   ```bash
   LWS_USERNAME=demo LWS_PASSWORD=secret LWS_IDLE_TIMEOUT=30 ./server myserver 127.0.0.1 6025 4
   ```
   [include/defs.hpp](include/defs.hpp) 中的默认凭据及 [assets/txt/test.txt](assets/txt/test.txt) 均已脱敏为通用占位符。
2. **本地一键构建与回归测试**：
   ```bash
   make clean && make && make test
   ```
