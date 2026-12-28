#pragma once
// ThreadPool — lightweight, reusable worker pool.
//
// Usage:
//     nxui::ThreadPool pool(2);                       // 2 workers
//     auto fut = pool.submit([]{ heavyWork(); });     // returns std::future<void>
//     // ... poll with fut.wait_for(0s) or block with fut.get() ...
//
// The pool shuts down cleanly in its destructor (waits for in-flight tasks).
#include <atomic>
#include <functional>
#include <future>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <vector>
#include <cstddef>
#include <stdexcept>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace nxui {

class ThreadPool {
public:
    /// Create a pool with `numWorkers` threads (pinned to Switch worker Cores 1-2).
    explicit ThreadPool(std::size_t numWorkers = 2) {
        m_workers.reserve(numWorkers);
        for (std::size_t i = 0; i < numWorkers; ++i) {
            m_workers.emplace_back([this]() { workerLoop(); });
        }
    }

    ~ThreadPool() {
        shutdown();
    }

    // Stops accepting work, optionally drains already accepted tasks, then joins every
    // worker. Safe to call concurrently or more than once. Owners should call this before
    // destroying any object captured by a task.
    void shutdown(bool drainQueue = true) {
        std::vector<std::thread> toJoin;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stop = true;
            if (!drainQueue) {
                m_dropQueued = true;
                while (!m_queue.empty()) m_queue.pop();
            }
            toJoin.swap(m_workers);
        }
        m_cv.notify_all();
        for (auto& w : toJoin)
            if (w.joinable()) w.join();
    }

    bool acceptingTasks() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return !m_stop;
    }

    // Non-copyable, non-movable.
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    /// Submit a task. Returns a future that resolves when the task completes.
    std::future<void> submit(std::function<void()> task) {
        auto promise = std::make_shared<std::promise<void>>();
        auto future  = promise->get_future();

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (m_stop) {
                promise->set_exception(std::make_exception_ptr(
                    std::runtime_error("ThreadPool is shutting down")));
                return future;
            }
            m_queue.push([t = std::move(task), p = std::move(promise)]() {
                try {
                    t();
                    p->set_value();
                } catch (...) {
                    p->set_exception(std::current_exception());
                }
            });
        }
        m_cv.notify_one();
        return future;
    }

private:
    void workerLoop() {
#ifdef __SWITCH__
        static std::atomic<int> s_coreIdx{0};
        const int core = 1 + (s_coreIdx.fetch_add(1, std::memory_order_relaxed) & 1);
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, (1u << 1) | (1u << 2));
#endif
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(m_mutex);
                m_cv.wait(lk, [this]() { return m_stop || !m_queue.empty(); });
                if (m_stop && (m_dropQueued || m_queue.empty())) return;
                task = std::move(m_queue.front());
                m_queue.pop();
            }
            task();
        }
    }

    std::vector<std::thread>            m_workers;
    std::queue<std::function<void()>>   m_queue;
    mutable std::mutex                  m_mutex;
    std::condition_variable             m_cv;
    bool                                m_stop = false;
    bool                                m_dropQueued = false;
};

} // namespace nxui
