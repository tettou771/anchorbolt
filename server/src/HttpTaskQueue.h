#pragma once

#include "ServeInternal.h"
#include <impl/httplib.h>
#include <type_traits>

namespace serveimpl {

// Older httplib takes (fixed workers, queued), without pool growth.
template<class Pool = httplib::ThreadPool>
unique_ptr<httplib::TaskQueue> makeHttpPool(size_t threads, size_t workers) {
    if constexpr (is_constructible_v<Pool, size_t, size_t, size_t, time_t>)
        return make_unique<Pool>(threads, workers, 0);
    else
        return make_unique<Pool>(workers, 0);
}

// Only admitted jobs reach the pool; the waiting queue stays bounded here.
class HttpTaskQueue : public httplib::TaskQueue {
public:
    HttpTaskQueue(int threads, size_t queued, int held)
        : HttpTaskQueue(workerCount(threads), held,
                        queued ? queued : kQueuedPerWorker * baseWorkerCount(threads),
                        makeHttpPool(threads, workerCount(threads) + held),
                        [] { g_agents.stopHolding(); }) {}

    HttpTaskQueue(size_t base, size_t held, size_t queued, unique_ptr<httplib::TaskQueue> pool,
                  function<void()> stopHolding)
        : baseWorkers_(base), maxHeld_(held), maxQueued_(queued),
          pool_(std::move(pool)), stopHolding_(std::move(stopHolding)) {}

    bool enqueue(function<void()> job) override {
        lock_guard<mutex> lock(mutex_);
        if (stopping_) return false;
        if (room()) start(std::move(job));
        else {
            if (waiting_.size() >= maxQueued_) {
                ++refused_;
                warn();
                return false;
            }
            waiting_.push_back(std::move(job));
        }
        return true;
    }
    void shutdown() override {
        stopHolding_();
        {
            lock_guard<mutex> lock(mutex_);
            stopping_ = true;
            while (!waiting_.empty()) startNext();
        }
        pool_->shutdown();
    }
    void on_idle() override {
        pool_->on_idle();
        lock_guard<mutex> lock(mutex_);
        if (!stopping_) warn();
    }
    // The running job holds a poll now: it does not count against the base
    // workers any more, until it ends with its connection; onEnd is called
    // then. False (and onEnd not kept) outside a job or when it has one already.
    static bool takeCredit(function<void()> onEnd) {
        if (!current_ || current_->credit) return false;
        auto& q = current_->queue;
        lock_guard<mutex> lock(q.mutex_);
        current_->credit = true;
        ++q.credits_;
        q.drain();
        current_->onEnd = std::move(onEnd);
        return true;
    }

protected:
    size_t baseWorkers_, maxHeld_, running_ = 0, credits_ = 0;

private:
    struct Job {
        HttpTaskQueue& queue;
        bool credit = false;
        function<void()> onEnd;
        explicit Job(HttpTaskQueue& q) : queue(q) { current_ = this; }
        ~Job() {
            current_ = nullptr;
            {
                lock_guard<mutex> lock(queue.mutex_);
                if (credit) --queue.credits_;
                --queue.running_;
                queue.drain();
            }
            if (onEnd) onEnd();   // after the credit: never more credits than slots
        }
    };
    inline static thread_local Job* current_ = nullptr;

    static size_t workerCount(int threads) {
        return is_constructible_v<httplib::ThreadPool, size_t, size_t, size_t, time_t>
            ? baseWorkerCount(threads) : (size_t)threads + kMaxLiveStreams;
    }
    bool room() const { return running_ < baseWorkers_ + min(credits_, maxHeld_); }
    void start(function<void()> fn) {
        ++running_;
        pool_->enqueue([this, fn = std::move(fn)] {
            Job job(*this);
            fn();
        });
    }
    void startNext() {
        auto job = std::move(waiting_.front());
        waiting_.pop_front();
        start(std::move(job));
    }
    void drain() {
        while (!stopping_ && !waiting_.empty() && room()) startNext();
    }
    void warn() {
        auto now = chrono::steady_clock::now();
        if (!refused_ || now - lastWarning_ < chrono::minutes(1)) return;
        logWarning("anchorbolt") << "HTTP worker queue full: closed " << refused_
            << " connection(s) without an answer in the last minute (" << baseWorkers_
            << " base workers, up to " << maxHeld_ << " held polls, " << maxQueued_
            << " queued; see --threads)";
        refused_ = 0;
        lastWarning_ = now;
    }
    size_t maxQueued_;
    unique_ptr<httplib::TaskQueue> pool_;
    function<void()> stopHolding_;
    mutex mutex_;
    deque<function<void()>> waiting_;
    bool stopping_ = false;
    size_t refused_ = 0;
    chrono::steady_clock::time_point lastWarning_ = chrono::steady_clock::now() - chrono::minutes(1);
};

} // namespace serveimpl
