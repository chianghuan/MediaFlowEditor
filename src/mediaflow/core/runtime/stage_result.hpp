// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

namespace mediaflow::core {

enum class StageStatus {
  ok,
  missing,
  no_material,
  failed,
  end_of_stream,
  end_of_file,
  skipped,
  cancelled,
};

enum class StageError {
  none,
  invalid_flow,
  too_many_samples,
  execution_failed,
};

}  // namespace mediaflow::core
