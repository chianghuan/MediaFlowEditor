// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/vulkan/vulkan_swapchain.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

#include "mediaflow/platform/vulkan/vulkan_internal.hpp"
#include "present_frag_spv.hpp"
#include "present_vert_spv.hpp"

namespace mediaflow::platform::vulkan {
namespace {

template <typename HandleT>
HandleT handle_from_u64(std::uint64_t raw) noexcept {
  if constexpr (std::is_pointer_v<HandleT>) {
    return reinterpret_cast<HandleT>(static_cast<std::uintptr_t>(raw));
  } else {
    return static_cast<HandleT>(raw);
  }
}

struct PresentPushConstants {
  float rect_norm[4];
  std::uint32_t apply_gamut;
  std::uint32_t is_overlay;
  std::uint32_t pad0;
  std::uint32_t pad1;
  float gamut_row0[4];
  float gamut_row1[4];
  float gamut_row2[4];
};
static_assert(sizeof(PresentPushConstants) == 80);

constexpr std::size_t kFramesInFlight = 2;

}  // namespace

struct VulkanSwapchain::Impl {
  struct PresentSync {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkSemaphore image_available = VK_NULL_HANDLE;
    VkSemaphore render_finished = VK_NULL_HANDLE;
    VkFence in_flight = VK_NULL_HANDLE;
    core::FrameRef held_video;
  };

  Impl(VulkanGpuContext& context, std::uint64_t surface_handle)
      : ctx_impl(context.impl()), surface(handle_from_u64<VkSurfaceKHR>(surface_handle)) {
    if (!context.swapchain_supported() || ctx_impl == nullptr || surface == VK_NULL_HANDLE) {
      return;
    }
    VkBool32 present_supported = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(ctx_impl->physical_device,
                                             ctx_impl->graphics_queue_family, surface,
                                             &present_supported) != VK_SUCCESS ||
        present_supported == VK_FALSE) {
      return;
    }
    ready = init_static_resources();
  }

  ~Impl() { destroy(); }

  bool init_static_resources() noexcept {
    VkDevice dev = ctx_impl->device;

    VkSamplerCreateInfo s_info{};
    s_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    s_info.magFilter = VK_FILTER_LINEAR;
    s_info.minFilter = VK_FILTER_LINEAR;
    s_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    s_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    s_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(dev, &s_info, nullptr, &sampler) != VK_SUCCESS) {
      return false;
    }

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dsl_info{};
    dsl_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl_info.bindingCount = 1;
    dsl_info.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(dev, &dsl_info, nullptr, &set_layout) != VK_SUCCESS) {
      return false;
    }

    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(PresentPushConstants);

    VkPipelineLayoutCreateInfo pl_info{};
    pl_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl_info.setLayoutCount = 1;
    pl_info.pSetLayouts = &set_layout;
    pl_info.pushConstantRangeCount = 1;
    pl_info.pPushConstantRanges = &pc_range;
    if (vkCreatePipelineLayout(dev, &pl_info, nullptr, &pipe_layout) != VK_SUCCESS) {
      return false;
    }

    VkCommandPoolCreateInfo cp_info{};
    cp_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp_info.queueFamilyIndex = ctx_impl->graphics_queue_family;
    if (vkCreateCommandPool(dev, &cp_info, nullptr, &cmd_pool) != VK_SUCCESS) {
      return false;
    }

    for (std::size_t i = 0; i < kFramesInFlight; ++i) {
      VkCommandBufferAllocateInfo cb_info{};
      cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      cb_info.commandPool = cmd_pool;
      cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      cb_info.commandBufferCount = 1;
      if (vkAllocateCommandBuffers(dev, &cb_info, &syncs[i].cmd) != VK_SUCCESS) {
        return false;
      }

      VkDescriptorPoolSize pool_size{};
      pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      pool_size.descriptorCount = 4;
      VkDescriptorPoolCreateInfo dp_info{};
      dp_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
      dp_info.maxSets = 4;
      dp_info.poolSizeCount = 1;
      dp_info.pPoolSizes = &pool_size;
      if (vkCreateDescriptorPool(dev, &dp_info, nullptr, &syncs[i].desc_pool) != VK_SUCCESS) {
        return false;
      }

      VkSemaphoreCreateInfo sem_info{};
      sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      if (vkCreateSemaphore(dev, &sem_info, nullptr, &syncs[i].image_available) != VK_SUCCESS ||
          vkCreateSemaphore(dev, &sem_info, nullptr, &syncs[i].render_finished) != VK_SUCCESS) {
        return false;
      }

      VkFenceCreateInfo fence_info{};
      fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
      fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      if (vkCreateFence(dev, &fence_info, nullptr, &syncs[i].in_flight) != VK_SUCCESS) {
        return false;
      }
    }
    return true;
  }

  void destroy_swapchain_only() noexcept {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    for (VkFramebuffer fb : framebuffers) {
      if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(dev, fb, nullptr);
    }
    framebuffers.clear();
    for (VkImageView iv : image_views) {
      if (iv != VK_NULL_HANDLE) vkDestroyImageView(dev, iv, nullptr);
    }
    image_views.clear();
    images.clear();
    if (pipe_video != VK_NULL_HANDLE) {
      vkDestroyPipeline(dev, pipe_video, nullptr);
      pipe_video = VK_NULL_HANDLE;
    }
    if (pipe_overlay != VK_NULL_HANDLE) {
      vkDestroyPipeline(dev, pipe_overlay, nullptr);
      pipe_overlay = VK_NULL_HANDLE;
    }
    if (render_pass != VK_NULL_HANDLE) {
      vkDestroyRenderPass(dev, render_pass, nullptr);
      render_pass = VK_NULL_HANDLE;
    }
    if (swapchain != VK_NULL_HANDLE) {
      vkDestroySwapchainKHR(dev, swapchain, nullptr);
      swapchain = VK_NULL_HANDLE;
    }
    extent = {0, 0};
  }

  void destroy_overlay_image() noexcept {
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    if (overlay_plane.view != VK_NULL_HANDLE) {
      vkDestroyImageView(dev, overlay_plane.view, nullptr);
      overlay_plane.view = VK_NULL_HANDLE;
    }
    if (overlay_plane.image != VK_NULL_HANDLE) {
      vkDestroyImage(dev, overlay_plane.image, nullptr);
      overlay_plane.image = VK_NULL_HANDLE;
    }
    if (overlay_plane.memory != VK_NULL_HANDLE) {
      vkFreeMemory(dev, overlay_plane.memory, nullptr);
      overlay_plane.memory = VK_NULL_HANDLE;
    }
    overlay_plane.width = 0;
    overlay_plane.height = 0;
    overlay_generation = 0;
    has_overlay_uploaded = false;
  }

  void release_cached_frame() noexcept {
    std::lock_guard<std::mutex> lock(present_mutex);
    if (ctx_impl != nullptr && ctx_impl->device != VK_NULL_HANDLE) {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      vkDeviceWaitIdle(ctx_impl->device);
    }
    last_video_frame.reset();
    for (PresentSync& s : syncs) {
      s.held_video.reset();
    }
  }

  void destroy() noexcept {
    std::lock_guard<std::mutex> lock(present_mutex);
    if (destroyed) {
      return;
    }
    destroyed = true;
    ready = false;
    if (ctx_impl == nullptr || ctx_impl->device == VK_NULL_HANDLE) {
      return;
    }
    VkDevice dev = ctx_impl->device;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      vkDeviceWaitIdle(dev);
    }
    last_video_frame.reset();
    for (PresentSync& s : syncs) {
      s.held_video.reset();
      if (s.in_flight != VK_NULL_HANDLE) {
        vkDestroyFence(dev, s.in_flight, nullptr);
        s.in_flight = VK_NULL_HANDLE;
      }
      if (s.image_available != VK_NULL_HANDLE) {
        vkDestroySemaphore(dev, s.image_available, nullptr);
        s.image_available = VK_NULL_HANDLE;
      }
      if (s.render_finished != VK_NULL_HANDLE) {
        vkDestroySemaphore(dev, s.render_finished, nullptr);
        s.render_finished = VK_NULL_HANDLE;
      }
      if (s.desc_pool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(dev, s.desc_pool, nullptr);
        s.desc_pool = VK_NULL_HANDLE;
      }
    }
    destroy_overlay_image();
    destroy_swapchain_only();
    if (cmd_pool != VK_NULL_HANDLE) {
      vkDestroyCommandPool(dev, cmd_pool, nullptr);
      cmd_pool = VK_NULL_HANDLE;
    }
    if (pipe_layout != VK_NULL_HANDLE) {
      vkDestroyPipelineLayout(dev, pipe_layout, nullptr);
      pipe_layout = VK_NULL_HANDLE;
    }
    if (set_layout != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
      set_layout = VK_NULL_HANDLE;
    }
    if (sampler != VK_NULL_HANDLE) {
      vkDestroySampler(dev, sampler, nullptr);
      sampler = VK_NULL_HANDLE;
    }
  }

  bool rebuild_swapchain(std::uint32_t width, std::uint32_t height) noexcept {
    VkDevice dev = ctx_impl->device;
    VkPhysicalDevice phys = ctx_impl->physical_device;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      vkDeviceWaitIdle(dev);
    }
    destroy_swapchain_only();

    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps) != VK_SUCCESS) {
      return false;
    }
    if (caps.currentExtent.width != UINT32_MAX) {
      extent = caps.currentExtent;
    } else {
      extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
      extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
      return false;
    }

    std::uint32_t fmt_count = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, nullptr) != VK_SUCCESS ||
        fmt_count == 0) {
      return false;
    }
    std::vector<VkSurfaceFormatKHR> formats(fmt_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmt_count, formats.data());

    VkSurfaceFormatKHR chosen = formats[0];
    for (const VkSurfaceFormatKHR& f : formats) {
      if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
          f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        chosen = f;
        break;
      }
      if (f.format == VK_FORMAT_R8G8B8A8_UNORM &&
          f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        chosen = f;
      }
    }
    swapchain_format = chosen.format;

    std::uint32_t pm_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, nullptr);
    std::vector<VkPresentModeKHR> modes(pm_count);
    if (pm_count > 0) {
      vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pm_count, modes.data());
    }
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    for (VkPresentModeKHR m : modes) {
      if (m == VK_PRESENT_MODE_MAILBOX_KHR) {
        present_mode = m;
        break;
      }
    }

    std::uint32_t image_count = caps.minImageCount + 1U;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
      image_count = caps.maxImageCount;
    }

    VkSwapchainCreateInfoKHR sc_info{};
    sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc_info.surface = surface;
    sc_info.minImageCount = image_count;
    sc_info.imageFormat = chosen.format;
    sc_info.imageColorSpace = chosen.colorSpace;
    sc_info.imageExtent = extent;
    sc_info.imageArrayLayers = 1;
    sc_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc_info.preTransform = caps.currentTransform;
    sc_info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sc_info.presentMode = present_mode;
    sc_info.clipped = VK_TRUE;

    if (vkCreateSwapchainKHR(dev, &sc_info, nullptr, &swapchain) != VK_SUCCESS) {
      return false;
    }

    std::uint32_t actual_count = 0;
    vkGetSwapchainImagesKHR(dev, swapchain, &actual_count, nullptr);
    images.resize(actual_count);
    vkGetSwapchainImagesKHR(dev, swapchain, &actual_count, images.data());

    // RenderPass: clear black -> draw video + optional overlay -> PRESENT_SRC_KHR
    VkAttachmentDescription att{};
    att.format = swapchain_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp_info{};
    rp_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_info.attachmentCount = 1;
    rp_info.pAttachments = &att;
    rp_info.subpassCount = 1;
    rp_info.pSubpasses = &subpass;
    rp_info.dependencyCount = 1;
    rp_info.pDependencies = &dep;
    if (vkCreateRenderPass(dev, &rp_info, nullptr, &render_pass) != VK_SUCCESS) {
      destroy_swapchain_only();
      return false;
    }

    VkShaderModule vs = vk_create_shader_module(
        dev, kSpvPresentVert, sizeof(kSpvPresentVert) / sizeof(std::uint32_t));
    VkShaderModule fs = vk_create_shader_module(
        dev, kSpvPresentFrag, sizeof(kSpvPresentFrag) / sizeof(std::uint32_t));
    if (vs == VK_NULL_HANDLE || fs == VK_NULL_HANDLE) {
      if (vs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, vs, nullptr);
      if (fs != VK_NULL_HANDLE) vkDestroyShaderModule(dev, fs, nullptr);
      destroy_swapchain_only();
      return false;
    }

    auto make_present_pipe = [&](bool enable_blend) -> VkPipeline {
      std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
      stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
      stages[0].module = vs;
      stages[0].pName = "main";
      stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[1].module = fs;
      stages[1].pName = "main";

      VkPipelineVertexInputStateCreateInfo vi{};
      vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

      VkPipelineInputAssemblyStateCreateInfo ia{};
      ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

      VkPipelineViewportStateCreateInfo vp_st{};
      vp_st.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
      vp_st.viewportCount = 1;
      vp_st.scissorCount = 1;

      VkPipelineRasterizationStateCreateInfo rs{};
      rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
      rs.lineWidth = 1.0F;

      VkPipelineMultisampleStateCreateInfo ms{};
      ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
      ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

      VkPipelineColorBlendAttachmentState ba{};
      ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      if (enable_blend) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
      }

      VkPipelineColorBlendStateCreateInfo cb{};
      cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
      cb.attachmentCount = 1;
      cb.pAttachments = &ba;

      const std::array<VkDynamicState, 2> dyn{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo ds{};
      ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
      ds.dynamicStateCount = static_cast<std::uint32_t>(dyn.size());
      ds.pDynamicStates = dyn.data();

      VkGraphicsPipelineCreateInfo pi{};
      pi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
      pi.stageCount = static_cast<std::uint32_t>(stages.size());
      pi.pStages = stages.data();
      pi.pVertexInputState = &vi;
      pi.pInputAssemblyState = &ia;
      pi.pViewportState = &vp_st;
      pi.pRasterizationState = &rs;
      pi.pMultisampleState = &ms;
      pi.pColorBlendState = &cb;
      pi.pDynamicState = &ds;
      pi.layout = pipe_layout;
      pi.renderPass = render_pass;
      pi.subpass = 0;

      VkPipeline p = VK_NULL_HANDLE;
      if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &p) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
      }
      return p;
    };

    pipe_video = make_present_pipe(false);
    pipe_overlay = make_present_pipe(true);
    vkDestroyShaderModule(dev, vs, nullptr);
    vkDestroyShaderModule(dev, fs, nullptr);
    if (pipe_video == VK_NULL_HANDLE || pipe_overlay == VK_NULL_HANDLE) {
      destroy_swapchain_only();
      return false;
    }

    image_views.resize(images.size(), VK_NULL_HANDLE);
    framebuffers.resize(images.size(), VK_NULL_HANDLE);
    for (std::size_t i = 0; i < images.size(); ++i) {
      VkImageViewCreateInfo iv_info{};
      iv_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      iv_info.image = images[i];
      iv_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      iv_info.format = swapchain_format;
      iv_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      iv_info.subresourceRange.baseMipLevel = 0;
      iv_info.subresourceRange.levelCount = 1;
      iv_info.subresourceRange.baseArrayLayer = 0;
      iv_info.subresourceRange.layerCount = 1;
      if (vkCreateImageView(dev, &iv_info, nullptr, &image_views[i]) != VK_SUCCESS) {
        destroy_swapchain_only();
        return false;
      }

      VkFramebufferCreateInfo fb_info{};
      fb_info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
      fb_info.renderPass = render_pass;
      fb_info.attachmentCount = 1;
      fb_info.pAttachments = &image_views[i];
      fb_info.width = extent.width;
      fb_info.height = extent.height;
      fb_info.layers = 1;
      if (vkCreateFramebuffer(dev, &fb_info, nullptr, &framebuffers[i]) != VK_SUCCESS) {
        destroy_swapchain_only();
        return false;
      }
    }
    return true;
  }

  void maybe_upload_overlay(const OverlayBitmap* overlay) noexcept {
    if (overlay == nullptr || overlay->bgra == nullptr || overlay->width == 0 ||
        overlay->height == 0) {
      has_overlay_uploaded = false;
      return;
    }
    if (has_overlay_uploaded && overlay->generation == overlay_generation &&
        overlay_plane.width == overlay->width && overlay_plane.height == overlay->height) {
      return;
    }

    std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
    if (overlay_plane.image == VK_NULL_HANDLE || overlay_plane.width != overlay->width ||
        overlay_plane.height != overlay->height) {
      vkDeviceWaitIdle(ctx_impl->device);
      destroy_overlay_image();
      if (!ctx_impl->create_image_plane(
              VK_FORMAT_B8G8R8A8_UNORM, overlay->width, overlay->height,
              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, overlay_plane)) {
        return;
      }
    }

    const VkDeviceSize bytes = static_cast<VkDeviceSize>(overlay->width) * overlay->height * 4U;
    if (!ctx_impl->ensure_staging_buffer(bytes)) {
      return;
    }
    std::memcpy(ctx_impl->staging_mapped, overlay->bgra, static_cast<std::size_t>(bytes));

    vkResetCommandBuffer(ctx_impl->upload_cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(ctx_impl->upload_cmd, &bi) != VK_SUCCESS) {
      return;
    }
    vk_cmd_transition_image(ctx_impl->upload_cmd, overlay_plane.image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {overlay->width, overlay->height, 1};
    vkCmdCopyBufferToImage(ctx_impl->upload_cmd, ctx_impl->staging_buffer, overlay_plane.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_cmd_transition_image(ctx_impl->upload_cmd, overlay_plane.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    overlay_plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    if (vkEndCommandBuffer(ctx_impl->upload_cmd) != VK_SUCCESS) {
      return;
    }
    vkResetFences(ctx_impl->device, 1, &ctx_impl->upload_fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &ctx_impl->upload_cmd;
    if (vkQueueSubmit(ctx_impl->graphics_queue, 1, &submit, ctx_impl->upload_fence) == VK_SUCCESS &&
        vkWaitForFences(ctx_impl->device, 1, &ctx_impl->upload_fence, VK_TRUE, UINT64_MAX) ==
            VK_SUCCESS) {
      overlay_generation = overlay->generation;
      has_overlay_uploaded = true;
    }
  }

  core::Status present_locked(const core::FrameRef& video_frame, std::uint32_t viewport_width,
                              std::uint32_t viewport_height, std::uint32_t rect_x,
                              std::uint32_t rect_y, std::uint32_t rect_w, std::uint32_t rect_h,
                              const DisplayColorTransform& display_color,
                              const OverlayBitmap* overlay) noexcept {
    if (!ready || destroyed) {
      return core::ErrorCode::not_ready;
    }
    if (viewport_width == 0 || viewport_height == 0) {
      return {};
    }

    if (swapchain == VK_NULL_HANDLE || extent.width != viewport_width ||
        extent.height != viewport_height) {
      if (!rebuild_swapchain(viewport_width, viewport_height)) {
        return {};
      }
    }

    maybe_upload_overlay(overlay);

    VkDevice dev = ctx_impl->device;
    PresentSync& sync = syncs[frame_cursor];
    vkWaitForFences(dev, 1, &sync.in_flight, VK_TRUE, UINT64_MAX);
    sync.held_video.reset();

    std::uint32_t image_index = 0;
    VkResult acq = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, sync.image_available,
                                         VK_NULL_HANDLE, &image_index);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
      if (!rebuild_swapchain(viewport_width, viewport_height)) {
        return {};
      }
      acq = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, sync.image_available, VK_NULL_HANDLE,
                                  &image_index);
    }
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
      return core::ErrorCode::render_failed;
    }

    vkResetFences(dev, 1, &sync.in_flight);
    vkResetCommandBuffer(sync.cmd, 0);
    vkResetDescriptorPool(dev, sync.desc_pool, 0);

    auto make_set = [&](VkImageView view) -> VkDescriptorSet {
      VkDescriptorSetAllocateInfo ai{};
      ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      ai.descriptorPool = sync.desc_pool;
      ai.descriptorSetCount = 1;
      ai.pSetLayouts = &set_layout;
      VkDescriptorSet set = VK_NULL_HANDLE;
      if (vkAllocateDescriptorSets(dev, &ai, &set) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
      }
      VkDescriptorImageInfo ii{};
      ii.sampler = sampler;
      ii.imageView = view;
      ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet wr{};
      wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      wr.dstSet = set;
      wr.dstBinding = 0;
      wr.descriptorCount = 1;
      wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      wr.pImageInfo = &ii;
      vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
      return set;
    };

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(sync.cmd, &bi) != VK_SUCCESS) {
      return core::ErrorCode::render_failed;
    }

    VkClearValue clear_val{};
    clear_val.color = {{0.0F, 0.0F, 0.0F, 1.0F}};

    VkRenderPassBeginInfo rp_begin{};
    rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp_begin.renderPass = render_pass;
    rp_begin.framebuffer = framebuffers[image_index];
    rp_begin.renderArea.offset = {0, 0};
    rp_begin.renderArea.extent = extent;
    rp_begin.clearValueCount = 1;
    rp_begin.pClearValues = &clear_val;
    vkCmdBeginRenderPass(sync.cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{};
    vp.x = 0.0F;
    vp.y = 0.0F;
    vp.width = static_cast<float>(extent.width);
    vp.height = static_cast<float>(extent.height);
    vp.minDepth = 0.0F;
    vp.maxDepth = 1.0F;
    vkCmdSetViewport(sync.cmd, 0, 1, &vp);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = extent;
    vkCmdSetScissor(sync.cmd, 0, 1, &scissor);

    if (video_frame.valid() && rect_w > 0 && rect_h > 0) {
      const auto* storage = video_frame.as<VulkanTextureStorage>();
      if (storage != nullptr && storage->plane_count > 0 &&
          storage->planes[0].view != VK_NULL_HANDLE) {
        VkDescriptorSet vid_set = make_set(storage->planes[0].view);
        if (vid_set != VK_NULL_HANDLE) {
          vkCmdBindPipeline(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_video);
          vkCmdBindDescriptorSets(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1,
                                  &vid_set, 0, nullptr);
          PresentPushConstants pc{};
          const float inv_w = 1.0F / static_cast<float>(std::max<std::uint32_t>(1, viewport_width));
          const float inv_h =
              1.0F / static_cast<float>(std::max<std::uint32_t>(1, viewport_height));
          pc.rect_norm[0] = static_cast<float>(rect_x) * inv_w;
          pc.rect_norm[1] = static_cast<float>(rect_y) * inv_h;
          pc.rect_norm[2] = static_cast<float>(rect_x + rect_w) * inv_w;
          pc.rect_norm[3] = static_cast<float>(rect_y + rect_h) * inv_h;
          pc.apply_gamut = display_color.enabled ? 1U : 0U;
          pc.is_overlay = 0U;
          for (int i = 0; i < 4; ++i) {
            pc.gamut_row0[i] = display_color.row0[static_cast<std::size_t>(i)];
            pc.gamut_row1[i] = display_color.row1[static_cast<std::size_t>(i)];
            pc.gamut_row2[i] = display_color.row2[static_cast<std::size_t>(i)];
          }
          vkCmdPushConstants(sync.cmd, pipe_layout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                             sizeof(pc), &pc);
          vkCmdDraw(sync.cmd, 4, 1, 0, 0);
          sync.held_video = video_frame;
        }
      }
    }

    if (has_overlay_uploaded && overlay_plane.view != VK_NULL_HANDLE) {
      VkDescriptorSet ov_set = make_set(overlay_plane.view);
      if (ov_set != VK_NULL_HANDLE) {
        vkCmdBindPipeline(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_overlay);
        vkCmdBindDescriptorSets(sync.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1,
                                &ov_set, 0, nullptr);
        PresentPushConstants pc{};
        pc.rect_norm[0] = 0.0F;
        pc.rect_norm[1] = 0.0F;
        pc.rect_norm[2] = 1.0F;
        pc.rect_norm[3] = 1.0F;
        pc.apply_gamut = 0U;
        pc.is_overlay = 1U;
        vkCmdPushConstants(sync.cmd, pipe_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                           &pc);
        vkCmdDraw(sync.cmd, 4, 1, 0, 0);
      }
    }

    vkCmdEndRenderPass(sync.cmd);
    if (vkEndCommandBuffer(sync.cmd) != VK_SUCCESS) {
      return core::ErrorCode::render_failed;
    }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &sync.image_available;
    submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &sync.cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &sync.render_finished;

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &sync.render_finished;
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &swapchain;
    present_info.pImageIndices = &image_index;

    VkResult pres = VK_SUCCESS;
    {
      std::lock_guard<std::mutex> qlock(ctx_impl->queue_mutex);
      if (vkQueueSubmit(ctx_impl->graphics_queue, 1, &submit, sync.in_flight) != VK_SUCCESS) {
        return core::ErrorCode::render_failed;
      }
      pres = vkQueuePresentKHR(ctx_impl->graphics_queue, &present_info);
    }

    frame_cursor = (frame_cursor + 1U) % kFramesInFlight;
    if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
      static_cast<void>(rebuild_swapchain(viewport_width, viewport_height));
      return {};
    }
    return pres == VK_SUCCESS ? core::Status{} : core::Status(core::ErrorCode::render_failed);
  }

  VulkanGpuContext::Impl* ctx_impl = nullptr;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  bool ready = false;
  bool destroyed = false;

  std::mutex present_mutex;
  VkSampler sampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat swapchain_format = VK_FORMAT_B8G8R8A8_UNORM;
  VkExtent2D extent{0, 0};
  VkRenderPass render_pass = VK_NULL_HANDLE;
  VkPipeline pipe_video = VK_NULL_HANDLE;
  VkPipeline pipe_overlay = VK_NULL_HANDLE;
  std::vector<VkImage> images;
  std::vector<VkImageView> image_views;
  std::vector<VkFramebuffer> framebuffers;
  std::array<PresentSync, kFramesInFlight> syncs{};
  std::size_t frame_cursor = 0;

  VulkanPlane overlay_plane{};
  std::uint64_t overlay_generation = 0;
  bool has_overlay_uploaded = false;

  core::FrameRef last_video_frame;
  std::uint32_t last_rect_x = 0;
  std::uint32_t last_rect_y = 0;
  std::uint32_t last_rect_w = 0;
  std::uint32_t last_rect_h = 0;
};

VulkanSwapchain::VulkanSwapchain(VulkanGpuContext& context, std::uint64_t vk_surface_handle)
    : impl_(std::make_unique<Impl>(context, vk_surface_handle)) {}

VulkanSwapchain::~VulkanSwapchain() = default;

bool VulkanSwapchain::valid() const noexcept { return impl_ != nullptr && impl_->ready; }

core::Status VulkanSwapchain::present(const core::FrameRef& video_frame,
                                      std::uint32_t viewport_width, std::uint32_t viewport_height,
                                      std::uint32_t rect_x, std::uint32_t rect_y,
                                      std::uint32_t rect_w, std::uint32_t rect_h,
                                      const DisplayColorTransform& display_color,
                                      const OverlayBitmap* overlay) {
  std::lock_guard<std::mutex> lock(impl_->present_mutex);
  impl_->last_video_frame = video_frame;
  impl_->last_rect_x = rect_x;
  impl_->last_rect_y = rect_y;
  impl_->last_rect_w = rect_w;
  impl_->last_rect_h = rect_h;
  return impl_->present_locked(video_frame, viewport_width, viewport_height, rect_x, rect_y, rect_w,
                               rect_h, display_color, overlay);
}

core::Status VulkanSwapchain::represent_overlay(std::uint32_t viewport_width,
                                                std::uint32_t viewport_height,
                                                const DisplayColorTransform& display_color,
                                                const OverlayBitmap* overlay) {
  std::lock_guard<std::mutex> lock(impl_->present_mutex);
  if (!impl_->last_video_frame.valid()) {
    return {};
  }
  return impl_->present_locked(impl_->last_video_frame, viewport_width, viewport_height,
                               impl_->last_rect_x, impl_->last_rect_y, impl_->last_rect_w,
                               impl_->last_rect_h, display_color, overlay);
}

void VulkanSwapchain::release_cached_frame() noexcept { impl_->release_cached_frame(); }

void VulkanSwapchain::destroy() noexcept { impl_->destroy(); }

}  // namespace mediaflow::platform::vulkan
