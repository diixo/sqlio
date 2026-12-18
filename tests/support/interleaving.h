#ifndef MULTISQLITE_TESTS_SUPPORT_INTERLEAVING_H
#define MULTISQLITE_TESTS_SUPPORT_INTERLEAVING_H

// Deterministic interleaving harness (roadmap M2-1 and M2-1b,
// docs/testing/strategy.md "Deterministic interleaving"). A test declares
// actors (for example two transactions) and a script; run() executes the
// script one entry at a time in exactly the scripted order.
//
// Script entries:
// - step(actor, label, body): runs `body` on the actor's own thread; the
//   next entry starts only after it has finished.
// - step_async(actor, label, body): starts `body` on the actor's thread and
//   lets the script continue at once. Use it for a step that is expected to
//   block (on a latch, a commit waiting for publication) until a later step
//   of another actor releases it.
// - expect_pending(handle, label, grace): checks that the async body has not
//   finished, waiting `grace` first so that a body that is merely slow to
//   finish is not mistaken for a blocked one.
// - await_async(handle, label): waits until the async body has finished.
//   Every async step must be awaited exactly once, and its actor gets no
//   other step until then (its thread is busy running the body).
//
// Guarantees:
// - all bodies of one actor run on that actor's own thread, never on the
//   caller's thread (engine objects may care which thread uses them);
// - everything an entry wrote is visible to later entries (the harness's
//   mutex orders them), so bodies need no synchronisation of their own;
//   an async body runs concurrently with later entries until it is awaited,
//   so data it shares with them must be synchronised by the test;
// - an exception in a body, or a fatal gtest assertion (ASSERT_*) inside it,
//   stops the script; run() returns a description and later entries do not
//   run (ASSERT_* only returns from the body's lambda, so the harness checks
//   for fatal failures after each body);
// - a step or an await that takes longer than the step timeout aborts the
//   process with its label, because a deadlocked thread cannot be stopped
//   safely. Under CTest the abort shows up as a failed test, not a stall.
//
// Pausing a thread inside an engine call (between two internal operations)
// needs test sync points in the engine, planned with roadmap task M2-2.
//
// Example:
//   Interleaving schedule;
//   auto t1 = schedule.actor("T1"), t2 = schedule.actor("T2");
//   schedule.step(t1, "T1 holds the latch", [&] { latch.lock(); });
//   auto wait = schedule.step_async(t2, "T2 waits", [&] { latch.lock_shared(); ... });
//   schedule.expect_pending(wait, "T2 is blocked");
//   schedule.step(t1, "T1 releases", [&] { latch.unlock(); });
//   schedule.await_async(wait, "T2 finishes");
//   ASSERT_EQ(schedule.run(), "");

#include "core/check.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace multisqlite {
namespace test_support {

class Interleaving {
 public:
  using ActorId = std::size_t;

  // Identifies an async step for expect_pending and await_async.
  struct AsyncStep {
    std::size_t index;
  };

  ActorId actor(std::string name) {
    MULTISQLITE_CHECK(!ran_, "actor() after run()");
    actors_.push_back(std::move(name));
    async_outstanding_.push_back(false);
    in_body_.push_back(nullptr);
    return actors_.size() - 1;
  }

  void step(ActorId actor, std::string label, std::function<void()> body) {
    MULTISQLITE_CHECK(!ran_, "step() after run()");
    MULTISQLITE_CHECK(actor < actors_.size(), "step() for an unknown actor");
    MULTISQLITE_CHECK(!async_outstanding_[actor], "step() for an actor whose async step is not awaited yet");
    entries_.push_back(Entry{Kind::kStep, actor, std::move(label), std::move(body), 0, {}});
  }

  AsyncStep step_async(ActorId actor, std::string label, std::function<void()> body) {
    MULTISQLITE_CHECK(!ran_, "step_async() after run()");
    MULTISQLITE_CHECK(actor < actors_.size(), "step_async() for an unknown actor");
    MULTISQLITE_CHECK(!async_outstanding_[actor], "step_async() for an actor whose async step is not awaited yet");
    async_outstanding_[actor] = true;
    const std::size_t index = asyncs_.size();
    asyncs_.push_back(AsyncState{label, actor, false, false, false});
    entries_.push_back(Entry{Kind::kStartAsync, actor, std::move(label), std::move(body), index, {}});
    return AsyncStep{index};
  }

  void expect_pending(AsyncStep handle, std::string label,
                      std::chrono::milliseconds grace = std::chrono::milliseconds(50)) {
    MULTISQLITE_CHECK(!ran_, "expect_pending() after run()");
    MULTISQLITE_CHECK(handle.index < asyncs_.size(), "expect_pending() for an unknown async step");
    MULTISQLITE_CHECK(!asyncs_[handle.index].awaited, "expect_pending() after await_async()");
    entries_.push_back(Entry{Kind::kExpectPending, 0, std::move(label), nullptr, handle.index, grace});
  }

  void await_async(AsyncStep handle, std::string label) {
    MULTISQLITE_CHECK(!ran_, "await_async() after run()");
    MULTISQLITE_CHECK(handle.index < asyncs_.size(), "await_async() for an unknown async step");
    MULTISQLITE_CHECK(!asyncs_[handle.index].awaited, "async step awaited twice");
    asyncs_[handle.index].awaited = true;
    async_outstanding_[asyncs_[handle.index].actor] = false;
    entries_.push_back(Entry{Kind::kAwait, 0, std::move(label), nullptr, handle.index, {}});
  }

  // Runs the script once. Returns "" on success, or which entry failed and
  // why. Aborts the process if one entry takes longer than `step_timeout`.
  std::string run(std::chrono::milliseconds step_timeout = std::chrono::seconds(30)) {
    MULTISQLITE_CHECK(!ran_, "run() called twice");
    for (const AsyncState& async : asyncs_) {
      MULTISQLITE_CHECK(async.awaited, "async step without await_async");
    }
    ran_ = true;

    std::vector<std::thread> threads;
    threads.reserve(actors_.size());
    for (ActorId id = 0; id < actors_.size(); ++id) {
      threads.emplace_back([this, id] { actor_loop(id); });
    }

    {
      std::unique_lock<std::mutex> guard(mutex_);
      while (!stop_ && next_ < entries_.size()) {
        const Entry& entry = entries_[next_];
        if (entry.kind == Kind::kAwait) {
          await_entry(guard, entry, step_timeout);
        } else if (entry.kind == Kind::kExpectPending) {
          expect_pending_entry(guard, entry);
        } else {
          wait_for_actor_entry(guard, step_timeout);
        }
      }
      stop_ = true;
      // After an error, async bodies may still run; wait for them so that
      // the threads can be joined, but never forever.
      for (const AsyncState& async : asyncs_) {
        if (async.started && !async.finished) {
          const bool done = changed_.wait_for(guard, step_timeout, [&] { return async.finished; });
          if (!done) abort_stuck("async step", async.label, async.actor, step_timeout);
        }
      }
      // A synchronous step of another actor may still run when an async
      // failure stopped the script; it must also finish before the join.
      for (ActorId id = 0; id < actors_.size(); ++id) {
        if (in_body_[id] != nullptr) {
          const std::string label = *in_body_[id];
          const bool done = changed_.wait_for(guard, step_timeout, [&] { return in_body_[id] == nullptr; });
          if (!done) abort_stuck("step", label, id, step_timeout);
        }
      }
    }
    changed_.notify_all();
    for (std::thread& thread : threads) thread.join();
    return error_;
  }

  // Labels of the entries that completed, in execution order.
  const std::vector<std::string>& trace() const { return trace_; }

 private:
  enum class Kind { kStep, kStartAsync, kExpectPending, kAwait };

  struct Entry {
    Kind kind;
    ActorId actor;
    std::string label;
    std::function<void()> body;
    std::size_t async;                // for kStartAsync, kExpectPending, kAwait
    std::chrono::milliseconds grace;  // for kExpectPending
  };

  struct AsyncState {
    std::string label;
    ActorId actor;
    bool awaited;   // set while building the script
    bool started;   // set at run time, under the mutex
    bool finished;  // set at run time, under the mutex
  };

  [[noreturn]] void abort_stuck(const char* what, const std::string& label, ActorId actor,
                                std::chrono::milliseconds timeout) const {
    // One line, so that log readers and death-test patterns see both the
    // stuck entry and the failure that caused it.
    const std::string cause = error_.empty() ? "" : " (after an earlier failure: " + error_ + ")";
    std::fprintf(stderr, "interleaving: %s '%s' of actor '%s' did not finish within %lld ms%s\n",
                 what, label.c_str(), actors_[actor].c_str(),
                 static_cast<long long>(timeout.count()), cause.c_str());
    std::fflush(stderr);
    std::abort();  // the stuck thread cannot be joined
  }

  void complete_entry(const std::string& label) {
    trace_.push_back(label);
    ++next_;
    changed_.notify_all();
  }

  void fail(const std::string& message) {
    if (error_.empty()) error_ = message;  // keep the root cause
    stop_ = true;
    changed_.notify_all();
  }

  // Main thread: an entry run by an actor thread (kStep or kStartAsync).
  void wait_for_actor_entry(std::unique_lock<std::mutex>& guard,
                            std::chrono::milliseconds timeout) {
    const std::size_t observed = next_;
    const bool progressed = changed_.wait_for(guard, timeout, [&] {
      return stop_ || next_ != observed;
    });
    if (!progressed) {
      const Entry& stuck = entries_[observed];
      abort_stuck("step", stuck.label, stuck.actor, timeout);
    }
  }

  // Main thread: await_async.
  void await_entry(std::unique_lock<std::mutex>& guard, const Entry& entry,
                   std::chrono::milliseconds timeout) {
    const AsyncState& async = asyncs_[entry.async];
    const bool done = changed_.wait_for(guard, timeout, [&] { return stop_ || async.finished; });
    if (!done) abort_stuck("async step", async.label, async.actor, timeout);
    if (!stop_) complete_entry(entry.label);
  }

  // Main thread: expect_pending.
  void expect_pending_entry(std::unique_lock<std::mutex>& guard, const Entry& entry) {
    const AsyncState& async = asyncs_[entry.async];
    // Give the body time to finish if it is not really blocked.
    changed_.wait_for(guard, entry.grace, [&] { return stop_ || async.finished; });
    if (stop_) return;
    if (async.finished) {
      fail("entry '" + entry.label + "': async step '" + async.label +
           "' finished but was expected to still be blocked");
      return;
    }
    complete_entry(entry.label);
  }

  // Runs a body; returns "" on success or a description of the failure.
  // While bodies overlap (async steps), a fatal assertion is attributed to
  // the body during which it first appeared, which may be a concurrent one.
  static std::string run_body(const std::function<void()>& body) {
    const bool fatal_before = ::testing::Test::HasFatalFailure();
    bool failed = false;
    std::string failure;
    try {
      body();
    } catch (const std::exception& e) {
      failed = true;
      failure = e.what();
    } catch (...) {
      failed = true;
      failure = "unknown exception";
    }
    if (!failed && !fatal_before && ::testing::Test::HasFatalFailure()) {
      failed = true;
      failure = "a fatal gtest assertion failed";
    }
    if (failed && failure.empty()) failure = "exception with an empty message";
    return failure;
  }

  void actor_loop(ActorId id) {
    std::unique_lock<std::mutex> guard(mutex_);
    for (;;) {
      changed_.wait(guard, [&] {
        return stop_ || next_ >= entries_.size() ||
               (entries_[next_].actor == id && (entries_[next_].kind == Kind::kStep ||
                                                entries_[next_].kind == Kind::kStartAsync));
      });
      if (stop_ || next_ >= entries_.size()) return;
      const Entry& current = entries_[next_];

      if (current.kind == Kind::kStartAsync) {
        AsyncState& async = asyncs_[current.async];
        async.started = true;
        complete_entry(current.label);  // the script moves on at once
        in_body_[id] = &current.label;
        guard.unlock();
        const std::string failure = run_body(current.body);
        guard.lock();
        in_body_[id] = nullptr;
        async.finished = true;
        if (!failure.empty()) {
          fail("async step '" + current.label + "' of actor '" + actors_[id] + "' threw: " + failure);
        }
        changed_.notify_all();
        continue;
      }

      in_body_[id] = &current.label;
      guard.unlock();
      const std::string failure = run_body(current.body);
      guard.lock();
      in_body_[id] = nullptr;
      changed_.notify_all();
      if (failure.empty()) {
        complete_entry(current.label);
      } else {
        fail("step '" + current.label + "' of actor '" + actors_[id] + "' threw: " + failure);
      }
    }
  }

  std::vector<std::string> actors_;
  std::vector<Entry> entries_;
  std::vector<AsyncState> asyncs_;
  std::vector<bool> async_outstanding_;  // per actor, while building the script
  bool ran_ = false;

  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t next_ = 0;  // index of the entry allowed to run
  bool stop_ = false;
  std::string error_;
  std::vector<std::string> trace_;
  std::vector<const std::string*> in_body_;  // per actor: label of the running body
};

}  // namespace test_support
}  // namespace multisqlite

#endif  // MULTISQLITE_TESTS_SUPPORT_INTERLEAVING_H
