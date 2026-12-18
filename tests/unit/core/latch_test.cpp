// Writer-preferring reader/writer latch (roadmap M1-5; INV-06, ADR-0001
// "Synchronisation"). Waits in these tests are bounded so a bug shows up as
// a failure, not a hang.

#include "core/latch.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace multisqlite {
namespace {

using namespace std::chrono_literals;

// Polls until `condition` holds or `limit` passes.
template <typename Condition>
bool eventually_within(std::chrono::milliseconds limit, Condition condition) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) return true;
    std::this_thread::sleep_for(1ms);
  }
  return condition();
}

template <typename Condition>
bool eventually(Condition condition) {
  return eventually_within(2s, condition);
}

TEST(SharedLatchTest, ReadersShareAndWriterExcludes) {
  SharedLatch latch;
  ASSERT_TRUE(latch.try_lock_shared());
  ASSERT_TRUE(latch.try_lock_shared());
  EXPECT_FALSE(latch.try_lock());
  latch.unlock_shared();
  latch.unlock_shared();
  ASSERT_TRUE(latch.try_lock());
  EXPECT_FALSE(latch.try_lock_shared());
  EXPECT_FALSE(latch.try_lock());
  latch.unlock();
}

TEST(SharedLatchTest, WorksWithStandardLockGuards) {
  SharedLatch latch;
  {
    std::shared_lock<SharedLatch> a(latch);
    std::shared_lock<SharedLatch> b(latch);
    EXPECT_FALSE(latch.try_lock());
  }
  {
    std::unique_lock<SharedLatch> w(latch);
    EXPECT_FALSE(latch.try_lock_shared());
  }
  EXPECT_TRUE(latch.try_lock());
  latch.unlock();
}

// The deterministic starvation check: once a writer waits, new readers queue
// behind it, so a stream of readers cannot hold the writer off forever.
TEST(SharedLatchTest, WaitingWriterBlocksNewReaders) {
  SharedLatch latch;
  latch.lock_shared();  // an existing reader

  std::atomic<bool> writer_done{false};
  std::thread writer([&] {
    latch.lock();
    writer_done = true;
    latch.unlock();
  });

  // No ASSERT before the threads are joined: returning early would leave a
  // joinable std::thread and abort the whole test binary.
  EXPECT_TRUE(eventually([&] { return latch.waiting_writers() == 1; }));
  if (latch.try_lock_shared()) {
    ADD_FAILURE() << "a new reader overtook a waiting writer";
    latch.unlock_shared();  // release it, or the writer below would never run
  }
  EXPECT_FALSE(writer_done.load());

  latch.unlock_shared();  // the last reader leaves; the writer must go next
  writer.join();
  EXPECT_TRUE(writer_done.load());
  EXPECT_EQ(latch.waiting_writers(), 0u);
  EXPECT_TRUE(latch.try_lock_shared());
  latch.unlock_shared();
}

// The same guarantee on the blocking path that OrderedTable uses
// (std::shared_lock calls lock_shared): a reader that arrives while a writer
// waits gets in only after the writer.
TEST(SharedLatchTest, BlockingReaderQueuesBehindWaitingWriter) {
  SharedLatch latch;
  latch.lock_shared();  // an existing reader

  std::atomic<bool> writer_done{false};
  std::atomic<bool> reader_saw_writer_done{false};
  std::atomic<bool> reader_in{false};
  std::thread writer([&] {
    latch.lock();
    writer_done = true;
    latch.unlock();
  });
  EXPECT_TRUE(eventually([&] { return latch.waiting_writers() == 1; }));

  std::thread reader([&] {
    latch.lock_shared();
    reader_saw_writer_done = writer_done.load();
    reader_in = true;
    latch.unlock_shared();
  });
  // The new reader must be blocked, not inside, while the writer waits.
  EXPECT_TRUE(eventually([&] { return latch.waiting_readers() == 1 || reader_in.load(); }));
  EXPECT_FALSE(reader_in.load()) << "a blocking reader overtook a waiting writer";

  latch.unlock_shared();  // the original reader leaves
  writer.join();
  reader.join();
  EXPECT_TRUE(writer_done.load());
  EXPECT_TRUE(reader_saw_writer_done.load()) << "the reader ran before the writer";
  EXPECT_EQ(latch.waiting_readers(), 0u);
}

// Smoke test only: a reader-preferring latch can also pass it, because the
// writer slips in between readers. WaitingWriterBlocksNewReaders is the test
// that proves writer preference.
TEST(SharedLatchTest, WriterProgressesUnderContinuousReaders) {
  SharedLatch latch;
  std::atomic<bool> stop{false};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&] {
      while (!stop.load()) {
        std::shared_lock<SharedLatch> guard(latch);
        std::this_thread::yield();
      }
    });
  }
  // Each writer acquisition must complete despite the reader stream. If the
  // writer is starved, the watchdog stops the readers after 10 s so that the
  // test fails instead of hanging.
  std::atomic<int> writes{0};
  std::thread writer([&] {
    for (int i = 0; i < 200; ++i) {
      std::unique_lock<SharedLatch> guard(latch);
      ++writes;
    }
  });
  const bool finished = eventually_within(10s, [&] { return writes.load() == 200; });
  stop = true;
  writer.join();
  for (std::thread& t : readers) t.join();
  EXPECT_TRUE(finished) << "writer completed only " << writes.load()
                        << " of 200 acquisitions while readers kept arriving";
}

TEST(SharedLatchTest, CountsAreExactUnderContention) {
  SharedLatch latch;
  long long counter = 0;  // protected by the exclusive latch
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 2000; ++i) {
        std::unique_lock<SharedLatch> guard(latch);
        ++counter;
      }
    });
  }
  for (std::thread& t : threads) t.join();
  EXPECT_EQ(counter, 8000);
}

using SharedLatchDeathTest = ::testing::Test;

TEST_F(SharedLatchDeathTest, UnlockWithoutHoldingAborts) {
  EXPECT_DEATH(
      {
        SharedLatch latch;
        latch.unlock_shared();
      },
      "unlock_shared without a shared hold");
  EXPECT_DEATH(
      {
        SharedLatch latch;
        latch.unlock();
      },
      "unlock without an exclusive hold");
}

}  // namespace
}  // namespace multisqlite
