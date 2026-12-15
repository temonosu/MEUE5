#include "core/parallel.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace vfx {
namespace {

thread_local bool tlsInsideWorker = false;
std::atomic<int> gThreadLimit{0};

class Pool {
public:
    Pool() {
        unsigned hc = std::thread::hardware_concurrency();
        int n = (int)std::max(1u, hc ? hc - 1 : 1u); // caller thread participates too
        for (int i = 0; i < n; ++i)
            workers_.emplace_back([this] {
                tlsInsideWorker = true;
                for (;;) {
                    std::function<void()> job;
                    {
                        std::unique_lock<std::mutex> lk(m_);
                        cv_.wait(lk, [this] { return stop_ || !jobs_.empty(); });
                        if (stop_ && jobs_.empty()) return;
                        job = std::move(jobs_.front());
                        jobs_.pop();
                    }
                    job();
                }
            });
    }
    ~Pool() {
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) t.join();
    }
    void submit(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lk(m_);
            jobs_.push(std::move(job));
        }
        cv_.notify_one();
    }
    int size() const { return (int)workers_.size(); }

private:
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> jobs_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
};

Pool& pool() {
    static Pool p;
    return p;
}

} // namespace

int parallelThreadCount() {
    int limit = gThreadLimit.load();
    int n = pool().size() + 1;
    return limit > 0 ? std::min(limit, n) : n;
}

void setParallelThreadLimit(int n) { gThreadLimit.store(n); }

void parallelFor(int64_t begin, int64_t end, int64_t grain, const std::function<void(int64_t, int64_t)>& fn) {
    if (end <= begin) return;
    grain = std::max<int64_t>(grain, 1);
    const int64_t total = end - begin;
    const int threads = parallelThreadCount();
    if (tlsInsideWorker || threads <= 1 || total <= grain) {
        fn(begin, end);
        return;
    }
    // Chunk size: aim for ~4 chunks per thread for load balancing, but not below the grain.
    int64_t chunk = std::max<int64_t>(grain, (total + threads * 4 - 1) / (threads * 4));
    struct Shared {
        std::atomic<int64_t> next;
        std::atomic<int> pending{0};
        std::mutex m;
        std::condition_variable cv;
        std::exception_ptr error;
    };
    auto sh = std::make_shared<Shared>();
    sh->next.store(begin);
    auto run = [sh, end, chunk, &fn] {
        for (;;) {
            int64_t b = sh->next.fetch_add(chunk);
            if (b >= end) break;
            int64_t e = std::min(end, b + chunk);
            try {
                fn(b, e);
            } catch (...) {
                std::lock_guard<std::mutex> lk(sh->m);
                if (!sh->error) sh->error = std::current_exception();
                sh->next.store(end);
            }
        }
    };
    int helpers = (int)std::min<int64_t>(threads - 1, (total + chunk - 1) / chunk - 1);
    helpers = std::max(helpers, 0);
    sh->pending.store(helpers);
    for (int i = 0; i < helpers; ++i)
        pool().submit([sh, run] {
            run();
            {
                std::lock_guard<std::mutex> lk(sh->m);
                sh->pending.fetch_sub(1);
            }
            sh->cv.notify_all();
        });
    bool wasInside = tlsInsideWorker;
    tlsInsideWorker = true; // nested parallelFor inside fn runs inline
    run();
    tlsInsideWorker = wasInside;
    {
        std::unique_lock<std::mutex> lk(sh->m);
        sh->cv.wait(lk, [&] { return sh->pending.load() == 0; });
    }
    if (sh->error) std::rethrow_exception(sh->error);
}

} // namespace vfx
