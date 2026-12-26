#include "ThreadPool.hpp"
#include <algorithm>
#include <iostream>

ThreadPool::ThreadPool(size_t num_threads) : stopping_(false) {
    if (num_threads == 0) {
        unsigned int hw = std::thread::hardware_concurrency();
        num_threads = std::clamp<size_t>(hw == 0 ? 4 : hw, 2, 16);
    }

    workers_.reserve(num_threads);
    for (size_t i = 0; i < num_threads; ++i) {
        workers_.emplace_back(&ThreadPool::worker_loop, this);
    }
}

ThreadPool::~ThreadPool() {
    shutdown();
}

void ThreadPool::worker_loop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() {
                return stopping_ || !tasks_.empty();
            });

            if (stopping_ && tasks_.empty()) {
                return;
            }

            task = std::move(tasks_.front());
            tasks_.pop();
        }

        // 兜底捕获异常，避免工作线程未捕获异常触发 std::terminate() 拖垮进程
        try {
            task();
        } catch (const std::exception &e) {
            std::cerr << "[ERR] ThreadPool worker caught exception: " << e.what() << std::endl;
        } catch (...) {
            std::cerr << "[ERR] ThreadPool worker caught unknown exception" << std::endl;
        }
    }
}

bool ThreadPool::enqueue(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return false;
        }
        tasks_.push(std::move(task));
    }
    cv_.notify_one();
    return true;
}

void ThreadPool::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return;
        }
        stopping_ = true;
    }
    cv_.notify_all();

    for (std::thread &worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();
}

size_t ThreadPool::size() const {
    return workers_.size();
}
