// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <gpu/GpuDevice.h>

#include <wayland-client.h>

#include "linux-dmabuf-v1-client-protocol.h"

#include <drm_fourcc.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace Phosphor {

/// A linear image of one color in a dma-buf, for a test client.
struct VulkanDmabuf
{
    int fd = -1;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t stride = 0;
    std::uint32_t offset = 0;
    std::uint32_t drmFormat = DRM_FORMAT_ARGB8888;
    std::uint64_t modifier = DRM_FORMAT_MOD_LINEAR;
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkImage vkImage = VK_NULL_HANDLE;
    VkDeviceMemory vkMem = VK_NULL_HANDLE;
    VkDeviceSize memSize = 0;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;
    wl_buffer* wlBuffer = nullptr;

    ~VulkanDmabuf()
    {
        reset();
    }

    void reset() noexcept
    {
        if (wlBuffer) {
            wl_buffer_destroy(wlBuffer);
            wlBuffer = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        if (vkDevice != VK_NULL_HANDLE) {
            if (vkImage != VK_NULL_HANDLE && destroyImage) {
                destroyImage(vkDevice, vkImage, nullptr);
            }
            if (vkMem != VK_NULL_HANDLE && freeMemory) {
                freeMemory(vkDevice, vkMem, nullptr);
            }
        }
        vkDevice = VK_NULL_HANDLE;
        vkImage = VK_NULL_HANDLE;
        vkMem = VK_NULL_HANDLE;
        memSize = 0;
    }

    bool create(GpuDevice& device, std::int32_t w, std::int32_t h, std::uint32_t fmt, std::uint32_t fillPixel)
    {
        reset();
        if (!device.canExportDmabuf() || w <= 0 || h <= 0) {
            return false;
        }
        const VkFormat vkFmt = (fmt == DRM_FORMAT_ABGR8888 || fmt == DRM_FORMAT_XBGR8888) ? VK_FORMAT_R8G8B8A8_UNORM
                                                                                          : VK_FORMAT_B8G8R8A8_UNORM;
        auto devProc = [&](const char* name) {
            return device.getDeviceProcAddr(name);
        };
        auto instProc = [&](const char* name) {
            return device.getInstanceProcAddr(name);
        };
        auto vkCreateImg = reinterpret_cast<PFN_vkCreateImage>(devProc("vkCreateImage"));
        auto vkDestroyImg = reinterpret_cast<PFN_vkDestroyImage>(devProc("vkDestroyImage"));
        auto vkGetMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(devProc("vkGetImageMemoryRequirements"));
        auto vkGetPhysMem =
            reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
        auto vkAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(devProc("vkAllocateMemory"));
        auto vkFreeMem = reinterpret_cast<PFN_vkFreeMemory>(devProc("vkFreeMemory"));
        auto vkBindImg = reinterpret_cast<PFN_vkBindImageMemory>(devProc("vkBindImageMemory"));
        auto vkMapMem = reinterpret_cast<PFN_vkMapMemory>(devProc("vkMapMemory"));
        auto vkUnmapMem = reinterpret_cast<PFN_vkUnmapMemory>(devProc("vkUnmapMemory"));
        auto vkGetSubres = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(devProc("vkGetImageSubresourceLayout"));
        auto vkGetMemFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(devProc("vkGetMemoryFdKHR"));
        if (!vkCreateImg || !vkDestroyImg || !vkGetMemReqs || !vkGetPhysMem || !vkAllocMem || !vkFreeMem || !vkBindImg
            || !vkMapMem || !vkUnmapMem || !vkGetSubres || !vkGetMemFd) {
            return false;
        }

        const std::uint64_t linearMod = DRM_FORMAT_MOD_LINEAR;
        VkImageDrmFormatModifierListCreateInfoEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
        modList.drmFormatModifierCount = 1;
        modList.pDrmFormatModifiers = &linearMod;

        VkExternalMemoryImageCreateInfo extImg{};
        extImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extImg.pNext = &modList;
        extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkImageCreateInfo imgCi{};
        imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgCi.pNext = &extImg;
        imgCi.imageType = VK_IMAGE_TYPE_2D;
        imgCi.format = vkFmt;
        imgCi.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1};
        imgCi.mipLevels = 1;
        imgCi.arrayLayers = 1;
        imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
        imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        imgCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage img = VK_NULL_HANDLE;
        if (vkCreateImg(device.vkDevice(), &imgCi, nullptr, &img) != VK_SUCCESS) {
            return false;
        }

        VkMemoryRequirements memReqs{};
        vkGetMemReqs(device.vkDevice(), img, &memReqs);
        VkPhysicalDeviceMemoryProperties memProps{};
        vkGetPhysMem(device.physicalDevice(), &memProps);

        std::uint32_t memType = UINT32_MAX;
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((memReqs.memoryTypeBits & (1u << i)) != 0 && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                memType = i;
                break;
            }
        }
        if (memType == UINT32_MAX) {
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }

        VkMemoryDedicatedAllocateInfo dedAlloc{};
        dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedAlloc.image = img;
        VkExportMemoryAllocateInfo exportAlloc{};
        exportAlloc.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exportAlloc.pNext = &dedAlloc;
        exportAlloc.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo allocCi{};
        allocCi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocCi.pNext = &exportAlloc;
        allocCi.allocationSize = memReqs.size;
        allocCi.memoryTypeIndex = memType;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocMem(device.vkDevice(), &allocCi, nullptr, &mem) != VK_SUCCESS) {
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }
        if (vkBindImg(device.vkDevice(), img, mem, 0) != VK_SUCCESS) {
            vkFreeMem(device.vkDevice(), mem, nullptr);
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }

        VkImageSubresource sub{};
        sub.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT;
        VkSubresourceLayout layout{};
        vkGetSubres(device.vkDevice(), img, &sub, &layout);

        void* ptr = nullptr;
        if (vkMapMem(device.vkDevice(), mem, 0, memReqs.size, 0, &ptr) != VK_SUCCESS || !ptr) {
            vkFreeMem(device.vkDevice(), mem, nullptr);
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }
        auto* base = static_cast<std::uint8_t*>(ptr) + layout.offset;
        for (std::int32_t y = 0; y < h; ++y) {
            auto* row = reinterpret_cast<std::uint32_t*>(base + static_cast<std::size_t>(y) * layout.rowPitch);
            std::fill(row, row + w, fillPixel);
        }
        vkUnmapMem(device.vkDevice(), mem);

        VkMemoryGetFdInfoKHR fdInfo{};
        fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        fdInfo.memory = mem;
        fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int dmabufFd = -1;
        if (vkGetMemFd(device.vkDevice(), &fdInfo, &dmabufFd) != VK_SUCCESS || dmabufFd < 0) {
            vkFreeMem(device.vkDevice(), mem, nullptr);
            vkDestroyImg(device.vkDevice(), img, nullptr);
            return false;
        }

        fd = dmabufFd;
        width = w;
        height = h;
        stride = static_cast<std::uint32_t>(layout.rowPitch);
        offset = static_cast<std::uint32_t>(layout.offset);
        drmFormat = fmt;
        modifier = DRM_FORMAT_MOD_LINEAR;
        vkDevice = device.vkDevice();
        vkImage = img;
        vkMem = mem;
        memSize = memReqs.size;
        destroyImage = vkDestroyImg;
        freeMemory = vkFreeMem;
        mapMemory = vkMapMem;
        unmapMemory = vkUnmapMem;
        return true;
    }

    bool importToWayland(zwp_linux_dmabuf_v1* dmabufGlobal, std::uint32_t flags = 0)
    {
        if (!dmabufGlobal || fd < 0) {
            return false;
        }
        if (wlBuffer) {
            wl_buffer_destroy(wlBuffer);
            wlBuffer = nullptr;
        }
        zwp_linux_buffer_params_v1* const params = zwp_linux_dmabuf_v1_create_params(dmabufGlobal);
        if (!params) {
            return false;
        }
        zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride, static_cast<std::uint32_t>(modifier >> 32),
                                       static_cast<std::uint32_t>(modifier & 0xFFFFFFFFu));
        wlBuffer = zwp_linux_buffer_params_v1_create_immed(params, width, height, drmFormat, flags);
        zwp_linux_buffer_params_v1_destroy(params);
        return wlBuffer != nullptr;
    }

    [[nodiscard]] std::uint32_t readPixel(std::int32_t x, std::int32_t y) const noexcept
    {
        if (vkDevice == VK_NULL_HANDLE || vkMem == VK_NULL_HANDLE || !mapMemory || !unmapMemory || x < 0 || y < 0
            || x >= width || y >= height) {
            return 0u;
        }
        void* ptr = nullptr;
        if (mapMemory(vkDevice, vkMem, 0, memSize, 0, &ptr) != VK_SUCCESS || !ptr) {
            return 0u;
        }
        std::uint32_t px = 0;
        const auto* const addr = static_cast<const std::uint8_t*>(ptr) + offset
            + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) + static_cast<std::size_t>(x) * 4u;
        std::memcpy(&px, addr, sizeof(px));
        unmapMemory(vkDevice, vkMem);
        return px;
    }
};

} // namespace Phosphor
