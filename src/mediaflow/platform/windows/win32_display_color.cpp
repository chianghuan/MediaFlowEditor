// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/win32_display_color.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

namespace mediaflow::platform::windows {
namespace {

struct Mat3 {
  double m[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
};

struct Vec3 {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
};

Mat3 mul_mat3(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    }
  }
  return r;
}

Vec3 mul_mat3_vec(const Mat3& a, Vec3 v) noexcept {
  return Vec3{
      a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z,
      a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
      a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z,
  };
}

bool invert_mat3(const Mat3& a, Mat3& out) noexcept {
  const double c00 = a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1];
  const double c01 = -(a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]);
  const double c02 = a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0];
  const double c10 = -(a.m[0][1] * a.m[2][2] - a.m[0][2] * a.m[2][1]);
  const double c11 = a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0];
  const double c12 = -(a.m[0][0] * a.m[2][1] - a.m[0][1] * a.m[2][0]);
  const double c20 = a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1];
  const double c21 = -(a.m[0][0] * a.m[1][2] - a.m[0][2] * a.m[1][0]);
  const double c22 = a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0];
  const double det = a.m[0][0] * c00 + a.m[0][1] * c01 + a.m[0][2] * c02;
  if (std::abs(det) < 1e-8) {
    return false;
  }
  const double inv = 1.0 / det;
  out.m[0][0] = c00 * inv;
  out.m[0][1] = c10 * inv;
  out.m[0][2] = c20 * inv;
  out.m[1][0] = c01 * inv;
  out.m[1][1] = c11 * inv;
  out.m[1][2] = c21 * inv;
  out.m[2][0] = c02 * inv;
  out.m[2][1] = c12 * inv;
  out.m[2][2] = c22 * inv;
  return true;
}

Vec3 xy_to_xyz(double x, double y) noexcept {
  return Vec3{x / y, 1.0, (1.0 - x - y) / y};
}

Mat3 bradford_adaptation(Vec3 src_white, Vec3 dst_white) noexcept {
  constexpr Mat3 kBradford{{{0.8951000, 0.2664000, -0.1614000},
                            {-0.7502000, 1.7135000, 0.0367000},
                            {0.0389000, -0.0685000, 1.0296000}}};
  Mat3 inv_bradford{};
  if (!invert_mat3(kBradford, inv_bradford)) {
    return Mat3{};
  }
  const Vec3 src_cone = mul_mat3_vec(kBradford, src_white);
  const Vec3 dst_cone = mul_mat3_vec(kBradford, dst_white);
  if (std::abs(src_cone.x) < 1e-8 || std::abs(src_cone.y) < 1e-8 || std::abs(src_cone.z) < 1e-8) {
    return Mat3{};
  }
  Mat3 scale{};
  scale.m[0][0] = dst_cone.x / src_cone.x;
  scale.m[1][1] = dst_cone.y / src_cone.y;
  scale.m[2][2] = dst_cone.z / src_cone.z;
  return mul_mat3(inv_bradford, mul_mat3(scale, kBradford));
}

bool rgb_to_xyz_from_xy(double rx, double ry, double gx, double gy, double bx, double by,
                        Vec3 white, Mat3& out) noexcept {
  if (ry <= 0.05 || gy <= 0.05 || by <= 0.005 || white.y <= 0.05) {
    return false;
  }
  Mat3 basis{};
  const Vec3 r = xy_to_xyz(rx, ry);
  const Vec3 g = xy_to_xyz(gx, gy);
  const Vec3 b = xy_to_xyz(bx, by);
  basis.m[0][0] = r.x;
  basis.m[1][0] = r.y;
  basis.m[2][0] = r.z;
  basis.m[0][1] = g.x;
  basis.m[1][1] = g.y;
  basis.m[2][1] = g.z;
  basis.m[0][2] = b.x;
  basis.m[1][2] = b.y;
  basis.m[2][2] = b.z;

  Mat3 inv_b{};
  if (!invert_mat3(basis, inv_b)) {
    return false;
  }
  const Vec3 s = mul_mat3_vec(inv_b, white);
  if (s.x <= 0.0 || s.y <= 0.0 || s.z <= 0.0) {
    return false;
  }
  for (int row = 0; row < 3; ++row) {
    out.m[row][0] = basis.m[row][0] * s.x;
    out.m[row][1] = basis.m[row][1] * s.y;
    out.m[row][2] = basis.m[row][2] * s.z;
  }
  return true;
}

DisplayColorMatrix3x3 finalize_matrix(const Mat3& m) noexcept {
  // 若与单位阵偏差极小（标准 sRGB 显示器），直接关闭矩阵跳过多余计算。
  double max_diff = 0.0;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      const double expected = (i == j) ? 1.0 : 0.0;
      const double diff = std::abs(m.m[i][j] - expected);
      if (diff > max_diff) {
        max_diff = diff;
      }
      if (!std::isfinite(m.m[i][j]) || std::abs(m.m[i][j]) > 4.0) {
        return DisplayColorMatrix3x3{};
      }
    }
  }
  if (max_diff < 0.015) {
    return DisplayColorMatrix3x3{};
  }
  DisplayColorMatrix3x3 out{};
  out.enabled = true;
  for (int j = 0; j < 3; ++j) {
    out.row0[static_cast<std::size_t>(j)] = static_cast<float>(m.m[0][j]);
    out.row1[static_cast<std::size_t>(j)] = static_cast<float>(m.m[1][j]);
    out.row2[static_cast<std::size_t>(j)] = static_cast<float>(m.m[2][j]);
  }
  return out;
}

std::uint32_t read_be_u32(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24U) | (static_cast<std::uint32_t>(p[1]) << 16U) |
         (static_cast<std::uint32_t>(p[2]) << 8U) | static_cast<std::uint32_t>(p[3]);
}

double read_s15fixed16(const std::uint8_t* p) noexcept {
  const auto raw = static_cast<std::int32_t>(read_be_u32(p));
  return static_cast<double>(raw) / 65536.0;
}

bool is_monitor_advanced_color_enabled(const wchar_t* gdi_device_name) noexcept {
  std::uint32_t path_count = 0;
  std::uint32_t mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
          ERROR_SUCCESS ||
      path_count == 0) {
    return false;
  }
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                         modes.data(), nullptr) != ERROR_SUCCESS) {
    return false;
  }

  for (std::uint32_t i = 0; i < path_count; ++i) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
    src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src_name.header.size = sizeof(src_name);
    src_name.header.adapterId = paths[i].sourceInfo.adapterId;
    src_name.header.id = paths[i].sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) {
      continue;
    }
    if (std::wcscmp(src_name.viewGdiDeviceName, gdi_device_name) != 0) {
      continue;
    }

    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color_info{};
    color_info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    color_info.header.size = sizeof(color_info);
    color_info.header.adapterId = paths[i].targetInfo.adapterId;
    color_info.header.id = paths[i].targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&color_info.header) == ERROR_SUCCESS) {
      return color_info.advancedColorEnabled != 0;
    }
  }
  return false;
}

bool query_dxgi_output_primaries(HMONITOR monitor, DisplayColorMatrix3x3& out) noexcept {
  IDXGIFactory4* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))) ||
      factory == nullptr) {
    return false;
  }
  bool found = false;
  for (UINT ai = 0; !found; ++ai) {
    IDXGIAdapter1* adapter = nullptr;
    if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND || adapter == nullptr) {
      break;
    }
    for (UINT oi = 0; !found; ++oi) {
      IDXGIOutput* output = nullptr;
      if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND || output == nullptr) {
        break;
      }
      IDXGIOutput6* output6 = nullptr;
      if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                           reinterpret_cast<void**>(&output6))) &&
          output6 != nullptr) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output6->GetDesc1(&desc1)) && desc1.Monitor == monitor) {
          out = compute_display_color_from_primaries(
              desc1.RedPrimary[0], desc1.RedPrimary[1], desc1.GreenPrimary[0],
              desc1.GreenPrimary[1], desc1.BluePrimary[0], desc1.BluePrimary[1],
              desc1.WhitePoint[0], desc1.WhitePoint[1]);
          found = true;
        }
        output6->Release();
      }
      output->Release();
    }
    adapter->Release();
  }
  factory->Release();
  return found;
}

}  // namespace

DisplayColorMatrix3x3 compute_display_color_from_icc(const std::uint8_t* icc_data,
                                                     std::size_t icc_size) noexcept {
  if (icc_data == nullptr || icc_size < 132) {
    return DisplayColorMatrix3x3{};
  }
  // 校验 ICC 头魔数 'acsp'（偏移 36）。
  if (std::memcmp(icc_data + 36, "acsp", 4) != 0) {
    return DisplayColorMatrix3x3{};
  }
  // 仅处理 RGB 色彩空间（偏移 16 == 'RGB '）。
  if (std::memcmp(icc_data + 16, "RGB ", 4) != 0) {
    return DisplayColorMatrix3x3{};
  }

  const std::uint32_t tag_count = read_be_u32(icc_data + 128);
  if (tag_count == 0 || tag_count > 256 ||
      132U + static_cast<std::size_t>(tag_count) * 12U > icc_size) {
    return DisplayColorMatrix3x3{};
  }

  bool has_r = false;
  bool has_g = false;
  bool has_b = false;
  Vec3 r_xyz{};
  Vec3 g_xyz{};
  Vec3 b_xyz{};

  for (std::uint32_t i = 0; i < tag_count; ++i) {
    const std::uint8_t* entry = icc_data + 132U + static_cast<std::size_t>(i) * 12U;
    const std::uint32_t offset = read_be_u32(entry + 4);
    const std::uint32_t size = read_be_u32(entry + 8);
    if (size < 20 || static_cast<std::size_t>(offset) + size > icc_size) {
      continue;
    }
    const std::uint8_t* tag = icc_data + offset;
    if (std::memcmp(tag, "XYZ ", 4) != 0) {
      continue;
    }
    const Vec3 xyz{read_s15fixed16(tag + 8), read_s15fixed16(tag + 12), read_s15fixed16(tag + 16)};
    if (std::memcmp(entry, "rXYZ", 4) == 0) {
      r_xyz = xyz;
      has_r = true;
    } else if (std::memcmp(entry, "gXYZ", 4) == 0) {
      g_xyz = xyz;
      has_g = true;
    } else if (std::memcmp(entry, "bXYZ", 4) == 0) {
      b_xyz = xyz;
      has_b = true;
    }
  }

  if (!has_r || !has_g || !has_b) {
    return DisplayColorMatrix3x3{};
  }

  // 检验 D50 PCS 白点加和合理性（避免异常/LUT-only 占位矩阵）。
  const double sum_x = r_xyz.x + g_xyz.x + b_xyz.x;
  const double sum_y = r_xyz.y + g_xyz.y + b_xyz.y;
  const double sum_z = r_xyz.z + g_xyz.z + b_xyz.z;
  if (sum_x < 0.7 || sum_x > 1.3 || sum_y < 0.8 || sum_y > 1.2 || sum_z < 0.5 || sum_z > 1.2) {
    return DisplayColorMatrix3x3{};
  }

  Mat3 display_to_d50{};
  display_to_d50.m[0][0] = r_xyz.x;
  display_to_d50.m[1][0] = r_xyz.y;
  display_to_d50.m[2][0] = r_xyz.z;
  display_to_d50.m[0][1] = g_xyz.x;
  display_to_d50.m[1][1] = g_xyz.y;
  display_to_d50.m[2][1] = g_xyz.z;
  display_to_d50.m[0][2] = b_xyz.x;
  display_to_d50.m[1][2] = b_xyz.y;
  display_to_d50.m[2][2] = b_xyz.z;

  Mat3 inv_display{};
  if (!invert_mat3(display_to_d50, inv_display)) {
    return DisplayColorMatrix3x3{};
  }

  // 计算标准 sRGB(D65) 经 Bradford 色适应到 ICC PCS D50 的矩阵。
  const Vec3 d65 = xy_to_xyz(0.3127, 0.3290);
  const Vec3 d50{0.9642, 1.0000, 0.8249};
  Mat3 srgb_d65{};
  if (!rgb_to_xyz_from_xy(0.640, 0.330, 0.300, 0.600, 0.150, 0.060, d65, srgb_d65)) {
    return DisplayColorMatrix3x3{};
  }
  const Mat3 srgb_d50 = mul_mat3(bradford_adaptation(d65, d50), srgb_d65);
  const Mat3 srgb_to_display = mul_mat3(inv_display, srgb_d50);
  return finalize_matrix(srgb_to_display);
}

DisplayColorMatrix3x3 compute_display_color_from_primaries(double rx, double ry, double gx,
                                                           double gy, double bx, double by,
                                                           double wx, double wy) noexcept {
  if (wy <= 0.05) {
    return DisplayColorMatrix3x3{};
  }
  const Vec3 d65 = xy_to_xyz(0.3127, 0.3290);
  const Vec3 dst_white = xy_to_xyz(wx, wy);

  Mat3 srgb_d65{};
  Mat3 display_xyz{};
  if (!rgb_to_xyz_from_xy(0.640, 0.330, 0.300, 0.600, 0.150, 0.060, d65, srgb_d65) ||
      !rgb_to_xyz_from_xy(rx, ry, gx, gy, bx, by, dst_white, display_xyz)) {
    return DisplayColorMatrix3x3{};
  }
  Mat3 inv_display{};
  if (!invert_mat3(display_xyz, inv_display)) {
    return DisplayColorMatrix3x3{};
  }
  const Mat3 adapt = bradford_adaptation(d65, dst_white);
  const Mat3 srgb_to_display = mul_mat3(inv_display, mul_mat3(adapt, srgb_d65));
  return finalize_matrix(srgb_to_display);
}

DisplayColorMatrix3x3 query_window_display_color(void* hwnd_raw) noexcept {
  HWND hwnd = static_cast<HWND>(hwnd_raw);
  HMONITOR monitor =
      hwnd != nullptr ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
  if (monitor == nullptr) {
    return DisplayColorMatrix3x3{};
  }

  MONITORINFOEXW mon_info{};
  mon_info.cbSize = sizeof(mon_info);
  if (!GetMonitorInfoW(monitor, &mon_info)) {
    return DisplayColorMatrix3x3{};
  }

  // 若系统已启用 Win11 ACM（自动色彩管理）或 HDR，则 DWM 已自动对 sRGB 窗口做色域映射，
  // 本端必须直通单位阵避免二次压缩。
  if (is_monitor_advanced_color_enabled(mon_info.szDevice)) {
    DisplayColorMatrix3x3 out{};
    out.enabled = false;
    out.advanced_color_active = true;
    return out;
  }

  // 1. 优先读取该显示器绑定的 ICC Profile。
  HDC mon_dc = CreateDCW(L"DISPLAY", mon_info.szDevice, nullptr, nullptr);
  if (mon_dc != nullptr) {
    DWORD path_len = 0;
    GetICMProfileW(mon_dc, &path_len, nullptr);
    if (path_len > 1 && path_len < 4096) {
      std::vector<wchar_t> path(path_len, L'\0');
      if (GetICMProfileW(mon_dc, &path_len, path.data())) {
        std::ifstream ifs(path.data(), std::ios::binary | std::ios::ate);
        if (ifs) {
          const auto sz = ifs.tellg();
          if (sz > 132 && sz < 16 * 1024 * 1024) {
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
            ifs.seekg(0, std::ios::beg);
            if (ifs.read(reinterpret_cast<char*>(bytes.data()), sz)) {
              const DisplayColorMatrix3x3 parsed =
                  compute_display_color_from_icc(bytes.data(), bytes.size());
              if (parsed.enabled) {
                DeleteDC(mon_dc);
                return parsed;
              }
            }
          }
        }
      }
    }
    DeleteDC(mon_dc);
  }

  // 2. 兜底查询 DXGIOutput6 原生 EDID 三原色坐标。
  DisplayColorMatrix3x3 dxgi_mat{};
  if (query_dxgi_output_primaries(monitor, dxgi_mat)) {
    return dxgi_mat;
  }
  return DisplayColorMatrix3x3{};
}

}  // namespace mediaflow::platform::windows
