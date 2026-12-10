// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/trace/trace.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>

namespace mediaflow::core {

void TokenTracer::logf(LogLevel level, const TraceContext& trace, const char* format, ...) const {
  if (!enabled(level)) {
    return;
  }

  char buffer[256];
  va_list args;
  va_start(args, format);
  const int written = std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  std::string_view message;
  if (written > 0) {
    const auto length = std::min(static_cast<std::size_t>(written), sizeof(buffer) - 1);
    message = std::string_view(buffer, length);
  }
  logger_->log(level, trace, message);
}

}  // namespace mediaflow::core
