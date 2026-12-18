#ifndef MULTISQLITE_CORE_LATCH_H
#define MULTISQLITE_CORE_LATCH_H

#include "multisqlite/config.h"

#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace multisqlite {

// Short-duration reader/writer latch that prefers writers (ADR-0001,
// "Synchronisation"). std::shared_mutex leaves fairness unspecified, and a
// reader-preferring implementation could starve installation of commits.
//
// Once a writer waits, new readers queue behind it; readers already inside
// finish first. A steady stream of writers can therefore delay readers, which
// is acceptable because writers hold the latch only for short installation
// steps. Not recursive: a thread must not lock it twice.
//
// Satisfies the standard Lockable and SharedLockable requirements, so it
// works with std::unique_lock and std::shared_lock.
class SharedLatch {
 public:
  SharedLatch() = default;
  SharedLatch(const SharedLatch&) = delete;
  SharedLatch& operator=(const SharedLatch&) = delete;

  void lock();
  bool try_lock();
  void unlock();

  void lock_shared();
  bool try_lock_shared();
  void unlock_shared();

  // Number of threads blocked in lock() or lock_shared(); for diagnostics
  // and tests.
  std::size_t waiting_writers() const;
  std::size_t waiting_readers() const;

 private:
  mutable std::mutex mutex_;
  std::condition_variable readers_cv_;
  std::condition_variable writers_cv_;
  std::size_t readers_ = 0;
  std::size_t waiting_writers_ = 0;
  std::size_t waiting_readers_ = 0;
  bool writer_ = false;
};

}  // namespace multisqlite

#endif  // MULTISQLITE_CORE_LATCH_H
