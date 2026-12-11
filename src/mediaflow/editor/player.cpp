// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/player.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/playback_clock.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player_graph.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/hal/audio_output.hpp"

namespace mediaflow::editor {
namespace {

using Clock = std::chrono::steady_clock;
using core::StageStatus;
using core::Status;
using core::VideoResult;
using core::VideoToken;

// 停播、自然结束与析构时的默认在途排空上限：只保护异常路径，不参与常规节拍。
constexpr std::chrono::milliseconds kDefaultDrainTimeout{2000};
// 暂停态定位的默认单帧刷新上限。
constexpr std::chrono::milliseconds kDefaultRefreshTimeout{2000};
constexpr std::size_t kAdmissionCapacity = 4;
// 持续严重过载时的保底刷新间隔（连续跳过达到该帧数后，下一帧关闭早停强制上屏，避免冻屏）。
constexpr std::size_t kMaxConsecutiveSkips = 4;
// 音频预渲染块长度：20ms @ 48kHz = 960 帧；开播预填 8 块 = 160ms（WASAPI 启动首填 40ms 后仍留 120ms 余量）。
constexpr std::int64_t kAudioBlockFrames = 960;
constexpr std::size_t kAudioPrerollBlocks = 8;
// 启用音频时驱动线程水位巡检的最大间隔（硬件回调严格无锁，不碰驱动锁）。
constexpr std::chrono::milliseconds kAudioPollInterval{10};

struct PlayerCommand {
  enum class Kind : std::uint8_t {
    play,
    pause,
    seek,
    begin_scrub,
    end_scrub,
    stop,
    set_loop,
    rebuild,
    shutdown,
  };

  Kind kind = Kind::play;
  std::chrono::nanoseconds position{0};
  bool flag = false;
  PlayerContent content;
  Status status{};
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
};

struct ScrubSample {
  std::chrono::steady_clock::time_point at{};
  std::chrono::nanoseconds position{0};
};

bool trace_scrub_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MEDIAFLOW_TRACE_SCRUB");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 驱动线程控制通道：由 Impl 独占强引用，PlayerSession 仅持 weak_ptr。
// 当停机排空超时并将 Session 移交后台回收时，Impl 析构使 weak_ptr 失效，
// 仍在途的协程结束时不会触碰已销毁的驱动锁与命令队列。
struct ControlChannel {
  std::mutex mutex;
  std::condition_variable signal;
  std::deque<std::shared_ptr<PlayerCommand>> commands;
  bool quit = false;
  bool refill_requested = false;
  bool scrub_pending = false;
  std::chrono::nanoseconds scrub_target{0};
  ScrubOptions scrub_options{};
  std::deque<ScrubSample> scrub_history;

  void request_refill() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (quit) {
        return;
      }
      refill_requested = true;
    }
    signal.notify_all();
  }
};

struct RefreshCompletion {
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
  VideoResult result;
};

// 播放会话共享壳：承载所有会被在途无主协程访问的对象（图、时钟、状态原子量与在途计数）。
// 注意：本结构刻意不持有 EditorRuntime 与 VideoSurface 的 shared_ptr；这两者的所有权仅留在
// Impl（正常同步拆除路径）或独立收尸线程（超时兜底路径）中，从而保证 ThreadPoolExecutor
// 绝不会在自己的工作线程上析构（避免 worker.join() 自死锁）。
struct PlayerSession {
  PlayerSession(EditorRuntime& rt, VideoSurface& surf, bool enable_audio,
                std::weak_ptr<ControlChannel> ctrl, std::shared_ptr<PlayerGraph> shared_graph = {})
      : surface(&surf),
        transport(rt.control),
        owns_graph(shared_graph == nullptr),
        graph(shared_graph ? std::move(shared_graph)
                           : std::make_shared<PlayerGraph>(rt, surf, enable_audio)),
        control(std::move(ctrl)) {}

  VideoSurface* surface = nullptr;
  // Transport 内部持有 EpochSource（CancelView 指向其原子量），放进 PlayerSession
  // 确保超时转交后台回收时所有在途 token 的 CancelView 始终有效。
  core::Transport transport;
  // 统一自适应主时钟：有真实硬件音频回调时自动由声卡主时钟接管，断流/无音频无缝回落墙钟。
  core::PlaybackClock clock;
  bool owns_graph = true;
  std::shared_ptr<PlayerGraph> graph;
  std::weak_ptr<ControlChannel> control;

  std::atomic<std::size_t> consecutive_skipped{0};
  std::atomic<bool> failed{false};

  std::mutex in_flight_mutex;
  std::condition_variable in_flight_cv;
  std::size_t video_tokens_in_flight = 0;
  std::size_t refresh_in_flight = 0;
  bool audio_in_flight = false;

  std::size_t total_in_flight_locked() const noexcept {
    return video_tokens_in_flight + refresh_in_flight + (audio_in_flight ? 1U : 0U);
  }

  bool wait_all_drained(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(in_flight_mutex);
    return in_flight_cv.wait_for(lock, timeout,
                                 [this] { return total_in_flight_locked() == 0; });
  }

  void wait_all_drained_forever() {
    std::unique_lock<std::mutex> lock(in_flight_mutex);
    in_flight_cv.wait(lock, [this] { return total_in_flight_locked() == 0; });
  }

  // 只能在 total_in_flight == 0 之后调用：先按模式拆图（释放图内阶段缓存的纹理句柄）或仅卸下预览汇点，
  // 再回调输出面释放渲染器纹理池。
  void teardown_after_drain(bool call_surface_destroy,
                            bool preserve_shared_graph = false) noexcept {
    if (graph != nullptr) {
      if (preserve_shared_graph && !owns_graph) {
        graph->video().detach_sink();
        if (graph->audio() != nullptr) {
          graph->audio()->detach_sink();
        }
      } else {
        graph->shutdown();
      }
      graph.reset();
    }
    if (call_surface_destroy && surface != nullptr) {
      surface->on_flow_destroy();
    }
    surface = nullptr;
  }
};

enum class InFlightKind : std::uint8_t { video_token, refresh, audio_block };

// 统一在途守卫：覆盖 run_token / run_refresh / run_audio_block 三条无主协程路径。
// 在派发前同步构造递增计数，协程退出或析构时必然归还计数并唤醒排空等待者。
class InFlightGuard {
 public:
  InFlightGuard() noexcept = default;

  InFlightGuard(std::shared_ptr<PlayerSession> session, InFlightKind kind) noexcept
      : session_(std::move(session)), kind_(kind) {
    if (!session_) {
      return;
    }
    std::lock_guard<std::mutex> lock(session_->in_flight_mutex);
    switch (kind_) {
      case InFlightKind::video_token:
        ++session_->video_tokens_in_flight;
        break;
      case InFlightKind::refresh:
        ++session_->refresh_in_flight;
        break;
      case InFlightKind::audio_block:
        session_->audio_in_flight = true;
        break;
    }
  }

  InFlightGuard(InFlightGuard&& other) noexcept
      : session_(std::move(other.session_)), kind_(other.kind_) {}

  InFlightGuard& operator=(InFlightGuard&& other) noexcept {
    if (this != &other) {
      release();
      session_ = std::move(other.session_);
      kind_ = other.kind_;
    }
    return *this;
  }

  ~InFlightGuard() { release(); }

  InFlightGuard(const InFlightGuard&) = delete;
  InFlightGuard& operator=(const InFlightGuard&) = delete;

  void release() noexcept {
    if (!session_) {
      return;
    }
    // 持有局部强引用直至解锁并通知完成，保证 in_flight_mutex / in_flight_cv 全程存活。
    std::shared_ptr<PlayerSession> session = std::move(session_);
    {
      std::lock_guard<std::mutex> lock(session->in_flight_mutex);
      switch (kind_) {
        case InFlightKind::video_token:
          if (session->video_tokens_in_flight > 0) {
            --session->video_tokens_in_flight;
          }
          break;
        case InFlightKind::refresh:
          if (session->refresh_in_flight > 0) {
            --session->refresh_in_flight;
          }
          break;
        case InFlightKind::audio_block:
          session->audio_in_flight = false;
          break;
      }
    }
    session->in_flight_cv.notify_all();
  }

 private:
  std::shared_ptr<PlayerSession> session_;
  InFlightKind kind_ = InFlightKind::video_token;
};

struct OrphanedSession {
  // 析构顺序要求：session 先于 surface_owner 与 runtime 拆除释放。
  std::shared_ptr<EditorRuntime> runtime;
  std::shared_ptr<VideoSurface> surface_owner;
  bool owns_surface = false;
  std::shared_ptr<PlayerSession> session;
};

// 极端驱动/内核卡死兜底：独立于线程池的后台回收线程，等在途协程真正归零后按序拆除图、
// 输出面与运行时；正常路径不会创建任何收尸线程。
void retire_orphaned_session(OrphanedSession orphan) {
  std::thread([state = std::move(orphan)]() mutable {
    if (state.session) {
      state.session->wait_all_drained_forever();
      state.session->teardown_after_drain(state.owns_surface);
      state.session.reset();
    }
    state.surface_owner.reset();
    state.runtime.reset();
  }).detach();
}

core::Task<void> run_token(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                           VideoToken token, core::TokenAdmission::Slot slot) {
  VideoResult result = co_await session->graph->video().execute(token);
  slot.release();

  if (result.status == StageStatus::ok) {
    session->consecutive_skipped.store(0, std::memory_order_relaxed);
  } else if (result.status == StageStatus::skipped) {
    session->consecutive_skipped.fetch_add(1, std::memory_order_relaxed);
  } else if (result.status == StageStatus::failed) {
    session->failed.store(true, std::memory_order_relaxed);
  }

  std::shared_ptr<ControlChannel> ctrl = session->control.lock();
  session.reset();
  guard.release();
  if (ctrl) {
    ctrl->request_refill();
  }
  co_return;
}

core::Task<void> run_refresh(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                             VideoToken token, std::shared_ptr<RefreshCompletion> completion) {
  VideoResult result = co_await session->graph->video().execute(token);
  {
    std::lock_guard<std::mutex> lock(completion->mutex);
    completion->result = std::move(result);
    completion->done = true;
  }
  completion->signal.notify_all();
  session.reset();
  guard.release();
  co_return;
}

core::Task<void> run_audio_block(std::shared_ptr<PlayerSession> session, InFlightGuard guard,
                                 core::AudioRequest request) {
  core::AudioResult result = co_await session->graph->audio()->flow().execute(request);
  if (result.status == StageStatus::failed) {
    session->failed.store(true, std::memory_order_relaxed);
  }
  std::shared_ptr<ControlChannel> ctrl = session->control.lock();
  session.reset();
  guard.release();
  // 写完一块后立刻触发下一轮水位检查，尽快把 SPSC 环缓填满到目标水位。
  if (result.status == StageStatus::ok && ctrl) {
    ctrl->request_refill();
  }
  co_return;
}

}  // namespace

class MediaFlowPlayer::Impl {
 public:
  Impl(std::shared_ptr<EditorRuntime> runtime, VideoSurface& surface, PlayerContent content,
       std::shared_ptr<PlayerGraph> shared_graph, hal::IAudioOutput* audio_output,
       std::shared_ptr<VideoSurface> surface_owner,
       std::shared_ptr<hal::IAudioOutput> audio_output_owner,
       std::chrono::milliseconds drain_timeout, std::chrono::milliseconds refresh_timeout)
      : runtime_(std::move(runtime)),
        surface_owner_(std::move(surface_owner)),
        audio_output_owner_(std::move(audio_output_owner)),
        audio_output_(audio_output),
        drain_timeout_(drain_timeout.count() > 0 ? drain_timeout : kDefaultDrainTimeout),
        refresh_timeout_(refresh_timeout.count() > 0 ? refresh_timeout : kDefaultRefreshTimeout),
        content_(std::move(content)),
        control_(std::make_shared<ControlChannel>()),
        session_(std::make_shared<PlayerSession>(*runtime_, surface, audio_output != nullptr,
                                                 control_, std::move(shared_graph))),
        admission_(kAdmissionCapacity),
        transport_(session_->transport),
        pump_(admission_, runtime_->clock,
              [this](VideoToken token, core::TokenAdmission::Slot slot) {
                issue(std::move(token), std::move(slot));
              }) {
    duration_ns_.store(content_.duration.count(), std::memory_order_relaxed);
    // 严重迟到早停阈值：超过 2 帧间隔时后半段 Stage（色转/上传/合成）与预览汇点短路跳过。
    normal_drop_threshold_ = runtime_->clock.frame_interval() * 2;
  }

  ~Impl() { static_cast<void>(shutdown(false)); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  Status initialize() {
    if (session_->surface != nullptr) {
      if (const Status sink_ok = session_->graph->video().attach_preview_sink(*session_->surface);
          !sink_ok.ok()) {
        return sink_ok;
      }
    }
    if (audio_output_ != nullptr && session_->graph->audio() != nullptr) {
      if (const Status a_sink = session_->graph->audio()->attach_realtime_sink(); !a_sink.ok()) {
        return a_sink;
      }
    }
    const core::VideoFlowUpdateResult result = session_->graph->compile(content_);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    if (audio_output_ != nullptr && session_->graph->audio() != nullptr) {
      const core::AudioFormat fmt = session_->graph->audio()->format();
      const Status opened =
          audio_output_->open(hal::AudioOutputConfig{fmt.sample_rate, fmt.channel_count});
      if (!opened.ok()) {
        return opened;
      }
      audio_device_open_ = true;
      audio_channels_ = fmt.channel_count;
    }
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    if (!session_->owns_graph) {
      // 复用既有热图切回预览时，用 barrier 复位 Reader/Decoder 状态并解除此前可能的打断标志。
      static_cast<void>(sync_epoch(state.epoch, state.playhead));
    }
    publish();
    return {};
  }

  void start() {
    driver_ = std::thread([this] { run(); });
    driver_id_.store(driver_.get_id(), std::memory_order_release);
    // 激活播放器即自动向独立后台 mf-prewarm 线程异步投递首拍预热（不阻塞主线程，避免首拍冷开）。
    if (session_ && session_->graph) {
      static_cast<void>(session_->graph->video().prepare(
          snapshot().playhead, /*direction=*/1, /*wait_ready=*/false));
    }
  }

  Status prepare(PrepareOptions options) {
    if (shut_down_ || !session_ || !session_->graph) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds dur = duration();
    std::chrono::nanoseconds target = options.position.value_or(snapshot().playhead);
    if (target < std::chrono::nanoseconds::zero()) {
      target = std::chrono::nanoseconds::zero();
    } else if (dur > std::chrono::nanoseconds::zero() && target > dur) {
      target = dur;
    }
    return session_->graph->video().prepare(target, /*direction=*/1, options.wait_ready);
  }

  Status play() { return submit(PlayerCommand::Kind::play); }
  Status pause() { return submit(PlayerCommand::Kind::pause); }
  Status stop() { return submit(PlayerCommand::Kind::stop); }
  Status set_loop(bool enabled) { return submit(PlayerCommand::Kind::set_loop, {}, enabled); }

  Status seek(std::chrono::nanoseconds position) {
    return submit(PlayerCommand::Kind::seek, position);
  }

  Status begin_scrub() { return submit(PlayerCommand::Kind::begin_scrub); }

  Status scrub_to(std::chrono::nanoseconds position, ScrubOptions options) {
    const std::chrono::nanoseconds dur{duration_ns_.load(std::memory_order_relaxed)};
    if (dur <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds clamped =
        std::clamp(position, std::chrono::nanoseconds::zero(), dur);
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (control_->quit) {
        return core::ErrorCode::shutting_down;
      }
      const Clock::time_point sample_now = Clock::now();
      control_->scrub_pending = true;
      control_->scrub_target = clamped;
      control_->scrub_options = options;
      control_->scrub_history.push_back(ScrubSample{sample_now, clamped});
      // 保留最近 ~150ms 的真实 UI 采样窗口，用于独立于解码耗时稳定估算拖动速度。
      while (control_->scrub_history.size() > 2 &&
             (sample_now - control_->scrub_history[1].at) > std::chrono::milliseconds(150)) {
        control_->scrub_history.pop_front();
      }
      if (control_->scrub_history.size() > 64) {
        control_->scrub_history.pop_front();
      }
    }
    control_->signal.notify_all();
    return {};
  }

  Status end_scrub(std::optional<std::chrono::nanoseconds> final_position) {
    return submit(PlayerCommand::Kind::end_scrub,
                  final_position.value_or(std::chrono::nanoseconds::zero()),
                  final_position.has_value());
  }

  Status rebuild(PlayerContent content) {
    return submit(PlayerCommand::Kind::rebuild, {}, false, std::move(content));
  }

  Status set_volume(float volume) noexcept {
    master_volume_.store(volume < 0.0F ? 0.0F : volume, std::memory_order_relaxed);
    return {};
  }

  Status set_mute(bool mute) noexcept {
    master_muted_.store(mute, std::memory_order_relaxed);
    return {};
  }

  void set_progress_callback(MediaFlowPlayer::ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    progress_callback_ = std::move(callback);
    has_last_progress_ = false;
  }

  core::TransportSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    return published_;
  }

  bool loop_enabled() const noexcept { return loop_.load(std::memory_order_relaxed); }

  std::chrono::nanoseconds duration() const noexcept {
    return std::chrono::nanoseconds{duration_ns_.load(std::memory_order_relaxed)};
  }

  Status shutdown(bool preserve_shared_graph = false) {
    if (shut_down_) {
      return shutdown_status_;
    }
    shut_down_ = true;

    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      control_->quit = true;
      for (const std::shared_ptr<PlayerCommand>& pending : control_->commands) {
        {
          std::lock_guard<std::mutex> pending_lock(pending->mutex);
          pending->status = core::ErrorCode::shutting_down;
          pending->done = true;
        }
        pending->signal.notify_all();
      }
      control_->commands.clear();
    }
    control_->signal.notify_all();
    if (driver_.joinable()) {
      driver_.join();
    }

    // 停机排空顺序：
    // 1. 停音频设备硬件回调并关闭音频设备（音频协程不碰 audio_output_，停回调后关闭安全）；
    // 2. 停泵 -> 递增代次触发 CancelView -> 全链路主动打断（汇点/视频Reader/预取器/音频Reader）；
    // 3. 关准入并等待所有在途协程（run_token / run_refresh / run_audio_block）归零；
    // 4. 归零则同步拆图并回调 on_flow_destroy；极端超时则移交独立后台收尸线程，严禁强拆 UAF。
    stop_audio_output();
    if (audio_device_open_ && audio_output_ != nullptr) {
      audio_output_->close();
      audio_device_open_ = false;
    }

    pump_.stop();
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
    sync_clock(stopped);
    if (session_ && session_->graph != nullptr) {
      session_->graph->abort_in_flight(/*permanent=*/true);
    }
    admission_.close();

    const bool drained = session_ ? session_->wait_all_drained(drain_timeout_) : true;
    if (drained) {
      static_cast<void>(admission_.wait_for_drain(drain_timeout_));
      if (session_) {
        session_->teardown_after_drain(/*call_surface_destroy=*/true, preserve_shared_graph);
        session_.reset();
      }
      surface_owner_.reset();
      audio_output_owner_.reset();
      audio_output_ = nullptr;
      runtime_.reset();
      shutdown_status_ = {};
      return shutdown_status_;
    }

    OrphanedSession orphan;
    orphan.runtime = std::move(runtime_);
    orphan.surface_owner = std::move(surface_owner_);
    orphan.owns_surface = orphan.surface_owner != nullptr;
    orphan.session = std::move(session_);
    if (!orphan.owns_surface && orphan.session) {
      // 非托管裸引用 Surface：detach 返回后宿主可能销毁它，后台线程不再回调 on_flow_destroy。
      orphan.session->surface = nullptr;
    }
    audio_output_owner_.reset();
    audio_output_ = nullptr;
    retire_orphaned_session(std::move(orphan));

    shutdown_status_ = core::ErrorCode::timeout;
    return shutdown_status_;
  }

 private:
  // 音频设备硬件回调（严格无锁、无分配、无协程）：只读 SPSC 环缓并更新主时钟。
  static void audio_fill_callback(void* user, std::span<float> interleaved_out) noexcept {
    auto* self = static_cast<Impl*>(user);
    if (self == nullptr || !self->session_ || self->session_->graph == nullptr ||
        self->session_->graph->audio() == nullptr ||
        self->session_->graph->audio()->ring() == nullptr) {
      std::fill(interleaved_out.begin(), interleaved_out.end(), 0.0F);
      return;
    }
    const std::size_t consumed =
        self->session_->graph->audio()->ring()->read_or_silence(interleaved_out);
    const std::uint32_t channels = self->audio_channels_;
    const std::size_t requested_frames =
        channels > 0 ? (interleaved_out.size() / static_cast<std::size_t>(channels)) : 0;
    // 流尾排空阶段（audio_eos_==true）：环缓读空后补发的静音正把硬件缓冲中最后那段
    // device_latency 的真声音推出扬声器，按硬件实际拉走帧数推进时钟至时间线终点。
    const std::size_t clock_frames =
        self->audio_eos_.load(std::memory_order_acquire)
            ? std::max(consumed, requested_frames)
            : consumed;
    const std::chrono::nanoseconds latency =
        self->audio_output_ != nullptr ? self->audio_output_->device_latency()
                                       : std::chrono::nanoseconds::zero();
    self->session_->clock.on_audio_consumed(clock_frames, latency);
  }

  bool audio_enabled() const noexcept {
    return audio_device_open_ && audio_output_ != nullptr && session_ &&
           session_->graph != nullptr && session_->graph->audio() != nullptr &&
           session_->graph->audio()->ring() != nullptr &&
           session_->graph->audio()->has_tracks();
  }

  // ---- 跨线程命令入口 --------------------------------------------------

  Status submit(PlayerCommand::Kind kind, std::chrono::nanoseconds position = {},
                bool flag = false, PlayerContent content = {}) {
    if (std::this_thread::get_id() == driver_id_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }
    auto command = std::make_shared<PlayerCommand>();
    command->kind = kind;
    command->position = position;
    command->flag = flag;
    command->content = std::move(content);

    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (control_->quit) {
        return core::ErrorCode::shutting_down;
      }
      control_->commands.push_back(command);
    }
    control_->signal.notify_all();

    std::unique_lock<std::mutex> lock(command->mutex);
    command->signal.wait(lock, [&command] { return command->done; });
    return command->status;
  }

  // ---- 驱动线程（视频空槽驱动 + 音频水位驱动） ---------------------------

  void run() {
    driver_id_.store(std::this_thread::get_id(), std::memory_order_release);
    for (;;) {
      std::shared_ptr<PlayerCommand> command;
      bool run_scrub = false;
      std::chrono::nanoseconds scrub_target{0};
      ScrubOptions scrub_options{};
      double ui_velocity = 0.0;
      std::chrono::nanoseconds ui_window_span{0};
      std::chrono::nanoseconds ui_window_dt{0};
      {
        std::unique_lock<std::mutex> lock(control_->mutex);
        if (control_->commands.empty() && control_->quit) {
          break;
        }
        if (!control_->commands.empty()) {
          command = std::move(control_->commands.front());
          control_->commands.pop_front();
        } else if (scrubbing_ && control_->scrub_pending) {
          run_scrub = true;
          scrub_target = control_->scrub_target;
          scrub_options = control_->scrub_options;
          if (control_->scrub_history.size() >= 2) {
            const ScrubSample& first = control_->scrub_history.front();
            const ScrubSample& last = control_->scrub_history.back();
            ui_window_dt = std::chrono::duration_cast<std::chrono::nanoseconds>(last.at - first.at);
            ui_window_span = last.position >= first.position ? (last.position - first.position)
                                                             : (first.position - last.position);
            if (ui_window_dt >= std::chrono::milliseconds(40)) {
              ui_velocity = static_cast<double>(ui_window_span.count()) /
                            static_cast<double>(ui_window_dt.count());
            }
          }
          control_->scrub_pending = false;
        } else if (!playing_) {
          control_->signal.wait(lock);
          continue;
        } else if (control_->refill_requested) {
          control_->refill_requested = false;
        } else {
          const Clock::time_point now = Clock::now();
          if (next_tick_ > now) {
            control_->signal.wait_until(lock, next_tick_);
            continue;
          }
        }
      }

      if (command) {
        execute(*command);
      } else if (run_scrub) {
        static_cast<void>(
            do_scrub_step(scrub_target, scrub_options, ui_velocity, ui_window_span, ui_window_dt));
        publish();
      } else {
        tick();
      }
    }
  }

  void execute(PlayerCommand& command) {
    switch (command.kind) {
      case PlayerCommand::Kind::play:
        command.status = do_play();
        break;
      case PlayerCommand::Kind::pause:
        command.status = do_pause();
        break;
      case PlayerCommand::Kind::seek:
        command.status = do_seek(command.position);
        break;
      case PlayerCommand::Kind::begin_scrub:
        command.status = do_begin_scrub();
        break;
      case PlayerCommand::Kind::end_scrub:
        command.status = do_end_scrub(command.flag, command.position);
        break;
      case PlayerCommand::Kind::stop:
        command.status = do_stop();
        break;
      case PlayerCommand::Kind::set_loop:
        loop_.store(command.flag, std::memory_order_relaxed);
        command.status = {};
        break;
      case PlayerCommand::Kind::rebuild:
        command.status = do_rebuild(std::move(command.content));
        break;
      case PlayerCommand::Kind::shutdown: {
        std::lock_guard<std::mutex> lock(control_->mutex);
        control_->quit = true;
      }
        control_->signal.notify_all();
        command.status = {};
        break;
    }

    publish();
    {
      std::lock_guard<std::mutex> lock(command.mutex);
      command.done = true;
    }
    command.signal.notify_all();
  }

  void tick() {
    if (!playing_) {
      return;
    }
    if (session_->failed.exchange(false, std::memory_order_relaxed)) {
      finish_session(/*resume_loop=*/false, /*from_failure=*/true);
      publish();
      return;
    }

    const Clock::time_point now = Clock::now();
    core::TransportSnapshot state = core::sync_wait(transport_.position(now));
    // 播放态统一以自适应主时钟（Audio Master / Wall）为准，消除控制面与视频汇点双时钟分裂。
    const core::MediaClockSnapshot master = session_->clock.snapshot();
    if (master.running && master.epoch == state.epoch) {
      state.playhead = std::min(master.playhead, content_.duration);
    }
    if (state.playhead >= content_.duration) {
      finish_session(loop_.load(std::memory_order_relaxed), /*from_failure=*/false);
      publish();
      return;
    }

    // 音频水位驱动：只要 SPSC 环缓剩余空间 >= 1 块，异步预渲染下一块样本。
    pump_audio_async(state);

    // Dry-Run 前瞻有界预热：按当前播放头探测未来 2s 活跃片段并推进 L0/L1 预热与冷却回收。
    session_->graph->video().prewarm_ahead(state.playhead, /*direction=*/1,
                                           /*keyframe_scrub_mode=*/false);

    // 长期过载追帧：如果主时钟已经越过待发视频帧号，先 skip_to 跳过尚未发出的过期帧。
    const std::uint64_t current = playback_index(state.playhead);
    if (current > pump_.next_index()) {
      pump_.skip_to(static_cast<core::TokenId>(current));
    }

    // 视频空槽驱动：只要有空槽且下一帧仍在时间线范围内，立即填满流水线槽位。
    while (playing_ && admission_.available() > 0) {
      if (runtime_->clock.timestamp(pump_.next_index()) >= content_.duration) {
        break;
      }
      const bool force_present =
          session_->consecutive_skipped.load(std::memory_order_relaxed) >= kMaxConsecutiveSkips;
      pump_.set_late_drop_threshold(
          force_present ? std::chrono::nanoseconds::zero() : normal_drop_threshold_);
      if (!pump_.pump()) {
        break;
      }
      if (force_present) {
        session_->consecutive_skipped.store(0, std::memory_order_relaxed);
        pump_.set_late_drop_threshold(normal_drop_threshold_);
      }
    }

    const std::chrono::nanoseconds remaining = content_.duration - state.playhead;
    const double speed = state.speed > 0.0 ? state.speed : 1.0;
    const auto remaining_wall = std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(
        static_cast<long double>(remaining.count()) / speed)};
    std::chrono::nanoseconds max_interval = runtime_->clock.frame_interval();
    if (audio_enabled()) {
      max_interval = std::min<std::chrono::nanoseconds>(max_interval, kAudioPollInterval);
    }
    const std::chrono::nanoseconds wake = std::min(
        remaining_wall > std::chrono::nanoseconds::zero() ? remaining_wall
                                                          : std::chrono::nanoseconds{0},
        max_interval);
    next_tick_ = now + wake;
    publish();
  }

  // ---- 音频预渲染与设备控制 --------------------------------------------

  void stop_audio_output() noexcept {
    audio_eos_.store(false, std::memory_order_release);
    if (audio_started_ && audio_output_ != nullptr) {
      audio_output_->stop();
      audio_started_ = false;
    }
  }

  bool abort_and_drain(bool permanent) {
    if (session_ && session_->graph != nullptr) {
      session_->graph->abort_in_flight(permanent);
    }
    return session_ ? session_->wait_all_drained(drain_timeout_) : true;
  }

  void preroll_and_start_audio(const core::TransportSnapshot& state) {
    if (!audio_enabled()) {
      return;
    }
    AudioFlow& audio = *session_->graph->audio();
    const core::AudioFormat fmt = audio.format();
    const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
    audio_next_sample_ = core::time_to_sample(state.playhead, fmt.sample_rate);
    audio_eos_.store(false, std::memory_order_release);
    audio.ring()->reset(state.epoch);

    for (std::size_t i = 0; i < kAudioPrerollBlocks; ++i) {
      if (audio_next_sample_ >= total_samples ||
          audio.ring()->writable_frames() < static_cast<std::size_t>(kAudioBlockFrames)) {
        break;
      }
      const std::int64_t frames = std::min(kAudioBlockFrames, total_samples - audio_next_sample_);
      core::AudioRequest req =
          audio.make_request(core::SampleRange{audio_next_sample_, frames}, state.epoch,
                             transport_.cancel_view(), state.speed,
                             master_volume_.load(std::memory_order_relaxed),
                             master_muted_.load(std::memory_order_relaxed));
      const core::AudioResult res = core::sync_wait(audio.flow().execute(req));
      if (!res.ok()) {
        break;
      }
      audio_next_sample_ += frames;
    }
    audio_eos_.store(audio_next_sample_ >= total_samples, std::memory_order_release);

    const Clock::time_point start_at = Clock::now();
    session_->clock.reset(state.playhead, state.speed, state.epoch, /*running=*/true, start_at,
                          /*audio_expected=*/true, fmt.sample_rate);
    if (!audio_started_) {
      if (audio_output_->start(&Impl::audio_fill_callback, this).ok()) {
        audio_started_ = true;
      } else {
        // 音频设备启动失败时立即切回纯墙钟，不白等启动宽限期。
        session_->clock.reset(state.playhead, state.speed, state.epoch, /*running=*/true, start_at,
                              /*audio_expected=*/false, fmt.sample_rate);
      }
    }
  }

  void pump_audio_async(const core::TransportSnapshot& state) {
    if (!audio_enabled()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(session_->in_flight_mutex);
      if (session_->audio_in_flight) {
        return;
      }
    }

    AudioFlow& audio = *session_->graph->audio();
    const core::AudioFormat fmt = audio.format();
    const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
    if (audio_next_sample_ >= total_samples) {
      audio_eos_.store(true, std::memory_order_release);
      return;
    }
    if (audio.ring()->writable_frames() < static_cast<std::size_t>(kAudioBlockFrames)) {
      return;
    }

    const std::int64_t frames = std::min(kAudioBlockFrames, total_samples - audio_next_sample_);
    core::AudioRequest req =
        audio.make_request(core::SampleRange{audio_next_sample_, frames}, state.epoch,
                           transport_.cancel_view(), state.speed,
                           master_volume_.load(std::memory_order_relaxed),
                           master_muted_.load(std::memory_order_relaxed));
    audio_next_sample_ += frames;
    if (audio_next_sample_ >= total_samples) {
      audio_eos_.store(true, std::memory_order_release);
    }

    InFlightGuard guard(session_, InFlightKind::audio_block);
    core::dispatch_on(runtime_->audio,
                      run_audio_block(session_, std::move(guard), std::move(req)));
  }

  // ---- 会话 ------------------------------------------------------------

  void clear_scrub_state() noexcept {
    scrubbing_ = false;
    scrub_in_keyframe_mode_ = false;
    std::lock_guard<std::mutex> lock(control_->mutex);
    control_->scrub_pending = false;
    control_->scrub_history.clear();
  }

  Status do_play() {
    clear_scrub_state();
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    if (state.state == core::TransportState::playing) {
      return {};
    }
    if (state.playhead >= content_.duration) {
      has_suspended_session_ = false;
      stop_audio_output();
      core::Expected<core::TransportSnapshot> rewound =
          core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
      if (!rewound) {
        return rewound.error();
      }
      state = rewound.value();
      sync_clock(state);
      notify_sink_clock_changed();
      if (!abort_and_drain(/*permanent=*/false)) {
        return core::ErrorCode::timeout;
      }
      if (const Status synced = sync_epoch(state.epoch, state.playhead); !synced.ok()) {
        return synced;
      }
    }

    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot playing_state = core::sync_wait(transport_.play(now));

    if (has_suspended_session_) {
      has_suspended_session_ = false;
      if (audio_enabled() && !audio_started_) {
        const core::AudioFormat fmt = session_->graph->audio()->format();
        const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
        audio_eos_.store(audio_next_sample_ >= total_samples, std::memory_order_release);
        session_->clock.reset(playing_state.playhead, playing_state.speed, playing_state.epoch,
                              /*running=*/true, now, /*audio_expected=*/true, fmt.sample_rate);
        if (audio_output_->start(&Impl::audio_fill_callback, this).ok()) {
          audio_started_ = true;
        } else {
          session_->clock.reset(playing_state.playhead, playing_state.speed, playing_state.epoch,
                                /*running=*/true, now, /*audio_expected=*/false, fmt.sample_rate);
        }
      } else {
        sync_clock(playing_state, now, /*audio_expected=*/audio_started_);
      }
      pump_.resume();
      playing_ = true;
      next_tick_ = now + runtime_->clock.frame_interval();
      notify_sink_clock_changed();
      control_->request_refill();
      return {};
    }

    // 从不早于当前播放头的下一帧号起泵：避免 pause seek / end_scrub 的 refresh_frame 在同代次下
    // 已裁剪掉 playhead 之前的源帧，导致 floor 取整出的过期帧号在 ClipDecoder 里一路扫到 EOF。
    start_session(next_frame_index(playing_state.playhead), playing_state, now);
    return {};
  }

  Status do_pause() {
    clear_scrub_state();
    if (!playing_) {
      return {};
    }
    // 暂停前先采当前权威主时钟播头（含蓝牙延迟扣除），避免暂停瞬间播头跳回墙钟。
    const core::MediaClockSnapshot master = session_->clock.snapshot();
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = true;
    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot state =
        master.running
            ? core::sync_wait(transport_.pause_at(std::min(master.playhead, content_.duration)))
            : core::sync_wait(transport_.pause(now));
    sync_clock(state, now);
    notify_sink_clock_changed();
    return {};
  }

  Status do_seek(std::chrono::nanoseconds position) {
    clear_scrub_state();
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds target =
        std::clamp(position, std::chrono::nanoseconds::zero(), content_.duration);

    const bool was_playing = playing_;
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = false;

    const Clock::time_point now = Clock::now();
    core::Expected<core::TransportSnapshot> seeked =
        core::sync_wait(transport_.seek(target, admission_, now));
    if (!seeked) {
      return seeked.error();
    }
    const core::TransportSnapshot state = seeked.value();
    sync_clock(state, now);
    notify_sink_clock_changed();
    if (!abort_and_drain(/*permanent=*/false)) {
      return core::ErrorCode::timeout;
    }

    const std::chrono::nanoseconds landing =
        was_playing ? runtime_->clock.timestamp(frame_index(target)) : target;
    if (const Status synced = sync_epoch(state.epoch, landing); !synced.ok()) {
      return synced;
    }

    if (was_playing) {
      const Clock::time_point restart_now = Clock::now();
      const core::TransportSnapshot fresh = core::sync_wait(transport_.position(restart_now));
      sync_clock(fresh, restart_now);
      start_session(frame_index(target), fresh, restart_now);
      return {};
    }
    if (state.state == core::TransportState::paused ||
        state.state == core::TransportState::stopped) {
      return refresh_frame(state, target);
    }
    return {};
  }

  Status do_begin_scrub() {
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const bool was_playing = playing_;
    if (playing_) {
      static_cast<void>(do_pause());
    }
    has_suspended_session_ = false;
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      control_->scrub_pending = false;
      control_->scrub_history.clear();
    }
    if (!scrubbing_) {
      const Clock::time_point now = Clock::now();
      core::TransportSnapshot state = core::sync_wait(transport_.snapshot(now));
      const std::chrono::nanoseconds clamped =
          std::clamp(state.playhead, std::chrono::nanoseconds::zero(), content_.duration);
      // 若从播放态进入 Scrub，必须抬高硬取消下限并排空残留在 PreviewSinkStage / AudioFlow 中的旧播放任务，
      // 避免它们在暂停时钟下阻塞后续 scrub_advance 的 drain。
      if (was_playing) {
        core::Expected<core::TransportSnapshot> settled =
            core::sync_wait(transport_.seek(clamped, admission_, now));
        if (!settled) {
          return settled.error();
        }
        state = settled.value();
        sync_clock(state, now);
        notify_sink_clock_changed();
        if (!abort_and_drain(/*permanent=*/false)) {
          return core::ErrorCode::timeout;
        }
      }
      last_scrub_target_ = clamped;
      scrub_in_keyframe_mode_ = false;
      scrub_keyframe_entered_at_ = now;
      scrubbing_ = true;
    }
    return {};
  }

  Status do_scrub_step(std::chrono::nanoseconds position, ScrubOptions options, double ui_velocity,
                       std::chrono::nanoseconds ui_window_span,
                       std::chrono::nanoseconds ui_window_dt) {
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds target =
        std::clamp(position, std::chrono::nanoseconds::zero(), content_.duration);
    const Clock::time_point now = Clock::now();
    const std::int64_t direction = (target >= last_scrub_target_) ? 1 : -1;

    core::SeekAccuracy accuracy = core::SeekAccuracy::exact;
    if (options.accuracy == ScrubAccuracy::keyframe) {
      accuracy = core::SeekAccuracy::keyframe;
      if (!scrub_in_keyframe_mode_) {
        scrub_in_keyframe_mode_ = true;
        scrub_keyframe_entered_at_ = now;
      }
    } else if (options.accuracy == ScrubAccuracy::exact) {
      accuracy = core::SeekAccuracy::exact;
      scrub_in_keyframe_mode_ = false;
    } else {
      // auto_velocity：基于最近 150ms 的真实 UI 滑动窗口速度 + 迟滞 + 最小驻留时长（150ms），
      // 彻底解耦 GPU/CPU 单步耗时差异，避免短间隔 16ms 钳制造成 exact ↔ keyframe 往复抖动。
      if (!scrub_in_keyframe_mode_) {
        const bool fast_fling = ui_window_dt >= std::chrono::milliseconds(60) &&
                                ui_window_span > std::chrono::milliseconds(600) &&
                                ui_velocity > 8.0;
        if (fast_fling) {
          scrub_in_keyframe_mode_ = true;
          scrub_keyframe_entered_at_ = now;
        }
      } else {
        const bool dwelled_enough =
            (now - scrub_keyframe_entered_at_) >= std::chrono::milliseconds(150);
        if (dwelled_enough && ui_velocity < 2.5 &&
            ui_window_span <= std::chrono::milliseconds(300)) {
          scrub_in_keyframe_mode_ = false;
        }
      }
      accuracy =
          scrub_in_keyframe_mode_ ? core::SeekAccuracy::keyframe : core::SeekAccuracy::exact;
    }

    if (trace_scrub_enabled()) {
      std::fprintf(stderr,
                   "[scrub-step] target_tl=%.3fs dir=%lld ui_vel=%.2fx win_span=%.0fms "
                   "win_dt=%.0fms mode=%s\n",
                   static_cast<double>(target.count()) / 1e9,
                   static_cast<long long>(direction), ui_velocity,
                   static_cast<double>(ui_window_span.count()) / 1e6,
                   static_cast<double>(ui_window_dt.count()) / 1e6,
                   accuracy == core::SeekAccuracy::keyframe ? "KEYFRAME" : "EXACT");
    }

    core::ScrubHint hint;
    hint.active = true;
    hint.accuracy = accuracy;
    hint.direction = direction;

    core::Expected<core::TransportSnapshot> advanced =
        core::sync_wait(transport_.scrub_advance(target, now));
    if (!advanced) {
      return advanced.error();
    }
    const core::TransportSnapshot state = advanced.value();
    sync_clock(state, now);
    notify_sink_clock_changed();
    if (!abort_and_drain(/*permanent=*/false)) {
      return core::ErrorCode::timeout;
    }

    session_->graph->video().set_scrub_hint(hint);
    session_->graph->video().prewarm_ahead(
        target, direction >= 0 ? 1 : -1,
        /*keyframe_scrub_mode=*/(accuracy == core::SeekAccuracy::keyframe));
    if (const Status synced = sync_epoch(state.epoch, target); !synced.ok()) {
      return synced;
    }

    const Status presented = refresh_frame(state, target, hint);
    last_scrub_target_ = target;
    return presented;
  }

  Status do_end_scrub(bool has_final_position, std::chrono::nanoseconds final_position) {
    std::chrono::nanoseconds pending_target = last_scrub_target_;
    bool had_pending = false;
    {
      std::lock_guard<std::mutex> lock(control_->mutex);
      if (control_->scrub_pending) {
        pending_target = control_->scrub_target;
        had_pending = true;
        control_->scrub_pending = false;
      }
      control_->scrub_history.clear();
    }
    const bool was_scrubbing = scrubbing_;
    scrubbing_ = false;
    scrub_in_keyframe_mode_ = false;
    has_suspended_session_ = false;

    if (!was_scrubbing && !has_final_position && !had_pending) {
      return {};
    }
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }

    const std::chrono::nanoseconds raw_target =
        has_final_position ? final_position : pending_target;
    const std::chrono::nanoseconds target =
        std::clamp(raw_target, std::chrono::nanoseconds::zero(), content_.duration);

    const Clock::time_point now = Clock::now();
    // settle + 精确落定：推进硬取消下限作废过程帧，确保最终上屏的是精确帧，并保持暂停态。
    static_cast<void>(core::sync_wait(transport_.scrub_settle(admission_, now)));
    core::Expected<core::TransportSnapshot> seeked =
        core::sync_wait(transport_.seek(target, admission_, now));
    if (!seeked) {
      return seeked.error();
    }
    const core::TransportSnapshot state = seeked.value();
    sync_clock(state, now);
    notify_sink_clock_changed();
    if (!abort_and_drain(/*permanent=*/false)) {
      return core::ErrorCode::timeout;
    }
    if (const Status synced = sync_epoch(state.epoch, target); !synced.ok()) {
      return synced;
    }
    return refresh_frame(state, target);
  }

  Status do_stop() {
    clear_scrub_state();
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = false;
    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_, now));
    sync_clock(stopped, now);
    notify_sink_clock_changed();
    if (!abort_and_drain(/*permanent=*/false)) {
      return core::ErrorCode::timeout;
    }
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    const Status synced = sync_epoch(state.epoch, state.playhead);
    if (synced.ok() && session_ && session_->graph) {
      static_cast<void>(session_->graph->video().prepare(
          state.playhead, /*direction=*/1, /*wait_ready=*/false));
    }
    return synced;
  }

  Status do_rebuild(PlayerContent content) {
    clear_scrub_state();
    if (playing_) {
      return core::ErrorCode::invalid_argument;
    }
    stop_audio_output();
    has_suspended_session_ = false;
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
    sync_clock(stopped);
    notify_sink_clock_changed();
    if (!abort_and_drain(/*permanent=*/false)) {
      return core::ErrorCode::timeout;
    }

    const core::VideoFlowUpdateResult result = session_->graph->compile(content);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    content_ = std::move(content);
    duration_ns_.store(content_.duration.count(), std::memory_order_relaxed);
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    const Status synced = sync_epoch(state.epoch, state.playhead);
    if (synced.ok() && session_ && session_->graph) {
      static_cast<void>(session_->graph->video().prepare(
          state.playhead, /*direction=*/1, /*wait_ready=*/false));
    }
    return synced;
  }

  void start_session(std::uint64_t start_index, const core::TransportSnapshot& state,
                     Clock::time_point now) {
    session_->consecutive_skipped.store(0, std::memory_order_relaxed);
    has_suspended_session_ = false;
    if (audio_enabled()) {
      preroll_and_start_audio(state);
    } else {
      sync_clock(state, now, /*audio_expected=*/false);
    }

    core::TokenPumpConfig config;
    config.output_kind = core::OutputKind::playback;
    config.speed = state.speed;
    config.epoch = state.epoch;
    config.deadline_budget = std::chrono::nanoseconds{-1};
    config.cancel = transport_.cancel_view();
    config.media_clock = &session_->clock;
    config.late_drop_threshold = normal_drop_threshold_;
    config.warmup_fill_all = true;
    config.clip_resolver = [this](std::chrono::nanoseconds timestamp) {
      return core::resolve_clip_requests(content_.timeline, timestamp);
    };

    pump_.restart(config, start_index);
    playing_ = true;
    next_tick_ = now + (audio_enabled() ? std::min<std::chrono::nanoseconds>(
                                              runtime_->clock.frame_interval(), kAudioPollInterval)
                                        : runtime_->clock.frame_interval());
  }

  void finish_session(bool resume_loop, bool from_failure) {
    stop_audio_output();
    pump_.stop();
    has_suspended_session_ = false;
    notify_sink_clock_changed();

    bool drained = false;
    if (from_failure) {
      const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
      sync_clock(stopped);
      notify_sink_clock_changed();
      drained = abort_and_drain(/*permanent=*/false);
    } else {
      drained = session_->wait_all_drained(drain_timeout_);
      if (!drained) {
        session_->graph->abort_in_flight(/*permanent=*/false);
      }
    }

    if (!drained) {
      // 在途协程未能按期排空：严禁继续调用 sync_epoch 触碰底层 Reader。
      playing_ = false;
      core::sync_wait(transport_.pause());
      return;
    }

    if (resume_loop && content_.duration > std::chrono::nanoseconds::zero()) {
      const Clock::time_point now = Clock::now();
      core::Expected<core::TransportSnapshot> rewound =
          core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_, now));
      if (rewound) {
        sync_clock(rewound.value(), now);
        if (const Status synced =
                sync_epoch(rewound.value().epoch, std::chrono::nanoseconds::zero());
            !synced.ok()) {
          playing_ = false;
          return;
        }
        const Clock::time_point restart_now = Clock::now();
        const core::TransportSnapshot fresh = core::sync_wait(transport_.position(restart_now));
        start_session(0, fresh, restart_now);
        return;
      }
    }

    playing_ = false;
    core::sync_wait(transport_.pause());
    core::sync_wait(transport_.seek(content_.duration, admission_));
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    notify_sink_clock_changed();
    static_cast<void>(sync_epoch(state.epoch, state.playhead));
  }

  // ---- 视频帧发放与执行 ------------------------------------------------

  void issue(VideoToken token, core::TokenAdmission::Slot slot) {
    if (token.timeline_ts >= content_.duration) {
      slot.release();
      return;
    }
    InFlightGuard guard(session_, InFlightKind::video_token);
    core::dispatch_on(
        runtime_->token,
        run_token(session_, std::move(guard), std::move(token), std::move(slot)));
  }

  Status refresh_frame(const core::TransportSnapshot& state, std::chrono::nanoseconds target,
                       core::ScrubHint scrub_hint = {}) {
    VideoToken token;
    token.context.epoch = state.epoch;
    token.timeline_ts = target;
    token.context.speed = state.speed;
    token.context.output_kind = core::OutputKind::playback;
    token.context.deadline = {};
    token.context.cancel = transport_.cancel_view();
    token.context.clock = &session_->clock;
    token.context.immediate_present = true;
    token.scrub = scrub_hint;
    token.clip_plan = true;
    token.clips = core::resolve_clip_requests(content_.timeline, target);
    token.active_tracks.clear();
    for (const core::ClipRequest& request : token.clips) {
      if (std::find(token.active_tracks.begin(), token.active_tracks.end(), request.track) ==
          token.active_tracks.end()) {
        token.active_tracks.push_back(request.track);
      }
    }

    auto completion = std::make_shared<RefreshCompletion>();
    InFlightGuard guard(session_, InFlightKind::refresh);
    core::dispatch_on(
        runtime_->token,
        run_refresh(session_, std::move(guard), std::move(token), completion));

    std::unique_lock<std::mutex> lock(completion->mutex);
    if (!completion->signal.wait_for(lock, refresh_timeout_,
                                     [&completion] { return completion->done; })) {
      return core::ErrorCode::timeout;
    }
    return completion->result.status == StageStatus::failed
               ? core::Status{core::ErrorCode::render_failed}
               : core::Status{};
  }

  // ---- 工具 ------------------------------------------------------------

  void sync_clock(const core::TransportSnapshot& state, Clock::time_point at = Clock::now(),
                  bool audio_expected = false) {
    if (!session_) {
      return;
    }
    const bool is_running = state.state == core::TransportState::playing;
    const std::uint32_t rate =
        (session_->graph != nullptr && session_->graph->audio() != nullptr)
            ? session_->graph->audio()->format().sample_rate
            : 0;
    session_->clock.reset(state.playhead, state.speed, state.epoch, is_running, at,
                          audio_expected, rate);
  }

  void notify_sink_clock_changed() noexcept {
    if (session_ && session_->graph != nullptr && session_->graph->video().sink() != nullptr) {
      session_->graph->video().sink()->notify_clock_changed();
    }
  }

  Status sync_epoch(std::uint64_t epoch, std::chrono::nanoseconds target) {
    return session_->graph->barrier().run(epoch, target);
  }

  std::uint64_t frame_index(std::chrono::nanoseconds timeline_ts) const {
    const std::chrono::nanoseconds interval = runtime_->clock.frame_interval();
    return static_cast<std::uint64_t>(timeline_ts.count() / interval.count());
  }

  std::uint64_t next_frame_index(std::chrono::nanoseconds timeline_ts) const {
    if (timeline_ts <= std::chrono::nanoseconds::zero()) {
      return 0;
    }
    std::uint64_t idx = frame_index(timeline_ts);
    while (runtime_->clock.timestamp(idx) < timeline_ts) {
      ++idx;
    }
    return idx;
  }

  std::uint64_t playback_index(std::chrono::nanoseconds position) const {
    const std::chrono::nanoseconds interval = runtime_->clock.frame_interval();
    if (position <= std::chrono::nanoseconds::zero() ||
        interval <= std::chrono::nanoseconds::zero()) {
      return 0;
    }
    const long double frames = static_cast<long double>(position.count()) /
                               static_cast<long double>(interval.count());
    return static_cast<std::uint64_t>(std::llround(frames));
  }

  void publish() {
    core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    if (session_) {
      const core::MediaClockSnapshot master = session_->clock.snapshot();
      if (master.running && master.epoch == state.epoch) {
        state.playhead = std::min(master.playhead, content_.duration);
      }
    }
    const std::chrono::nanoseconds clamped_playhead =
        std::clamp(state.playhead, std::chrono::nanoseconds::zero(), content_.duration);
    PlayerProgress progress;
    progress.playhead = clamped_playhead;
    progress.duration = content_.duration;
    progress.state = state.state;
    if (content_.duration > std::chrono::nanoseconds::zero()) {
      progress.progress = (clamped_playhead >= content_.duration)
                              ? 1.0
                              : std::clamp(static_cast<double>(clamped_playhead.count()) /
                                               static_cast<double>(content_.duration.count()),
                                           0.0, 1.0);
    }

    MediaFlowPlayer::ProgressCallback callback;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(snapshot_mutex_);
      published_ = state;
      if (progress_callback_) {
        const bool changed = !has_last_progress_ ||
                             last_progress_.playhead != progress.playhead ||
                             last_progress_.duration != progress.duration ||
                             last_progress_.state != progress.state;
        if (changed) {
          last_progress_ = progress;
          has_last_progress_ = true;
          callback = progress_callback_;
          should_notify = true;
        }
      }
    }
    if (should_notify && callback) {
      callback(progress);
    }
  }

  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<VideoSurface> surface_owner_;
  std::shared_ptr<hal::IAudioOutput> audio_output_owner_;
  hal::IAudioOutput* audio_output_ = nullptr;
  bool audio_device_open_ = false;
  bool audio_started_ = false;
  std::uint32_t audio_channels_ = 0;
  std::atomic<bool> audio_eos_{false};
  std::int64_t audio_next_sample_ = 0;

  std::chrono::milliseconds drain_timeout_{kDefaultDrainTimeout};
  std::chrono::milliseconds refresh_timeout_{kDefaultRefreshTimeout};
  bool shut_down_ = false;
  Status shutdown_status_{};

  PlayerContent content_;
  std::shared_ptr<ControlChannel> control_;
  std::shared_ptr<PlayerSession> session_;
  core::TokenAdmission admission_;
  core::Transport& transport_;
  core::TokenPump pump_;

  std::thread driver_;
  std::atomic<std::thread::id> driver_id_{};
  bool playing_ = false;
  bool scrubbing_ = false;
  bool scrub_in_keyframe_mode_ = false;
  std::chrono::nanoseconds last_scrub_target_{0};
  Clock::time_point scrub_keyframe_entered_at_{};
  bool has_suspended_session_ = false;
  Clock::time_point next_tick_{};
  std::chrono::nanoseconds normal_drop_threshold_{0};
  std::atomic<float> master_volume_{1.0F};
  std::atomic<bool> master_muted_{false};
  std::atomic<bool> loop_{false};
  std::atomic<std::int64_t> duration_ns_{0};

  mutable std::mutex snapshot_mutex_;
  core::TransportSnapshot published_;
  MediaFlowPlayer::ProgressCallback progress_callback_;
  PlayerProgress last_progress_{};
  bool has_last_progress_ = false;
};

MediaFlowPlayer::MediaFlowPlayer() = default;

MediaFlowPlayer::MediaFlowPlayer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

MediaFlowPlayer::~MediaFlowPlayer() { static_cast<void>(shutdown(false)); }

core::Status MediaFlowPlayer::prepare(PrepareOptions options) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->prepare(options);
}

core::Status MediaFlowPlayer::play() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->play();
}

core::Status MediaFlowPlayer::pause() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->pause();
}

core::Status MediaFlowPlayer::seek(std::chrono::nanoseconds position) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->seek(position);
}

core::Status MediaFlowPlayer::begin_scrub() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->begin_scrub();
}

core::Status MediaFlowPlayer::scrub_to(std::chrono::nanoseconds position, ScrubOptions options) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->scrub_to(position, options);
}

core::Status MediaFlowPlayer::end_scrub(std::optional<std::chrono::nanoseconds> final_position) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->end_scrub(final_position);
}

core::Status MediaFlowPlayer::stop() {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->stop();
}

core::Status MediaFlowPlayer::set_loop(bool enabled) {
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    saved_loop_ = enabled;
  }
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->set_loop(enabled);
}

core::Status MediaFlowPlayer::set_volume(float volume) {
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    saved_volume_ = volume < 0.0F ? 0.0F : volume;
  }
  if (!impl_) {
    return {};
  }
  return impl_->set_volume(volume);
}

core::Status MediaFlowPlayer::set_mute(bool mute) {
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    saved_muted_ = mute;
  }
  if (!impl_) {
    return {};
  }
  return impl_->set_mute(mute);
}

void MediaFlowPlayer::set_progress_callback(ProgressCallback callback) {
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    saved_progress_callback_ = callback;
  }
  if (impl_) {
    impl_->set_progress_callback(std::move(callback));
  }
}

core::TransportSnapshot MediaFlowPlayer::snapshot() const {
  if (impl_) {
    return impl_->snapshot();
  }
  std::lock_guard<std::mutex> lock(facade_mutex_);
  return frozen_snapshot_;
}

bool MediaFlowPlayer::loop_enabled() const noexcept {
  if (impl_) {
    return impl_->loop_enabled();
  }
  std::lock_guard<std::mutex> lock(facade_mutex_);
  return saved_loop_;
}

std::chrono::nanoseconds MediaFlowPlayer::duration() const noexcept {
  if (impl_) {
    return impl_->duration();
  }
  std::lock_guard<std::mutex> lock(facade_mutex_);
  return frozen_duration_;
}

bool MediaFlowPlayer::active() const noexcept { return impl_ != nullptr; }

core::Status MediaFlowPlayer::rebuild(PlayerContent content) {
  if (!impl_) {
    return core::ErrorCode::not_ready;
  }
  return impl_->rebuild(std::move(content));
}

core::Status MediaFlowPlayer::shutdown(bool preserve_shared_graph) {
  if (!impl_) {
    return {};
  }
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    frozen_snapshot_ = impl_->snapshot();
    frozen_snapshot_.state = core::TransportState::stopped;
    frozen_duration_ = impl_->duration();
  }
  const core::Status st = impl_->shutdown(preserve_shared_graph);
  impl_.reset();
  return st;
}

core::Status MediaFlowPlayer::activate(std::shared_ptr<EditorRuntime> runtime, VideoSurface& surface,
                                       PlayerContent content,
                                       std::shared_ptr<PlayerGraph> shared_graph,
                                       hal::IAudioOutput* audio_output,
                                       std::shared_ptr<VideoSurface> surface_owner,
                                       std::shared_ptr<hal::IAudioOutput> audio_output_owner,
                                       std::chrono::milliseconds drain_timeout,
                                       std::chrono::milliseconds refresh_timeout) {
  if (impl_) {
    return core::ErrorCode::invalid_argument;
  }
  auto next = std::make_unique<Impl>(std::move(runtime), surface, std::move(content),
                                     std::move(shared_graph), audio_output,
                                     std::move(surface_owner), std::move(audio_output_owner),
                                     drain_timeout, refresh_timeout);
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    static_cast<void>(next->set_volume(saved_volume_));
    static_cast<void>(next->set_mute(saved_muted_));
    if (saved_progress_callback_) {
      next->set_progress_callback(saved_progress_callback_);
    }
  }
  if (const core::Status initialized = next->initialize(); !initialized.ok()) {
    return initialized;
  }
  next->start();
  bool loop_flag = false;
  {
    std::lock_guard<std::mutex> lock(facade_mutex_);
    loop_flag = saved_loop_;
  }
  if (loop_flag) {
    static_cast<void>(next->set_loop(true));
  }
  impl_ = std::move(next);
  return {};
}

}  // namespace mediaflow::editor
