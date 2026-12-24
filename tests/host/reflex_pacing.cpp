// NVAPI Reflex V1, NvAPI_D3D_SetSleepMode and NvAPI_D3D_Sleep in nvapi.h. minimumIntervalUs caps the frame rate.
// Mullion's opt-in policy moves spare time before input and yields pacing to Frame Generation.
// https://github.com/NVIDIA/nvapi/blob/main/nvapi.h
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "mullion_reflex.hpp"
#include <cstdio>
#include <cstdlib>
#include <limits>

using mullion::ReflexMarkerType;
using mullion::ReflexOutOfBandQueueType;
using mullion::ReflexState;

static void
check(bool ok, const char *what) {
  if (!ok) {
    std::printf("failed: %s\n", what);
    std::exit(1);
  }
}

static void
frame(ReflexState &state, uint64_t id, uint64_t cpu, uint64_t gpu, bool present_marker = true) {
  auto start = id * 40'000;
  state.setLatencyMarker(id, ReflexMarkerType::SimulationStart, start);
  if (present_marker)
    state.setLatencyMarker(id, ReflexMarkerType::PresentStart, start + cpu);
  auto driver_start = start + cpu + (present_marker ? 100 : 0);
  auto end = driver_start + 500;
  auto token = state.recordDriverPresent(driver_start, end);
  state.recordGpuWork(end * 1000, (end + gpu) * 1000, true, token, end + gpu);
}

static void
disabled() {
  ReflexState state;
  state.setSleepMode({1, 1, 8333, 0});
  frame(state, 1, 3000, 12000);
  state.recordPresentPacing(1, 0, 16667);
  for (uint64_t now = 100'000; now < 100'020; ++now) {
    auto plan = state.planSleep(now, false);
    check(!plan.sleep_us && plan.deadline_us == now && !plan.boost_qos, "disabled pacing slept or boosted");
  }
  auto status = state.getSleepStatus();
  check(status.use_game_sleep && status.sleep_interval_us == 8333, "disabled Sleep status");
  state.setSleepMode({0, 1, 0, 0});
  auto plan = state.planSleep(200'000, true);
  check(!plan.sleep_us && !plan.boost_qos, "boost without a cap or low latency mode");
}

static void
cap() {
  ReflexState state;
  constexpr uint64_t interval = 16667, start = 1'000'000;
  state.setSleepMode({0, 0, interval, 0});
  auto first = state.planSleep(start, true);
  check(!first.sleep_us && first.deadline_us == start, "first capped frame slept");
  uint64_t now = start + 3000;
  for (unsigned i = 1; i <= 100; ++i) {
    state.setSleepMode({0, 0, interval, 0});
    auto plan = state.planSleep(now, true);
    check(plan.deadline_us == start + i * interval && plan.sleep_us == plan.deadline_us - now, "cap drifted");
    auto wake = plan.deadline_us + i % 200;
    state.recordSleepCompleted(plan.deadline_us, wake);
    now = wake + 3000;
  }
  now = start + 100 * interval + 50'000;
  auto plan = state.planSleep(now, true);
  check(!plan.sleep_us && plan.deadline_us == now, "cap stretched a 50 ms hitch");
  check(state.planSleep(now, true).sleep_us == interval, "cap burst after restarting");
  now += interval;
  for (auto frame_us : {16'667, 18'000, 34'000}) {
    for (unsigned i = 0; i < 100; ++i) {
      now += frame_us;
      auto slow = state.planSleep(now, true);
      check(!slow.sleep_us && slow.deadline_us == now, "frame at or below the cap slept");
    }
    check(state.planSleep(now, true).sleep_us == interval, "slow frames left a stale deadline");
    now += interval;
  }
  state.setSleepMode({0, 0, 8333, 0});
  check(state.getSleepStatus().sleep_interval_us == 8333, "stale cap status");
  check(!state.planSleep(now, true).sleep_us, "changed cap kept the old deadline");
  check(state.planSleep(now, true).sleep_us == 8333, "changed cap did not take effect");
  state.setSleepMode({0, 0, UINT32_MAX, 0});
  now += 8333;
  check(!state.planSleep(now, true).sleep_us, "first frame under a large cap slept");
  check(state.planSleep(now, true).sleep_us == 250'000, "unbounded cap");
}

static void
missingCpuSample() {
  ReflexState state;
  state.setSleepMode({1, 0, 0, 0});
  state.recordPresentPacing(1, 0, 16667);
  check(!state.planSleep(20'000, true).sleep_us, "VSync slept before the first CPU sample");
  state.recordPresentPacing(0, 0);
  auto token = state.recordDriverPresent(21'000, 22'000);
  state.recordGpuWork(22'000'000, 34'000'000, true, token, 34'000);
  check(!state.planSleep(40'000, true).sleep_us, "GPU time alone triggered a delay");
  state.setLatencyMarker(2, ReflexMarkerType::SimulationStart, 41'000);
  token = state.recordDriverPresent(0, 44'000);
  state.recordGpuWork(44'000'000, 56'000'000, true, token, 56'000);
  check(state.planSleep(60'000, true).sleep_us == 8250, "missing driver start lost the CPU sample");
}

static void
lowLatency() {
  ReflexState state;
  state.setSleepMode({1, 1, 0, 0});
  frame(state, 1, 3000, 12000);
  auto plan = state.planSleep(100'000, true);
  check(plan.boost_qos && plan.sleep_us == 8250 && plan.deadline_us == 108'250, "GPU slack before input");
  check(state.getSleepStatus().sleep_interval_us == plan.sleep_us, "planned interval not reported");
  state.recordPresentPacing(0, 3000);
  check(state.planSleep(120'000, true).sleep_us == 5250, "GPU delay ignored Present wait");
  state.recordSleepCompleted(plan.deadline_us, plan.deadline_us + 800);
  auto adjusted = state.planSleep(140'000, true).sleep_us;
  check(adjusted < plan.sleep_us && adjusted > plan.sleep_us - 800, "overshoot was not smoothed");
  state.recordSleepCompleted(150'000, 150'000);
  check(state.planSleep(160'000, true).sleep_us > adjusted, "overshoot did not decay");
  frame(state, 2, 8000, 2000);
  auto transition = state.planSleep(180'000, true);
  check(transition.sleep_us && transition.sleep_us < adjusted, "CPU and GPU estimates did not smooth a load change");

  ReflexState cpu;
  cpu.setSleepMode({1, 0, 0, 0});
  frame(cpu, 1, 8000, 2000, false);
  check(!cpu.planSleep(100'000, true).sleep_us, "CPU-bound frame slept");
  cpu.setSleepMode({1, 0, 8333, 0});
  check(!cpu.planSleep(120'000, true).sleep_us, "CPU-bound frame slept when setting a cap");
  check(cpu.planSleep(120'000, true).sleep_us == 8333, "CPU-bound frame dropped its cap");
}

static void
vsync() {
  ReflexState state;
  state.setSleepMode({1, 0, 0, 0});
  frame(state, 1, 3000, 2000, false);
  auto refresh = mullion::ReflexRefreshIntervalUs(1.0 / 60);
  check(refresh == 16667 && !mullion::ReflexRefreshIntervalUs(std::numeric_limits<double>::infinity()), "refresh");
  state.recordPresentPacing(1, 0, refresh);
  auto full = state.planSleep(100'000, true).sleep_us;
  check(full == 12917, "vblank slack with no PRESENT_START");
  state.recordPresentPacing(1, 4000, refresh);
  state.recordPresentPacing(1, 1000, refresh);
  check(state.planSleep(120'000, true).sleep_us == full - 5000, "Present waits did not accumulate");
  check(state.planSleep(140'000, true).sleep_us == full, "reused wait credit");
  state.recordPresentPacing(1, full + 1, refresh);
  check(!state.planSleep(160'000, true).sleep_us, "wait exceeded vblank slack");
  state.recordPresentPacing(2, 0, refresh);
  check(state.planSleep(180'000, true).sleep_us == full + refresh, "second refresh lost");
  state.recordPresentPacing(1, 0);
  check(!state.planSleep(200'000, true).sleep_us, "used a stale refresh rate");
  state.recordPresentPacing(0, 0, refresh);
  check(!state.planSleep(220'000, true).sleep_us, "unsynced Present used vblank");
  state.recordPresentPacing(2, UINT64_MAX, UINT64_MAX);
  state.recordPresentPacing(2, 1, UINT64_MAX);
  check(!state.planSleep(240'000, true).sleep_us, "wait credit wrapped");
  check(state.planSleep(260'000, true).sleep_us == 250'000, "vblank target wrapped or exceeded the sleep limit");
}

static void
frameGeneration() {
  using enum ReflexOutOfBandQueueType;
  ReflexState state;
  state.setSleepMode({1, 1, 8333, 0});
  check(!state.planSleep(100'000, true).sleep_us, "first frame before Reflex Sync slept");
  check(state.planSleep(100'000, true).sleep_us == 8333, "missing cap before Reflex Sync");
  state.setReflexSync({1, 0, 16667, 0, 0});
  auto plan = state.planSleep(110'000, true);
  check(!plan.sleep_us && plan.deadline_us == 110'000 && plan.boost_qos, "Reflex Sync did not bypass pacing");
  state.setReflexSync({0, 1, 0, 0, 0});
  check(!state.planSleep(111'000, true).sleep_us, "stale deadline after Reflex Sync");
  check(state.planSleep(111'000, true).sleep_us == 8333, "cap did not resume after Reflex Sync");
  int queue = 0, ignored = 0;
  state.notifyOutOfBandQueue(&ignored, Ignore);
  uint64_t now = 120'000;
  for (auto type : {Render, Present, RenderPresent}) {
    state.notifyOutOfBandQueue(&queue, type);
    check(!state.planSleep(now, true).sleep_us, "out-of-band queue did not bypass pacing");
    state.forgetQueue(&queue);
    check(!state.planSleep(now, true).sleep_us, "stale deadline after forgetting queue");
    check(state.planSleep(now, true).sleep_us == 8333, "ignored or forgotten queue blocked pacing");
    now += 8333;
  }
}

int
main() {
  disabled();
  cap();
  missingCpuSample();
  lowLatency();
  vsync();
  frameGeneration();
  std::puts("passed: Reflex pacing");
}
