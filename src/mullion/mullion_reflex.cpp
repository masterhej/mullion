// SPDX-License-Identifier: LGPL-2.1-or-later
#include "mullion_reflex.hpp"
#include <algorithm>
#include <limits>
#include <utility>

namespace mullion {

uint64_t
ReflexRefreshIntervalUs(double seconds) {
  const double us = seconds * 1'000'000 + 0.5;
  return us > 0 && us < static_cast<double>(UINT64_MAX) ? static_cast<uint64_t>(us) : 0;
}

void
ReflexState::setSleepMode(ReflexSleepMode mode) {
  std::lock_guard lock(mutex_);
  if (mode.minimum_interval_us != mode_.minimum_interval_us)
    next_cap_deadline_us_ = 0;
  if (mode.minimum_interval_us != mode_.minimum_interval_us || mode.low_latency_mode != mode_.low_latency_mode)
    last_planned_sleep_us_ = 0;
  mode_ = mode;
  active_.store(true, std::memory_order_relaxed);
}

ReflexSleepStatus
ReflexState::getSleepStatus() const {
  std::lock_guard lock(mutex_);
  auto interval = last_planned_sleep_us_ ? last_planned_sleep_us_ : mode_.minimum_interval_us;
  return {mode_.low_latency_mode, 0, 0, interval, use_game_sleep_};
}

void
ReflexState::recordSleepCall() {
  planSleep(0, false);
}

void
ReflexState::recordPresentPacing(uint32_t sync_interval, uint64_t wait_credit_us, uint64_t refresh_interval_us) {
  std::lock_guard lock(mutex_);
  last_sync_interval_ = sync_interval;
  last_refresh_interval_us_ = refresh_interval_us;
  wait_credit_us_ += std::min(wait_credit_us, UINT64_MAX - wait_credit_us_);
}

ReflexSleepPlan
ReflexState::planSleep(uint64_t now_us, bool pacing_enabled) {
  std::lock_guard lock(mutex_);
  use_game_sleep_ = true;
  active_.store(true, std::memory_order_relaxed);
  if (!pacing_enabled)
    return {0, now_us, false};

  const auto credit = std::exchange(wait_credit_us_, 0);
  last_planned_sleep_us_ = 0;
  const bool boost = mode_.low_latency_boost != 0;
  // Frame Generation owns the cadence until both Reflex Sync and its render/present queues are gone.
  if (sync_enabled_ || std::any_of(queues_.begin(), queues_.end(), [](const auto &queue) {
        return queue.second != ReflexOutOfBandQueueType::Ignore;
      })) {
    next_cap_deadline_us_ = 0;
    return {0, now_us, boost};
  }
  const uint64_t interval = mode_.minimum_interval_us;
  if (!mode_.low_latency_mode && !interval)
    return {0, now_us, false};

  // early frames keep the cadence. the first frame and any missed deadline anchor it to now.
  uint64_t cap_delay = 0;
  if (interval) {
    const auto target = std::max(now_us, next_cap_deadline_us_);
    cap_delay = target - now_us;
    next_cap_deadline_us_ = target + std::min(interval, UINT64_MAX - target);
  }

  // a wait in Present already counts against the absolute cap. deduct it once from the longer of GPU and vblank.
  uint64_t ll_delay = 0;
  if (mode_.low_latency_mode && cpu_ema_us_ > 0) {
    uint64_t target = gpu_ema_us_;
    if (last_sync_interval_ && last_refresh_interval_us_) {
      auto refresh = std::min(last_refresh_interval_us_, UINT64_MAX / last_sync_interval_);
      target = std::max(target, refresh * last_sync_interval_);
    }
    const uint64_t budget = cpu_ema_us_ + 750 + overshoot_ema_us_;
    if (target > budget && target - budget > credit)
      ll_delay = target - budget - credit;
  }
  auto delay = std::min<uint64_t>(std::max(cap_delay, ll_delay), 250'000);
  delay = std::min(delay, UINT64_MAX - now_us);
  last_planned_sleep_us_ = static_cast<uint32_t>(delay);
  return {delay, now_us + delay, boost};
}

void
ReflexState::recordSleepCompleted(uint64_t deadline_us, uint64_t wake_us) {
  std::lock_guard lock(mutex_);
  // bound the contribution of a descheduled thread to the next frame's safety margin.
  auto late = wake_us > deadline_us ? wake_us - deadline_us : 0;
  overshoot_ema_us_ = (7 * overshoot_ema_us_ + std::min<uint64_t>(late, 4'000)) / 8;
}

void
ReflexState::setReflexSync(ReflexSyncParams params) {
  std::lock_guard lock(mutex_);
  sync_ = params;
  if (params.enable || params.disable)
    sync_enabled_ = !params.disable;
}

bool
ReflexState::isReflexSyncEnabled() const {
  std::lock_guard lock(mutex_);
  return sync_enabled_;
}

void
ReflexState::notifyOutOfBandQueue(const void *queue_key, ReflexOutOfBandQueueType type) {
  if (!queue_key || type > ReflexOutOfBandQueueType::RenderPresent)
    return;
  std::lock_guard lock(mutex_);
  queues_[queue_key] = type;
}

void
ReflexState::forgetQueue(const void *queue_key) {
  std::lock_guard lock(mutex_);
  queues_.erase(queue_key);
}

bool
ReflexState::isOutOfBandQueue(const void *queue_key) const {
  std::lock_guard lock(mutex_);
  return queues_.contains(queue_key);
}

void
ReflexState::setAsyncFrameMarker(uint64_t frame_id, ReflexMarkerType type, uint64_t present_frame_id, uint64_t now_us) {
  if (type > ReflexMarkerType::OutOfBandPresentEnd)
    return;
  std::lock_guard lock(mutex_);
  active_.store(true, std::memory_order_relaxed);
  async_[static_cast<unsigned>(type)] = {frame_id, present_frame_id, now_us};
}

void
ReflexState::setLatencyMarker(uint64_t frame_id, ReflexMarkerType type, uint64_t now_us) {
  if (type >= ReflexMarkerType::OutOfBandRenderSubmitStart) {
    setAsyncFrameMarker(frame_id, type, frame_id, now_us);
    return;
  }
  std::lock_guard lock(mutex_);
  active_.store(true, std::memory_order_relaxed);
  if (type == ReflexMarkerType::PcLatencyPing || type == ReflexMarkerType::TriggerFlash) {
    (type == ReflexMarkerType::PcLatencyPing ? ping_ : flash_) = {frame_id, frame_id, now_us};
    return;
  }

  auto it = std::find_if(markers_.begin(), markers_.end(), [frame_id](const Markers &m) {
    return m.sequence && m.report.frame_id == frame_id;
  });
  const bool starts_frame = type == ReflexMarkerType::SimulationStart || type == ReflexMarkerType::PresentStart;
  if (it == markers_.end() || (it->token && starts_frame)) {
    if (it == markers_.end()) {
      if (type == ReflexMarkerType::PresentEnd)
        return;
      it = markers_.begin() + next_marker_;
      next_marker_ = (next_marker_ + 1) % kFrames;
    }
    if (presenting_ == &*it)
      presenting_ = nullptr;
    *it = {};
    it->report.frame_id = frame_id;
  }
  // Present can return after the GPU work completes. late markers still name this token.
  auto frame = it->token ? findFrame(it->token) : nullptr;
  if (it->token && !frame)
    return;
  it->sequence = ++marker_sequence_;
  auto &report = frame ? frame->report : it->report;
  switch (type) {
  case ReflexMarkerType::SimulationStart:
    report.sim_start_time = now_us;
    break;
  case ReflexMarkerType::SimulationEnd:
    report.sim_end_time = now_us;
    break;
  case ReflexMarkerType::RenderSubmitStart:
    report.render_submit_start_time = now_us;
    break;
  case ReflexMarkerType::RenderSubmitEnd:
    report.render_submit_end_time = now_us;
    break;
  case ReflexMarkerType::PresentStart:
    report.present_start_time = now_us;
    presenting_ = &*it;
    break;
  case ReflexMarkerType::PresentEnd:
    report.present_end_time = now_us;
    break;
  case ReflexMarkerType::InputSample:
    report.input_sample_time = now_us;
    break;
  default:
    break;
  }
}

uint64_t
ReflexState::workToken(const void *queue_key) const {
  if (!isTelemetryActive())
    return 0;
  std::lock_guard lock(mutex_);
  return queues_.contains(queue_key) ? 0 : next_present_;
}

ReflexState::Frame &
ReflexState::pending(uint64_t token) {
  if (token - next_completion_ >= kFrames) {
    next_completion_ = token - kFrames + 1;
    publish();
  }
  auto &frame = inflight_[token % kFrames];
  if (frame.token != token) {
    frame = {};
    frame.token = token;
  }
  return frame;
}

ReflexState::Frame *
ReflexState::findFrame(uint64_t token) {
  auto &pending = inflight_[token % kFrames];
  if (pending.token == token && !pending.cancelled)
    return &pending;
  for (auto &frame : completed_)
    if (frame.token == token)
      return &frame;
  return nullptr;
}

uint64_t
ReflexState::recordDriverPresent(uint64_t driver_start_us, uint64_t driver_end_us) {
  if (!isTelemetryActive())
    return 0;
  std::lock_guard lock(mutex_);
  const auto token = next_present_++;
  auto &report = pending(token).report;
  if (!presenting_) {
    // some games omit PRESENT_START. simulation may already have started on another frame.
    for (auto &marker : markers_)
      if (!marker.token && marker.sequence && (!presenting_ || marker.sequence > presenting_->sequence))
        presenting_ = &marker;
  }
  if (presenting_) {
    // a command buffer can have completed before Present
    auto start = report.gpu_render_start_time, end = report.gpu_render_end_time;
    auto active = report.gpu_active_render_time_us;
    report = presenting_->report;
    report.gpu_active_render_time_us = active;
    report.gpu_render_start_time = start;
    report.gpu_render_end_time = end;
    presenting_->token = token;
    presenting_ = nullptr;
  }
  report.driver_start_time = driver_start_us;
  report.driver_end_time = driver_end_us;
  report.os_render_queue_start_time = driver_end_us;
  return token;
}

static uint32_t
duration(uint64_t us) {
  return static_cast<uint32_t>(std::min<uint64_t>(us, std::numeric_limits<uint32_t>::max()));
}

void
ReflexState::Frame::addInterval(Interval interval) {
  // queues can run concurrently. keep the disjoint spans so a late buffer counts neither overlaps nor idle gaps.
  auto first =
      std::lower_bound(intervals.begin(), intervals.end(), interval.start_ns, [](Interval span, uint64_t start) {
        return span.end_ns < start;
      });
  auto last = first;
  while (last != intervals.end() && last->start_ns <= interval.end_ns) {
    interval.start_ns = std::min(interval.start_ns, last->start_ns);
    interval.end_ns = std::max(interval.end_ns, last->end_ns);
    active_ns -= last->end_ns - last->start_ns;
    ++last;
  }
  active_ns += interval.end_ns - interval.start_ns;
  intervals.insert(intervals.erase(first, last), interval);
  report.gpu_render_start_time = intervals.front().start_ns / 1000;
  report.gpu_render_end_time = intervals.back().end_ns / 1000;
  report.gpu_active_render_time_us = duration(active_ns / 1000);
}

void
ReflexState::cancelPresent(uint64_t present_token) {
  if (!present_token)
    return;
  std::lock_guard lock(mutex_);
  if (present_token >= next_present_ || present_token < next_completion_)
    return;
  auto &frame = inflight_[present_token % kFrames];
  if (frame.token != present_token || frame.ready || frame.cancelled)
    return;
  frame.cancelled = true;
  publish();
}

void
ReflexState::recordGpuWork(
    uint64_t gpu_start_ns, uint64_t gpu_end_ns, bool is_present, uint64_t present_token, uint64_t cpu_now_us,
    bool out_of_band
) {
  if (out_of_band || !isTelemetryActive() || (is_present && !present_token))
    return;
  std::lock_guard lock(mutex_);
  const auto token = present_token ? present_token : next_completion_;
  if (token > next_present_ || (is_present && token == next_present_))
    return;
  // an empty present has no GPU timestamp to bound late work from another queue
  auto frame = token < next_completion_ ? findFrame(token) : &pending(token);
  if (!frame || frame->cancelled || (frame->ready && is_present) ||
      (frame->present_end_ns && gpu_end_ns > frame->present_end_ns))
    return;
  if (gpu_start_ns && gpu_end_ns > gpu_start_ns) {
    frame->addInterval({gpu_start_ns, gpu_end_ns});
    if (is_present && frame->report.gpu_render_end_time)
      frame->present_end_ns = gpu_end_ns;
  }
  if (is_present) {
    frame->report.os_render_queue_end_time = cpu_now_us;
    frame->ready = true;
    publish();
  }
}

void
ReflexState::updatePacing(const ReflexFrameReport &report) {
  auto smooth = [](uint64_t &estimate, uint32_t sample) {
    if (sample)
      estimate = estimate ? (7 * estimate + sample) / 8 : sample;
  };
  // blocking inside Present already contributes wait credit.
  auto end = report.present_start_time ? report.present_start_time : report.driver_start_time;
  if (!end)
    end = report.driver_end_time;
  if (report.sim_start_time && end > report.sim_start_time)
    smooth(cpu_ema_us_, duration(end - report.sim_start_time));

  auto gpu = report.gpu_active_render_time_us;
  if (!gpu && count_) {
    auto previous = completed_[(oldest_ + count_ - 1) % kFrames].report.gpu_render_end_time;
    if (previous && report.gpu_render_end_time > previous)
      gpu = duration(report.gpu_render_end_time - previous);
  }
  smooth(gpu_ema_us_, gpu);
}

void
ReflexState::publish() {
  // Metal feedback can arrive in a different order from submission
  while (next_completion_ < next_present_) {
    auto &frame = inflight_[next_completion_ % kFrames];
    if (frame.token != next_completion_ || (!frame.ready && !frame.cancelled))
      break;
    if (!frame.cancelled) {
      updatePacing(frame.report);
      auto &slot = completed_[(oldest_ + count_) % kFrames];
      if (count_ == kFrames) {
        previous_gpu_end_ = slot.report.gpu_render_end_time;
        oldest_ = (oldest_ + 1) % kFrames;
      } else {
        ++count_;
      }
      slot = std::move(frame);
    }
    frame = {};
    ++next_completion_;
  }
}

void
ReflexState::getLatency(Reports &out) const {
  std::lock_guard lock(mutex_);
  if (count_ < kFrames) {
    out = {};
    return;
  }
  // late feedback for an empty present can change both its delta and the following frame's
  auto previous = previous_gpu_end_;
  for (size_t i = 0; i < kFrames; ++i) {
    auto &report = out[i];
    report = completed_[(oldest_ + i) % kFrames].report;
    if (previous && report.gpu_render_end_time > previous)
      report.gpu_frame_time_us = duration(report.gpu_render_end_time - previous);
    previous = report.gpu_render_end_time;
  }
}

} // namespace mullion
