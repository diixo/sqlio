#include "core/latch.h"

#include "core/check.h"

namespace multisqlite {

void SharedLatch::lock() {
  std::unique_lock<std::mutex> guard(mutex_);
  ++waiting_writers_;
  writers_cv_.wait(guard, [this] { return !writer_ && readers_ == 0; });
  --waiting_writers_;
  writer_ = true;
}

bool SharedLatch::try_lock() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (writer_ || readers_ > 0) return false;
  writer_ = true;
  return true;
}

void SharedLatch::unlock() {
  bool wake_writer = false;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    MULTISQLITE_CHECK(writer_, "unlock without an exclusive hold");
    writer_ = false;
    wake_writer = waiting_writers_ > 0;
  }
  // Notify outside the mutex so the woken thread does not block on it.
  if (wake_writer) {
    writers_cv_.notify_one();
  } else {
    readers_cv_.notify_all();
  }
}

void SharedLatch::lock_shared() {
  std::unique_lock<std::mutex> guard(mutex_);
  readers_cv_.wait(guard, [this] { return !writer_ && waiting_writers_ == 0; });
  ++readers_;
}

bool SharedLatch::try_lock_shared() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (writer_ || waiting_writers_ > 0) return false;
  ++readers_;
  return true;
}

void SharedLatch::unlock_shared() {
  bool wake_writer = false;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    MULTISQLITE_CHECK(readers_ > 0, "unlock_shared without a shared hold");
    --readers_;
    wake_writer = readers_ == 0 && waiting_writers_ > 0;
  }
  if (wake_writer) writers_cv_.notify_one();
}

std::size_t SharedLatch::waiting_writers() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return waiting_writers_;
}

}  // namespace multisqlite
