#include "net/async.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "net/http.h"

#include <nxui/core/ThreadPool.hpp>

#include "core/BackgroundThread.hpp"

namespace Async {
namespace {

struct WorkerEntry {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
};

struct WorkerPool : std::enable_shared_from_this<WorkerPool> {
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable doneCv;
    std::deque<std::function<void()>> jobs;
    std::vector<WorkerEntry> workers;
    int live = 0;       // protected by mu
    bool stop = false;  // protected by mu

    void Start(int n) {
        std::lock_guard<std::mutex> lk(mu);
        stop = false;
        live += n;
        auto self = shared_from_this();
        for (int i = 0; i < n; i++) {
            auto doneFlag = std::make_shared<std::atomic<bool>>(false);
            std::thread th([self, doneFlag] {
                nxui::moveToWorkerCores(); // HomeNX: keep core 0 for the menu's frames
                while (true) {
                    std::function<void()> job;
                    {
                        std::unique_lock<std::mutex> lk(self->mu);
                        self->cv.wait(lk, [&] { return self->stop || !self->jobs.empty(); });
                        if (self->stop) break;
                        job = std::move(self->jobs.front());
                        self->jobs.pop_front();
                    }
                    try {
                        job();
                    } catch (...) {}
                }
                Http::ThreadCleanup();
                doneFlag->store(true, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lk(self->mu);
                    --self->live;
                }
                self->doneCv.notify_all();
            });
            workers.push_back(WorkerEntry{std::move(th), std::move(doneFlag)});
        }
    }

    void RequestStop() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
            jobs.clear();
        }
        cv.notify_all();
    }

    bool StopFor(int timeoutMs) {
        RequestStop();
        {
            std::unique_lock<std::mutex> lk(mu);
            if (timeoutMs > 0) {
                doneCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] { return live <= 0; });
            }
        }
        bool allDone = true;
        for (auto& w : workers) {
            if (!w.thread.joinable()) continue;
            if (w.done->load(std::memory_order_acquire)) {
                w.thread.join();
            } else {
                abandonThread(w.thread); // only abandon threads still blocked (libnx can't detach)
                allDone = false;
            }
        }
        workers.clear();
        return allDone;
    }

    void Stop() {
        RequestStop();
        for (auto& w : workers) {
            if (w.thread.joinable()) w.thread.join();
        }
        workers.clear();
    }
};

// Never destroyed: a worker let go by StopFor() may still use them at exit.
std::mutex& g_poolMu = *new std::mutex;
std::shared_ptr<WorkerPool>& g_api = *new std::shared_ptr<WorkerPool>;
std::mutex& g_mainMu = *new std::mutex;
std::vector<std::function<void()>>& g_main = *new std::vector<std::function<void()>>;

std::shared_ptr<WorkerPool> CurrentPool() {
    std::lock_guard<std::mutex> lk(g_poolMu);
    return g_api;
}

}  // namespace

void Start() {
    std::shared_ptr<WorkerPool> oldPool;
    auto fresh = std::make_shared<WorkerPool>();
    fresh->Start(2);
    {
        std::lock_guard<std::mutex> lk(g_poolMu);
        oldPool = std::move(g_api);
        g_api = std::move(fresh);
    }
    if (oldPool) oldPool->StopFor(0);
}

void Stop() {
    std::shared_ptr<WorkerPool> pool;
    {
        std::lock_guard<std::mutex> lk(g_poolMu);
        pool = std::move(g_api);
    }
    if (pool) pool->Stop();
    std::lock_guard<std::mutex> lk(g_mainMu);
    g_main.clear();
}

bool StopFor(int timeoutMs) {
    std::shared_ptr<WorkerPool> pool;
    {
        std::lock_guard<std::mutex> lk(g_poolMu);
        pool = std::move(g_api);
    }
    const bool api = pool ? pool->StopFor(timeoutMs) : true;
    std::lock_guard<std::mutex> lk(g_mainMu);
    g_main.clear();
    return api;
}

void RequestStop() {
    if (auto pool = CurrentPool()) pool->RequestStop();
}

void Run(Pool, std::function<void()> work) {
    auto pool = CurrentPool();
    if (!pool) return;
    {
        std::lock_guard<std::mutex> lk(pool->mu);
        if (pool->stop) return;
        pool->jobs.push_back(std::move(work));
    }
    pool->cv.notify_one();
}

void Post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_mainMu);
    g_main.push_back(std::move(fn));
}

int Pump() {
    std::vector<std::function<void()>> todo;
    {
        std::lock_guard<std::mutex> lk(g_mainMu);
        todo.swap(g_main);
    }
    for (auto& fn : todo) fn();
    return (int)todo.size();
}

void ClearPending(Pool) {
    if (auto pool = CurrentPool()) {
        std::lock_guard<std::mutex> lk(pool->mu);
        pool->jobs.clear();
    }
}

int PendingCount(Pool) {
    if (auto pool = CurrentPool()) {
        std::lock_guard<std::mutex> lk(pool->mu);
        return (int)pool->jobs.size();
    }
    return 0;
}

}  // namespace Async
