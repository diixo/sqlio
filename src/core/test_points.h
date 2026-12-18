#ifndef SQLITE_MT_CORE_TEST_POINTS_H
#define SQLITE_MT_CORE_TEST_POINTS_H

#include "sqlite_mt/config.h"

#include <functional>
#include <string>

// Test sync points (roadmap M2-2). SQLITE_MT_TEST_POINT("name") marks a
// place inside the engine where a test can run code, for example to park a
// thread between two internal operations and release it from another
// thread. Builds with tests define SQLITE_MT_TEST_POINTS=1; in other
// builds the macro compiles to nothing.
//
// Names follow "module.class.function.where", e.g.
// "storage.versioned_table.install.before_latch". A point must never be
// placed while a latch or mutex is held unless the handler is known not to
// need it; handlers run on the thread that reaches the point.

namespace sqlite_mt {
namespace test_points {

using Handler = std::function<void()>;

// Whether this build of the library calls handlers at test points.
bool enabled() noexcept;

// Runs the handler registered for `name`, if any. Use the macro instead.
void hit(const char* name);

// Registers a handler for one test point for the lifetime of the object.
// A point has at most one handler; registering a second one aborts. The
// destructor waits for calls of the handler that are already running, so it
// must not be destroyed from inside its own handler.
class ScopedHandler {
 public:
  ScopedHandler(std::string name, Handler handler);
  ~ScopedHandler();
  ScopedHandler(const ScopedHandler&) = delete;
  ScopedHandler& operator=(const ScopedHandler&) = delete;

 private:
  std::string name_;
};

}  // namespace test_points
}  // namespace sqlite_mt

#if defined(SQLITE_MT_TEST_POINTS) && SQLITE_MT_TEST_POINTS
#define SQLITE_MT_TEST_POINT(name) ::sqlite_mt::test_points::hit(name)
#else
#define SQLITE_MT_TEST_POINT(name) \
  do {                               \
  } while (false)
#endif

#endif  // SQLITE_MT_CORE_TEST_POINTS_H
