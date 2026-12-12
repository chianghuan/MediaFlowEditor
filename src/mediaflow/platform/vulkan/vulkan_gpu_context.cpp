// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/vulkan/vulkan_gpu_context.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/platform/vulkan/vulkan_internal.hpp"

namespace mediaflow::platform::vulkan {
namespace {

VkFormat vk_format_for_single_plane(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::rgba8:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case hal::PixelFormat::bgra8:
      return VK_FORMAT_B8G8R8A8_UNORM;
    case hal::PixelFormat::rgba16f:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case hal::PixelFormat::rgb10a2:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

bool has_extension(const std::vector<VkExtensionProperties>& available, const char* name) noexcept {
  for (const VkExtensionProperties& prop : available) {
    if (std::strcmp(prop.extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

int device_type_score(VkPhysicalDeviceType type) noexcept {
  switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
      return 100;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
      return 80;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
      return 40;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
      return 20;
    default:
      return 10;
  }
}

// timeline semaphore 为 Vulkan 1.2 核心特性：实例与设备都必须声明 1.2 才能启用。
bool timeline_supported(VkPhysicalDevice dev, const VkPhysicalDeviceProperties& props,
                        std::uint32_t instance_api_version) noexcept {
  if (instance_api_version < VK_API_VERSION_1_2 || props.apiVersion < VK_API_VERSION_1_2) {
    return false;
  }
  VkPhysicalDeviceVulkan12Features features12{};
  features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  VkPhysicalDeviceFeatures2 features{};
  features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features.pNext = &features12;
  vkGetPhysicalDeviceFeatures2(dev, &features);
  return features12.timelineSemaphore == VK_TRUE;
}

core::BufferTraits pool_texture_traits(VulkanGpuContext::Impl* ctx,
                                       const hal::TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [ctx, descriptor]() -> void* {
    auto* storage = new VulkanTextureStorage{};
    storage->device = ctx->device;
    storage->texture.completion_fence = 0;
    storage->texture.width = descriptor.width;
    storage->texture.height = descriptor.height;
    storage->texture.format = descriptor.format;
    storage->texture.kind = descriptor.kind;

    const bool is_yuv = descriptor.format == hal::PixelFormat::nv12 ||
                        descriptor.format == hal::PixelFormat::yuv420p;
    const VkImageUsageFlags usage =
        is_yuv ? (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
               : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    bool ok = true;
    if (descriptor.format == hal::PixelFormat::nv12) {
      const std::uint32_t cw = (descriptor.width + 1U) / 2U;
      const std::uint32_t ch = (descriptor.height + 1U) / 2U;
      ok = ctx->create_image_plane(VK_FORMAT_R8_UNORM, descriptor.width, descriptor.height, usage,
                                   storage->planes[0]) &&
           ctx->create_image_plane(VK_FORMAT_R8G8_UNORM, cw, ch, usage, storage->planes[1]);
      storage->plane_count = ok ? 2 : 0;
    } else if (descriptor.format == hal::PixelFormat::yuv420p) {
      const std::uint32_t cw = (descriptor.width + 1U) / 2U;
      const std::uint32_t ch = (descriptor.height + 1U) / 2U;
      ok = ctx->create_image_plane(VK_FORMAT_R8_UNORM, descriptor.width, descriptor.height, usage,
                                   storage->planes[0]) &&
           ctx->create_image_plane(VK_FORMAT_R8_UNORM, cw, ch, usage, storage->planes[1]) &&
           ctx->create_image_plane(VK_FORMAT_R8_UNORM, cw, ch, usage, storage->planes[2]);
      storage->plane_count = ok ? 3 : 0;
    } else {
      const VkFormat vk_fmt = vk_format_for_single_plane(descriptor.format);
      if (vk_fmt == VK_FORMAT_UNDEFINED) {
        ok = false;
      } else {
        ok = ctx->create_image_plane(vk_fmt, descriptor.width, descriptor.height, usage,
                                     storage->planes[0]);
        storage->plane_count = ok ? 1 : 0;
      }
    }

    if (ok && descriptor.kind == hal::TextureKind::cpu_buffer) {
      const VkDeviceSize bytes =
          static_cast<VkDeviceSize>(descriptor.width) * descriptor.height * 4U;
      ok = ctx->create_buffer(
          bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
          storage->readback_buffer, storage->readback_memory);
      if (ok) {
        if (vkMapMemory(ctx->device, storage->readback_memory, 0, bytes, 0,
                        &storage->readback_mapped) != VK_SUCCESS) {
          ok = false;
        } else {
          storage->readback_size = bytes;
          std::memset(storage->readback_mapped, 0, static_cast<std::size_t>(bytes));
          storage->texture.native_texture = storage->readback_mapped;
        }
      }
    } else if (ok) {
      storage->texture.native_texture = storage;
    }

    if (!ok) {
      delete storage;
      return nullptr;
    }
    return storage;
  };
  traits.destroy = [](void* payload) { delete static_cast<VulkanTextureStorage*>(payload); };
  traits.reset = [](void* payload) {
    auto* storage = static_cast<VulkanTextureStorage*>(payload);
    storage->owner.reset();
  };
  traits.payload_size = 0;
  return traits;
}

}  // namespace

void vk_cmd_transition_image(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
                             VkImageLayout new_layout, VkPipelineStageFlags src_stage,
                             VkPipelineStageFlags dst_stage, VkAccessFlags src_access,
                             VkAccessFlags dst_access) noexcept {
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout = old_layout;
  barrier.newLayout = new_layout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.baseMipLevel = 0;
  barrier.subresourceRange.levelCount = 1;
  barrier.subresourceRange.baseArrayLayer = 0;
  barrier.subresourceRange.layerCount = 1;
  barrier.srcAccessMask = src_access;
  barrier.dstAccessMask = dst_access;
  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

VkShaderModule vk_create_shader_module(VkDevice device, const std::uint32_t* code,
                                       std::size_t word_count) noexcept {
  if (device == VK_NULL_HANDLE || code == nullptr || word_count == 0) {
    return VK_NULL_HANDLE;
  }
  VkShaderModuleCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  info.codeSize = word_count * sizeof(std::uint32_t);
  info.pCode = code;
  VkShaderModule mod = VK_NULL_HANDLE;
  if (vkCreateShaderModule(device, &info, nullptr, &mod) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return mod;
}

void VulkanTextureStorage::destroy_gpu_resources() noexcept {
  if (device == VK_NULL_HANDLE) {
    return;
  }
  if (cached_framebuffer != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(device, cached_framebuffer, nullptr);
    cached_framebuffer = VK_NULL_HANDLE;
    cached_render_pass = VK_NULL_HANDLE;
  }
  if (readback_mapped != nullptr && readback_memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, readback_memory);
    readback_mapped = nullptr;
  }
  if (readback_buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, readback_buffer, nullptr);
    readback_buffer = VK_NULL_HANDLE;
  }
  if (readback_memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, readback_memory, nullptr);
    readback_memory = VK_NULL_HANDLE;
  }
  for (VulkanPlane& plane : planes) {
    if (plane.view != VK_NULL_HANDLE) {
      vkDestroyImageView(device, plane.view, nullptr);
      plane.view = VK_NULL_HANDLE;
    }
    if (plane.image != VK_NULL_HANDLE) {
      vkDestroyImage(device, plane.image, nullptr);
      plane.image = VK_NULL_HANDLE;
    }
    if (plane.memory != VK_NULL_HANDLE) {
      vkFreeMemory(device, plane.memory, nullptr);
      plane.memory = VK_NULL_HANDLE;
    }
    plane.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  }
  plane_count = 0;
}

VulkanTextureStorage::~VulkanTextureStorage() {
  owner.reset();
  destroy_gpu_resources();
}

VulkanGpuContext::Impl::Impl(VulkanContextOptions opts)
    : gpu_pool(1, "mf-vk-gpu"), strand(gpu_pool) {
  if (init_instance_and_device(opts)) {
    watcher_thread = std::thread([this] { watcher_loop(); });
  }
}

VulkanGpuContext::Impl::~Impl() {
  drain_fences();
  {
    std::lock_guard<std::mutex> lock(watcher_mutex);
    watcher_stop = true;
  }
  watcher_cv.notify_all();
  if (watcher_thread.joinable()) {
    watcher_thread.join();
  }

  clear_pools();

  if (device != VK_NULL_HANDLE) {
    std::lock_guard<std::mutex> qlock(queue_mutex);
    vkDeviceWaitIdle(device);
    for (UploadSlot& slot : upload_slots) {
      if (slot.mapped != nullptr && slot.memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device, slot.memory);
        slot.mapped = nullptr;
      }
      if (slot.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, slot.buffer, nullptr);
        slot.buffer = VK_NULL_HANDLE;
      }
      if (slot.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, slot.memory, nullptr);
        slot.memory = VK_NULL_HANDLE;
      }
      if (slot.fence != VK_NULL_HANDLE) {
        vkDestroyFence(device, slot.fence, nullptr);
        slot.fence = VK_NULL_HANDLE;
      }
      if (slot.cmd_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device, slot.cmd_pool, nullptr);
        slot.cmd_pool = VK_NULL_HANDLE;
        slot.cmd = VK_NULL_HANDLE;
      }
    }
    upload_slots.clear();
    if (timeline_sem != VK_NULL_HANDLE) {
      vkDestroySemaphore(device, timeline_sem, nullptr);
      timeline_sem = VK_NULL_HANDLE;
    }
    vkDestroyDevice(device, nullptr);
    device = VK_NULL_HANDLE;
  }

  if (instance != VK_NULL_HANDLE) {
    vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
  }
}

bool VulkanGpuContext::Impl::init_instance_and_device(const VulkanContextOptions& opts) {
  std::uint32_t ext_count = 0;
  if (vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) != VK_SUCCESS) {
    return false;
  }
  std::vector<VkExtensionProperties> avail_exts(ext_count);
  if (ext_count > 0 &&
      vkEnumerateInstanceExtensionProperties(nullptr, &ext_count, avail_exts.data()) !=
          VK_SUCCESS) {
    return false;
  }

  std::vector<const char*> enabled_inst_exts;
  for (const std::string& req : opts.required_instance_extensions) {
    if (!has_extension(avail_exts, req.c_str())) {
      return false;
    }
    enabled_inst_exts.push_back(req.c_str());
  }
  for (const std::string& opt : opts.optional_instance_extensions) {
    if (has_extension(avail_exts, opt.c_str())) {
      enabled_inst_exts.push_back(opt.c_str());
      if (opt == "VK_EXT_swapchain_colorspace") {
        has_swapchain_colorspace = true;
      }
    }
  }

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "MediaFlowEditor";
  app_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
  app_info.pEngineName = "MediaFlow";
  app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);

  VkInstanceCreateInfo inst_info{};
  inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  inst_info.pApplicationInfo = &app_info;
  inst_info.enabledExtensionCount = static_cast<std::uint32_t>(enabled_inst_exts.size());
  inst_info.ppEnabledExtensionNames =
      enabled_inst_exts.empty() ? nullptr : enabled_inst_exts.data();

  // 优先 1.2（timeline semaphore 为设备特性，异步帧依赖需要它）；不支持时逐级降级。
  constexpr std::array<std::uint32_t, 3> kApiVersions{VK_API_VERSION_1_2, VK_API_VERSION_1_1,
                                                      VK_API_VERSION_1_0};
  for (const std::uint32_t api_version : kApiVersions) {
    app_info.apiVersion = api_version;
    if (vkCreateInstance(&inst_info, nullptr, &instance) == VK_SUCCESS &&
        instance != VK_NULL_HANDLE) {
      instance_api_version = api_version;
      break;
    }
    instance = VK_NULL_HANDLE;
  }
  if (instance == VK_NULL_HANDLE) {
    return false;
  }

  std::uint32_t dev_count = 0;
  if (vkEnumeratePhysicalDevices(instance, &dev_count, nullptr) != VK_SUCCESS || dev_count == 0) {
    return false;
  }
  std::vector<VkPhysicalDevice> devices(dev_count);
  if (vkEnumeratePhysicalDevices(instance, &dev_count, devices.data()) != VK_SUCCESS) {
    return false;
  }

  int best_score = -1;
  VkPhysicalDevice best_dev = VK_NULL_HANDLE;
  std::uint32_t best_family = UINT32_MAX;
  bool best_has_swapchain = false;
  bool best_has_timeline = false;

  for (VkPhysicalDevice candidate : devices) {
    std::uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qf_count, nullptr);
    if (qf_count == 0) {
      continue;
    }
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &qf_count, qfs.data());

    std::uint32_t gfx_idx = UINT32_MAX;
    for (std::uint32_t i = 0; i < qf_count; ++i) {
      if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
        gfx_idx = i;
        break;
      }
    }
    if (gfx_idx == UINT32_MAX) {
      continue;
    }

    bool swapchain_ok = false;
    if (opts.enable_swapchain) {
      std::uint32_t dext_count = 0;
      if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &dext_count, nullptr) ==
              VK_SUCCESS &&
          dext_count > 0) {
        std::vector<VkExtensionProperties> dexts(dext_count);
        if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &dext_count, dexts.data()) ==
            VK_SUCCESS) {
          swapchain_ok = has_extension(dexts, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        }
      }
      if (!swapchain_ok) {
        continue;
      }
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(candidate, &props);
    const int score = device_type_score(props.deviceType);
    if (score > best_score) {
      best_score = score;
      best_dev = candidate;
      best_family = gfx_idx;
      best_has_swapchain = swapchain_ok;
      best_has_timeline = timeline_supported(candidate, props, instance_api_version);
    }
  }

  if (best_dev == VK_NULL_HANDLE) {
    return false;
  }

  physical_device = best_dev;
  graphics_queue_family = best_family;
  has_swapchain = best_has_swapchain;
  has_timeline = best_has_timeline;

  const float priority = 1.0F;
  VkDeviceQueueCreateInfo queue_info{};
  queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queue_info.queueFamilyIndex = graphics_queue_family;
  queue_info.queueCount = 1;
  queue_info.pQueuePriorities = &priority;

  std::vector<const char*> dev_exts;
  if (has_swapchain) {
    dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  }

  VkPhysicalDeviceVulkan12Features enabled12{};
  enabled12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  enabled12.timelineSemaphore = VK_TRUE;

  VkDeviceCreateInfo dev_info{};
  dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_info.pNext = has_timeline ? &enabled12 : nullptr;
  dev_info.queueCreateInfoCount = 1;
  dev_info.pQueueCreateInfos = &queue_info;
  dev_info.enabledExtensionCount = static_cast<std::uint32_t>(dev_exts.size());
  dev_info.ppEnabledExtensionNames = dev_exts.empty() ? nullptr : dev_exts.data();

  if (vkCreateDevice(physical_device, &dev_info, nullptr, &device) != VK_SUCCESS ||
      device == VK_NULL_HANDLE) {
    return false;
  }

  vkGetDeviceQueue(device, graphics_queue_family, 0, &graphics_queue);
  return create_timeline_semaphore();
}

bool VulkanGpuContext::Impl::create_timeline_semaphore() noexcept {
  if (!has_timeline) {
    return true;
  }
  VkSemaphoreTypeCreateInfo type_info{};
  type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
  type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
  type_info.initialValue = 0;

  VkSemaphoreCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  info.pNext = &type_info;
  if (vkCreateSemaphore(device, &info, nullptr, &timeline_sem) != VK_SUCCESS) {
    timeline_sem = VK_NULL_HANDLE;
    has_timeline = false;
    return false;
  }
  timeline_value = 0;
  return true;
}

std::uint64_t VulkanGpuContext::Impl::next_timeline_seq_locked() noexcept {
  return ++timeline_value;
}

bool VulkanGpuContext::Impl::submit_locked(VkCommandBuffer cmd, VkFence fence,
                                           std::uint64_t wait_seq, std::uint64_t signal_seq) noexcept {
  VkTimelineSemaphoreSubmitInfo timeline_submit{};
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &cmd;

  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  std::uint64_t wait_value = wait_seq;
  std::uint64_t signal_value = signal_seq;
  if (timeline_sem != VK_NULL_HANDLE) {
    timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    timeline_submit.signalSemaphoreValueCount = 1;
    timeline_submit.pSignalSemaphoreValues = &signal_value;
    submit.pNext = &timeline_submit;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &timeline_sem;
    if (wait_seq > 0) {
      timeline_submit.waitSemaphoreValueCount = 1;
      timeline_submit.pWaitSemaphoreValues = &wait_value;
      submit.waitSemaphoreCount = 1;
      submit.pWaitSemaphores = &timeline_sem;
      submit.pWaitDstStageMask = &wait_stage;
    }
  }
  return vkQueueSubmit(graphics_queue, 1, &submit, fence) == VK_SUCCESS;
}

bool VulkanGpuContext::Impl::wait_timeline(std::uint64_t seq) noexcept {
  if (seq == 0 || timeline_sem == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
    return true;
  }
  VkSemaphoreWaitInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
  info.semaphoreCount = 1;
  info.pSemaphores = &timeline_sem;
  info.pValues = &seq;
  return vkWaitSemaphores(device, &info, UINT64_MAX) == VK_SUCCESS;
}

std::uint32_t VulkanGpuContext::Impl::find_memory_type(
    std::uint32_t type_filter, VkMemoryPropertyFlags properties) const noexcept {
  VkPhysicalDeviceMemoryProperties mem_props{};
  vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
  for (std::uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
    if ((type_filter & (1U << i)) != 0U &&
        (mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool VulkanGpuContext::Impl::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                           VkMemoryPropertyFlags properties, VkBuffer& out_buffer,
                                           VkDeviceMemory& out_memory) noexcept {
  VkBufferCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  info.size = size;
  info.usage = usage;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(device, &info, nullptr, &out_buffer) != VK_SUCCESS) {
    return false;
  }

  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(device, out_buffer, &req);
  const std::uint32_t mem_type = find_memory_type(req.memoryTypeBits, properties);
  if (mem_type == UINT32_MAX) {
    vkDestroyBuffer(device, out_buffer, nullptr);
    out_buffer = VK_NULL_HANDLE;
    return false;
  }

  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = mem_type;
  if (vkAllocateMemory(device, &alloc, nullptr, &out_memory) != VK_SUCCESS) {
    vkDestroyBuffer(device, out_buffer, nullptr);
    out_buffer = VK_NULL_HANDLE;
    return false;
  }

  if (vkBindBufferMemory(device, out_buffer, out_memory, 0) != VK_SUCCESS) {
    vkFreeMemory(device, out_memory, nullptr);
    vkDestroyBuffer(device, out_buffer, nullptr);
    out_buffer = VK_NULL_HANDLE;
    out_memory = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

bool VulkanGpuContext::Impl::create_image_plane(VkFormat format, std::uint32_t width,
                                                std::uint32_t height, VkImageUsageFlags usage,
                                                VulkanPlane& out) noexcept {
  VkImageCreateInfo img_info{};
  img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_info.imageType = VK_IMAGE_TYPE_2D;
  img_info.format = format;
  img_info.extent.width = width;
  img_info.extent.height = height;
  img_info.extent.depth = 1;
  img_info.mipLevels = 1;
  img_info.arrayLayers = 1;
  img_info.samples = VK_SAMPLE_COUNT_1_BIT;
  img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_info.usage = usage;
  img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  if (vkCreateImage(device, &img_info, nullptr, &out.image) != VK_SUCCESS) {
    return false;
  }

  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(device, out.image, &req);
  const std::uint32_t mem_type =
      find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mem_type == UINT32_MAX) {
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    return false;
  }

  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = mem_type;
  if (vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS) {
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    return false;
  }

  if (vkBindImageMemory(device, out.image, out.memory, 0) != VK_SUCCESS) {
    vkFreeMemory(device, out.memory, nullptr);
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    out.memory = VK_NULL_HANDLE;
    return false;
  }

  VkImageViewCreateInfo view_info{};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = out.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = format;
  view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  view_info.subresourceRange.baseMipLevel = 0;
  view_info.subresourceRange.levelCount = 1;
  view_info.subresourceRange.baseArrayLayer = 0;
  view_info.subresourceRange.layerCount = 1;
  if (vkCreateImageView(device, &view_info, nullptr, &out.view) != VK_SUCCESS) {
    vkFreeMemory(device, out.memory, nullptr);
    vkDestroyImage(device, out.image, nullptr);
    out.image = VK_NULL_HANDLE;
    out.memory = VK_NULL_HANDLE;
    return false;
  }

  out.format = format;
  out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  out.width = width;
  out.height = height;
  return true;
}

bool VulkanGpuContext::Impl::ensure_upload_slot(UploadSlot& slot,
                                                VkDeviceSize required_bytes) noexcept {
  if (slot.cmd_pool == VK_NULL_HANDLE) {
    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = graphics_queue_family;
    if (vkCreateCommandPool(device, &pool_info, nullptr, &slot.cmd_pool) != VK_SUCCESS) {
      return false;
    }

    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = slot.cmd_pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd) != VK_SUCCESS) {
      return false;
    }

    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fence_info, nullptr, &slot.fence) != VK_SUCCESS) {
      return false;
    }
  }

  if (slot.buffer != VK_NULL_HANDLE && slot.capacity >= required_bytes) {
    return true;
  }
  if (slot.mapped != nullptr && slot.memory != VK_NULL_HANDLE) {
    vkUnmapMemory(device, slot.memory);
    slot.mapped = nullptr;
  }
  if (slot.buffer != VK_NULL_HANDLE) {
    vkDestroyBuffer(device, slot.buffer, nullptr);
    slot.buffer = VK_NULL_HANDLE;
  }
  if (slot.memory != VK_NULL_HANDLE) {
    vkFreeMemory(device, slot.memory, nullptr);
    slot.memory = VK_NULL_HANDLE;
  }
  slot.capacity = 0;

  const VkDeviceSize alloc_size = std::max<VkDeviceSize>(required_bytes, 4U * 1024U * 1024U);
  if (!create_buffer(alloc_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     slot.buffer, slot.memory)) {
    return false;
  }
  if (vkMapMemory(device, slot.memory, 0, alloc_size, 0, &slot.mapped) != VK_SUCCESS) {
    vkDestroyBuffer(device, slot.buffer, nullptr);
    vkFreeMemory(device, slot.memory, nullptr);
    slot.buffer = VK_NULL_HANDLE;
    slot.memory = VK_NULL_HANDLE;
    return false;
  }
  slot.capacity = alloc_size;
  return true;
}

VulkanGpuContext::Impl::UploadSlot* VulkanGpuContext::Impl::acquire_upload_slot_locked(
    VkDeviceSize required_bytes) noexcept {
  if (upload_slots.empty()) {
    upload_slots.resize(3);
  }
  UploadSlot& slot = upload_slots[upload_cursor];
  upload_cursor = (upload_cursor + 1U) % upload_slots.size();

  // 槽位仍在被 GPU 读取时先等它完成：环深 3，正常情况下无需等待。
  if (slot.in_flight) {
    if (slot.fence == VK_NULL_HANDLE ||
        vkWaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
      return nullptr;
    }
    slot.in_flight = false;
  }
  if (!ensure_upload_slot(slot, required_bytes)) {
    return nullptr;
  }
  vkResetCommandBuffer(slot.cmd, 0);
  return &slot;
}

bool VulkanGpuContext::Impl::upload_planes_locked(VulkanTextureStorage& storage,
                                                  const std::uint8_t* src, hal::PixelFormat fmt,
                                                  std::uint32_t width, std::uint32_t height,
                                                  std::uint64_t* out_seq) noexcept {
  const std::uint32_t cw = (width + 1U) / 2U;
  const std::uint32_t ch = (height + 1U) / 2U;
  const std::size_t y_bytes = static_cast<std::size_t>(width) * height;
  const std::size_t c_bytes = static_cast<std::size_t>(cw) * ch;

  VkDeviceSize total_bytes = 0;
  std::array<VkDeviceSize, 3> offsets{0, 0, 0};
  if (fmt == hal::PixelFormat::nv12) {
    offsets[0] = 0;
    offsets[1] = static_cast<VkDeviceSize>(y_bytes);
    total_bytes = static_cast<VkDeviceSize>(y_bytes + c_bytes * 2U);
  } else if (fmt == hal::PixelFormat::yuv420p) {
    offsets[0] = 0;
    offsets[1] = static_cast<VkDeviceSize>(y_bytes);
    offsets[2] = static_cast<VkDeviceSize>(y_bytes + c_bytes);
    total_bytes = static_cast<VkDeviceSize>(y_bytes + c_bytes * 2U);
  } else {
    offsets[0] = 0;
    total_bytes = static_cast<VkDeviceSize>(width) * height * 4U;
  }

  UploadSlot* slot = acquire_upload_slot_locked(total_bytes);
  if (slot == nullptr) {
    return false;
  }
  std::memcpy(slot->mapped, src, static_cast<std::size_t>(total_bytes));

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    return false;
  }

  for (std::size_t i = 0; i < storage.plane_count; ++i) {
    VulkanPlane& plane = storage.planes[i];
    vk_cmd_transition_image(slot->cmd, plane.image, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = offsets[i];
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = plane.width;
    region.imageExtent.height = plane.height;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(slot->cmd, slot->buffer, plane.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    vk_cmd_transition_image(slot->cmd, plane.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    plane.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    return false;
  }

  vkResetFences(device, 1, &slot->fence);
  // 等上一次分配的序号：同队列提交只有执行顺序保证，内存依赖仍需 semaphore 显式建立。
  const std::uint64_t wait_seq = last_timeline_seq_locked();
  std::uint64_t seq = next_timeline_seq_locked();
  if (!submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
    return false;
  }
  if (timeline_sem == VK_NULL_HANDLE) {
    // 无 timeline 能力的驱动退回同步上传：提交后立即等待，后续读取必然可见。
    if (vkWaitForFences(device, 1, &slot->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
      return false;
    }
    seq = 0;
  } else {
    slot->in_flight = true;
  }

  if (out_seq != nullptr) {
    *out_seq = seq;
  }
  return true;
}

core::FrameBufferPool& VulkanGpuContext::Impl::texture_pool(
    const hal::TextureDescriptor& descriptor) {
  std::lock_guard<std::mutex> lock(pools_mutex);
  for (PoolEntry& entry : pools) {
    if (entry.descriptor == descriptor) {
      return *entry.pool;
    }
  }
  pools.push_back(PoolEntry{
      descriptor,
      std::make_unique<core::FrameBufferPool>(pool_texture_traits(this, descriptor), 16)});
  return *pools.back().pool;
}

void VulkanGpuContext::Impl::enqueue_fence(VkFence fence,
                                           std::shared_ptr<core::CallbackAwaiter> awaiter,
                                           std::function<void()> on_complete) {
  {
    std::lock_guard<std::mutex> lock(watcher_mutex);
    pending_fences.push_back(PendingFence{fence, std::move(awaiter), std::move(on_complete)});
  }
  watcher_cv.notify_one();
}

void VulkanGpuContext::Impl::drain_fences() noexcept {
  if (!watcher_thread.joinable()) {
    return;
  }
  std::unique_lock<std::mutex> lock(watcher_mutex);
  watcher_cv.wait(lock, [this] { return pending_fences.empty(); });
}

void VulkanGpuContext::Impl::watcher_loop() {
  for (;;) {
    PendingFence item;
    {
      std::unique_lock<std::mutex> lock(watcher_mutex);
      watcher_cv.wait(lock, [this] { return watcher_stop || !pending_fences.empty(); });
      if (pending_fences.empty()) {
        if (watcher_stop) {
          return;
        }
        continue;
      }
      item = std::move(pending_fences.front());
    }

    if (device != VK_NULL_HANDLE && item.fence != VK_NULL_HANDLE) {
      static_cast<void>(vkWaitForFences(device, 1, &item.fence, VK_TRUE, UINT64_MAX));
    }
    if (item.on_complete) {
      item.on_complete();
    }
    if (item.awaiter) {
      item.awaiter->complete();
    }

    {
      std::lock_guard<std::mutex> lock(watcher_mutex);
      if (!pending_fences.empty()) {
        pending_fences.pop_front();
      }
    }
    watcher_cv.notify_all();
  }
}

void VulkanGpuContext::Impl::clear_pools() noexcept {
  drain_fences();
  if (device != VK_NULL_HANDLE) {
    std::lock_guard<std::mutex> qlock(queue_mutex);
    vkDeviceWaitIdle(device);
  }
  std::lock_guard<std::mutex> lock(pools_mutex);
  pools.clear();
}

VulkanGpuContext::VulkanGpuContext(VulkanContextOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VulkanGpuContext::~VulkanGpuContext() = default;

bool VulkanGpuContext::valid() const noexcept {
  return impl_ != nullptr && impl_->instance != VK_NULL_HANDLE && impl_->device != VK_NULL_HANDLE &&
         impl_->graphics_queue != VK_NULL_HANDLE;
}

bool VulkanGpuContext::swapchain_supported() const noexcept {
  return valid() && impl_->has_swapchain;
}

bool VulkanGpuContext::swapchain_colorspace_supported() const noexcept {
  return valid() && impl_->has_swapchain_colorspace;
}

core::SerialExecutor& VulkanGpuContext::executor() noexcept { return impl_->strand; }

core::FrameBufferPool& VulkanGpuContext::texture_pool(const hal::TextureDescriptor& descriptor) {
  return impl_->texture_pool(descriptor);
}

core::Expected<hal::ImportedTexture> VulkanGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (external.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (external.format != hal::PixelFormat::nv12 && external.format != hal::PixelFormat::yuv420p &&
      external.format != hal::PixelFormat::bgra8 && external.format != hal::PixelFormat::rgba8) {
    return core::ErrorCode::unsupported_format;
  }

  const hal::TextureDescriptor desc{hal::TextureKind::native_texture, external.format,
                                    external.width, external.height};
  core::BufferHandle handle = texture_pool(desc).acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }

  auto* storage = handle.as<VulkanTextureStorage>();
  if (storage == nullptr || storage->plane_count == 0) {
    return core::ErrorCode::render_failed;
  }

  std::uint64_t upload_seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
    if (!impl_->upload_planes_locked(*storage,
                                     static_cast<const std::uint8_t*>(external.native_handle),
                                     external.format, external.width, external.height,
                                     &upload_seq)) {
      return core::ErrorCode::render_failed;
    }
  }

  storage->texture.color = external.color;
  storage->texture.completion_fence = upload_seq;
  storage->texture.kind = hal::TextureKind::native_texture;
  storage->texture.native_texture = storage;
  core::FrameRef frame(std::move(handle), core::FrameSync{upload_seq});
  return hal::ImportedTexture{std::move(frame), upload_seq};
}

bool VulkanGpuContext::wait_cpu(core::FrameSync sync) {
  if (impl_ == nullptr) {
    return true;
  }
  return impl_->wait_timeline(sync.seq);
}

void VulkanGpuContext::clear_pools() noexcept { impl_->clear_pools(); }

void* VulkanGpuContext::native_instance() const noexcept {
  return reinterpret_cast<void*>(impl_->instance);
}

void* VulkanGpuContext::native_physical_device() const noexcept {
  return reinterpret_cast<void*>(impl_->physical_device);
}

void* VulkanGpuContext::native_device() const noexcept {
  return reinterpret_cast<void*>(impl_->device);
}

std::uint32_t VulkanGpuContext::graphics_queue_family() const noexcept {
  return impl_->graphics_queue_family;
}

}  // namespace mediaflow::platform::vulkan
