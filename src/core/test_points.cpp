#include "core/test_points.h"

#include "core/check.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>

namespace sqlite_mt {
namespace test_points {
namespace {

struct Entry {
  Handler handler;
  std::size_t running = 0;  // calls in progress
};

struct Registry {
  std::mutex mutex;
  std::condition_variable idle;
  std::map<std::string, std::shared_ptr<Entry>> handlers;
  std::atomic<std::size_t> count{0};  // fast path: no handlers at all
};

Registry& registry() {
  static Registry instance;  // constructed on first use, thread-safe
  return instance;
}

}  // namespace

bool enabled() noexcept {
#if defined(SQLITE_MT_TEST_POINTS) && SQLITE_MT_TEST_POINTS
  return true;
#else
  return false;
#endif
}

void hit(const char* name) {
  Registry& r = registry();
  if (r.count.load(std::memory_order_acquire) == 0) return;
  std::shared_ptr<Entry> entry;
  {
    std::lock_guard<std::mutex> guard(r.mutex);
    const auto it = r.handlers.find(name);
    if (it == r.handlers.end()) return;
    entry = it->second;
    ++entry->running;
  }
  // The call is counted as finished even if the handler throws (tests use
  // throwing handlers to inject failures), or ~ScopedHandler would wait
  // forever.
  struct Done {
    Registry& r;
    Entry& e;
    ~Done() {
      {
        std::lock_guard<std::mutex> guard(r.mutex);
        --e.running;
      }
      r.idle.notify_all();
    }
  } done{r, *entry};
  entry->handler();  // outside the lock: a handler may block or hit other points
}

ScopedHandler::ScopedHandler(std::string name, Handler handler) : name_(std::move(name)) {
  Registry& r = registry();
  std::lock_guard<std::mutex> guard(r.mutex);
  auto entry = std::make_shared<Entry>();
  entry->handler = std::move(handler);
  const bool inserted = r.handlers.emplace(name_, std::move(entry)).second;
  SQLITE_MT_CHECK(inserted, "test point already has a handler");
  r.count.fetch_add(1, std::memory_order_release);
}

ScopedHandler::~ScopedHandler() {
  Registry& r = registry();
  std::unique_lock<std::mutex> guard(r.mutex);
  const auto it = r.handlers.find(name_);
  const std::shared_ptr<Entry> entry = it->second;
  r.handlers.erase(it);  // no new calls start
  r.count.fetch_sub(1, std::memory_order_release);
  // Calls already running may use state the test frees after this object
  // goes away, so wait for them.
  r.idle.wait(guard, [&] { return entry->running == 0; });
}

}  // namespace test_points
}  // namespace sqlite_mt
