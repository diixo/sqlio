#include "scheduler/thread_pool.h"

#include "core/check.h"
#include "core/limits.h"

#include <algorithm>
#include <utility>

namespace sqlite_mt {
namespace {

constexpr Status kQueueFull(StatusCode::kLimitExceeded, "worker pool queue is full");

std::size_t worker_count(std::size_t requested) {
  if (requested == 0) {
    return std::min<std::size_t>(std::max(1u, std::thread::hardware_concurrency()),
                                 Limits::kMaxWorkerThreadsCeiling);
  }
  SQLITE_MT_CHECK(requested <= Limits::kMaxWorkerThreadsCeiling, "too many worker threads");
  return requested;
}

}  // namespace

ThreadPool::ThreadPool(std::size_t threads, std::size_t max_queued) : max_queued_(max_queued) {
  const std::size_t count = worker_count(threads);
  workers_.reserve(count);
  try {
    for (std::size_t i = 0; i < count; ++i) workers_.emplace_back([this] { worker_loop(); });
  } catch (...) {  // could not start a thread: stop the ones that did
    {
      std::lock_guard<std::mutex> guard(mutex_);
      stopping_ = true;
    }
    work_available_.notify_all();
    for (std::thread& worker : workers_) worker.join();
    throw;
  }
}

ThreadPool::~ThreadPool() {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    stopping_ = true;
  }
  work_available_.notify_all();
  for (std::thread& worker : workers_) worker.join();
}

Result<TaskHandle> ThreadPool::submit(std::function<void()> work) {
  auto task = std::make_shared<scheduler_detail::TaskState>(this, std::move(work));
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (max_queued_ != 0 && queue_.size() >= max_queued_) return kQueueFull;
    queue_.push_back(task);
  }
  work_available_.notify_one();
  return TaskHandle(std::move(task));
}

// Runs `task` (taken off the queue, phase kRunning) without the lock and
// marks it done. Called with `lock` held; returns with it held.
void ThreadPool::run(scheduler_detail::TaskState& task, std::unique_lock<std::mutex>& lock) {
  lock.unlock();
  std::exception_ptr error;
  try {
    task.work();
  } catch (...) {
    error = std::current_exception();
  }
  std::function<void()>().swap(task.work);  // free captures outside the lock
  lock.lock();
  task.error = std::move(error);
  task.phase = scheduler_detail::TaskState::Phase::kDone;
  task_done_.notify_all();
}

void ThreadPool::worker_loop() {
  std::unique_lock<std::mutex> lock(mutex_);
  for (;;) {
    work_available_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
    if (queue_.empty()) return;  // stopping, and every queued task has run
    std::shared_ptr<scheduler_detail::TaskState> task = std::move(queue_.front());
    queue_.pop_front();
    task->phase = scheduler_detail::TaskState::Phase::kRunning;
    run(*task, lock);
  }
}

void ThreadPool::wait(const TaskHandle& handle) {
  SQLITE_MT_CHECK(handle.valid(), "waiting for an empty task handle");
  SQLITE_MT_CHECK(handle.state_->owner == this, "waiting for a task of another pool");
  scheduler_detail::TaskState& task = *handle.state_;
  std::unique_lock<std::mutex> lock(mutex_);
  if (task.phase == scheduler_detail::TaskState::Phase::kQueued) {
    // Help while waiting: nobody runs it yet, so run it here.
    const auto it = std::find(queue_.begin(), queue_.end(), handle.state_);
    SQLITE_MT_CHECK(it != queue_.end(), "a queued task is missing from the queue");
    queue_.erase(it);
    task.phase = scheduler_detail::TaskState::Phase::kRunning;
    run(task, lock);
  } else {
    // Running on another thread, which will finish it (it can itself only
    // wait by helping): block until then.
    task_done_.wait(lock, [&] { return task.phase == scheduler_detail::TaskState::Phase::kDone; });
  }
  if (task.error) std::rethrow_exception(task.error);
}

bool ThreadPool::done(const TaskHandle& handle) const {
  SQLITE_MT_CHECK(handle.valid(), "querying an empty task handle");
  SQLITE_MT_CHECK(handle.state_->owner == this, "querying a task of another pool");
  std::lock_guard<std::mutex> guard(mutex_);
  return handle.state_->phase == scheduler_detail::TaskState::Phase::kDone;
}

}  // namespace sqlite_mt
