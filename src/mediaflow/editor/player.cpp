#include "mediaflow/editor/player.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/audio_media_clock.hpp"
#include "mediaflow/core/runtime/media_clock.hpp"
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

// 停播、自然结束与析构时的在途排空上限：只保护异常路径，不参与常规节拍。
constexpr std::chrono::milliseconds kDrainTimeout{2000};
// 暂停态定位的单帧刷新上限。
constexpr std::chrono::milliseconds kRefreshTimeout{2000};
constexpr std::size_t kAdmissionCapacity = 4;
// 持续严重过载时的保底刷新间隔（连续跳过达到该帧数后，下一帧关闭早停强制上屏，避免冻屏）。
constexpr std::size_t kMaxConsecutiveSkips = 4;
// 音频预渲染块长度：20ms @ 48kHz = 960 帧；开播预填 8 块 = 160ms（WASAPI 启动首填 40ms 后仍留 120ms 余量）。
constexpr std::int64_t kAudioBlockFrames = 960;
constexpr std::size_t kAudioPrerollBlocks = 8;
// 启用音频时驱动线程水位巡检的最大间隔（硬件回调严格无锁，不碰驱动锁）。
constexpr std::chrono::milliseconds kAudioPollInterval{10};

struct RefreshCompletion {
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
  VideoResult result;
};

core::Task<void> run_refresh(core::VideoFlow& flow, VideoToken token,
                             std::shared_ptr<RefreshCompletion> completion) {
  VideoResult result = co_await flow.execute(token);
  {
    std::lock_guard<std::mutex> lock(completion->mutex);
    completion->result = std::move(result);
    completion->done = true;
  }
  completion->signal.notify_all();
  co_return;
}

}  // namespace

class MediaFlowPlayer::Impl {
 public:
  Impl(EditorRuntime& runtime, VideoSurface& surface, PlayerContent content,
       hal::IAudioOutput* audio_output)
      : runtime_(runtime),
        surface_(&surface),
        audio_output_(audio_output),
        content_(std::move(content)),
        graph_(std::make_unique<PlayerGraph>(runtime, surface, audio_output != nullptr)),
        admission_(kAdmissionCapacity),
        transport_(runtime.control),
        pump_(admission_, runtime.clock,
              [this](VideoToken token, core::TokenAdmission::Slot slot) {
                issue(std::move(token), std::move(slot));
              }) {
    duration_ns_.store(content_.duration.count(), std::memory_order_relaxed);
    // 严重迟到早停阈值：超过 2 帧间隔时后半段 Stage（色转/上传/合成）与预览汇点短路跳过。
    normal_drop_threshold_ = runtime_.clock.frame_interval() * 2;
  }

  ~Impl() { shutdown(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  Status initialize() {
    const core::VideoFlowUpdateResult result = graph_->compile(content_);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    if (audio_output_ != nullptr && graph_->audio() != nullptr) {
      const core::AudioFormat fmt = graph_->audio()->format();
      const Status opened =
          audio_output_->open(hal::AudioOutputConfig{fmt.sample_rate, fmt.channel_count});
      if (!opened.ok()) {
        return opened;
      }
      audio_device_open_ = true;
    }
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    publish();
    return {};
  }

  void start() {
    driver_ = std::thread([this] { run(); });
    driver_id_.store(driver_.get_id(), std::memory_order_release);
  }

  Status play() { return submit(Command::Kind::play); }
  Status pause() { return submit(Command::Kind::pause); }
  Status stop() { return submit(Command::Kind::stop); }
  Status set_loop(bool enabled) { return submit(Command::Kind::set_loop, {}, enabled); }

  Status seek(std::chrono::nanoseconds position) {
    return submit(Command::Kind::seek, position);
  }

  Status rebuild(PlayerContent content) {
    return submit(Command::Kind::rebuild, {}, false, std::move(content));
  }

  Status set_volume(float volume) noexcept {
    master_volume_.store(volume < 0.0F ? 0.0F : volume, std::memory_order_relaxed);
    return {};
  }

  Status set_mute(bool mute) noexcept {
    master_muted_.store(mute, std::memory_order_relaxed);
    return {};
  }

  core::TransportSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    return published_;
  }

  bool loop_enabled() const noexcept { return loop_.load(std::memory_order_relaxed); }

  std::chrono::nanoseconds duration() const noexcept {
    return std::chrono::nanoseconds{duration_ns_.load(std::memory_order_relaxed)};
  }

 private:
  struct Command {
    enum class Kind : std::uint8_t { play, pause, seek, stop, set_loop, rebuild, shutdown };

    Kind kind = Kind::play;
    std::chrono::nanoseconds position{0};
    bool flag = false;
    PlayerContent content;
    Status status{};
    std::mutex mutex;
    std::condition_variable signal;
    bool done = false;
  };

  // 音频设备硬件回调（严格无锁、无分配、无协程）：只读 SPSC 环缓并更新音频主时钟。
  static void audio_fill_callback(void* user, std::span<float> interleaved_out) noexcept {
    auto* self = static_cast<Impl*>(user);
    if (self == nullptr || self->graph_ == nullptr || self->graph_->audio() == nullptr ||
        self->graph_->audio()->ring() == nullptr) {
      std::fill(interleaved_out.begin(), interleaved_out.end(), 0.0F);
      return;
    }
    const std::size_t consumed = self->graph_->audio()->ring()->read_or_silence(interleaved_out);
    const std::chrono::nanoseconds latency =
        self->audio_output_ != nullptr ? self->audio_output_->device_latency()
                                       : std::chrono::nanoseconds::zero();
    self->audio_clock_.on_frames_consumed(consumed, latency);
  }

  bool audio_enabled() const noexcept {
    return audio_device_open_ && audio_output_ != nullptr && graph_ != nullptr &&
           graph_->audio() != nullptr && graph_->audio()->ring() != nullptr &&
           graph_->audio()->has_tracks();
  }

  // ---- 跨线程命令入口 --------------------------------------------------

  Status submit(Command::Kind kind, std::chrono::nanoseconds position = {},
                bool flag = false, PlayerContent content = {}) {
    if (std::this_thread::get_id() == driver_id_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }
    auto command = std::make_shared<Command>();
    command->kind = kind;
    command->position = position;
    command->flag = flag;
    command->content = std::move(content);

    {
      std::lock_guard<std::mutex> lock(command_mutex_);
      if (quit_) {
        return core::ErrorCode::shutting_down;
      }
      commands_.push_back(command);
    }
    command_signal_.notify_all();

    std::unique_lock<std::mutex> lock(command->mutex);
    command->signal.wait(lock, [&command] { return command->done; });
    return command->status;
  }

  // ---- 驱动线程（视频空槽驱动 + 音频水位驱动） ---------------------------

  void run() {
    driver_id_.store(std::this_thread::get_id(), std::memory_order_release);
    for (;;) {
      std::shared_ptr<Command> command;
      {
        std::unique_lock<std::mutex> lock(command_mutex_);
        if (commands_.empty() && quit_) {
          break;
        }
        if (!commands_.empty()) {
          command = std::move(commands_.front());
          commands_.pop_front();
        } else if (!playing_) {
          command_signal_.wait(lock);
          continue;
        } else if (refill_requested_) {
          refill_requested_ = false;
        } else {
          const Clock::time_point now = Clock::now();
          if (next_tick_ > now) {
            command_signal_.wait_until(lock, next_tick_);
            continue;
          }
        }
      }

      if (command) {
        execute(*command);
      } else {
        tick();
      }
    }
  }

  void execute(Command& command) {
    switch (command.kind) {
      case Command::Kind::play:
        command.status = do_play();
        break;
      case Command::Kind::pause:
        command.status = do_pause();
        break;
      case Command::Kind::seek:
        command.status = do_seek(command.position);
        break;
      case Command::Kind::stop:
        command.status = do_stop();
        break;
      case Command::Kind::set_loop:
        loop_.store(command.flag, std::memory_order_relaxed);
        command.status = {};
        break;
      case Command::Kind::rebuild:
        command.status = do_rebuild(std::move(command.content));
        break;
      case Command::Kind::shutdown:
        {
          std::lock_guard<std::mutex> lock(command_mutex_);
          quit_ = true;
        }
        command_signal_.notify_all();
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
    if (failed_.exchange(false, std::memory_order_relaxed)) {
      finish_session(/*resume_loop=*/false);
      publish();
      return;
    }

    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot state = core::sync_wait(transport_.position(now));
    if (state.playhead >= content_.duration) {
      finish_session(loop_.load(std::memory_order_relaxed));
      publish();
      return;
    }

    // 音频水位驱动：只要 SPSC 环缓剩余空间 >= 1 块，异步预渲染下一块样本。
    pump_audio_async(state);

    // 长期过载追帧：如果主时钟已经越过待发视频帧号，先 skip_to 跳过尚未发出的过期帧。
    const std::uint64_t current = playback_index(state.playhead);
    if (current > pump_.next_index()) {
      pump_.skip_to(static_cast<core::TokenId>(current));
    }

    // 视频空槽驱动：只要有空槽且下一帧仍在时间线范围内，立即填满流水线槽位。
    while (playing_ && admission_.available() > 0) {
      if (runtime_.clock.timestamp(pump_.next_index()) >= content_.duration) {
        break;
      }
      const bool force_present =
          consecutive_skipped_.load(std::memory_order_relaxed) >= kMaxConsecutiveSkips;
      pump_.set_late_drop_threshold(
          force_present ? std::chrono::nanoseconds::zero() : normal_drop_threshold_);
      if (!pump_.pump()) {
        break;
      }
      if (force_present) {
        consecutive_skipped_.store(0, std::memory_order_relaxed);
        pump_.set_late_drop_threshold(normal_drop_threshold_);
      }
    }

    const std::chrono::nanoseconds remaining = content_.duration - state.playhead;
    const double speed = state.speed > 0.0 ? state.speed : 1.0;
    const auto remaining_wall = std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(
        static_cast<long double>(remaining.count()) / speed)};
    std::chrono::nanoseconds max_interval = runtime_.clock.frame_interval();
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
    if (audio_started_ && audio_output_ != nullptr) {
      audio_output_->stop();
      audio_started_ = false;
    }
  }

  bool wait_audio_idle() {
    std::unique_lock<std::mutex> lock(audio_mutex_);
    return audio_signal_.wait_for(lock, kDrainTimeout, [this] { return !audio_in_flight_; });
  }

  void preroll_and_start_audio(const core::TransportSnapshot& state) {
    if (!audio_enabled()) {
      return;
    }
    AudioFlow& audio = *graph_->audio();
    const core::AudioFormat fmt = audio.format();
    const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
    audio_next_sample_ = core::time_to_sample(state.playhead, fmt.sample_rate);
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

    audio_clock_.reset_anchor(state.playhead, state.speed, state.epoch, true, fmt.sample_rate);
    if (!audio_started_) {
      if (audio_output_->start(&Impl::audio_fill_callback, this).ok()) {
        audio_started_ = true;
      }
    }
  }

  void pump_audio_async(const core::TransportSnapshot& state) {
    if (!audio_enabled()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(audio_mutex_);
      if (audio_in_flight_) {
        return;
      }
    }

    AudioFlow& audio = *graph_->audio();
    const core::AudioFormat fmt = audio.format();
    const std::int64_t total_samples = core::time_to_sample(content_.duration, fmt.sample_rate);
    if (audio_next_sample_ >= total_samples) {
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

    {
      std::lock_guard<std::mutex> lock(audio_mutex_);
      audio_in_flight_ = true;
    }
    core::dispatch_on(runtime_.audio, run_audio_block(audio.flow(), std::move(req), *this));
  }

  static core::Task<void> run_audio_block(core::AudioFlowGraph& flow, core::AudioRequest request,
                                          Impl& impl) {
    core::AudioResult result = co_await flow.execute(request);
    impl.finish_audio_block(result.status);
    co_return;
  }

  void finish_audio_block(StageStatus status) {
    if (status == StageStatus::failed) {
      failed_.store(true, std::memory_order_relaxed);
    }
    {
      std::lock_guard<std::mutex> lock(audio_mutex_);
      audio_in_flight_ = false;
    }
    audio_signal_.notify_all();
    // 写完一块后立刻触发下一轮水位检查，尽快把 SPSC 环缓填满到目标水位。
    if (status == StageStatus::ok) {
      request_refill();
    }
  }

  // ---- 会话 ------------------------------------------------------------

  Status do_play() {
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
      wait_audio_idle();
      wait_active();
      if (const Status synced = sync_epoch(state.epoch, state.playhead); !synced.ok()) {
        return synced;
      }
    }

    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot playing_state = core::sync_wait(transport_.play(now));
    sync_clock(playing_state, now);

    if (has_suspended_session_) {
      has_suspended_session_ = false;
      if (audio_enabled() && !audio_started_) {
        audio_clock_.reset_anchor(playing_state.playhead, playing_state.speed, playing_state.epoch,
                                  true, graph_->audio()->format().sample_rate);
        if (audio_output_->start(&Impl::audio_fill_callback, this).ok()) {
          audio_started_ = true;
        }
      }
      pump_.resume();
      playing_ = true;
      next_tick_ = now + runtime_.clock.frame_interval();
      notify_sink_clock_changed();
      request_refill();
      return {};
    }

    start_session(frame_index(playing_state.playhead), playing_state, now);
    return {};
  }

  Status do_pause() {
    if (!playing_) {
      return {};
    }
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = true;
    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot state = core::sync_wait(transport_.pause(now));
    sync_clock(state, now);
    notify_sink_clock_changed();
    return {};
  }

  Status do_seek(std::chrono::nanoseconds position) {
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
    wait_audio_idle();
    wait_active();

    const std::chrono::nanoseconds landing =
        was_playing ? runtime_.clock.timestamp(frame_index(target)) : target;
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
    if (state.state == core::TransportState::paused) {
      return refresh_frame(state, target);
    }
    return {};
  }

  Status do_stop() {
    stop_audio_output();
    pump_.stop();
    playing_ = false;
    has_suspended_session_ = false;
    const Clock::time_point now = Clock::now();
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_, now));
    sync_clock(stopped, now);
    notify_sink_clock_changed();
    wait_audio_idle();
    wait_active();
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    return sync_epoch(state.epoch, state.playhead);
  }

  Status do_rebuild(PlayerContent content) {
    if (playing_) {
      return core::ErrorCode::invalid_argument;
    }
    stop_audio_output();
    has_suspended_session_ = false;
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
    sync_clock(stopped);
    notify_sink_clock_changed();
    wait_audio_idle();
    wait_active();

    const core::VideoFlowUpdateResult result = graph_->compile(content);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    content_ = std::move(content);
    duration_ns_.store(content_.duration.count(), std::memory_order_relaxed);
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    sync_clock(state);
    return sync_epoch(state.epoch, state.playhead);
  }

  void start_session(std::uint64_t start_index, const core::TransportSnapshot& state,
                     Clock::time_point now) {
    consecutive_skipped_.store(0, std::memory_order_relaxed);
    has_suspended_session_ = false;
    sync_clock(state, now);
    preroll_and_start_audio(state);

    core::TokenPumpConfig config;
    config.output_kind = core::OutputKind::playback;
    config.speed = state.speed;
    config.epoch = state.epoch;
    config.deadline_budget = std::chrono::nanoseconds{-1};
    config.cancel = transport_.cancel_view();
    config.media_clock = &media_clock_;
    config.late_drop_threshold = normal_drop_threshold_;
    config.warmup_fill_all = true;
    config.clip_resolver = [this](std::chrono::nanoseconds timestamp) {
      return core::resolve_clip_requests(content_.timeline, timestamp);
    };

    pump_.restart(config, start_index);
    playing_ = true;
    next_tick_ = now + (audio_enabled() ? std::min<std::chrono::nanoseconds>(
                                              runtime_.clock.frame_interval(), kAudioPollInterval)
                                        : runtime_.clock.frame_interval());
  }

  void finish_session(bool resume_loop) {
    stop_audio_output();
    pump_.stop();
    has_suspended_session_ = false;
    notify_sink_clock_changed();
    wait_audio_idle();
    wait_active();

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
    {
      std::lock_guard<std::mutex> lock(active_mutex_);
      ++active_;
    }
    core::dispatch_on(runtime_.token,
                      run_token(graph_->video().flow(), std::move(token), std::move(slot), *this));
  }

  static core::Task<void> run_token(core::VideoFlow& flow, VideoToken token,
                                    core::TokenAdmission::Slot slot, Impl& impl) {
    VideoResult result = co_await flow.execute(token);
    slot.release();
    impl.finish_token(std::move(result));
    co_return;
  }

  void finish_token(VideoResult result) {
    if (result.status == StageStatus::ok) {
      consecutive_skipped_.store(0, std::memory_order_relaxed);
    } else if (result.status == StageStatus::skipped) {
      consecutive_skipped_.fetch_add(1, std::memory_order_relaxed);
    } else if (result.status == StageStatus::failed) {
      failed_.store(true, std::memory_order_relaxed);
    }

    {
      std::lock_guard<std::mutex> lock(active_mutex_);
      if (active_ > 0) {
        --active_;
      }
    }
    active_signal_.notify_all();
    request_refill();
  }

  Status refresh_frame(const core::TransportSnapshot& state, std::chrono::nanoseconds target) {
    VideoToken token;
    token.context.epoch = state.epoch;
    token.timeline_ts = target;
    token.context.speed = state.speed;
    token.context.output_kind = core::OutputKind::playback;
    token.context.deadline = {};
    token.context.cancel = transport_.cancel_view();
    token.context.immediate_present = true;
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
    core::dispatch_on(runtime_.token,
                      run_refresh(graph_->video().flow(), std::move(token), completion));

    std::unique_lock<std::mutex> lock(completion->mutex);
    if (!completion->signal.wait_for(lock, kRefreshTimeout,
                                     [&completion] { return completion->done; })) {
      return core::ErrorCode::timeout;
    }
    return completion->result.status == StageStatus::failed
               ? core::Status{core::ErrorCode::render_failed}
               : core::Status{};
  }

  // ---- 工具 ------------------------------------------------------------

  void sync_clock(const core::TransportSnapshot& state, Clock::time_point at = Clock::now()) {
    const bool is_running = state.state == core::TransportState::playing;
    media_clock_.update(state.playhead, state.speed, state.epoch, is_running, at);
    if (graph_ != nullptr && graph_->audio() != nullptr) {
      audio_clock_.reset_anchor(state.playhead, state.speed, state.epoch, is_running,
                                graph_->audio()->format().sample_rate);
    }
  }

  void notify_sink_clock_changed() noexcept {
    if (graph_ != nullptr && graph_->video().sink() != nullptr) {
      graph_->video().sink()->notify_clock_changed();
    }
  }

  void abort_sink() noexcept {
    if (graph_ != nullptr && graph_->video().sink() != nullptr) {
      graph_->video().sink()->abort();
    }
  }

  void request_refill() noexcept {
    {
      std::lock_guard<std::mutex> lock(command_mutex_);
      if (quit_) {
        return;
      }
      refill_requested_ = true;
    }
    command_signal_.notify_all();
  }

  Status sync_epoch(std::uint64_t epoch, std::chrono::nanoseconds target) {
    return graph_->barrier().run(epoch, target);
  }

  std::uint64_t frame_index(std::chrono::nanoseconds timeline_ts) const {
    const std::chrono::nanoseconds interval = runtime_.clock.frame_interval();
    return static_cast<std::uint64_t>(timeline_ts.count() / interval.count());
  }

  std::uint64_t playback_index(std::chrono::nanoseconds position) const {
    const std::chrono::nanoseconds interval = runtime_.clock.frame_interval();
    if (position <= std::chrono::nanoseconds::zero() ||
        interval <= std::chrono::nanoseconds::zero()) {
      return 0;
    }
    const long double frames = static_cast<long double>(position.count()) /
                               static_cast<long double>(interval.count());
    return static_cast<std::uint64_t>(std::llround(frames));
  }

  bool wait_active() {
    std::unique_lock<std::mutex> lock(active_mutex_);
    return active_signal_.wait_for(lock, kDrainTimeout, [this] { return active_ == 0; });
  }

  void publish() {
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    published_ = state;
  }

  void shutdown() {
    {
      std::lock_guard<std::mutex> lock(command_mutex_);
      quit_ = true;
      for (const std::shared_ptr<Command>& pending : commands_) {
        {
          std::lock_guard<std::mutex> pending_lock(pending->mutex);
          pending->status = core::ErrorCode::shutting_down;
          pending->done = true;
        }
        pending->signal.notify_all();
      }
      commands_.clear();
    }
    command_signal_.notify_all();
    if (driver_.joinable()) {
      driver_.join();
    }

    // 排空顺序：停音频设备 -> 停泵 -> 失效代次唤醒汇点 -> 等音视频在途归零 -> 关准入 -> 拆图 -> 关设备。
    stop_audio_output();
    pump_.stop();
    const core::TransportSnapshot stopped = core::sync_wait(transport_.stop(admission_));
    sync_clock(stopped);
    abort_sink();
    wait_audio_idle();
    wait_active();
    admission_.close();
    admission_.wait_for_drain(kDrainTimeout);
    if (surface_ != nullptr) {
      surface_->on_flow_destroy();
    }
    graph_->shutdown();
    graph_.reset();
    if (audio_device_open_ && audio_output_ != nullptr) {
      audio_output_->close();
      audio_device_open_ = false;
    }
    surface_ = nullptr;
  }

  EditorRuntime& runtime_;
  VideoSurface* surface_;
  hal::IAudioOutput* audio_output_ = nullptr;
  bool audio_device_open_ = false;
  bool audio_started_ = false;
  std::int64_t audio_next_sample_ = 0;

  PlayerContent content_;
  std::unique_ptr<PlayerGraph> graph_;
  core::TokenAdmission admission_;
  core::Transport transport_;
  core::WallMediaClock media_clock_;
  core::AudioMediaClock audio_clock_;
  core::TokenPump pump_;

  std::thread driver_;
  std::atomic<std::thread::id> driver_id_{};
  bool playing_ = false;
  bool has_suspended_session_ = false;
  bool refill_requested_ = false;
  Clock::time_point next_tick_{};
  std::chrono::nanoseconds normal_drop_threshold_{0};
  std::atomic<std::size_t> consecutive_skipped_{0};
  std::atomic<float> master_volume_{1.0F};
  std::atomic<bool> master_muted_{false};
  std::atomic<bool> failed_{false};
  std::atomic<bool> loop_{false};
  std::atomic<std::int64_t> duration_ns_{0};

  std::mutex command_mutex_;
  std::condition_variable command_signal_;
  std::deque<std::shared_ptr<Command>> commands_;
  bool quit_ = false;

  mutable std::mutex snapshot_mutex_;
  core::TransportSnapshot published_;

  std::mutex active_mutex_;
  std::condition_variable active_signal_;
  std::size_t active_ = 0;

  std::mutex audio_mutex_;
  std::condition_variable audio_signal_;
  bool audio_in_flight_ = false;
};

MediaFlowPlayer::MediaFlowPlayer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

MediaFlowPlayer::~MediaFlowPlayer() = default;

core::Status MediaFlowPlayer::play() { return impl_->play(); }
core::Status MediaFlowPlayer::pause() { return impl_->pause(); }
core::Status MediaFlowPlayer::seek(std::chrono::nanoseconds position) {
  return impl_->seek(position);
}
core::Status MediaFlowPlayer::stop() { return impl_->stop(); }
core::Status MediaFlowPlayer::set_loop(bool enabled) { return impl_->set_loop(enabled); }

core::Status MediaFlowPlayer::set_volume(float volume) { return impl_->set_volume(volume); }
core::Status MediaFlowPlayer::set_mute(bool mute) { return impl_->set_mute(mute); }

core::TransportSnapshot MediaFlowPlayer::snapshot() const { return impl_->snapshot(); }
bool MediaFlowPlayer::loop_enabled() const noexcept { return impl_->loop_enabled(); }
std::chrono::nanoseconds MediaFlowPlayer::duration() const noexcept { return impl_->duration(); }

core::Status MediaFlowPlayer::rebuild(PlayerContent content) {
  return impl_->rebuild(std::move(content));
}

core::Expected<std::unique_ptr<MediaFlowPlayer>> MediaFlowPlayer::create(
    EditorRuntime& runtime, VideoSurface& surface, PlayerContent content,
    hal::IAudioOutput* audio_output) {
  auto impl = std::make_unique<Impl>(runtime, surface, std::move(content), audio_output);
  if (const core::Status initialized = impl->initialize(); !initialized.ok()) {
    return initialized.error();
  }
  impl->start();
  return std::unique_ptr<MediaFlowPlayer>(new MediaFlowPlayer(std::move(impl)));
}

}  // namespace mediaflow::editor
