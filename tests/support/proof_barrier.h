#ifndef SQLITE_MT_TESTS_SUPPORT_PROOF_BARRIER_H
#define SQLITE_MT_TESTS_SUPPORT_PROOF_BARRIER_H

// The barrier of the concurrency proofs (roadmap M2-6 and M4-12, FR-TX-02):
// workers wait inside the engine until all of them hold staged writes.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <vector>

namespace sqlite_mt {
namespace test_support {

// Waits until `count` distinct workers have arrived, the barrier is given
// up, or the deadline passes. After a timeout or give_up() every later
// arrival passes straight through, so a serializing engine or a failed
// worker fails the test instead of hanging it.
class Barrier {
 public:
  Barrier(int count, std::chrono::milliseconds timeout)
      : arrived_(static_cast<std::size_t>(count), false), timeout_(timeout) {}

  void arrive(int worker) {
    std::unique_lock<std::mutex> lock(mutex_);
    std::vector<bool>::reference seen = arrived_.at(static_cast<std::size_t>(worker));
    if (!seen) {
      seen = true;
      ++distinct_;
    }
    if (all_arrived_locked()) {
      ready_.notify_all();
      return;
    }
    if (timed_out_ || given_up_) return;
    ++waiting_;
    if (!ready_.wait_for(lock, timeout_, [&] { return all_arrived_locked() || given_up_; })) {
      timed_out_ = true;
    }
    --waiting_;
  }

  int waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return waiting_;
  }

  // A worker that cannot reach the barrier releases the others at once.
  void give_up() {
    std::lock_guard<std::mutex> lock(mutex_);
    given_up_ = true;
    ready_.notify_all();
  }

  bool all_arrived() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return all_arrived_locked();
  }

  bool timed_out() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timed_out_;
  }

 private:
  bool all_arrived_locked() const { return distinct_ == arrived_.size(); }

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<bool> arrived_;
  const std::chrono::milliseconds timeout_;
  std::size_t distinct_ = 0;
  int waiting_ = 0;
  bool timed_out_ = false;
  bool given_up_ = false;
};

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_PROOF_BARRIER_H
