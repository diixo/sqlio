#include "core/latch.h"

#include "core/check.h"

namespace multisqlite {

// Notifications are sent while the mutex is held. Notifying after releasing
// it would let another thread acquire and release the latch and destroy its
// owner before the notify runs, touching a destroyed condition variable;
// std::mutex allows destruction right after another thread's unlock, and so
// must this latch.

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
  std::lock_guard<std::mutex> guard(mutex_);
  MULTISQLITE_CHECK(writer_, "unlock without an exclusive hold");
  writer_ = false;
  if (waiting_writers_ > 0) {
    writers_cv_.notify_one();
  } else {
    readers_cv_.notify_all();
  }
}

void SharedLatch::lock_shared() {
  std::unique_lock<std::mutex> guard(mutex_);
  ++waiting_readers_;
  readers_cv_.wait(guard, [this] { return !writer_ && waiting_writers_ == 0; });
  --waiting_readers_;
  ++readers_;
}

bool SharedLatch::try_lock_shared() {
  std::lock_guard<std::mutex> guard(mutex_);
  if (writer_ || waiting_writers_ > 0) return false;
  ++readers_;
  return true;
}

void SharedLatch::unlock_shared() {
  std::lock_guard<std::mutex> guard(mutex_);
  MULTISQLITE_CHECK(readers_ > 0, "unlock_shared without a shared hold");
  --readers_;
  if (readers_ == 0 && waiting_writers_ > 0) writers_cv_.notify_one();
}

std::size_t SharedLatch::waiting_writers() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return waiting_writers_;
}

std::size_t SharedLatch::waiting_readers() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return waiting_readers_;
}

}  // namespace multisqlite
