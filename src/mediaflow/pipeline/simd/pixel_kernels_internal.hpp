// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 内部实现契约：由按架构划分的 .cpp 编译单元分别实现，并由 pixel_kernels_dispatch.cpp 分派。

#include <cstddef>
#include <cstdint>

#include "mediaflow/pipeline/simd/pixel_kernels.hpp"

namespace mediaflow::pipeline::simd::detail {

void convert_row_scalar_tail(const std::uint8_t* y_row, const std::uint8_t* u_row,
                             const std::uint8_t* v_row, std::uint8_t* out_row,
                             std::size_t x_begin, std::size_t width, const IntMatrixQ13& matrix,
                             bool nv12, bool dst_bgra) noexcept;

void yuv420_to_rgb32_scalar(const YuvToRgbParams& params) noexcept;
void blit_row_1to1_source_over_scalar(std::uint8_t* dst, const std::uint8_t* src,
                                      std::size_t pixel_count, bool source_is_rgba,
                                      bool dst_is_black) noexcept;

void yuv420_to_rgb32_neon(const YuvToRgbParams& params) noexcept;
void blit_row_1to1_source_over_neon(std::uint8_t* dst, const std::uint8_t* src,
                                    std::size_t pixel_count, bool source_is_rgba,
                                    bool dst_is_black) noexcept;

void yuv420_to_rgb32_avx2(const YuvToRgbParams& params) noexcept;
void blit_row_1to1_source_over_avx2(std::uint8_t* dst, const std::uint8_t* src,
                                    std::size_t pixel_count, bool source_is_rgba,
                                    bool dst_is_black) noexcept;

}  // namespace mediaflow::pipeline::simd::detail
