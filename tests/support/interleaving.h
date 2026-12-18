#ifndef MULTISQLITE_TESTS_SUPPORT_INTERLEAVING_H
#define MULTISQLITE_TESTS_SUPPORT_INTERLEAVING_H

// Deterministic interleaving harness (roadmap M2-1, docs/testing/strategy.md
// "Deterministic interleaving"). A test declares actors (for example two
// transactions) and a script of steps; run() executes the steps one at a
// time in exactly the scripted order, each on the thread of its actor.
//
// Guarantees:
// - all steps of one actor run on that actor's own thread, never on the
//   caller's thread (engine objects may care which thread uses them);
// - a step starts only after the previous step has finished, and everything
//   the previous step wrote is visible to it (the harness's mutex orders
//   them), so steps need no synchronisation of their own;
// - an exception in a step, or a fatal gtest assertion (ASSERT_*) inside it,
//   stops the schedule; run() returns a description and the remaining steps
//   do not run (ASSERT_* only returns from the step's lambda, so the harness
//   checks for fatal failures after each step);
// - a step that runs longer than the step timeout aborts the process with
//   its label, because a deadlocked thread cannot be stopped safely. Under
//   CTest the abort shows up as a failed test instead of a stalled run.
//
// Steps must therefore not wait for a later step. Steps that are expected to
// block (on a latch, a commit waiting for publication) and pausing a thread
// inside an engine call are planned as roadmap tasks M2-1b (asynchronous
// steps) and M2-2 (test sync points in the engine).
//
// Example:
//   Interleaving schedule;
//   auto t1 = schedule.actor("T1"), t2 = schedule.actor("T2");
//   schedule.step(t1, "T1 reads x", [&] { ... });
//   schedule.step(t2, "T2 writes x", [&] { ... });
//   schedule.step(t1, "T1 commits", [&] { ... });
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

  ActorId actor(std::string name) {
    MULTISQLITE_CHECK(!ran_, "actor() after run()");
    actors_.push_back(std::move(name));
    return actors_.size() - 1;
  }

  // Appends a step to the script; steps run in the order they are added.
  void step(ActorId actor, std::string label, std::function<void()> body) {
    MULTISQLITE_CHECK(!ran_, "step() after run()");
    MULTISQLITE_CHECK(actor < actors_.size(), "step() for an unknown actor");
    steps_.push_back(Step{actor, std::move(label), std::move(body)});
  }

  // Runs the script once. Returns "" on success, or which step failed and
  // why. Aborts the process if one step takes longer than `step_timeout`.
  std::string run(std::chrono::milliseconds step_timeout = std::chrono::seconds(30)) {
    MULTISQLITE_CHECK(!ran_, "run() called twice");
    ran_ = true;

    std::vector<std::thread> threads;
    threads.reserve(actors_.size());
    for (ActorId id = 0; id < actors_.size(); ++id) {
      threads.emplace_back([this, id] { actor_loop(id); });
    }

    {
      std::unique_lock<std::mutex> guard(mutex_);
      while (!stop_ && next_ < steps_.size()) {
        const std::size_t observed = next_;
        const bool progressed = changed_.wait_for(guard, step_timeout, [&] {
          return stop_ || next_ != observed;
        });
        if (!progressed) {
          const Step& stuck = steps_[observed];
          std::fprintf(stderr, "interleaving: step '%s' of actor '%s' did not finish within %lld ms\n",
                       stuck.label.c_str(), actors_[stuck.actor].c_str(),
                       static_cast<long long>(step_timeout.count()));
          std::fflush(stderr);
          std::abort();  // the stuck thread cannot be joined
        }
      }
      stop_ = true;
    }
    changed_.notify_all();
    for (std::thread& thread : threads) thread.join();
    return error_;
  }

  // Labels of the steps that completed, in execution order.
  const std::vector<std::string>& trace() const { return trace_; }

 private:
  struct Step {
    ActorId actor;
    std::string label;
    std::function<void()> body;
  };

  void actor_loop(ActorId id) {
    std::unique_lock<std::mutex> guard(mutex_);
    for (;;) {
      changed_.wait(guard, [&] {
        return stop_ || next_ >= steps_.size() || steps_[next_].actor == id;
      });
      if (stop_ || next_ >= steps_.size()) return;
      Step& current = steps_[next_];
      guard.unlock();

      bool failed = false;
      std::string failure;
      try {
        current.body();
      } catch (const std::exception& e) {
        failed = true;
        failure = e.what();
      } catch (...) {
        failed = true;
        failure = "unknown exception";
      }
      if (!failed && ::testing::Test::HasFatalFailure()) {
        failed = true;
        failure = "a fatal gtest assertion failed";
      }
      if (failed && failure.empty()) failure = "exception with an empty message";

      guard.lock();
      if (!failed) {
        trace_.push_back(current.label);
        ++next_;
      } else {
        error_ = "step '" + current.label + "' of actor '" + actors_[id] + "' threw: " + failure;
        stop_ = true;
      }
      changed_.notify_all();
    }
  }

  std::vector<std::string> actors_;
  std::vector<Step> steps_;
  bool ran_ = false;

  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t next_ = 0;  // index of the step allowed to run
  bool stop_ = false;
  std::string error_;
  std::vector<std::string> trace_;
};

}  // namespace test_support
}  // namespace multisqlite

#endif  // MULTISQLITE_TESTS_SUPPORT_INTERLEAVING_H
