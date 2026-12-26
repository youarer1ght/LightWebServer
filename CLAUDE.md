# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with this repository.

## Build, Test & Run

```bash
make                              # build server with -O2 -std=c++17 -pthread -Wall -Wextra -Wshadow -MMD -MP
make test                         # build and run test/integration_test.py (15 end-to-end tests)
make clean                        # remove *.o, *.d, and server binary
./server [name] [addr] [port] [workers]  # run (default: hostname, 0.0.0.0, 6025, auto workers)
```

Optional runtime environment variables: `LWS_USERNAME`, `LWS_PASSWORD`, `LWS_IDLE_TIMEOUT` (default `15`s).
Stop gracefully by typing `exit` on stdin or sending `SIGINT`/`SIGTERM`.

## Architecture (v2.0 Reactor + ThreadPool)

Linux-only HTTP/1.1 server built around a **single-threaded `epoll` (`EPOLLET`) Reactor** paired with a **fixed-size `ThreadPool`** and **zero-copy `sendfile()`** static file serving.

### Component layers

1. **`include/defs.hpp`** — Buffer sizes, protocol limits (`MAX_HEADER_SIZE`, `MAX_BODY_SIZE`, `MAX_URI_LENGTH`), `MAX_CLIENT_NUM` (1024), `IDLE_TIMEOUT_SEC`, and default credentials.
2. **`lib/`** — Reusable library components:
   - `Message` (`Request` / `Response`) — HTTP/1.1 models with case-insensitive header lookup, `should_keep_alive()`, `serialize_headers()`, `url_decode()`, and `split_url_query()`.
   - `HttpParser` — Incremental `HEADERS`/`BODY` state machine supporting arbitrary TCP fragmentation, strict unsigned `Content-Length`, Keep-Alive, and Pipelining.
   - `ThreadPool` — Fixed-size worker pool with exception safety and idempotent shutdown.
   - `Receiver` / `Sender` — Standalone single-socket I/O wrappers (using `HttpParser`, `eventfd` lock-free wakeup, `MSG_NOSIGNAL`, and `poll(POLLOUT)`).
3. **`src/server/`** — Server binary:
   - `Server` — Owns `ScopedFd`s (`listen_fd_`, `epoll_fd_`, `wakeup_fd_`), Reactor-only `connections_` map (zero lock contention, monotonic `conn_id` ABA protection), `ThreadPool`, `completed_queue_`, `sendfile()` async writes, and idle/Slowloris timeout sweeper.
   - `main.cpp` — Route table (`/`, `/index.html`, `/index_noimg.html`, `/info/server`, `/assets/logo.jpg`, `/dopost`), `SIGPIPE` ignore, `SIGINT`/`SIGTERM` handling, and `poll(STDIN_FILENO)` command loop.
