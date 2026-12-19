#ifndef SQLITE_MT_SCHEDULER_THREAD_POOL_H
#define SQLITE_MT_SCHEDULER_THREAD_POOL_H

#include "core/result.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace sqlite_mt {

class ThreadPool;

namespace scheduler_detail {

struct TaskState {
  enum class Phase { kQueued, kRunning, kDone };
  TaskState(const ThreadPool* pool, std::function<void()> fn) : owner(pool), work(std::move(fn)) {}
  const ThreadPool* const owner;  // the pool it was submitted to
  std::function<void()> work;
  Phase phase = Phase::kQueued;  // guarded by the pool mutex
  std::exception_ptr error;      // set before kDone
};

}  // namespace scheduler_detail

// A submitted task. Copyable; wait for it through ThreadPool::wait.
class TaskHandle {
 public:
  TaskHandle() = default;
  bool valid() const noexcept { return state_ != nullptr; }

 private:
  friend class ThreadPool;
  explicit TaskHandle(std::shared_ptr<scheduler_detail::TaskState> state)
      : state_(std::move(state)) {}
  std::shared_ptr<scheduler_detail::TaskState> state_;
};

// The engine's internal worker pool (roadmap M2-10; spec §5.2; architecture
// "Engine and threads"): a fixed number of threads, never one per
// statement. Used from M3 for group commit and from M7 for parallel
// operators.
//
// Scheduling policy: workers take tasks in FIFO order (a waiter may run the
// task it waits for early, and tasks finish in any order). A task (or any thread)
// that waits for another task never just blocks while that task is still
// queued: wait() takes it out of the queue and runs it on the waiting
// thread (help-while-waiting). A task that is already running is on some
// thread and will finish, so nested waits cannot deadlock even on a pool of
// size 1, however full the pool is. (A cycle of tasks waiting for each
// other is a caller bug and is not detected.)
//
// Thread-safe. The destructor runs every task still queued, then joins the
// threads; tasks may submit and wait for further tasks until then.
class ThreadPool {
 public:
  // `threads` workers; 0 means the number of hardware threads (at least 1,
  // at most Limits::kMaxWorkerThreadsCeiling; an explicit larger number aborts).
  // `max_queued` bounds the tasks waiting to run (0: no bound); submit
  // fails with kLimitExceeded beyond it (backpressure).
  explicit ThreadPool(std::size_t threads, std::size_t max_queued = 0);
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;
  ~ThreadPool();

  std::size_t size() const noexcept { return workers_.size(); }

  Result<TaskHandle> submit(std::function<void()> work);

  // Returns when `task` has run, rethrowing its exception if it threw.
  // Runs the task on this thread if it has not started yet. `task` must
  // come from this pool.
  void wait(const TaskHandle& task);

  // Whether `task` has finished (without waiting).
  bool done(const TaskHandle& task) const;

 private:
  void worker_loop();
  void run(scheduler_detail::TaskState& task, std::unique_lock<std::mutex>& lock);

  mutable std::mutex mutex_;
  std::condition_variable work_available_;
  std::condition_variable task_done_;
  std::deque<std::shared_ptr<scheduler_detail::TaskState>> queue_;
  const std::size_t max_queued_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace sqlite_mt

#endif  // SQLITE_MT_SCHEDULER_THREAD_POOL_H
