// NVAPI, NvAPI_D3D_GetLatency and NV_LATENCY_RESULT_PARAMS_V1::frameReport in nvapi.h. fewer than 64 completed
// frames give all zeroes. the last 64 are in order, newest at index 63. GPU active time excludes idle gaps.
// https://github.com/NVIDIA/nvapi/blob/main/nvapi.h
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "mullion_reflex.hpp"
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

using mullion::ReflexMarkerType;
using mullion::ReflexOutOfBandQueueType;
using mullion::ReflexState;

static void
check(bool ok, const char *what, uint64_t frame = 0) {
  if (!ok) {
    std::printf("failed at frame %llu: %s\n", static_cast<unsigned long long>(frame), what);
    std::exit(1);
  }
}

static void
empty(const ReflexState &state) {
  ReflexState::Reports reports, zero{};
  std::memset(&reports, 0xff, sizeof(reports));
  state.getLatency(reports);
  check(!std::memcmp(&reports, &zero, sizeof(reports)), "partial reports were visible");
}

static void
settings() {
  ReflexState state;
  empty(state);
  check(!state.isTelemetryActive() && !state.recordDriverPresent(10, 20), "active before any calls");
  check(!state.getSleepStatus().low_latency_mode && !state.getSleepStatus().use_game_sleep, "initial sleep status");
  state.setSleepMode({1, 1, 12345, 0});
  auto status = state.getSleepStatus();
  check(state.isTelemetryActive() && status.low_latency_mode && status.sleep_interval_us == 12345, "sleep mode");
  check(!status.use_game_sleep && !status.fs_vrr && !status.cpl_vsync_on, "sleep status before Sleep");
  state.recordSleepCall();
  check(state.getSleepStatus().use_game_sleep, "Sleep was missed");
  state.setSleepMode({});
  check(!state.getSleepStatus().low_latency_mode && !state.getSleepStatus().sleep_interval_us, "disable sleep mode");

  check(!state.isReflexSyncEnabled(), "initial sync");
  state.setReflexSync({1, 0, 16667, -10, 100});
  check(state.isReflexSyncEnabled(), "enable sync");
  state.setReflexSync({0, 0, 8333, 123, 250});
  check(state.isReflexSyncEnabled(), "timing update changed sync");
  state.setReflexSync({0, 1, 0, 0, 0});
  check(!state.isReflexSyncEnabled(), "disable sync");

  int queue = 0, other = 0;
  for (unsigned i = 0; i < 4; ++i) {
    state.notifyOutOfBandQueue(&queue, ReflexOutOfBandQueueType(i));
    check(state.isOutOfBandQueue(&queue) && !state.isOutOfBandQueue(&other), "wrong out-of-band queue");
    check(!state.workToken(&queue) && state.workToken(&other), "work on an out-of-band queue");
    state.forgetQueue(&queue);
    check(!state.isOutOfBandQueue(&queue), "queue address stayed registered after destruction");
  }
}

static void
history() {
  using enum ReflexMarkerType;
  ReflexState state;
  uint64_t last_token = 0;
  for (uint64_t id = 1; id <= 257; ++id) {
    const uint64_t t = id * 1000;
    state.setLatencyMarker(id, SimulationStart, t);
    check(state.isTelemetryActive(), "marker did not activate telemetry");
    state.setLatencyMarker(id, InputSample, t + 1);
    state.setLatencyMarker(id, SimulationEnd, t + 2);
    state.setLatencyMarker(id, RenderSubmitStart, t + 3);
    auto work = state.workToken();
    state.recordGpuWork((t + 20) * 1000, (t + 31) * 1000 + 750, false, work, t + 33);
    state.setLatencyMarker(id, RenderSubmitEnd, t + 4);
    state.setLatencyMarker(id, PresentStart, t + 5);
    state.setLatencyMarker(id, TriggerFlash, t + 6);
    state.setLatencyMarker(id, PcLatencyPing, t + 7);
    for (unsigned i = 9; i <= 12; ++i)
      state.setLatencyMarker(id + 10000, ReflexMarkerType(i), t + 8);
    state.setAsyncFrameMarker(id, SimulationStart, id + 10000, t + 9);
    state.setAsyncFrameMarker(id + 10000, PresentStart, id, t + 10);
    auto token = state.recordDriverPresent(t + 11, t + 12);
    check(token == work && token > last_token, "present token", id);
    last_token = token;
    state.recordGpuWork(1, 9000000000, true, token, t + 13, true);
    state.recordGpuWork(1, 9000000000, false, token, t + 14, true);
    state.recordGpuWork(2000, 1000, false, token, t + 15);
    state.recordGpuWork((t + 41) * 1000, (t + 53) * 1000 + 500, false, 0, t + 55);
    if (id == 64)
      empty(state);
    state.recordGpuWork((t + 80) * 1000, (t + 88) * 1000, true, token, t + 90);
    state.setLatencyMarker(id, PresentEnd, t + 91);
    state.recordGpuWork(1, 9000000000, true, token, t + 92);
    if (id < 64) {
      empty(state);
      continue;
    }
    ReflexState::Reports reports;
    state.getLatency(reports);
    for (unsigned i = 0; i < 64; ++i) {
      auto &r = reports[i];
      auto wanted = id - 63 + i;
      auto base = wanted * 1000;
      check(r.frame_id == wanted, "64-frame order", wanted);
      check(
          r.sim_start_time == base && r.input_sample_time == base + 1 && r.sim_end_time == base + 2,
          "simulation or input", wanted
      );
      check(r.render_submit_start_time == base + 3 && r.render_submit_end_time == base + 4, "render submit", wanted);
      check(r.present_start_time == base + 5 && r.present_end_time == base + 91, "present", wanted);
      check(r.driver_start_time == base + 11 && r.driver_end_time == base + 12, "driver", wanted);
      check(r.os_render_queue_start_time == base + 12 && r.os_render_queue_end_time == base + 90, "queue", wanted);
      check(r.gpu_render_start_time == base + 20 && r.gpu_render_end_time == base + 88, "GPU interval", wanted);
      check(r.gpu_active_render_time_us == 32, "sum of active nanoseconds", wanted);
      check(r.gpu_frame_time_us == (wanted == 1 ? 0u : 1000u), "GPU frame delta", wanted);
    }
  }
}

static void
overlap() {
  using enum ReflexMarkerType;
  ReflexState state;
  for (uint64_t i = 0; i < 64; i += 2) {
    auto a = i * 64, b = a + 64;
    state.setLatencyMarker(a, SimulationStart, 1);
    state.setLatencyMarker(b, SimulationStart, 2);
    state.setLatencyMarker(a, PresentStart, 3);
    auto first = state.recordDriverPresent(4, 5);
    state.setLatencyMarker(a, PresentEnd, 6);
    state.setLatencyMarker(b, PresentStart, 7);
    auto second = state.recordDriverPresent(8, 9);
    state.recordGpuWork(30000, 37000, true, second, 38);
    state.recordGpuWork(10000, 12000, false, first, 39);
    empty(state);
    state.recordGpuWork(14000, 17000, true, first, 40);
    state.recordGpuWork(18000, 21000, false, second, 41);
  }
  ReflexState::Reports reports;
  state.getLatency(reports);
  for (unsigned i = 0; i < reports.size(); ++i) {
    auto &r = reports[i];
    check(r.frame_id == i * 64 && r.sim_start_time == 1 + i % 2, "overlapping markers", i);
    check(r.gpu_active_render_time_us == (i % 2 ? 10u : 5u), "out-of-order feedback", i);
    check(r.present_end_time == (i % 2 ? 0u : 6u), "early present end", i);
  }
}

static void
lateFeedback() {
  using enum ReflexMarkerType;
  ReflexState state;
  for (uint64_t id = 1; id <= 66; id += 2) {
    auto t = id * 50;
    state.setLatencyMarker(id, SimulationStart, t);
    state.setLatencyMarker(id + 1, SimulationStart, t + 1);
    state.setLatencyMarker(id, InputSample, t + 2);
    state.setLatencyMarker(id, RenderSubmitStart, t + 3);
    // no PRESENT_START. the latest game marker belongs to the first frame.
    auto first = state.recordDriverPresent(t + 4, t + 5);
    state.setLatencyMarker(id, RenderSubmitEnd, t + 6);
    state.recordGpuWork(0, 0, true, first, t + 40);
    state.setLatencyMarker(id, PresentEnd, t + 41);

    auto second = state.recordDriverPresent(t + 42, t + 43);
    state.recordGpuWork((t + 55) * 1000, (t + 75) * 1000, true, second, t + 76);
    state.setLatencyMarker(id + 1, RenderSubmitEnd, t + 77);
    state.setLatencyMarker(id + 1, PresentEnd, t + 78);
    state.recordGpuWork((t + 50) * 1000, (t + 65) * 1000, false, second, t + 79);

    // another queue returns the empty present's render times after both reports have been published
    state.recordGpuWork((t + 10) * 1000, (t + 20) * 1000, false, first, t + 80);
    state.recordGpuWork((t + 25) * 1000, (t + 35) * 1000, false, first, t + 81);
    state.recordGpuWork((t + 15) * 1000, (t + 23) * 1000, false, first, t + 82);
  }
  ReflexState::Reports reports;
  state.getLatency(reports);
  for (unsigned i = 0; i < reports.size(); i += 2) {
    const auto &a = reports[i], &b = reports[i + 1];
    auto id = i + 3, t = id * 50;
    check(a.frame_id == id && b.frame_id == id + 1, "fallback frame order", id);
    check(
        a.sim_start_time == t && a.input_sample_time == t + 2 && a.render_submit_start_time == t + 3 &&
            !a.present_start_time && b.sim_start_time == t + 1,
        "markers without PresentStart", id
    );
    check(a.render_submit_end_time == t + 6 && a.present_end_time == t + 41, "late in-flight markers", id);
    check(b.render_submit_end_time == t + 77 && b.present_end_time == t + 78, "late completed markers", id);
    check(a.gpu_render_start_time == t + 10 && a.gpu_render_end_time == t + 35, "empty present", id);
    check(a.gpu_active_render_time_us == 23 && b.gpu_active_render_time_us == 25, "overlapping GPU intervals", id);
    check(a.gpu_frame_time_us == 60 && b.gpu_frame_time_us == 40, "late GPU frame deltas", id);
  }
}

static void
reusedId() {
  using enum ReflexMarkerType;
  ReflexState state;
  for (uint64_t i = 1; i <= 64; ++i) {
    state.setLatencyMarker(0, SimulationStart, i);
    if (i == 1)
      state.setLatencyMarker(0, InputSample, 2);
    state.setLatencyMarker(0, PresentStart, i + 2);
    auto token = state.recordDriverPresent(i + 3, i + 4);
    state.recordGpuWork(0, 0, true, token, i + 5);
    state.setLatencyMarker(0, PresentEnd, i + 6);
  }
  ReflexState::Reports reports;
  state.getLatency(reports);
  for (unsigned i = 0; i < reports.size(); ++i) {
    const auto &r = reports[i];
    check(
        r.sim_start_time == i + 1 && r.present_end_time == i + 7 && r.input_sample_time == (i ? 0u : 2u),
        "reused frame ID", i
    );
  }
}

static void
concurrent() {
  using enum ReflexMarkerType;
  ReflexState state;
  constexpr uint64_t frames = 192;
  std::barrier phase(3);
  uint64_t token = 0;
  std::thread gpu([&] {
    for (uint64_t id = 1; id <= frames; ++id) {
      phase.arrive_and_wait();
      state.recordGpuWork(id * 10000, id * 10000 + 5000, true, token, id * 10 + 6);
      phase.arrive_and_wait();
    }
  });
  std::thread query([&] {
    for (uint64_t id = 1; id <= frames; ++id) {
      phase.arrive_and_wait();
      ReflexState::Reports reports;
      state.getLatency(reports);
      auto last = reports.back().frame_id;
      if (last || id > 64) {
        check(last >= 64 && (last == id || last == id - 1), "concurrent publication", id);
        for (unsigned i = 0; i < reports.size(); ++i) {
          const auto &r = reports[i];
          check(
              r.frame_id == last - 63 + i && r.sim_start_time == r.frame_id * 10 && r.gpu_active_render_time_us == 5,
              "torn report", id
          );
        }
      }
      phase.arrive_and_wait();
    }
  });
  for (uint64_t id = 1; id <= frames; ++id) {
    state.setLatencyMarker(id, SimulationStart, id * 10);
    state.setLatencyMarker(id, PresentStart, id * 10 + 1);
    token = state.recordDriverPresent(id * 10 + 2, id * 10 + 3);
    phase.arrive_and_wait();
    state.setLatencyMarker(id, RenderSubmitEnd, id * 10 + 4);
    state.setLatencyMarker(id, PresentEnd, id * 10 + 5);
    phase.arrive_and_wait();
  }
  gpu.join();
  query.join();
  ReflexState::Reports reports;
  state.getLatency(reports);
  for (const auto &r : reports)
    check(
        r.render_submit_end_time == r.frame_id * 10 + 4 && r.present_end_time == r.frame_id * 10 + 5,
        "lost concurrent markers", r.frame_id
    );
}

static void
cancelledPresent() {
  using enum ReflexMarkerType;
  ReflexState state;
  // 63 completed frames, then a cancelled present ahead of a second swap chain's completed frame
  for (uint64_t id = 1; id <= 63; ++id) {
    state.setLatencyMarker(id, SimulationStart, id * 100);
    state.setLatencyMarker(id, PresentStart, id * 100 + 10);
    auto token = state.recordDriverPresent(id * 100 + 11, id * 100 + 12);
    state.recordGpuWork((id * 100 + 20) * 1000, (id * 100 + 40) * 1000, true, token, id * 100 + 41);
  }
  state.setLatencyMarker(9001, SimulationStart, 6400);
  state.setLatencyMarker(9001, PresentStart, 6410);
  auto cancelled = state.recordDriverPresent(6411, 6412);

  state.setLatencyMarker(64, SimulationStart, 6500);
  state.setLatencyMarker(64, PresentStart, 6510);
  auto second_chain = state.recordDriverPresent(6511, 6512);
  state.recordGpuWork(6520'000, 6540'000, true, second_chain, 6541);

  ReflexState::Reports reports;
  state.getLatency(reports);
  check(reports.back().frame_id == 0, "published past an unsettled present");

  state.cancelPresent(cancelled);
  state.setLatencyMarker(9001, PresentEnd, 6550);
  state.recordGpuWork(6420'000, 6440'000, true, cancelled, 6551);
  state.getLatency(reports);
  check(reports.front().frame_id == 1 && reports.back().frame_id == 64, "cancelled present blocked later reports");
  check(reports.back().gpu_frame_time_us == 200, "cancelled present distorted frame delta");
  for (const auto &r : reports)
    check(r.frame_id != 9001, "cancelled present counted as displayed");

  // cancel a later token out of order, then complete the tokens around it
  state.setLatencyMarker(65, PresentStart, 6600);
  auto before = state.recordDriverPresent(6601, 6602);
  state.setLatencyMarker(9002, PresentStart, 6610);
  auto skipped = state.recordDriverPresent(6611, 6612);
  state.setLatencyMarker(66, PresentStart, 6620);
  auto after = state.recordDriverPresent(6621, 6622);
  state.cancelPresent(skipped);
  state.recordGpuWork(6630'000, 6650'000, true, after, 6651);
  state.recordGpuWork(6605'000, 6625'000, true, before, 6626);
  state.getLatency(reports);
  check(reports[62].frame_id == 65 && reports[63].frame_id == 66, "out-of-order cancellation stalled publish");
}

int
main() {
  settings();
  history();
  overlap();
  lateFeedback();
  reusedId();
  cancelledPresent();
  concurrent();
  std::puts("passed: Reflex state");
}
