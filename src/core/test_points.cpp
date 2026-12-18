#include "core/test_points.h"

#include "core/check.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>

namespace multisqlite {
namespace test_points {
namespace {

struct Registry {
  std::mutex mutex;
  std::map<std::string, std::shared_ptr<Handler>> handlers;
  std::atomic<std::size_t> count{0};  // fast path: no handlers at all
};

Registry& registry() {
  static Registry instance;  // constructed on first use, thread-safe
  return instance;
}

}  // namespace

bool enabled() noexcept {
#if defined(MULTISQLITE_TEST_POINTS) && MULTISQLITE_TEST_POINTS
  return true;
#else
  return false;
#endif
}

void hit(const char* name) {
  Registry& r = registry();
  if (r.count.load(std::memory_order_acquire) == 0) return;
  std::shared_ptr<Handler> handler;
  {
    std::lock_guard<std::mutex> guard(r.mutex);
    const auto it = r.handlers.find(name);
    if (it == r.handlers.end()) return;
    handler = it->second;  // keeps the handler alive while it runs
  }
  (*handler)();  // outside the lock: a handler may block or hit other points
}

ScopedHandler::ScopedHandler(std::string name, Handler handler) : name_(std::move(name)) {
  Registry& r = registry();
  std::lock_guard<std::mutex> guard(r.mutex);
  const bool inserted =
      r.handlers.emplace(name_, std::make_shared<Handler>(std::move(handler))).second;
  MULTISQLITE_CHECK(inserted, "test point already has a handler");
  r.count.fetch_add(1, std::memory_order_release);
}

ScopedHandler::~ScopedHandler() {
  Registry& r = registry();
  std::lock_guard<std::mutex> guard(r.mutex);
  r.handlers.erase(name_);
  r.count.fetch_sub(1, std::memory_order_release);
}

}  // namespace test_points
}  // namespace multisqlite
