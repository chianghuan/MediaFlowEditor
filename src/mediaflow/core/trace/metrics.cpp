#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

Metrics::Metrics(MetricsSink& sink, NowFunction now_fn) noexcept : sink_(&sink), now_(now_fn) {
  if (now_ == nullptr) {
    now_ = &Clock::now;
  }
}

void Metrics::phase(WaitPhase phase, std::string_view stage, const Token& token,
                    std::chrono::nanoseconds duration) const {
  if (sink_ == nullptr) {
    return;
  }

  PhaseSample sample;
  sample.phase = phase;
  sample.stage = stage;
  sample.token_id = token.id;
  sample.epoch = token.epoch;
  sample.duration = duration;
  sink_->on_phase(sample);
}

PhaseTimer::PhaseTimer(const Metrics* metrics) noexcept : metrics_(metrics) {
  if (metrics_ != nullptr && metrics_->enabled()) {
    start_ = metrics_->now();
  }
}

std::chrono::nanoseconds PhaseTimer::elapsed() const noexcept {
  if (metrics_ == nullptr || !metrics_->enabled()) {
    return std::chrono::nanoseconds::zero();
  }
  return metrics_->now() - start_;
}

void PhaseTimer::record(WaitPhase phase, std::string_view stage, const Token& token) const {
  if (metrics_ == nullptr || !metrics_->enabled()) {
    return;
  }
  metrics_->phase(phase, stage, token, elapsed());
}

}  // namespace mediaflow::core
