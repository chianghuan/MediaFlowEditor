#include "mediaflow/editor/player.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player_graph.hpp"
#include "mediaflow/editor/surface.hpp"

namespace mediaflow::editor {
namespace {

using Clock = std::chrono::steady_clock;
using core::StageResult;
using core::StageStatus;
using core::Status;
using core::Token;

// 停播、自然结束与析构时的在途排空上限：只保护异常路径，不参与常规节拍。
constexpr std::chrono::milliseconds kDrainTimeout{2000};
// 暂停态定位的单帧刷新上限。
constexpr std::chrono::milliseconds kRefreshTimeout{2000};
constexpr std::size_t kAdmissionCapacity = 4;

struct RefreshCompletion {
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
  StageResult result;
};

core::Task<void> run_refresh(core::Flow& flow, Token token,
                             std::shared_ptr<RefreshCompletion> completion) {
  StageResult result = co_await flow.execute(token);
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
  Impl(EditorRuntime& runtime, VideoSurface& surface, PlayerContent content)
      : runtime_(runtime),
        surface_(&surface),
        content_(std::move(content)),
        graph_(std::make_unique<PlayerGraph>(runtime, surface)),
        admission_(kAdmissionCapacity),
        transport_(runtime.control),
        pump_(admission_, runtime.clock,
              [this](Token token, core::TokenAdmission::Slot slot) {
                issue(std::move(token), std::move(slot));
              }) {
    duration_ns_.store(content_.duration.count(), std::memory_order_relaxed);
  }

  ~Impl() { shutdown(); }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  Status initialize() {
    const core::FlowUpdateResult result = graph_->compile(content_);
    if (!result.ok()) {
      return core::ErrorCode::invalid_argument;
    }
    publish();
    return {};
  }

  void start() { driver_ = std::thread([this] { run(); }); }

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

  // ---- 跨线程命令入口 --------------------------------------------------

  Status submit(Command::Kind kind, std::chrono::nanoseconds position = {},
                bool flag = false, PlayerContent content = {}) {
    if (std::this_thread::get_id() == driver_id_) {
      // 从驱动线程（含呈现回调）回调播控会等待自己，属于契约违反。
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

  // ---- 驱动线程 --------------------------------------------------------

  void run() {
    driver_id_ = std::this_thread::get_id();
    for (;;) {
      std::shared_ptr<Command> command;
      {
        std::unique_lock<std::mutex> lock(command_mutex_);
        if (commands_.empty() && quit_) {
          break;
        }
        if (commands_.empty() && !playing_) {
          command_signal_.wait(lock);
          continue;
        }
        if (!commands_.empty()) {
          command = std::move(commands_.front());
          commands_.pop_front();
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
    if (runtime_.clock.timestamp(pump_.next_index()) >= content_.duration) {
      finish_session(loop_.load(std::memory_order_relaxed));
      publish();
      return;
    }

    pump_.pump();
    advance_to(runtime_.clock.timestamp(pump_.next_index()));
    next_tick_ += runtime_.clock.frame_interval();
    publish();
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
      core::Expected<core::TransportSnapshot> rewound =
          core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
      if (!rewound) {
        return rewound.error();
      }
      state = rewound.value();
    }

    core::sync_wait(transport_.play());
    start_session(frame_index(state.playhead));
    return {};
  }

  Status do_pause() {
    if (!playing_) {
      return {};
    }
    // 停泵后不再发放；已发出的 token 允许完成呈现，播放头保留在最后推进处。
    pump_.stop();
    playing_ = false;
    core::sync_wait(transport_.pause());
    return {};
  }

  Status do_seek(std::chrono::nanoseconds position) {
    if (content_.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }
    const std::chrono::nanoseconds target =
        std::clamp(position, std::chrono::nanoseconds::zero(), content_.duration);

    const bool was_playing = playing_;
    if (was_playing) {
      pump_.stop();
    }

    core::Expected<core::TransportSnapshot> seeked =
        core::sync_wait(transport_.seek(target, admission_));
    if (!seeked) {
      return seeked.error();
    }
    const core::TransportSnapshot state = seeked.value();

    if (was_playing) {
      // 状态仍是 playing：以新代次重起会话，旧在途请求由准入失效。
      start_session(frame_index(target));
      return {};
    }
    if (state.state == core::TransportState::paused) {
      return refresh_frame(state, target);
    }
    return {};
  }

  Status do_stop() {
    pump_.stop();
    playing_ = false;
    // 先等已发放的 token 收尾，再归零：停止后不再有新帧送入输出面。
    wait_active();
    core::sync_wait(transport_.stop(admission_));
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    return {};
  }

  Status do_rebuild(PlayerContent content) {
    if (playing_) {
      return core::ErrorCode::invalid_argument;
    }
    const core::FlowUpdateResult result = graph_->compile(content);
    if (!result.ok()) {
      // 编译失败时保留旧内容与旧图，修正输入后可重试。
      return core::ErrorCode::invalid_argument;
    }
    content_ = std::move(content);
    duration_ns_.store(content_.duration.count(), std::memory_order_relaxed);
    // 新内容可能更短：播放头归零，避免停在越界时刻。
    core::sync_wait(transport_.stop(admission_));
    core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
    return {};
  }

  void start_session(std::uint64_t start_index) {
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());

    core::TokenPumpConfig config;
    config.output_kind = core::OutputKind::playback;
    config.speed = state.speed;
    config.epoch = state.epoch;
    // 预览不需要迟到判定：汇点永不为丢弃而等待。
    config.deadline_budget = std::chrono::nanoseconds{-1};
    config.cancel = transport_.cancel_view();
    config.clip_resolver = [this](std::chrono::nanoseconds timestamp) {
      return core::resolve_clip_requests(content_.timeline, timestamp);
    };

    pump_.restart(config, start_index);
    advance_to(runtime_.clock.timestamp(pump_.next_index()));
    playing_ = true;
    next_tick_ = Clock::now() + runtime_.clock.frame_interval();
  }

  // 自然结束（尾部）或失败收尾：循环开启则归零续播，否则停在尾部并暂停。
  void finish_session(bool resume_loop) {
    pump_.stop();
    wait_active();
    if (resume_loop && content_.duration > std::chrono::nanoseconds::zero()) {
      core::Expected<core::TransportSnapshot> rewound =
          core::sync_wait(transport_.seek(std::chrono::nanoseconds::zero(), admission_));
      if (rewound) {
        start_session(0);
        return;
      }
    }

    playing_ = false;
    core::sync_wait(transport_.pause());
    core::sync_wait(transport_.seek(content_.duration, admission_));
  }

  // ---- 帧发放与执行 ----------------------------------------------------

  void issue(Token token, core::TokenAdmission::Slot slot) {
    if (token.timeline_ts >= content_.duration) {
      slot.release();
      return;
    }
    {
      std::lock_guard<std::mutex> lock(active_mutex_);
      ++active_;
    }
    core::dispatch_on(runtime_.token,
                      run_token(graph_->flow(), std::move(token), std::move(slot), *this));
  }

  static core::Task<void> run_token(core::Flow& flow, Token token,
                                    core::TokenAdmission::Slot slot, Impl& impl) {
    StageResult result = co_await flow.execute(token);
    slot.release();
    impl.finish_token(std::move(result));
    co_return;
  }

  void finish_token(StageResult result) {
    {
      std::lock_guard<std::mutex> lock(active_mutex_);
      if (active_ > 0) {
        --active_;
      }
    }
    active_signal_.notify_all();
    if (result.status == StageStatus::failed) {
      failed_.store(true, std::memory_order_relaxed);
    }
  }

  Status refresh_frame(const core::TransportSnapshot& state, std::chrono::nanoseconds target) {
    Token token;
    token.epoch = state.epoch;
    token.timeline_ts = target;
    token.speed = state.speed;
    token.output_kind = core::OutputKind::playback;
    // 刷新帧不设截止时间：必须真正呈现。
    token.deadline = {};
    token.cancel = transport_.cancel_view();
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
    core::dispatch_on(runtime_.token, run_refresh(graph_->flow(), std::move(token), completion));

    std::unique_lock<std::mutex> lock(completion->mutex);
    if (!completion->signal.wait_for(lock, kRefreshTimeout,
                                     [&completion] { return completion->done; })) {
      return core::ErrorCode::timeout;
    }
    return completion->result.status == StageStatus::failed ? core::Status{core::ErrorCode::render_failed}
                                                            : core::Status{};
  }

  // ---- 工具 ------------------------------------------------------------

  void advance_to(std::chrono::nanoseconds target) {
    const core::TransportSnapshot state = core::sync_wait(transport_.snapshot());
    if (target > state.playhead) {
      core::sync_wait(transport_.advance(target - state.playhead));
    }
  }

  std::uint64_t frame_index(std::chrono::nanoseconds timeline_ts) const {
    const std::chrono::nanoseconds interval = runtime_.clock.frame_interval();
    return static_cast<std::uint64_t>(timeline_ts.count() / interval.count());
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

    // 排空顺序：停泵 -> 等在途 token -> 关准入 -> 图拆除 -> 释放输出面引用。
    pump_.stop();
    wait_active();
    admission_.close();
    admission_.wait_for_drain(kDrainTimeout);
    if (surface_ != nullptr) {
      surface_->on_flow_destroy();
    }
    graph_.reset();
    surface_ = nullptr;
  }

  EditorRuntime& runtime_;
  VideoSurface* surface_;
  PlayerContent content_;
  std::unique_ptr<PlayerGraph> graph_;
  core::TokenAdmission admission_;
  core::Transport transport_;
  core::TokenPump pump_;

  std::thread driver_;
  std::thread::id driver_id_;
  bool playing_ = false;
  Clock::time_point next_tick_{};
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

core::Status MediaFlowPlayer::set_volume(float volume) {
  // 音频占位：本轮不实现音频，接受并忽略。
  (void)volume;
  return {};
}

core::Status MediaFlowPlayer::set_mute(bool mute) {
  (void)mute;
  return {};
}

core::TransportSnapshot MediaFlowPlayer::snapshot() const { return impl_->snapshot(); }
bool MediaFlowPlayer::loop_enabled() const noexcept { return impl_->loop_enabled(); }
std::chrono::nanoseconds MediaFlowPlayer::duration() const noexcept { return impl_->duration(); }

core::Status MediaFlowPlayer::rebuild(PlayerContent content) {
  return impl_->rebuild(std::move(content));
}

core::Expected<std::unique_ptr<MediaFlowPlayer>> MediaFlowPlayer::create(EditorRuntime& runtime,
                                                                         VideoSurface& surface,
                                                                         PlayerContent content) {
  auto impl = std::make_unique<Impl>(runtime, surface, std::move(content));
  if (const core::Status initialized = impl->initialize(); !initialized.ok()) {
    return initialized.error();
  }
  impl->start();
  return std::unique_ptr<MediaFlowPlayer>(new MediaFlowPlayer(std::move(impl)));
}

}  // namespace mediaflow::editor
