#ifndef __THREAD_POOL_HPP__
#define __THREAD_POOL_HPP__

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

/**
 * 固定大小工作线程池
 *
 * 与主线程 epoll Reactor 配合：
 * - Reactor 负责全部非阻塞网络 I/O（accept / read / write / sendfile）；
 * - ThreadPool 负责请求路由、表单解析、鉴权、文件元数据与打开等业务逻辑。
 */
class ThreadPool {
private:
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> tasks_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_;

    void worker_loop();

public:
    explicit ThreadPool(size_t num_threads = 0);
    ~ThreadPool();

    ThreadPool(const ThreadPool &) = delete;
    ThreadPool &operator=(const ThreadPool &) = delete;

    bool enqueue(std::function<void()> task);
    void shutdown();
    size_t size() const;
};

#endif
