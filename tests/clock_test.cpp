#include <rl/clock.hpp>

#include <chrono> // IWYU pragma: keep
#include <gtest/gtest.h>

using namespace std::chrono_literals;

TEST(FakeClockTest, StartsAtEpoch) {
  rl::FakeClock clock;
  EXPECT_EQ(clock.now(), rl::Clock::time_point{});
}

TEST(FakeClockTest, AdvanceMovesTimeForward) {
  rl::FakeClock clock;
  clock.advance(100ms);
  auto elapsed = clock.now() - rl::Clock::time_point{};
  EXPECT_EQ(elapsed, 100ms);
}

TEST(FakeClockTest, MultipleAdvancesAccumulate) {
  rl::FakeClock clock;
  clock.advance(50ms);
  clock.advance(30ms);
  auto elapsed = clock.now() - rl::Clock::time_point{};
  EXPECT_EQ(elapsed, 80ms);
}

TEST(FakeClockTest, CopiesShareTimeline) {
  // Copies share state so multiple injected components observe the same
  // timeline.
  rl::FakeClock original;
  rl::FakeClock copy = original;

  original.advance(200ms);
  EXPECT_EQ(original.now(), copy.now());
}

TEST(FakeClockTest, CopyAdvanceVisibleToOriginal) {
  rl::FakeClock original;
  rl::FakeClock copy = original;

  copy.advance(300ms);
  EXPECT_EQ(original.now(), copy.now());
  auto elapsed = original.now() - rl::Clock::time_point{};
  EXPECT_EQ(elapsed, 300ms);
}

TEST(FakeClockTest, SetAbsoluteTime) {
  rl::FakeClock clock;
  auto target = rl::Clock::time_point{} + 1s;
  clock.set(target);
  EXPECT_EQ(clock.now(), target);
}

TEST(SteadyClockTest, NowReturnsNonZero) {
  rl::SteadyClock clock;
  // steady_clock's epoch is implementation-defined (typically system boot
  // time), but on any running machine it will be well past zero.
  auto tp = clock.now();
  EXPECT_GT(tp.time_since_epoch().count(), 0);
}

TEST(SteadyClockTest, NowIsMonotonic) {
  rl::SteadyClock clock;
  auto t1 = clock.now();
  auto t2 = clock.now();
  EXPECT_GE(t2, t1);
}

TEST(ClockPolymorphismTest, FakeClockUsableViaBasePointer) {
  rl::FakeClock fake;
  rl::Clock &clock_ref = fake;

  auto before = clock_ref.now();
  fake.advance(500ms);
  auto after = clock_ref.now();

  EXPECT_EQ(after - before, 500ms);
}

TEST(ClockPolymorphismTest, SteadyClockUsableViaBasePointer) {
  rl::SteadyClock steady;
  rl::Clock &clock_ref = steady;
  EXPECT_GT(clock_ref.now().time_since_epoch().count(), 0);
}
