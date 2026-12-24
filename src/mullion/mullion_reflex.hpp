// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace mullion {

// NV_LATENCY_MARKER_TYPE and NV_OUT_OF_BAND_CQ_TYPE in nvapi.h
enum class ReflexMarkerType : uint32_t {
  SimulationStart = 0,
  SimulationEnd = 1,
  RenderSubmitStart = 2,
  RenderSubmitEnd = 3,
  PresentStart = 4,
  PresentEnd = 5,
  InputSample = 6,
  TriggerFlash = 7,
  PcLatencyPing = 8,
  OutOfBandRenderSubmitStart = 9,
  OutOfBandRenderSubmitEnd = 10,
  OutOfBandPresentStart = 11,
  OutOfBandPresentEnd = 12,
};

enum class ReflexOutOfBandQueueType : uint32_t { Render = 0, Present = 1, Ignore = 2, RenderPresent = 3 };

struct ReflexSleepMode {
  uint32_t low_latency_mode, low_latency_boost, minimum_interval_us, use_markers_to_optimize;
};

struct ReflexSleepStatus {
  uint32_t low_latency_mode, fs_vrr, cpl_vsync_on, sleep_interval_us, use_game_sleep;
};

struct ReflexSyncParams {
  uint32_t enable, disable, vblank_interval_us;
  int32_t time_in_queue_us;
  uint32_t time_in_queue_us_target;
};

struct ReflexFrameReport {
  uint64_t frame_id, input_sample_time, sim_start_time, sim_end_time;
  uint64_t render_submit_start_time, render_submit_end_time, present_start_time, present_end_time;
  uint64_t driver_start_time, driver_end_time, os_render_queue_start_time, os_render_queue_end_time;
  uint64_t gpu_render_start_time, gpu_render_end_time;
  uint32_t gpu_active_render_time_us, gpu_frame_time_us;
};

class ReflexState {
public:
  // NV_LATENCY_RESULT_PARAMS_V1::frameReport
  using Reports = std::array<ReflexFrameReport, 64>;

  bool
  isTelemetryActive() const {
    return active_.load(std::memory_order_relaxed);
  }

  void setSleepMode(ReflexSleepMode mode);
  ReflexSleepStatus getSleepStatus() const;
  void recordSleepCall();
  void setReflexSync(ReflexSyncParams params);
  bool isReflexSyncEnabled() const;
  void notifyOutOfBandQueue(const void *queue_key, ReflexOutOfBandQueueType type);
  void forgetQueue(const void *queue_key);
  bool isOutOfBandQueue(const void *queue_key) const;

  void setLatencyMarker(uint64_t frame_id, ReflexMarkerType type, uint64_t now_us);
  void setAsyncFrameMarker(uint64_t frame_id, ReflexMarkerType type, uint64_t present_frame_id, uint64_t now_us);

  // capture the upcoming present at submission, before a queue thread can defer encoding past another Present
  uint64_t workToken(const void *queue_key = nullptr) const;
  uint64_t recordDriverPresent(uint64_t driver_start_us, uint64_t driver_end_us);
  void cancelPresent(uint64_t present_token);
  void recordGpuWork(
      uint64_t gpu_start_ns, uint64_t gpu_end_ns, bool is_present, uint64_t present_token, uint64_t cpu_now_us,
      bool out_of_band = false
  );
  void getLatency(Reports &out) const;

private:
  std::atomic<bool> active_ = false;
  mutable std::mutex mutex_;
  ReflexSleepMode mode_{};
  bool use_game_sleep_ = false;
  ReflexSyncParams sync_{};
  bool sync_enabled_ = false;
  std::unordered_map<const void *, ReflexOutOfBandQueueType> queues_;
  struct Marker {
    uint64_t frame_id, present_frame_id, time;
  };
  std::array<Marker, static_cast<unsigned>(ReflexMarkerType::OutOfBandPresentEnd) + 1> async_{};
  Marker ping_{}, flash_{};

  // the application can start simulation of a later frame before it presents this one
  struct Markers {
    ReflexFrameReport report{};
    uint64_t token = 0, sequence = 0;
  };
  static constexpr size_t kFrames = std::tuple_size_v<Reports>;
  std::array<Markers, kFrames> markers_{};
  size_t next_marker_ = 0;
  uint64_t marker_sequence_ = 0;
  Markers *presenting_ = nullptr;

  struct Interval {
    uint64_t start_ns, end_ns;
  };
  struct Frame {
    ReflexFrameReport report{};
    uint64_t token = 0, active_ns = 0, present_end_ns = 0;
    std::vector<Interval> intervals;
    bool ready = false, cancelled = false;
    void addInterval(Interval interval);
  };
  std::array<Frame, kFrames> inflight_{}, completed_{};
  uint64_t next_present_ = 1, next_completion_ = 1;
  uint64_t previous_gpu_end_ = 0;
  size_t count_ = 0, oldest_ = 0;
  Frame &pending(uint64_t token);
  Frame *findFrame(uint64_t token);
  void publish();
};

#ifdef MULLION_REFLEX_DEVICE_DEFINED
// IUnknown belongs to the D3D device on both paths
class ReflexDevice : public IMTLReflexDevice {
protected:
  ReflexState reflex_;

public:
  HRESULT STDMETHODCALLTYPE
  GetSleepStatus(MullionReflexSleepStatus *status) final {
    if (!status)
      return E_POINTER;
    *status = std::bit_cast<MullionReflexSleepStatus>(reflex_.getSleepStatus());
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetSleepMode(const MullionReflexSleepMode *mode) final {
    if (!mode)
      return E_POINTER;
    reflex_.setSleepMode(std::bit_cast<ReflexSleepMode>(*mode));
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetLatencyMarker(uint64_t frame_id, uint32_t type, uint64_t now_us) final {
    reflex_.setLatencyMarker(frame_id, ReflexMarkerType(type), now_us);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetReflexSync(const MullionReflexSyncParams *params) final {
    if (!params)
      return E_POINTER;
    reflex_.setReflexSync(std::bit_cast<ReflexSyncParams>(*params));
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  SetAsyncFrameMarker(uint64_t frame_id, uint32_t type, uint64_t present_frame_id, uint64_t now_us) final {
    reflex_.setAsyncFrameMarker(frame_id, ReflexMarkerType(type), present_frame_id, now_us);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  NotifyOutOfBandCommandQueue(ID3D12CommandQueue *queue, uint32_t type) final {
    if (!queue)
      return E_POINTER;
    reflex_.notifyOutOfBandQueue(queue, ReflexOutOfBandQueueType(type));
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  Sleep() final {
    reflex_.recordSleepCall();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  GetLatency(MullionReflexFrameReport *reports) override {
    if (!reports)
      return E_POINTER;
    ReflexState::Reports frames;
    reflex_.getLatency(frames);
    static_assert(std::tuple_size_v<ReflexState::Reports> == kMullionReflexFrameCount);
    for (size_t i = 0; i < frames.size(); ++i)
      reports[i] = std::bit_cast<MullionReflexFrameReport>(frames[i]);
    return S_OK;
  }
};
#endif

} // namespace mullion
