// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/vulkan/vulkan_renderer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/platform/vulkan/vulkan_internal.hpp"

// 由 glslangValidator 在构建期生成的内嵌 SPIR-V 着色器字节码。
#include "color_convert_nv12_frag_spv.hpp"
#include "color_convert_rgb_frag_spv.hpp"
#include "color_convert_vert_spv.hpp"
#include "color_convert_yuv420p_frag_spv.hpp"
#include "compose_frag_spv.hpp"
#include "compose_vert_spv.hpp"

namespace mediaflow::platform::vulkan {
namespace {

constexpr std::array<hal::PixelFormat, 2> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8};
constexpr std::array<hal::TransferFunction, 2> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb};
constexpr std::uint32_t kMaxTextureSize = 8192;
constexpr std::uint32_t kMaxLayerCount = 64;

struct ColorConvertPushConstants {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 255.0F / 219.0F;
  float r_v = 1.5748F;
  float g_u = -0.187324F;
  float g_v = -0.468124F;
  float b_u = 1.8556F;
  float chroma_scale = 255.0F / 224.0F;
  std::uint32_t flags = 0;
  float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
};
static_assert(sizeof(ColorConvertPushConstants) == 80);

struct ComposePushConstants {
  float col0[4];
  float col1[4];
  float col2[4];
  float col3[4];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t multiply_mode;
  std::uint32_t pad0;
  std::uint32_t pad1;
};
static_assert(sizeof(ComposePushConstants) == 96);

struct Mat3 {
  double m[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
};

struct PrimariesXy {
  double rx, ry, gx, gy, bx, by;
};

PrimariesXy primaries_xy(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt601:
      return {0.630, 0.340, 0.310, 0.595, 0.155, 0.070};
    case hal::ColorPrimaries::display_p3:
      return {0.680, 0.320, 0.265, 0.690, 0.150, 0.060};
    case hal::ColorPrimaries::bt2020:
      return {0.708, 0.292, 0.170, 0.797, 0.131, 0.046};
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
    default:
      return {0.640, 0.330, 0.300, 0.600, 0.150, 0.060};
  }
}

Mat3 invert_mat3(const Mat3& a) noexcept {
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
  if (std::abs(det) < 1e-12) {
    return Mat3{};
  }
  const double inv = 1.0 / det;
  Mat3 r;
  r.m[0][0] = c00 * inv;
  r.m[0][1] = c10 * inv;
  r.m[0][2] = c20 * inv;
  r.m[1][0] = c01 * inv;
  r.m[1][1] = c11 * inv;
  r.m[1][2] = c21 * inv;
  r.m[2][0] = c02 * inv;
  r.m[2][1] = c12 * inv;
  r.m[2][2] = c22 * inv;
  return r;
}

Mat3 mul_mat3(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    }
  }
  return r;
}

Mat3 rgb_to_xyz_mat3(hal::ColorPrimaries p) noexcept {
  constexpr double kD65X = 0.3127;
  constexpr double kD65Y = 0.3290;
  const PrimariesXy xy = primaries_xy(p);
  Mat3 basis;
  basis.m[0][0] = xy.rx / xy.ry;
  basis.m[1][0] = 1.0;
  basis.m[2][0] = (1.0 - xy.rx - xy.ry) / xy.ry;
  basis.m[0][1] = xy.gx / xy.gy;
  basis.m[1][1] = 1.0;
  basis.m[2][1] = (1.0 - xy.gx - xy.gy) / xy.gy;
  basis.m[0][2] = xy.bx / xy.by;
  basis.m[1][2] = 1.0;
  basis.m[2][2] = (1.0 - xy.bx - xy.by) / xy.by;

  const double wx = kD65X / kD65Y;
  const double wy = 1.0;
  const double wz = (1.0 - kD65X - kD65Y) / kD65Y;
  const Mat3 inv_b = invert_mat3(basis);
  const double sr = inv_b.m[0][0] * wx + inv_b.m[0][1] * wy + inv_b.m[0][2] * wz;
  const double sg = inv_b.m[1][0] * wx + inv_b.m[1][1] * wy + inv_b.m[1][2] * wz;
  const double sb = inv_b.m[2][0] * wx + inv_b.m[2][1] * wy + inv_b.m[2][2] * wz;

  Mat3 res;
  for (int row = 0; row < 3; ++row) {
    res.m[row][0] = basis.m[row][0] * sr;
    res.m[row][1] = basis.m[row][1] * sg;
    res.m[row][2] = basis.m[row][2] * sb;
  }
  return res;
}

ColorConvertPushConstants make_color_push_constants(const hal::ColorInfo& src,
                                                    const hal::ColorInfo& dst, int rotation_cw,
                                                    bool flip_horizontal) noexcept {
  ColorConvertPushConstants pc{};
  const bool full_range = src.range == hal::ColorRange::full;
  pc.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
  pc.y_scale = full_range ? 1.0F : (255.0F / 219.0F);
  pc.chroma_scale = full_range ? 1.0F : (255.0F / 224.0F);

  switch (src.matrix) {
    case hal::MatrixCoefficients::bt601:
      pc.r_v = 1.402F;
      pc.g_u = -0.344136F;
      pc.g_v = -0.714136F;
      pc.b_u = 1.772F;
      break;
    case hal::MatrixCoefficients::bt2020_ncl:
      pc.r_v = 1.4746F;
      pc.g_u = -0.164553F;
      pc.g_v = -0.571353F;
      pc.b_u = 1.8814F;
      break;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::smpte2085:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      pc.r_v = 1.5748F;
      pc.g_u = -0.187324F;
      pc.g_v = -0.468124F;
      pc.b_u = 1.8556F;
      break;
  }

  const int norm_rot = ((rotation_cw % 360) + 360) % 360;
  std::uint32_t rot_bits = 0;
  if (norm_rot == 90) {
    rot_bits = 1U;
  } else if (norm_rot == 180) {
    rot_bits = 2U;
  } else if (norm_rot == 270) {
    rot_bits = 3U;
  }
  pc.flags = rot_bits | (flip_horizontal ? 4U : 0U);

  if (src.primaries != hal::ColorPrimaries::unspecified &&
      dst.primaries != hal::ColorPrimaries::unspecified && src.primaries != dst.primaries) {
    const Mat3 m = mul_mat3(invert_mat3(rgb_to_xyz_mat3(dst.primaries)),
                            rgb_to_xyz_mat3(src.primaries));
    pc.flags |= 8U;
    for (int j = 0; j < 3; ++j) {
      pc.gamut_row0[j] = static_cast<float>(m.m[0][j]);
      pc.gamut_row1[j] = static_cast<float>(m.m[1][j]);
      pc.gamut_row2[j] = static_cast<float>(m.m[2][j]);
    }
  }
  return pc;
}

VkDescriptorSetLayout create_sampler_set_layout(VkDevice device, std::uint32_t count) noexcept {
  std::vector<VkDescriptorSetLayoutBinding> bindings(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[i].pImmutableSamplers = nullptr;
  }
  VkDescriptorSetLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  info.bindingCount = count;
  info.pBindings = bindings.data();
  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  if (vkCreateDescriptorSetLayout(device, &info, nullptr, &layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return layout;
}

VkPipelineLayout create_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout,
                                        VkShaderStageFlags pc_stages,
                                        std::uint32_t pc_size) noexcept {
  VkPushConstantRange pc_range{};
  pc_range.stageFlags = pc_stages;
  pc_range.offset = 0;
  pc_range.size = pc_size;

  VkPipelineLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  info.setLayoutCount = 1;
  info.pSetLayouts = &set_layout;
  info.pushConstantRangeCount = 1;
  info.pPushConstantRanges = &pc_range;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return layout;
}

VkRenderPass create_offscreen_render_pass(VkDevice device, VkFormat format,
                                          VkAttachmentLoadOp load_op) noexcept {
  VkAttachmentDescription att{};
  att.format = format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = load_op;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  VkAttachmentReference ref{};
  ref.attachment = 0;
  ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &ref;

  std::array<VkSubpassDependency, 2> deps{};
  deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  deps[0].dstSubpass = 0;
  deps[0].srcStageMask =
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

  deps[1].srcSubpass = 0;
  deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
  deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

  VkRenderPassCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  info.attachmentCount = 1;
  info.pAttachments = &att;
  info.subpassCount = 1;
  info.pSubpasses = &subpass;
  info.dependencyCount = static_cast<std::uint32_t>(deps.size());
  info.pDependencies = deps.data();

  VkRenderPass rp = VK_NULL_HANDLE;
  if (vkCreateRenderPass(device, &info, nullptr, &rp) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return rp;
}

VkPipeline create_graphics_pipeline(VkDevice device, VkRenderPass render_pass,
                                    VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs,
                                    VkPrimitiveTopology topology, bool enable_blend,
                                    hal::BlendMode blend_mode) noexcept {
  if (vs == VK_NULL_HANDLE || fs == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }

  std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vs;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fs;
  stages[1].pName = "main";

  VkPipelineVertexInputStateCreateInfo vertex_input{};
  vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly{};
  input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly.topology = topology;

  VkPipelineViewportStateCreateInfo viewport_state{};
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.viewportCount = 1;
  viewport_state.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo raster{};
  raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.cullMode = VK_CULL_MODE_NONE;
  raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
  raster.lineWidth = 1.0F;

  VkPipelineMultisampleStateCreateInfo msaa{};
  msaa.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  msaa.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  VkPipelineColorBlendAttachmentState blend_att{};
  blend_att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  if (enable_blend) {
    blend_att.blendEnable = VK_TRUE;
    blend_att.colorBlendOp = VK_BLEND_OP_ADD;
    blend_att.alphaBlendOp = VK_BLEND_OP_ADD;
    blend_att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    blend_att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    if (blend_mode == hal::BlendMode::source_over) {
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
      blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    } else if (blend_mode == hal::BlendMode::add) {
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
      blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    } else {
      // multiply：片元已输出 mix(1, src, a)，用 dst * src_out 精确混合。
      blend_att.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
      blend_att.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    }
  } else {
    blend_att.blendEnable = VK_FALSE;
  }

  VkPipelineColorBlendStateCreateInfo blend{};
  blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  blend.attachmentCount = 1;
  blend.pAttachments = &blend_att;

  const std::array<VkDynamicState, 2> dyn_states{VK_DYNAMIC_STATE_VIEWPORT,
                                                 VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic{};
  dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic.dynamicStateCount = static_cast<std::uint32_t>(dyn_states.size());
  dynamic.pDynamicStates = dyn_states.data();

  VkGraphicsPipelineCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  info.stageCount = static_cast<std::uint32_t>(stages.size());
  info.pStages = stages.data();
  info.pVertexInputState = &vertex_input;
  info.pInputAssemblyState = &input_assembly;
  info.pViewportState = &viewport_state;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &msaa;
  info.pColorBlendState = &blend;
  info.pDynamicState = &dynamic;
  info.layout = layout;
  info.renderPass = render_pass;
  info.subpass = 0;

  VkPipeline pipeline = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) !=
      VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return pipeline;
}

struct CommandSlot {
  VkDevice device = VK_NULL_HANDLE;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  ~CommandSlot() {
    if (device == VK_NULL_HANDLE) {
      return;
    }
    if (fence != VK_NULL_HANDLE) {
      vkDestroyFence(device, fence, nullptr);
    }
    if (desc_pool != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(device, desc_pool, nullptr);
    }
    if (cmd_pool != VK_NULL_HANDLE) {
      vkDestroyCommandPool(device, cmd_pool, nullptr);
    }
  }
};

VkFramebuffer ensure_framebuffer(VulkanTextureStorage& storage, VkRenderPass rp) noexcept {
  if (storage.cached_framebuffer != VK_NULL_HANDLE) {
    return storage.cached_framebuffer;
  }
  if (storage.device == VK_NULL_HANDLE || storage.plane_count == 0 ||
      storage.planes[0].view == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  VkFramebufferCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  info.renderPass = rp;
  info.attachmentCount = 1;
  info.pAttachments = &storage.planes[0].view;
  info.width = storage.planes[0].width;
  info.height = storage.planes[0].height;
  info.layers = 1;
  if (vkCreateFramebuffer(storage.device, &info, nullptr, &storage.cached_framebuffer) !=
      VK_SUCCESS) {
    storage.cached_framebuffer = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
  }
  storage.cached_render_pass = rp;
  return storage.cached_framebuffer;
}

}  // namespace

struct VulkanRenderer::Impl {
  explicit Impl(VulkanGpuContext& ctx) : ctx_impl(ctx.impl()) {
    if (!ctx.valid() || ctx_impl == nullptr) {
      return;
    }
    VkDevice dev = ctx_impl->device;

    VkSamplerCreateInfo s_info{};
    s_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    s_info.magFilter = VK_FILTER_LINEAR;
    s_info.minFilter = VK_FILTER_LINEAR;
    s_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    s_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(dev, &s_info, nullptr, &linear_sampler) != VK_SUCCESS) {
      return;
    }

    set_layout_1 = create_sampler_set_layout(dev, 1);
    set_layout_2 = create_sampler_set_layout(dev, 2);
    set_layout_3 = create_sampler_set_layout(dev, 3);
    if (set_layout_1 == VK_NULL_HANDLE || set_layout_2 == VK_NULL_HANDLE ||
        set_layout_3 == VK_NULL_HANDLE) {
      return;
    }

    layout_nv12 = create_pipeline_layout(dev, set_layout_2, VK_SHADER_STAGE_FRAGMENT_BIT,
                                         sizeof(ColorConvertPushConstants));
    layout_yuv420p = create_pipeline_layout(dev, set_layout_3, VK_SHADER_STAGE_FRAGMENT_BIT,
                                            sizeof(ColorConvertPushConstants));
    layout_rgb = create_pipeline_layout(dev, set_layout_1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                        sizeof(ColorConvertPushConstants));
    layout_compose = create_pipeline_layout(
        dev, set_layout_1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        sizeof(ComposePushConstants));
    if (layout_nv12 == VK_NULL_HANDLE || layout_yuv420p == VK_NULL_HANDLE ||
        layout_rgb == VK_NULL_HANDLE || layout_compose == VK_NULL_HANDLE) {
      return;
    }

    VkShaderModule mod_cc_vs = vk_create_shader_module(
        dev, kSpvColorConvertVert, sizeof(kSpvColorConvertVert) / sizeof(std::uint32_t));
    VkShaderModule mod_cc_nv12 = vk_create_shader_module(
        dev, kSpvColorConvertNv12Frag, sizeof(kSpvColorConvertNv12Frag) / sizeof(std::uint32_t));
    VkShaderModule mod_cc_yuv = vk_create_shader_module(
        dev, kSpvColorConvertYuvFrag, sizeof(kSpvColorConvertYuvFrag) / sizeof(std::uint32_t));
    VkShaderModule mod_cc_rgb = vk_create_shader_module(
        dev, kSpvColorConvertRgbFrag, sizeof(kSpvColorConvertRgbFrag) / sizeof(std::uint32_t));
    VkShaderModule mod_comp_vs = vk_create_shader_module(
        dev, kSpvComposeVert, sizeof(kSpvComposeVert) / sizeof(std::uint32_t));
    VkShaderModule mod_comp_fs = vk_create_shader_module(
        dev, kSpvComposeFrag, sizeof(kSpvComposeFrag) / sizeof(std::uint32_t));

    const std::array<VkFormat, 2> fmts{VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    bool ok = (mod_cc_vs != VK_NULL_HANDLE && mod_cc_nv12 != VK_NULL_HANDLE &&
               mod_cc_yuv != VK_NULL_HANDLE && mod_cc_rgb != VK_NULL_HANDLE &&
               mod_comp_vs != VK_NULL_HANDLE && mod_comp_fs != VK_NULL_HANDLE);

    for (std::size_t f = 0; ok && f < 2; ++f) {
      rp_convert[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_DONT_CARE);
      rp_compose[f] = create_offscreen_render_pass(dev, fmts[f], VK_ATTACHMENT_LOAD_OP_CLEAR);
      if (rp_convert[f] == VK_NULL_HANDLE || rp_compose[f] == VK_NULL_HANDLE) {
        ok = false;
        break;
      }
      pso_nv12[f] = create_graphics_pipeline(dev, rp_convert[f], layout_nv12, mod_cc_vs,
                                             mod_cc_nv12, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                             false, hal::BlendMode::source_over);
      pso_yuv420p[f] = create_graphics_pipeline(dev, rp_convert[f], layout_yuv420p, mod_cc_vs,
                                                mod_cc_yuv, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                false, hal::BlendMode::source_over);
      pso_rgb[f] = create_graphics_pipeline(dev, rp_convert[f], layout_rgb, mod_cc_vs, mod_cc_rgb,
                                            VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                                            hal::BlendMode::source_over);
      pso_compose[f][0] = create_graphics_pipeline(
          dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::source_over);
      pso_compose[f][1] = create_graphics_pipeline(
          dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::add);
      pso_compose[f][2] = create_graphics_pipeline(
          dev, rp_compose[f], layout_compose, mod_comp_vs, mod_comp_fs,
          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, hal::BlendMode::multiply);

      ok = (pso_nv12[f] != VK_NULL_HANDLE && pso_yuv420p[f] != VK_NULL_HANDLE &&
            pso_rgb[f] != VK_NULL_HANDLE && pso_compose[f][0] != VK_NULL_HANDLE &&
            pso_compose[f][1] != VK_NULL_HANDLE && pso_compose[f][2] != VK_NULL_HANDLE);
    }

    if (mod_cc_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_vs, nullptr);
    if (mod_cc_nv12 != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_nv12, nullptr);
    if (mod_cc_yuv != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_yuv, nullptr);
    if (mod_cc_rgb != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_cc_rgb, nullptr);
    if (mod_comp_vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_vs, nullptr);
    if (mod_comp_fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod_comp_fs, nullptr);

    ready = ok;
  }

  ~Impl() {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    ctx_impl->drain_fences();
    VkDevice dev = ctx_impl->device;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      vkDeviceWaitIdle(dev);
    }
    {
      std::lock_guard<std::mutex> slock(slot_mutex);
      free_slots.clear();
      all_slots.clear();
    }
    for (std::size_t f = 0; f < 2; ++f) {
      if (pso_nv12[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_nv12[f], nullptr);
      if (pso_yuv420p[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_yuv420p[f], nullptr);
      if (pso_rgb[f] != VK_NULL_HANDLE) vkDestroyPipeline(dev, pso_rgb[f], nullptr);
      for (std::size_t b = 0; b < 3; ++b) {
        if (pso_compose[f][b] != VK_NULL_HANDLE) {
          vkDestroyPipeline(dev, pso_compose[f][b], nullptr);
        }
      }
      if (rp_convert[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_convert[f], nullptr);
      if (rp_compose[f] != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp_compose[f], nullptr);
    }
    if (layout_nv12 != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_nv12, nullptr);
    if (layout_yuv420p != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_yuv420p, nullptr);
    if (layout_rgb != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_rgb, nullptr);
    if (layout_compose != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, layout_compose, nullptr);
    if (set_layout_1 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_1, nullptr);
    if (set_layout_2 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_2, nullptr);
    if (set_layout_3 != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(dev, set_layout_3, nullptr);
    if (linear_sampler != VK_NULL_HANDLE) vkDestroySampler(dev, linear_sampler, nullptr);
  }

  CommandSlot* acquire_slot() {
    std::lock_guard<std::mutex> lock(slot_mutex);
    if (!free_slots.empty()) {
      CommandSlot* slot = free_slots.back();
      free_slots.pop_back();
      return slot;
    }

    auto slot = std::make_unique<CommandSlot>();
    slot->device = ctx_impl->device;

    VkCommandPoolCreateInfo cp_info{};
    cp_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp_info.queueFamilyIndex = ctx_impl->graphics_queue_family;
    if (vkCreateCommandPool(ctx_impl->device, &cp_info, nullptr, &slot->cmd_pool) != VK_SUCCESS) {
      return nullptr;
    }

    VkCommandBufferAllocateInfo cb_info{};
    cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cb_info.commandPool = slot->cmd_pool;
    cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_info.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(ctx_impl->device, &cb_info, &slot->cmd) != VK_SUCCESS) {
      return nullptr;
    }

    VkDescriptorPoolSize pool_size{};
    pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_size.descriptorCount = kMaxLayerCount * 3U;

    VkDescriptorPoolCreateInfo dp_info{};
    dp_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dp_info.maxSets = kMaxLayerCount + 4U;
    dp_info.poolSizeCount = 1;
    dp_info.pPoolSizes = &pool_size;
    if (vkCreateDescriptorPool(ctx_impl->device, &dp_info, nullptr, &slot->desc_pool) !=
        VK_SUCCESS) {
      return nullptr;
    }

    VkFenceCreateInfo f_info{};
    f_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(ctx_impl->device, &f_info, nullptr, &slot->fence) != VK_SUCCESS) {
      return nullptr;
    }

    CommandSlot* raw = slot.get();
    all_slots.push_back(std::move(slot));
    return raw;
  }

  void release_slot(CommandSlot* slot) noexcept {
    if (slot == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(slot_mutex);
    free_slots.push_back(slot);
  }

  VulkanGpuContext::Impl* ctx_impl = nullptr;
  bool ready = false;
  bool configured = false;
  hal::RendererConfig config{};
  std::atomic<std::int64_t> latency_ns{0};

  VkSampler linear_sampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_1 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_2 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_3 = VK_NULL_HANDLE;

  VkPipelineLayout layout_nv12 = VK_NULL_HANDLE;
  VkPipelineLayout layout_yuv420p = VK_NULL_HANDLE;
  VkPipelineLayout layout_rgb = VK_NULL_HANDLE;
  VkPipelineLayout layout_compose = VK_NULL_HANDLE;

  std::array<VkRenderPass, 2> rp_convert{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkRenderPass, 2> rp_compose{VK_NULL_HANDLE, VK_NULL_HANDLE};

  std::array<VkPipeline, 2> pso_nv12{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, 2> pso_yuv420p{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, 2> pso_rgb{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<std::array<VkPipeline, 3>, 2> pso_compose{};

  std::mutex slot_mutex;
  std::vector<std::unique_ptr<CommandSlot>> all_slots;
  std::vector<CommandSlot*> free_slots;
};

VulkanRenderer::VulkanRenderer(VulkanContextOptions options)
    : context_(std::move(options)), impl_(std::make_unique<Impl>(context_)) {}

VulkanRenderer::~VulkanRenderer() { reset_pools(); }

bool VulkanRenderer::valid() const noexcept {
  return context_.valid() && impl_ != nullptr && impl_->ready;
}

hal::RendererCapabilities VulkanRenderer::query_capabilities() const noexcept {
  return hal::RendererCapabilities{
      kMaxTextureSize,
      kMaxTextureSize,
      kMaxLayerCount,
      std::span<const hal::PixelFormat>(kOutputFormats.data(), kOutputFormats.size()),
      std::span<const hal::TransferFunction>(kTransferFunctions.data(), kTransferFunctions.size()),
  };
}

core::Status VulkanRenderer::configure(const hal::RendererConfig& config) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (config.output.width == 0 || config.output.height == 0 ||
      config.output.width > kMaxTextureSize || config.output.height > kMaxTextureSize) {
    return core::ErrorCode::invalid_argument;
  }
  if (config.output.format != hal::PixelFormat::bgra8 &&
      config.output.format != hal::PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }
  if (config.output.kind != hal::TextureKind::native_texture &&
      config.output.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (config.output_color.hdr()) {
    return core::ErrorCode::unsupported_format;
  }

  impl_->config = config;
  impl_->configured = true;
  return {};
}

bool VulkanRenderer::supports_input(hal::PixelFormat format) const noexcept {
  if (!valid()) {
    return false;
  }
  return format == hal::PixelFormat::nv12 || format == hal::PixelFormat::yuv420p ||
         format == hal::PixelFormat::bgra8 || format == hal::PixelFormat::rgba8;
}

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::convert(
    const hal::GpuColorConvertRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output_width == 0 || request.output_height == 0 ||
      request.output_width > kMaxTextureSize || request.output_height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output_format != hal::PixelFormat::bgra8 &&
      request.output_format != hal::PixelFormat::rgba8) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_storage = request.input.as<VulkanTextureStorage>();
  if (in_storage == nullptr || !supports_input(in_storage->texture.format)) {
    co_return core::ErrorCode::unsupported_format;
  }
  if (in_storage->texture.color.hdr() || request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc{hal::TextureKind::native_texture, request.output_format,
                                        request.output_width, request.output_height};
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = out_handle.as<VulkanTextureStorage>();
  out_storage->texture.color = request.output_color;
  out_storage->texture.completion_fence = 0;

  const std::size_t fmt_idx = request.output_format == hal::PixelFormat::rgba8 ? 1U : 0U;
  VkFramebuffer fb = ensure_framebuffer(*out_storage, impl_->rp_convert[fmt_idx]);
  if (fb == VK_NULL_HANDLE) {
    co_return core::ErrorCode::render_failed;
  }

  CommandSlot* slot = impl_->acquire_slot();
  if (slot == nullptr) {
    co_return core::ErrorCode::render_failed;
  }

  VkDevice dev = impl_->ctx_impl->device;
  vkResetCommandBuffer(slot->cmd, 0);
  vkResetDescriptorPool(dev, slot->desc_pool, 0);

  VkDescriptorSetLayout set_layout = impl_->set_layout_1;
  VkPipelineLayout pipe_layout = impl_->layout_rgb;
  VkPipeline pipeline = impl_->pso_rgb[fmt_idx];
  std::size_t expected_planes = 1;
  if (in_storage->texture.format == hal::PixelFormat::nv12) {
    set_layout = impl_->set_layout_2;
    pipe_layout = impl_->layout_nv12;
    pipeline = impl_->pso_nv12[fmt_idx];
    expected_planes = 2;
  } else if (in_storage->texture.format == hal::PixelFormat::yuv420p) {
    set_layout = impl_->set_layout_3;
    pipe_layout = impl_->layout_yuv420p;
    pipeline = impl_->pso_yuv420p[fmt_idx];
    expected_planes = 3;
  }

  if (in_storage->plane_count < expected_planes) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkDescriptorSetAllocateInfo ds_alloc{};
  ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  ds_alloc.descriptorPool = slot->desc_pool;
  ds_alloc.descriptorSetCount = 1;
  ds_alloc.pSetLayouts = &set_layout;
  VkDescriptorSet desc_set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  std::array<VkDescriptorImageInfo, 3> img_infos{};
  std::array<VkWriteDescriptorSet, 3> writes{};
  for (std::size_t i = 0; i < expected_planes; ++i) {
    img_infos[i].sampler = impl_->linear_sampler;
    img_infos[i].imageView = in_storage->planes[i].view;
    img_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = desc_set;
    writes[i].dstBinding = static_cast<std::uint32_t>(i);
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[i].pImageInfo = &img_infos[i];
  }
  vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(expected_planes), writes.data(), 0,
                         nullptr);

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkRenderPassBeginInfo rp_begin{};
  rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rp_begin.renderPass = impl_->rp_convert[fmt_idx];
  rp_begin.framebuffer = fb;
  rp_begin.renderArea.offset = {0, 0};
  rp_begin.renderArea.extent = {request.output_width, request.output_height};

  vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

  VkViewport vp{};
  vp.x = 0.0F;
  vp.y = 0.0F;
  vp.width = static_cast<float>(request.output_width);
  vp.height = static_cast<float>(request.output_height);
  vp.minDepth = 0.0F;
  vp.maxDepth = 1.0F;
  vkCmdSetViewport(slot->cmd, 0, 1, &vp);

  VkRect2D scissor{};
  scissor.offset = {0, 0};
  scissor.extent = {request.output_width, request.output_height};
  vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

  vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &desc_set,
                          0, nullptr);

  const ColorConvertPushConstants pc = make_color_push_constants(
      in_storage->texture.color, request.output_color, request.rotation_cw,
      request.flip_horizontal);
  vkCmdPushConstants(slot->cmd, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
  vkCmdDraw(slot->cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(slot->cmd);

  out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());

  vkResetFences(dev, 1, &slot->fence);
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->cmd;
    if (vkQueueSubmit(impl_->ctx_impl->graphics_queue, 1, &submit, slot->fence) != VK_SUCCESS) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  auto keep_alive = std::make_shared<std::pair<core::FrameRef, core::FrameRef>>(request.input,
                                                                                 out_frame);
  Impl* renderer_impl = impl_.get();
  impl_->ctx_impl->enqueue_fence(slot->fence, done, [renderer_impl, slot, keep_alive]() mutable {
    keep_alive.reset();
    renderer_impl->release_slot(slot);
  });

  co_await *done;

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  co_return hal::RenderResult{std::move(out_frame), 0, elapsed};
}

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid() || !impl_->configured) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::ErrorCode::invalid_argument;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc = impl_->config.output;
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = out_handle.as<VulkanTextureStorage>();
  out_storage->texture.color = impl_->config.output_color;
  out_storage->texture.completion_fence = 0;

  const std::size_t fmt_idx = out_desc.format == hal::PixelFormat::rgba8 ? 1U : 0U;
  VkFramebuffer fb = ensure_framebuffer(*out_storage, impl_->rp_compose[fmt_idx]);
  if (fb == VK_NULL_HANDLE) {
    co_return core::ErrorCode::render_failed;
  }

  CommandSlot* slot = impl_->acquire_slot();
  if (slot == nullptr) {
    co_return core::ErrorCode::render_failed;
  }

  VkDevice dev = impl_->ctx_impl->device;
  vkResetCommandBuffer(slot->cmd, 0);
  vkResetDescriptorPool(dev, slot->desc_pool, 0);

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkClearValue clear_val{};
  clear_val.color = {{0.0F, 0.0F, 0.0F, 1.0F}};

  VkRenderPassBeginInfo rp_begin{};
  rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rp_begin.renderPass = impl_->rp_compose[fmt_idx];
  rp_begin.framebuffer = fb;
  rp_begin.renderArea.offset = {0, 0};
  rp_begin.renderArea.extent = {out_desc.width, out_desc.height};
  rp_begin.clearValueCount = 1;
  rp_begin.pClearValues = &clear_val;

  vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

  VkViewport vp{};
  vp.x = 0.0F;
  vp.y = 0.0F;
  vp.width = static_cast<float>(out_desc.width);
  vp.height = static_cast<float>(out_desc.height);
  vp.minDepth = 0.0F;
  vp.maxDepth = 1.0F;
  vkCmdSetViewport(slot->cmd, 0, 1, &vp);

  VkRect2D scissor{};
  scissor.offset = {0, 0};
  scissor.extent = {out_desc.width, out_desc.height};
  vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

  auto held_frames = std::make_shared<std::vector<core::FrameRef>>();
  held_frames->reserve(request.layers.size() + 1U);

  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const auto* src_storage = layer.texture.as<VulkanTextureStorage>();
    if (src_storage == nullptr || src_storage->texture.width == 0 ||
        src_storage->texture.height == 0) {
      continue;
    }
    if (src_storage->plane_count == 0 || src_storage->planes[0].view == VK_NULL_HANDLE) {
      vkCmdEndRenderPass(slot->cmd);
      impl_->release_slot(slot);
      co_return core::ErrorCode::unsupported_format;
    }

    VkDescriptorSetAllocateInfo ds_alloc{};
    ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ds_alloc.descriptorPool = slot->desc_pool;
    ds_alloc.descriptorSetCount = 1;
    ds_alloc.pSetLayouts = &impl_->set_layout_1;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
      vkCmdEndRenderPass(slot->cmd);
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    VkDescriptorImageInfo img_info{};
    img_info.sampler = impl_->linear_sampler;
    img_info.imageView = src_storage->planes[0].view;
    img_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = desc_set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &img_info;
    vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);

    const std::size_t blend_idx =
        layer.blend == hal::BlendMode::add
            ? 1U
            : (layer.blend == hal::BlendMode::multiply ? 2U : 0U);
    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                      impl_->pso_compose[fmt_idx][blend_idx]);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->layout_compose, 0,
                            1, &desc_set, 0, nullptr);

    ComposePushConstants pc{};
    for (int i = 0; i < 4; ++i) {
      pc.col0[i] = layer.transform[static_cast<std::size_t>(0 + i)];
      pc.col1[i] = layer.transform[static_cast<std::size_t>(4 + i)];
      pc.col2[i] = layer.transform[static_cast<std::size_t>(8 + i)];
      pc.col3[i] = layer.transform[static_cast<std::size_t>(12 + i)];
    }
    pc.src_size[0] = static_cast<float>(src_storage->texture.width);
    pc.src_size[1] = static_cast<float>(src_storage->texture.height);
    pc.dst_size[0] = static_cast<float>(out_desc.width);
    pc.dst_size[1] = static_cast<float>(out_desc.height);
    pc.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
    pc.multiply_mode = layer.blend == hal::BlendMode::multiply ? 1U : 0U;

    vkCmdPushConstants(slot->cmd, impl_->layout_compose,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                       &pc);
    vkCmdDraw(slot->cmd, 4, 1, 0, 0);
    held_frames->push_back(layer.texture);
  }

  vkCmdEndRenderPass(slot->cmd);

  if (out_desc.kind == hal::TextureKind::cpu_buffer) {
    if (out_storage->readback_buffer == VK_NULL_HANDLE || out_storage->readback_mapped == nullptr) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
    vk_cmd_transition_image(slot->cmd, out_storage->planes[0].image,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {out_desc.width, out_desc.height, 1};
    vkCmdCopyImageToBuffer(slot->cmd, out_storage->planes[0].image,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out_storage->readback_buffer, 1,
                           &region);

    VkMemoryBarrier mem_barrier{};
    mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mem_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mem_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &mem_barrier, 0, nullptr, 0, nullptr);
    out_storage->planes[0].layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  } else {
    out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));
  held_frames->push_back(out_frame);
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());

  vkResetFences(dev, 1, &slot->fence);
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->cmd;
    if (vkQueueSubmit(impl_->ctx_impl->graphics_queue, 1, &submit, slot->fence) != VK_SUCCESS) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  Impl* renderer_impl = impl_.get();
  impl_->ctx_impl->enqueue_fence(slot->fence, done, [renderer_impl, slot, held_frames]() mutable {
    held_frames.reset();
    renderer_impl->release_slot(slot);
  });

  co_await *done;

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(out_frame), 0, elapsed};
}

std::chrono::nanoseconds VulkanRenderer::latency() const noexcept {
  return std::chrono::nanoseconds{impl_->latency_ns.load(std::memory_order_relaxed)};
}

hal::IGpuContext& VulkanRenderer::context() noexcept { return context_; }

void VulkanRenderer::reset_pools() noexcept { context_.clear_pools(); }

}  // namespace mediaflow::platform::vulkan
