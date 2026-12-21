// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/ClientDmabufPool.h>

#include <core/Compositor.h>

#include <QLoggingCategory>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef DMA_BUF_MAGIC
#define DMA_BUF_MAGIC 0x444d4142UL
#endif

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace Phosphor {

namespace {

struct ClientFormatInfo
{
    std::uint32_t drmFormat;
    VkFormat vkFormat;
    QRhiTexture::Format qrhiFormat;
    bool needsMutableFormat;
};

// QRhi-wrappable formats (workspace#32 section 2 "Formats").
constexpr ClientFormatInfo kClientFormats[] = {
    {DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8, false},
    {DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8, false},
    {DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8, false},
    {DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8, false},
    {DRM_FORMAT_ABGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2, false},
    {DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2, false},
    {DRM_FORMAT_ARGB2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2, true},
    {DRM_FORMAT_XRGB2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2, true},
    {DRM_FORMAT_ABGR16161616F, VK_FORMAT_R16G16B16A16_SFLOAT, QRhiTexture::RGBA16F, false},
    {DRM_FORMAT_XBGR16161616F, VK_FORMAT_R16G16B16A16_SFLOAT, QRhiTexture::RGBA16F, false},
};

constexpr VkImageUsageFlags kClientImageUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
constexpr VkFormatFeatureFlags kRequiredSampledFeatures =
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

constexpr ClientFormatInfo kCaptureDestFormats[] = {
    {DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8, false},
    {DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8, false},
    {DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8, false},
    {DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8, false},
};

constexpr VkImageUsageFlags kCaptureDestImageUsage =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkFormatFeatureFlags kRequiredCaptureDestFeatures =
    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

const ClientFormatInfo* findCaptureDestFormat(std::uint32_t drmFormat) noexcept
{
    for (const ClientFormatInfo& info : kCaptureDestFormats) {
        if (info.drmFormat == drmFormat) {
            return &info;
        }
    }
    return nullptr;
}

const ClientFormatInfo* findClientFormat(std::uint32_t drmFormat) noexcept
{
    for (const ClientFormatInfo& info : kClientFormats) {
        if (info.drmFormat == drmFormat) {
            return &info;
        }
    }
    return nullptr;
}

std::uint32_t findMemoryType(const VkPhysicalDeviceMemoryProperties& props, std::uint32_t typeBits) noexcept
{
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0
            && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
            return i;
        }
    }
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool sameUnderlyingFile(int fdA, int fdB) noexcept
{
    if (fdA == fdB) {
        return true;
    }
    struct stat stA{};
    struct stat stB{};
    if (::fstat(fdA, &stA) != 0 || ::fstat(fdB, &stB) != 0) {
        return false;
    }
    return stA.st_dev == stB.st_dev && stA.st_ino == stB.st_ino;
}

bool isKernelDmabufFd(int fd) noexcept
{
    if (fd < 0) {
        return false;
    }
    // Verify the file descriptor belongs to the kernel dma_buf pseudofilesystem.
    // Software Vulkan drivers such as lavapipe can mmap plain memfds unless we reject them here.
    struct statfs sfs{};
    if (::fstatfs(fd, &sfs) != 0) {
        return false;
    }
    return static_cast<unsigned long>(sfs.f_type) == static_cast<unsigned long>(DMA_BUF_MAGIC);
}

} // namespace

ClientDmabufPool::~ClientDmabufPool()
{
    shutdown();
}

bool ClientDmabufPool::loadProcs(GpuDevice& device)
{
    auto instProc = [&](const char* name) {
        return device.getInstanceProcAddr(name);
    };
    auto devProc = [&](const char* name) {
        return device.getDeviceProcAddr(name);
    };

    m_vk.getPhysFormatProps2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(instProc("vkGetPhysicalDeviceFormatProperties2"));
    m_vk.getPhysImageFormatProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        instProc("vkGetPhysicalDeviceImageFormatProperties2"));
    m_vk.getPhysMemProps =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
    m_vk.getPhysExtSemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        instProc("vkGetPhysicalDeviceExternalSemaphoreProperties"));

    m_vk.createImage = reinterpret_cast<PFN_vkCreateImage>(devProc("vkCreateImage"));
    m_vk.destroyImage = reinterpret_cast<PFN_vkDestroyImage>(devProc("vkDestroyImage"));
    m_vk.getImageMemReqs2 =
        reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(devProc("vkGetImageMemoryRequirements2"));
    m_vk.getMemoryFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(devProc("vkGetMemoryFdPropertiesKHR"));
    m_vk.allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(devProc("vkAllocateMemory"));
    m_vk.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(devProc("vkFreeMemory"));
    m_vk.bindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(devProc("vkBindImageMemory"));
    m_vk.bindImageMemory2 = reinterpret_cast<PFN_vkBindImageMemory2>(devProc("vkBindImageMemory2"));
    m_vk.createCmdPool = reinterpret_cast<PFN_vkCreateCommandPool>(devProc("vkCreateCommandPool"));
    m_vk.destroyCmdPool = reinterpret_cast<PFN_vkDestroyCommandPool>(devProc("vkDestroyCommandPool"));
    m_vk.allocCmdBufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(devProc("vkAllocateCommandBuffers"));
    m_vk.beginCmdBuf = reinterpret_cast<PFN_vkBeginCommandBuffer>(devProc("vkBeginCommandBuffer"));
    m_vk.endCmdBuf = reinterpret_cast<PFN_vkEndCommandBuffer>(devProc("vkEndCommandBuffer"));
    m_vk.resetCmdBuf = reinterpret_cast<PFN_vkResetCommandBuffer>(devProc("vkResetCommandBuffer"));
    m_vk.cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(devProc("vkCmdPipelineBarrier"));
    m_vk.createFence = reinterpret_cast<PFN_vkCreateFence>(devProc("vkCreateFence"));
    m_vk.destroyFence = reinterpret_cast<PFN_vkDestroyFence>(devProc("vkDestroyFence"));
    m_vk.getFenceStatus = reinterpret_cast<PFN_vkGetFenceStatus>(devProc("vkGetFenceStatus"));
    m_vk.waitForFences = reinterpret_cast<PFN_vkWaitForFences>(devProc("vkWaitForFences"));
    m_vk.resetFences = reinterpret_cast<PFN_vkResetFences>(devProc("vkResetFences"));
    m_vk.createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(devProc("vkCreateSemaphore"));
    m_vk.destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(devProc("vkDestroySemaphore"));
    m_vk.getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(devProc("vkGetSemaphoreFdKHR"));
    m_vk.queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(devProc("vkQueueSubmit"));
    m_vk.queueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(devProc("vkQueueWaitIdle"));

    return m_vk.getPhysFormatProps2 && m_vk.getPhysImageFormatProps2 && m_vk.getPhysMemProps && m_vk.createImage
        && m_vk.destroyImage && m_vk.getImageMemReqs2 && m_vk.getMemoryFdProps && m_vk.allocateMemory && m_vk.freeMemory
        && m_vk.bindImageMemory && m_vk.createCmdPool && m_vk.destroyCmdPool && m_vk.allocCmdBufs && m_vk.beginCmdBuf
        && m_vk.endCmdBuf && m_vk.resetCmdBuf && m_vk.cmdPipelineBarrier && m_vk.createFence && m_vk.destroyFence
        && m_vk.getFenceStatus && m_vk.waitForFences && m_vk.resetFences && m_vk.createSemaphore
        && m_vk.destroySemaphore && m_vk.queueSubmit && m_vk.queueWaitIdle;
}

bool ClientDmabufPool::init(GpuDevice* device)
{
    shutdown();
    if (!device || !device->canImportDmabuf() || !device->rhi()) {
        return false;
    }
    if (!loadProcs(*device)) {
        return false;
    }

    m_device = device;
    m_vkDevice = device->vkDevice();

    VkCommandPoolCreateInfo poolCi{};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCi.queueFamilyIndex = device->graphicsQueueFamily();
    if (m_vk.createCmdPool(m_vkDevice, &poolCi, nullptr, &m_cmdPool) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_cmdPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = static_cast<std::uint32_t>(m_cmdSlots.size());
    std::array<VkCommandBuffer, 4> bufs{};
    if (m_vk.allocCmdBufs(m_vkDevice, &allocInfo, bufs.data()) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    VkFenceCreateInfo fenceCi{};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (std::size_t i = 0; i < m_cmdSlots.size(); ++i) {
        m_cmdSlots[i].cmdBuf = bufs[i];
        m_cmdSlots[i].inFlight = false;
        if (m_vk.createFence(m_vkDevice, &fenceCi, nullptr, &m_cmdSlots[i].fence) != VK_SUCCESS) {
            shutdown();
            return false;
        }
    }

    // Check SYNC_FD export support on binary semaphores (workspace#32: SYNC_FD, never OPAQUE_FD).
    if (device->capabilities().hasExternalSemaphoreFd && m_vk.getPhysExtSemProps && m_vk.getSemaphoreFd) {
        VkPhysicalDeviceExternalSemaphoreInfo extSemInfo{};
        extSemInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        extSemInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalSemaphoreProperties extSemProps{};
        extSemProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        m_vk.getPhysExtSemProps(device->physicalDevice(), &extSemInfo, &extSemProps);
        if ((extSemProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0) {
            VkExportSemaphoreCreateInfo exportCi{};
            exportCi.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
            exportCi.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkSemaphoreCreateInfo semCi{};
            semCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            semCi.pNext = &exportCi;
            if (m_vk.createSemaphore(m_vkDevice, &semCi, nullptr, &m_exportSemaphore) == VK_SUCCESS) {
                m_canExportSyncFd = true;
            }
        }
    }

    m_initialized = true;
    return true;
}

void ClientDmabufPool::freeVulkanEntry(const std::array<VkImage, 3>& images, std::uint32_t imageCount,
                                       const std::array<VkDeviceMemory, 4>& memories, std::uint32_t memCount) noexcept
{
    if (m_vkDevice == VK_NULL_HANDLE) {
        return;
    }
    if (m_vk.destroyImage) {
        for (std::uint32_t i = 0; i < imageCount && i < 3; ++i) {
            if (images[i] != VK_NULL_HANDLE) {
                m_vk.destroyImage(m_vkDevice, images[i], nullptr);
            }
        }
    }
    if (m_vk.freeMemory) {
        for (std::uint32_t i = 0; i < memCount && i < 4; ++i) {
            if (memories[i] != VK_NULL_HANDLE) {
                m_vk.freeMemory(m_vkDevice, memories[i], nullptr);
            }
        }
    }
}

void ClientDmabufPool::shutdown()
{
    if (m_device) {
        if (m_device->rhi()) {
            m_device->rhi()->finish();
        }
        // Destroy any deferred QRhiTexture / SRB wrappers referencing retired VkImages first.
        m_device->deferredDestroy().flushAll();
    }
    if (m_vkDevice != VK_NULL_HANDLE && m_device && m_device->graphicsQueue() != VK_NULL_HANDLE && m_vk.queueWaitIdle) {
        (void)m_vk.queueWaitIdle(m_device->graphicsQueue());
    }

    m_pendingReleases.clear();
    m_releaseBatchScratch.clear();
    m_toAcquireScratch.clear();
    m_acquireBarriersScratch.clear();
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
    m_acquireUnmodifiedScratch.clear();
#endif
    m_toReleaseScratch.clear();
    m_releaseBarriersScratch.clear();

    for (auto& [bid, entry] : m_entries) {
        entry.yuvSrb.reset();
        entry.srb.reset();
        entry.yuvPlane2Tex.reset();
        entry.yuvPlane1Tex.reset();
        entry.texture.reset();
        freeVulkanEntry(entry.images, entry.imageCount, entry.memories, entry.memoryCount);
    }
    m_entries.clear();

    for (auto& [bid, target] : m_captureTargets) {
        target.renderTarget.reset();
        target.renderPassDesc.reset();
        target.texture.reset();
        const std::array<VkImage, 3> imgs{target.image, VK_NULL_HANDLE, VK_NULL_HANDLE};
        freeVulkanEntry(imgs, target.image != VK_NULL_HANDLE ? 1u : 0u, target.memories, target.memoryCount);
    }
    m_captureTargets.clear();

    for (const RetiredVulkanEntry& r : m_retired) {
        freeVulkanEntry(r.images, r.imageCount, r.memories, r.memoryCount);
    }
    m_retired.clear();

    if (m_vkDevice != VK_NULL_HANDLE) {
        if (m_exportSemaphore != VK_NULL_HANDLE && m_vk.destroySemaphore) {
            m_vk.destroySemaphore(m_vkDevice, m_exportSemaphore, nullptr);
        }
        for (CmdSlot& slot : m_cmdSlots) {
            if (slot.fence != VK_NULL_HANDLE && m_vk.destroyFence) {
                m_vk.destroyFence(m_vkDevice, slot.fence, nullptr);
            }
            slot = CmdSlot{};
        }
        if (m_cmdPool != VK_NULL_HANDLE && m_vk.destroyCmdPool) {
            m_vk.destroyCmdPool(m_vkDevice, m_cmdPool, nullptr);
        }
    }

    m_exportSemaphore = VK_NULL_HANDLE;
    m_cmdPool = VK_NULL_HANDLE;
    m_nextCmdSlot = 0;
    m_submitSerial = 0;
    m_canExportSyncFd = false;
    m_vkDevice = VK_NULL_HANDLE;
    m_device = nullptr;
    m_initialized = false;
}

std::vector<DrmFormatModifier> ClientDmabufPool::queryImportableFormats() const
{
    std::vector<DrmFormatModifier> result;
    if (!m_initialized || !m_device) {
        return result;
    }

    for (const ClientFormatInfo& info : kClientFormats) {
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), info.vkFormat, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            continue;
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = rawMods.data();
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), info.vkFormat, &fmtProps2);

        for (const auto& mp : rawMods) {
            if ((mp.drmFormatModifierTilingFeatures & kRequiredSampledFeatures) != kRequiredSampledFeatures) {
                continue;
            }
            if (mp.drmFormatModifierPlaneCount == 0 || mp.drmFormatModifierPlaneCount > 4) {
                continue;
            }

            const bool useMutable = info.needsMutableFormat && m_device->capabilities().hasImageFormatList;
            const std::array<VkFormat, 2> viewFormats{info.vkFormat, VK_FORMAT_A2R10G10B10_UNORM_PACK32};
            VkImageFormatListCreateInfo fmtListInfo{};
            fmtListInfo.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
            fmtListInfo.viewFormatCount = 2;
            fmtListInfo.pViewFormats = viewFormats.data();

            VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo{};
            drmModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
            drmModInfo.pNext = useMutable ? &fmtListInfo : nullptr;
            drmModInfo.drmFormatModifier = mp.drmFormatModifier;
            drmModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

            VkPhysicalDeviceExternalImageFormatInfo extInfo{};
            extInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            extInfo.pNext = &drmModInfo;
            extInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

            VkPhysicalDeviceImageFormatInfo2 imgFmtInfo{};
            imgFmtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
            imgFmtInfo.pNext = &extInfo;
            imgFmtInfo.format = info.vkFormat;
            imgFmtInfo.type = VK_IMAGE_TYPE_2D;
            imgFmtInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            imgFmtInfo.usage = kClientImageUsage;
            if (useMutable) {
                imgFmtInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            }

            VkExternalImageFormatProperties extProps{};
            extProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
            VkImageFormatProperties2 imgFmtProps{};
            imgFmtProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
            imgFmtProps.pNext = &extProps;

            if (m_vk.getPhysImageFormatProps2(m_device->physicalDevice(), &imgFmtInfo, &imgFmtProps) != VK_SUCCESS) {
                continue;
            }
            if ((extProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                == 0) {
                continue;
            }
            result.push_back(DrmFormatModifier{info.drmFormat, mp.drmFormatModifier});
        }
    }

    // Probe multi-plane YUV formats (NV12, P010, YUV420, YVU420) backed by per-plane single-plane VkImages.
    const auto querySinglePlaneMods = [&](VkFormat vkFmt) -> std::vector<std::uint64_t> {
        std::vector<std::uint64_t> mods;
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), vkFmt, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            return mods;
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = rawMods.data();
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), vkFmt, &fmtProps2);
        for (const auto& mp : rawMods) {
            if (mp.drmFormatModifierPlaneCount != 1
                || (mp.drmFormatModifierTilingFeatures & kRequiredSampledFeatures) != kRequiredSampledFeatures) {
                continue;
            }
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo{};
            drmModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
            drmModInfo.drmFormatModifier = mp.drmFormatModifier;
            drmModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkPhysicalDeviceExternalImageFormatInfo extInfo{};
            extInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            extInfo.pNext = &drmModInfo;
            extInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            VkPhysicalDeviceImageFormatInfo2 imgFmtInfo{};
            imgFmtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
            imgFmtInfo.pNext = &extInfo;
            imgFmtInfo.format = vkFmt;
            imgFmtInfo.type = VK_IMAGE_TYPE_2D;
            imgFmtInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            imgFmtInfo.usage = kClientImageUsage;
            VkExternalImageFormatProperties extProps{};
            extProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
            VkImageFormatProperties2 imgFmtProps{};
            imgFmtProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
            imgFmtProps.pNext = &extProps;
            if (m_vk.getPhysImageFormatProps2(m_device->physicalDevice(), &imgFmtInfo, &imgFmtProps) == VK_SUCCESS
                && (extProps.externalMemoryProperties.externalMemoryFeatures
                    & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                    != 0) {
                mods.push_back(mp.drmFormatModifier);
            }
        }
        return mods;
    };

    const auto r8Mods = querySinglePlaneMods(VK_FORMAT_R8_UNORM);
    const auto rg8Mods = querySinglePlaneMods(VK_FORMAT_R8G8_UNORM);
    for (const std::uint64_t mod : r8Mods) {
        if (std::find(rg8Mods.begin(), rg8Mods.end(), mod) != rg8Mods.end()) {
            result.push_back(DrmFormatModifier{DRM_FORMAT_NV12, mod});
        }
        result.push_back(DrmFormatModifier{DRM_FORMAT_YUV420, mod});
        result.push_back(DrmFormatModifier{DRM_FORMAT_YVU420, mod});
    }
    const auto r16Mods = querySinglePlaneMods(VK_FORMAT_R16_UNORM);
    const auto rg16Mods = querySinglePlaneMods(VK_FORMAT_R16G16_UNORM);
    for (const std::uint64_t mod : r16Mods) {
        if (std::find(rg16Mods.begin(), rg16Mods.end(), mod) != rg16Mods.end()) {
            result.push_back(DrmFormatModifier{DRM_FORMAT_P010, mod});
        }
    }

    return result;
}

std::vector<DrmFormatModifier> ClientDmabufPool::queryCaptureDestinationFormats() const
{
    std::vector<DrmFormatModifier> result;
    if (!m_initialized || !m_device) {
        return result;
    }

    const VkFormatFeatureFlags combinedFeatures = kRequiredCaptureDestFeatures | kRequiredSampledFeatures;
    for (const ClientFormatInfo& info : kCaptureDestFormats) {
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), info.vkFormat, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            continue;
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = rawMods.data();
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), info.vkFormat, &fmtProps2);

        std::vector<std::uint64_t> linearMods;
        std::vector<std::uint64_t> otherMods;
        for (const auto& mp : rawMods) {
            if ((mp.drmFormatModifierTilingFeatures & combinedFeatures) != combinedFeatures) {
                continue;
            }
            if (mp.drmFormatModifierPlaneCount == 0 || mp.drmFormatModifierPlaneCount > 4) {
                continue;
            }

            auto checkUsageImportable = [&](VkImageUsageFlags usage) -> bool {
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo{};
                drmModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
                drmModInfo.drmFormatModifier = mp.drmFormatModifier;
                drmModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

                VkPhysicalDeviceExternalImageFormatInfo extInfo{};
                extInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
                extInfo.pNext = &drmModInfo;
                extInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

                VkPhysicalDeviceImageFormatInfo2 imgFmtInfo{};
                imgFmtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
                imgFmtInfo.pNext = &extInfo;
                imgFmtInfo.format = info.vkFormat;
                imgFmtInfo.type = VK_IMAGE_TYPE_2D;
                imgFmtInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                imgFmtInfo.usage = usage;

                VkExternalImageFormatProperties extProps{};
                extProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
                VkImageFormatProperties2 imgFmtProps{};
                imgFmtProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
                imgFmtProps.pNext = &extProps;

                return m_vk.getPhysImageFormatProps2(m_device->physicalDevice(), &imgFmtInfo, &imgFmtProps)
                    == VK_SUCCESS
                    && (extProps.externalMemoryProperties.externalMemoryFeatures
                        & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                    != 0;
            };

            if (!checkUsageImportable(kCaptureDestImageUsage) || !checkUsageImportable(kClientImageUsage)) {
                continue;
            }
            if (mp.drmFormatModifier == DRM_FORMAT_MOD_LINEAR) {
                linearMods.push_back(mp.drmFormatModifier);
            } else {
                otherMods.push_back(mp.drmFormatModifier);
            }
        }
        for (const std::uint64_t mod : linearMods) {
            result.push_back(DrmFormatModifier{info.drmFormat, mod});
        }
        for (const std::uint64_t mod : otherMods) {
            result.push_back(DrmFormatModifier{info.drmFormat, mod});
        }
    }

    return result;
}

ClientDmabufPool::CaptureTargetEntry* ClientDmabufPool::ensureCaptureTarget(BufferId bufferId,
                                                                            const ClientDmabufDesc& desc)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !bufferId.isValid() || desc.width <= 0 || desc.height <= 0
        || desc.planeCount == 0 || desc.planeCount > 4) {
        return nullptr;
    }

    const std::uint64_t effectiveModifier =
        (desc.modifier == DRM_FORMAT_MOD_INVALID) ? DRM_FORMAT_MOD_LINEAR : desc.modifier;

    if (const auto it = m_captureTargets.find(bufferId); it != m_captureTargets.end()) {
        CaptureTargetEntry& existing = it->second;
        if (existing.width == desc.width && existing.height == desc.height && existing.drmFormat == desc.drmFormat
            && existing.modifier == effectiveModifier && existing.renderTarget && existing.texture) {
            return &existing;
        }
        return nullptr;
    }

    const ClientFormatInfo* const fmtInfo = findCaptureDestFormat(desc.drmFormat);
    if (!fmtInfo) {
        return nullptr;
    }

    bool disjoint = false;
    if (desc.planeCount > 1) {
        for (std::uint32_t i = 1; i < desc.planeCount; ++i) {
            if (!sameUnderlyingFile(desc.planes[0].fd, desc.planes[i].fd)) {
                disjoint = true;
                break;
            }
        }
    }
    if (disjoint && !m_vk.bindImageMemory2) {
        return nullptr;
    }

    {
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), fmtInfo->vkFormat, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            return nullptr;
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = rawMods.data();
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), fmtInfo->vkFormat, &fmtProps2);

        const VkDrmFormatModifierPropertiesEXT* matchedMod = nullptr;
        for (const auto& mp : rawMods) {
            if (mp.drmFormatModifier == effectiveModifier) {
                matchedMod = &mp;
                break;
            }
        }
        const VkFormatFeatureFlags reqFeat = kRequiredCaptureDestFeatures
            | (disjoint ? VkFormatFeatureFlags{VK_FORMAT_FEATURE_DISJOINT_BIT} : VkFormatFeatureFlags{0});
        if (!matchedMod || matchedMod->drmFormatModifierPlaneCount != desc.planeCount
            || (matchedMod->drmFormatModifierTilingFeatures & reqFeat) != reqFeat) {
            return nullptr;
        }

        VkPhysicalDeviceImageDrmFormatModifierInfoEXT qModInfo{};
        qModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
        qModInfo.drmFormatModifier = effectiveModifier;
        qModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VkPhysicalDeviceExternalImageFormatInfo qExtInfo{};
        qExtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        qExtInfo.pNext = &qModInfo;
        qExtInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkPhysicalDeviceImageFormatInfo2 qImgInfo{};
        qImgInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        qImgInfo.pNext = &qExtInfo;
        qImgInfo.format = fmtInfo->vkFormat;
        qImgInfo.type = VK_IMAGE_TYPE_2D;
        qImgInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        qImgInfo.usage = kCaptureDestImageUsage;
        qImgInfo.flags = disjoint ? VkImageCreateFlags{VK_IMAGE_CREATE_DISJOINT_BIT} : VkImageCreateFlags{0};

        VkExternalImageFormatProperties qExtProps{};
        qExtProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        VkImageFormatProperties2 qImgProps{};
        qImgProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        qImgProps.pNext = &qExtProps;

        if (m_vk.getPhysImageFormatProps2(m_device->physicalDevice(), &qImgInfo, &qImgProps) != VK_SUCCESS
            || (qExtProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                == 0
            || static_cast<std::uint32_t>(desc.width) > qImgProps.imageFormatProperties.maxExtent.width
            || static_cast<std::uint32_t>(desc.height) > qImgProps.imageFormatProperties.maxExtent.height) {
            return nullptr;
        }
    }

    std::array<VkSubresourceLayout, 4> planeLayouts{};
    for (std::uint32_t i = 0; i < desc.planeCount; ++i) {
        if (!isKernelDmabufFd(desc.planes[i].fd) || desc.planes[i].stride == 0) {
            return nullptr;
        }
        planeLayouts[i].offset = desc.planes[i].offset;
        planeLayouts[i].size = 0;
        planeLayouts[i].rowPitch = desc.planes[i].stride;
        planeLayouts[i].arrayPitch = 0;
        planeLayouts[i].depthPitch = 0;
    }

    VkImageDrmFormatModifierExplicitCreateInfoEXT modCi{};
    modCi.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    modCi.drmFormatModifier = effectiveModifier;
    modCi.drmFormatModifierPlaneCount = desc.planeCount;
    modCi.pPlaneLayouts = planeLayouts.data();

    VkExternalMemoryImageCreateInfo extImgCi{};
    extImgCi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extImgCi.pNext = &modCi;
    extImgCi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgCi{};
    imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgCi.pNext = &extImgCi;
    imgCi.flags = disjoint ? VkImageCreateFlags{VK_IMAGE_CREATE_DISJOINT_BIT} : VkImageCreateFlags{0};
    imgCi.imageType = VK_IMAGE_TYPE_2D;
    imgCi.format = fmtInfo->vkFormat;
    imgCi.extent = {static_cast<std::uint32_t>(desc.width), static_cast<std::uint32_t>(desc.height), 1};
    imgCi.mipLevels = 1;
    imgCi.arrayLayers = 1;
    imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgCi.usage = kCaptureDestImageUsage;
    imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    if (m_vk.createImage(m_vkDevice, &imgCi, nullptr, &image) != VK_SUCCESS || image == VK_NULL_HANDLE) {
        return nullptr;
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    m_vk.getPhysMemProps(m_device->physicalDevice(), &memProps);

    std::array<VkDeviceMemory, 4> memories{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::uint32_t memCount = 0;

    auto cleanupFail = [&]() -> CaptureTargetEntry* {
        const std::array<VkImage, 3> imgs{image, VK_NULL_HANDLE, VK_NULL_HANDLE};
        freeVulkanEntry(imgs, image != VK_NULL_HANDLE ? 1u : 0u, memories, memCount);
        return nullptr;
    };

    const std::uint32_t allocCount = disjoint ? desc.planeCount : 1u;
    for (std::uint32_t p = 0; p < allocCount; ++p) {
        VkImagePlaneMemoryRequirementsInfo planeReqInfo{};
        planeReqInfo.sType = VK_STRUCTURE_TYPE_IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO;
        planeReqInfo.planeAspect = static_cast<VkImageAspectFlagBits>(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << p);

        VkImageMemoryRequirementsInfo2 memReqInfo{};
        memReqInfo.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
        memReqInfo.pNext = disjoint ? &planeReqInfo : nullptr;
        memReqInfo.image = image;

        VkMemoryDedicatedRequirements dedReqs{};
        dedReqs.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        VkMemoryRequirements2 memReqs2{};
        memReqs2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        memReqs2.pNext = &dedReqs;
        m_vk.getImageMemReqs2(m_vkDevice, &memReqInfo, &memReqs2);

        VkMemoryFdPropertiesKHR fdProps{};
        fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        if (m_vk.getMemoryFdProps(m_vkDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, desc.planes[p].fd,
                                  &fdProps)
            != VK_SUCCESS) {
            return cleanupFail();
        }

        const std::uint32_t typeBits = memReqs2.memoryRequirements.memoryTypeBits & fdProps.memoryTypeBits;
        const std::uint32_t memTypeIdx = findMemoryType(memProps, typeBits);
        if (memTypeIdx == UINT32_MAX) {
            return cleanupFail();
        }

        const off_t fdSize = ::lseek(desc.planes[p].fd, 0, SEEK_END);
        if (fdSize >= 0) {
            (void)::lseek(desc.planes[p].fd, 0, SEEK_SET);
            if (static_cast<std::uint64_t>(fdSize) < memReqs2.memoryRequirements.size) {
                return cleanupFail();
            }
        }

        const int dupFd = ::fcntl(desc.planes[p].fd, F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            return cleanupFail();
        }

        VkMemoryDedicatedAllocateInfo dedAlloc{};
        dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedAlloc.image = image;

        VkImportMemoryFdInfoKHR importInfo{};
        importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        importInfo.pNext = !disjoint ? &dedAlloc : nullptr;
        importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        importInfo.fd = dupFd;

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.pNext = &importInfo;
        allocInfo.allocationSize = memReqs2.memoryRequirements.size;
        allocInfo.memoryTypeIndex = memTypeIdx;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (m_vk.allocateMemory(m_vkDevice, &allocInfo, nullptr, &mem) != VK_SUCCESS || mem == VK_NULL_HANDLE) {
            ::close(dupFd);
            return cleanupFail();
        }
        memories[memCount++] = mem;
    }

    if (!disjoint) {
        if (m_vk.bindImageMemory(m_vkDevice, image, memories[0], 0) != VK_SUCCESS) {
            return cleanupFail();
        }
    } else {
        std::array<VkBindImagePlaneMemoryInfo, 4> planeInfos{};
        std::array<VkBindImageMemoryInfo, 4> bindInfos{};
        for (std::uint32_t p = 0; p < desc.planeCount; ++p) {
            planeInfos[p].sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO;
            planeInfos[p].planeAspect = static_cast<VkImageAspectFlagBits>(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << p);
            bindInfos[p].sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO;
            bindInfos[p].pNext = &planeInfos[p];
            bindInfos[p].image = image;
            bindInfos[p].memory = memories[p];
            bindInfos[p].memoryOffset = 0;
        }
        if (m_vk.bindImageMemory2(m_vkDevice, desc.planeCount, bindInfos.data()) != VK_SUCCESS) {
            return cleanupFail();
        }
    }

    QRhi* const rhi = m_device->rhi();
    auto tex = std::unique_ptr<QRhiTexture>(
        rhi->newTexture(fmtInfo->qrhiFormat, QSize(desc.width, desc.height), 1, QRhiTexture::RenderTarget));
    if (!tex
        || !tex->createFrom(QRhiTexture::NativeTexture{reinterpret_cast<quint64>(image),
                                                       static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED)})) {
        tex.reset();
        return cleanupFail();
    }

    QRhiTextureRenderTargetDescription rtDesc;
    rtDesc.setColorAttachments({QRhiColorAttachment(tex.get())});
    auto rt = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(rtDesc));
    if (!rt) {
        tex.reset();
        return cleanupFail();
    }
    auto rpDesc = std::unique_ptr<QRhiRenderPassDescriptor>(rt->newCompatibleRenderPassDescriptor());
    if (!rpDesc) {
        rt.reset();
        tex.reset();
        return cleanupFail();
    }
    rt->setRenderPassDescriptor(rpDesc.get());
    if (!rt->create()) {
        rt.reset();
        rpDesc.reset();
        tex.reset();
        return cleanupFail();
    }

    CaptureTargetEntry entry;
    entry.texture = std::move(tex);
    entry.renderPassDesc = std::move(rpDesc);
    entry.renderTarget = std::move(rt);
    entry.image = image;
    entry.memories = memories;
    entry.memoryCount = memCount;
    entry.width = desc.width;
    entry.height = desc.height;
    entry.drmFormat = desc.drmFormat;
    entry.modifier = effectiveModifier;

    auto [it, _] = m_captureTargets.emplace(bufferId, std::move(entry));
    ++m_stats.captureTargetsImported;
    return &it->second;
}

bool ClientDmabufPool::acquireCaptureTarget(CaptureTargetEntry& target, const ClientDmabufDesc& desc)
{
    if (!m_initialized || !m_device || target.image == VK_NULL_HANDLE || !target.texture) {
        return false;
    }

    for (std::uint32_t i = 0; i < desc.planeCount && i < 4; ++i) {
        const int fd = desc.planes[i].fd;
        if (fd < 0) {
            continue;
        }
        bool dupOfEarlier = false;
        for (std::uint32_t j = 0; j < i; ++j) {
            if (sameUnderlyingFile(desc.planes[j].fd, fd)) {
                dupOfEarlier = true;
                break;
            }
        }
        if (dupOfEarlier) {
            continue;
        }
        const int syncFd = exportDmabufSyncFile(fd, /*forWrite=*/true);
        if (syncFd >= 0) {
            const bool ready = waitSyncFile(syncFd, 1000);
            ::close(syncFd);
            if (!ready) {
                return false;
            }
        }
    }

    CmdSlot* const slot = acquireCmdSlot();
    if (!slot) {
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_vk.beginCmdBuf(slot->cmdBuf, &beginInfo) != VK_SUCCESS) {
        return false;
    }

    const std::uint32_t foreignFamily =
        m_device->capabilities().hasQueueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    const std::uint32_t gfxFamily = m_device->graphicsQueueFamily();

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = foreignFamily;
    barrier.dstQueueFamilyIndex = gfxFamily;
    barrier.image = target.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    m_vk.cmdPipelineBarrier(slot->cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                            nullptr, 0, nullptr, 1, &barrier);
    if (m_vk.endCmdBuf(slot->cmdBuf) != VK_SUCCESS) {
        return false;
    }

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->cmdBuf;
    if (m_vk.queueSubmit(m_device->graphicsQueue(), 1, &submit, slot->fence) != VK_SUCCESS) {
        return false;
    }
    slot->submitSerial = ++m_submitSerial;
    slot->inFlight = true;

    target.texture->setNativeLayout(static_cast<int>(VK_IMAGE_LAYOUT_GENERAL));
    return true;
}

bool ClientDmabufPool::releaseCaptureTargetAndWait(CaptureTargetEntry& target, bool countBlit)
{
    if (!m_initialized || !m_device || target.image == VK_NULL_HANDLE || !target.texture) {
        return false;
    }

    CmdSlot* const slot = acquireCmdSlot();
    if (!slot) {
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_vk.beginCmdBuf(slot->cmdBuf, &beginInfo) != VK_SUCCESS) {
        return false;
    }

    const std::uint32_t foreignFamily =
        m_device->capabilities().hasQueueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    const std::uint32_t gfxFamily = m_device->graphicsQueueFamily();
    const VkImageLayout oldLayout = static_cast<VkImageLayout>(target.texture->nativeTexture().layout);

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = gfxFamily;
    barrier.dstQueueFamilyIndex = foreignFamily;
    barrier.image = target.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    m_vk.cmdPipelineBarrier(slot->cmdBuf,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    if (m_vk.endCmdBuf(slot->cmdBuf) != VK_SUCCESS) {
        return false;
    }

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->cmdBuf;
    if (m_vk.queueSubmit(m_device->graphicsQueue(), 1, &submit, slot->fence) != VK_SUCCESS) {
        return false;
    }
    slot->submitSerial = ++m_submitSerial;
    slot->inFlight = true;

    const VkResult waitRes =
        m_vk.waitForFences(m_vkDevice, 1, &slot->fence, VK_TRUE, std::numeric_limits<std::uint64_t>::max());
    if (waitRes != VK_SUCCESS) {
        return false;
    }
    if (m_vk.resetFences(m_vkDevice, 1, &slot->fence) == VK_SUCCESS) {
        slot->inFlight = false;
    }

    target.texture->setNativeLayout(static_cast<int>(VK_IMAGE_LAYOUT_GENERAL));
    if (countBlit) {
        ++m_stats.captureTargetBlits;
    }
    return true;
}

bool ClientDmabufPool::importYuvBuffer(BufferId bufferId, const ClientDmabufDesc& desc)
{
    const bool isBiplanar = (desc.drmFormat == DRM_FORMAT_NV12 || desc.drmFormat == DRM_FORMAT_P010);
    const bool isP010 = (desc.drmFormat == DRM_FORMAT_P010);
    const std::uint32_t expectedPlanes = isBiplanar ? 2u : 3u;
    if (desc.planeCount != expectedPlanes || desc.width < 2 || desc.height < 2 || (desc.width & 1) != 0
        || (desc.height & 1) != 0) {
        ++m_stats.importFailures;
        return false;
    }

    const std::uint64_t effectiveModifier =
        (desc.modifier == DRM_FORMAT_MOD_INVALID) ? DRM_FORMAT_MOD_LINEAR : desc.modifier;

    struct PlaneSpec
    {
        std::int32_t w = 0;
        std::int32_t h = 0;
        VkFormat vkFmt = VK_FORMAT_R8_UNORM;
        QRhiTexture::Format qrhiFmt = QRhiTexture::R8;
    };
    std::array<PlaneSpec, 3> specs{};
    specs[0] = PlaneSpec{desc.width, desc.height, isP010 ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM,
                         isP010 ? QRhiTexture::R16 : QRhiTexture::R8};
    if (isBiplanar) {
        specs[1] = PlaneSpec{desc.width / 2, desc.height / 2, isP010 ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM,
                             isP010 ? QRhiTexture::RG16 : QRhiTexture::RG8};
    } else {
        specs[1] = PlaneSpec{desc.width / 2, desc.height / 2, VK_FORMAT_R8_UNORM, QRhiTexture::R8};
        specs[2] = PlaneSpec{desc.width / 2, desc.height / 2, VK_FORMAT_R8_UNORM, QRhiTexture::R8};
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    m_vk.getPhysMemProps(m_device->physicalDevice(), &memProps);

    std::array<VkImage, 3> images{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<VkDeviceMemory, 4> memories{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::array<std::unique_ptr<QRhiTexture>, 3> texes{};
    std::uint32_t imageCount = 0;
    std::uint32_t memCount = 0;

    auto cleanupFail = [&]() {
        for (auto& t : texes) {
            t.reset();
        }
        freeVulkanEntry(images, imageCount, memories, memCount);
        ++m_stats.importFailures;
        return false;
    };

    for (std::uint32_t p = 0; p < expectedPlanes; ++p) {
        if (!isKernelDmabufFd(desc.planes[p].fd) || desc.planes[p].stride == 0) {
            return cleanupFail();
        }
        const PlaneSpec& sp = specs[p];

        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), sp.vkFmt, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            return cleanupFail();
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = rawMods.data();
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), sp.vkFmt, &fmtProps2);
        bool modSupported = false;
        for (const auto& mp : rawMods) {
            if (mp.drmFormatModifier == effectiveModifier && mp.drmFormatModifierPlaneCount == 1
                && (mp.drmFormatModifierTilingFeatures & kRequiredSampledFeatures) == kRequiredSampledFeatures) {
                modSupported = true;
                break;
            }
        }
        if (!modSupported) {
            return cleanupFail();
        }

        if (m_vk.getPhysImageFormatProps2) {
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT qModInfo{};
            qModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
            qModInfo.drmFormatModifier = effectiveModifier;
            qModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

            VkPhysicalDeviceExternalImageFormatInfo qExtInfo{};
            qExtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            qExtInfo.pNext = &qModInfo;
            qExtInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

            VkPhysicalDeviceImageFormatInfo2 qImgInfo{};
            qImgInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
            qImgInfo.pNext = &qExtInfo;
            qImgInfo.format = sp.vkFmt;
            qImgInfo.type = VK_IMAGE_TYPE_2D;
            qImgInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            qImgInfo.usage = kClientImageUsage;

            VkExternalImageFormatProperties qExtProps{};
            qExtProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
            VkImageFormatProperties2 qImgProps{};
            qImgProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
            qImgProps.pNext = &qExtProps;

            if (m_vk.getPhysImageFormatProps2(m_device->physicalDevice(), &qImgInfo, &qImgProps) != VK_SUCCESS
                || (qExtProps.externalMemoryProperties.externalMemoryFeatures
                    & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                    == 0
                || static_cast<std::uint32_t>(sp.w) > qImgProps.imageFormatProperties.maxExtent.width
                || static_cast<std::uint32_t>(sp.h) > qImgProps.imageFormatProperties.maxExtent.height) {
                return cleanupFail();
            }
        }

        VkSubresourceLayout planeLayout{};
        planeLayout.offset = desc.planes[p].offset;
        planeLayout.rowPitch = desc.planes[p].stride;

        VkImageDrmFormatModifierExplicitCreateInfoEXT modCi{};
        modCi.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        modCi.drmFormatModifier = effectiveModifier;
        modCi.drmFormatModifierPlaneCount = 1;
        modCi.pPlaneLayouts = &planeLayout;

        VkExternalMemoryImageCreateInfo extImgCi{};
        extImgCi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extImgCi.pNext = &modCi;
        extImgCi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkImageCreateInfo imgCi{};
        imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgCi.pNext = &extImgCi;
        imgCi.imageType = VK_IMAGE_TYPE_2D;
        imgCi.format = sp.vkFmt;
        imgCi.extent = {static_cast<std::uint32_t>(sp.w), static_cast<std::uint32_t>(sp.h), 1};
        imgCi.mipLevels = 1;
        imgCi.arrayLayers = 1;
        imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
        imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        imgCi.usage = kClientImageUsage;
        imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage img = VK_NULL_HANDLE;
        if (m_vk.createImage(m_vkDevice, &imgCi, nullptr, &img) != VK_SUCCESS || img == VK_NULL_HANDLE) {
            return cleanupFail();
        }
        images[imageCount++] = img;

        VkImageMemoryRequirementsInfo2 memReqInfo{};
        memReqInfo.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
        memReqInfo.image = img;
        VkMemoryDedicatedRequirements dedReqs{};
        dedReqs.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        VkMemoryRequirements2 memReqs2{};
        memReqs2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        memReqs2.pNext = &dedReqs;
        m_vk.getImageMemReqs2(m_vkDevice, &memReqInfo, &memReqs2);

        VkMemoryFdPropertiesKHR fdProps{};
        fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        if (m_vk.getMemoryFdProps(m_vkDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, desc.planes[p].fd,
                                  &fdProps)
            != VK_SUCCESS) {
            return cleanupFail();
        }
        const std::uint32_t typeBits = memReqs2.memoryRequirements.memoryTypeBits & fdProps.memoryTypeBits;
        const std::uint32_t memTypeIdx = findMemoryType(memProps, typeBits);
        if (memTypeIdx == UINT32_MAX) {
            return cleanupFail();
        }
        const off_t fdSize = ::lseek(desc.planes[p].fd, 0, SEEK_END);
        if (fdSize >= 0) {
            (void)::lseek(desc.planes[p].fd, 0, SEEK_SET);
            if (static_cast<std::uint64_t>(fdSize) < memReqs2.memoryRequirements.size) {
                return cleanupFail();
            }
        }
        const int dupFd = ::fcntl(desc.planes[p].fd, F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            return cleanupFail();
        }

        VkMemoryDedicatedAllocateInfo dedAlloc{};
        dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedAlloc.image = img;

        VkImportMemoryFdInfoKHR importInfo{};
        importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        importInfo.pNext = dedReqs.requiresDedicatedAllocation ? &dedAlloc : nullptr;
        importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        importInfo.fd = dupFd;

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.pNext = &importInfo;
        allocInfo.allocationSize = memReqs2.memoryRequirements.size;
        allocInfo.memoryTypeIndex = memTypeIdx;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (m_vk.allocateMemory(m_vkDevice, &allocInfo, nullptr, &mem) != VK_SUCCESS || mem == VK_NULL_HANDLE) {
            ::close(dupFd);
            return cleanupFail();
        }
        memories[memCount++] = mem;

        if (m_vk.bindImageMemory(m_vkDevice, img, mem, 0) != VK_SUCCESS) {
            return cleanupFail();
        }

        texes[p] = std::unique_ptr<QRhiTexture>(m_device->rhi()->newTexture(sp.qrhiFmt, QSize(sp.w, sp.h), 1));
        if (!texes[p]
            || !texes[p]->createFrom(
                QRhiTexture::NativeTexture{reinterpret_cast<quint64>(img), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL})) {
            return cleanupFail();
        }
    }

    ImportedEntry entry;
    entry.texture = std::move(texes[0]);
    entry.yuvPlane1Tex = std::move(texes[1]);
    entry.yuvPlane2Tex = std::move(texes[2]);
    entry.image = images[0];
    entry.images = images;
    entry.imageCount = imageCount;
    entry.memories = memories;
    entry.memoryCount = memCount;
    entry.width = desc.width;
    entry.height = desc.height;
    entry.drmFormat = desc.drmFormat;
    entry.modifier = effectiveModifier;
    entry.isYuv = true;
    m_entries[bufferId] = std::move(entry);
    ++m_stats.importedCount;
    return true;
}

bool ClientDmabufPool::importBuffer(BufferId bufferId, const ClientDmabufDesc& desc)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !bufferId.isValid() || desc.width <= 0 || desc.height <= 0
        || desc.planeCount == 0 || desc.planeCount > 4) {
        ++m_stats.importFailures;
        return false;
    }
    if (m_entries.find(bufferId) != m_entries.end()) {
        ++m_stats.importFailures;
        return false;
    }

    if (isDrmFormatYuv(desc.drmFormat)) {
        return importYuvBuffer(bufferId, desc);
    }

    const ClientFormatInfo* const fmtInfo = findClientFormat(desc.drmFormat);
    if (!fmtInfo) {
        ++m_stats.importFailures;
        return false;
    }

    const std::uint64_t effectiveModifier =
        (desc.modifier == DRM_FORMAT_MOD_INVALID) ? DRM_FORMAT_MOD_LINEAR : desc.modifier;

    // Determine whether planes share one memory object or require VK_IMAGE_CREATE_DISJOINT_BIT.
    bool disjoint = false;
    if (desc.planeCount > 1) {
        for (std::uint32_t i = 1; i < desc.planeCount; ++i) {
            if (!sameUnderlyingFile(desc.planes[0].fd, desc.planes[i].fd)) {
                disjoint = true;
                break;
            }
        }
    }
    if (disjoint && !m_vk.bindImageMemory2) {
        ++m_stats.importFailures;
        return false;
    }

    // Pre-validate untrusted client modifier, plane count, disjoint capability, and maxExtent
    // before invoking vkCreateImage to avoid Vulkan VUID violations.
    const bool useMutable = fmtInfo->needsMutableFormat && m_device->capabilities().hasImageFormatList;
    {
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), fmtInfo->vkFormat, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            ++m_stats.importFailures;
            return false;
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = rawMods.data();
        m_vk.getPhysFormatProps2(m_device->physicalDevice(), fmtInfo->vkFormat, &fmtProps2);

        const VkDrmFormatModifierPropertiesEXT* matchedMod = nullptr;
        for (const auto& mp : rawMods) {
            if (mp.drmFormatModifier == effectiveModifier) {
                matchedMod = &mp;
                break;
            }
        }
        const VkFormatFeatureFlags reqFeat = kRequiredSampledFeatures
            | (disjoint ? VkFormatFeatureFlags{VK_FORMAT_FEATURE_DISJOINT_BIT} : VkFormatFeatureFlags{0});
        if (!matchedMod || matchedMod->drmFormatModifierPlaneCount != desc.planeCount
            || (matchedMod->drmFormatModifierTilingFeatures & reqFeat) != reqFeat) {
            ++m_stats.importFailures;
            return false;
        }

        const std::array<VkFormat, 2> qViewFormats{fmtInfo->vkFormat, VK_FORMAT_A2R10G10B10_UNORM_PACK32};
        VkImageFormatListCreateInfo qFmtList{};
        qFmtList.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
        qFmtList.viewFormatCount = 2;
        qFmtList.pViewFormats = qViewFormats.data();

        VkPhysicalDeviceImageDrmFormatModifierInfoEXT qModInfo{};
        qModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
        qModInfo.pNext = useMutable ? &qFmtList : nullptr;
        qModInfo.drmFormatModifier = effectiveModifier;
        qModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VkPhysicalDeviceExternalImageFormatInfo qExtInfo{};
        qExtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        qExtInfo.pNext = &qModInfo;
        qExtInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkPhysicalDeviceImageFormatInfo2 qImgInfo{};
        qImgInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        qImgInfo.pNext = &qExtInfo;
        qImgInfo.format = fmtInfo->vkFormat;
        qImgInfo.type = VK_IMAGE_TYPE_2D;
        qImgInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        qImgInfo.usage = kClientImageUsage;
        qImgInfo.flags = (useMutable ? VkImageCreateFlags{VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT} : VkImageCreateFlags{0})
            | (disjoint ? VkImageCreateFlags{VK_IMAGE_CREATE_DISJOINT_BIT} : VkImageCreateFlags{0});

        VkExternalImageFormatProperties qExtProps{};
        qExtProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        VkImageFormatProperties2 qImgProps{};
        qImgProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        qImgProps.pNext = &qExtProps;

        if (m_vk.getPhysImageFormatProps2(m_device->physicalDevice(), &qImgInfo, &qImgProps) != VK_SUCCESS
            || (qExtProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)
                == 0
            || static_cast<std::uint32_t>(desc.width) > qImgProps.imageFormatProperties.maxExtent.width
            || static_cast<std::uint32_t>(desc.height) > qImgProps.imageFormatProperties.maxExtent.height) {
            ++m_stats.importFailures;
            return false;
        }
    }

    std::array<VkSubresourceLayout, 4> planeLayouts{};
    for (std::uint32_t i = 0; i < desc.planeCount; ++i) {
        if (!isKernelDmabufFd(desc.planes[i].fd) || desc.planes[i].stride == 0) {
            ++m_stats.importFailures;
            return false;
        }
        planeLayouts[i].offset = desc.planes[i].offset;
        planeLayouts[i].size = 0;
        planeLayouts[i].rowPitch = desc.planes[i].stride;
        planeLayouts[i].arrayPitch = 0;
        planeLayouts[i].depthPitch = 0;
    }

    const std::array<VkFormat, 2> viewFormats{fmtInfo->vkFormat, VK_FORMAT_A2R10G10B10_UNORM_PACK32};
    VkImageFormatListCreateInfo fmtListCi{};
    fmtListCi.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    fmtListCi.viewFormatCount = 2;
    fmtListCi.pViewFormats = viewFormats.data();

    VkImageDrmFormatModifierExplicitCreateInfoEXT modCi{};
    modCi.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    modCi.pNext = useMutable ? &fmtListCi : nullptr;
    modCi.drmFormatModifier = effectiveModifier;
    modCi.drmFormatModifierPlaneCount = desc.planeCount;
    modCi.pPlaneLayouts = planeLayouts.data();

    VkExternalMemoryImageCreateInfo extImgCi{};
    extImgCi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extImgCi.pNext = &modCi;
    extImgCi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgCi{};
    imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgCi.pNext = &extImgCi;
    imgCi.flags = (useMutable ? VkImageCreateFlags{VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT} : VkImageCreateFlags{0})
        | (disjoint ? VkImageCreateFlags{VK_IMAGE_CREATE_DISJOINT_BIT} : VkImageCreateFlags{0});
    imgCi.imageType = VK_IMAGE_TYPE_2D;
    imgCi.format = fmtInfo->vkFormat;
    imgCi.extent = {static_cast<std::uint32_t>(desc.width), static_cast<std::uint32_t>(desc.height), 1};
    imgCi.mipLevels = 1;
    imgCi.arrayLayers = 1;
    imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgCi.usage = kClientImageUsage;
    imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    if (m_vk.createImage(m_vkDevice, &imgCi, nullptr, &image) != VK_SUCCESS || image == VK_NULL_HANDLE) {
        ++m_stats.importFailures;
        return false;
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    m_vk.getPhysMemProps(m_device->physicalDevice(), &memProps);

    std::array<VkDeviceMemory, 4> memories{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    std::uint32_t memCount = 0;

    auto cleanupFail = [&]() {
        const std::array<VkImage, 3> imgs{image, VK_NULL_HANDLE, VK_NULL_HANDLE};
        freeVulkanEntry(imgs, image != VK_NULL_HANDLE ? 1u : 0u, memories, memCount);
        ++m_stats.importFailures;
        return false;
    };

    const std::uint32_t allocCount = disjoint ? desc.planeCount : 1u;
    for (std::uint32_t p = 0; p < allocCount; ++p) {
        VkImagePlaneMemoryRequirementsInfo planeReqInfo{};
        planeReqInfo.sType = VK_STRUCTURE_TYPE_IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO;
        planeReqInfo.planeAspect = static_cast<VkImageAspectFlagBits>(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << p);

        VkImageMemoryRequirementsInfo2 memReqInfo{};
        memReqInfo.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
        memReqInfo.pNext = disjoint ? &planeReqInfo : nullptr;
        memReqInfo.image = image;

        VkMemoryDedicatedRequirements dedReqs{};
        dedReqs.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        VkMemoryRequirements2 memReqs2{};
        memReqs2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        memReqs2.pNext = &dedReqs;
        m_vk.getImageMemReqs2(m_vkDevice, &memReqInfo, &memReqs2);

        VkMemoryFdPropertiesKHR fdProps{};
        fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        if (m_vk.getMemoryFdProps(m_vkDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, desc.planes[p].fd,
                                  &fdProps)
            != VK_SUCCESS) {
            return cleanupFail();
        }

        const std::uint32_t typeBits = memReqs2.memoryRequirements.memoryTypeBits & fdProps.memoryTypeBits;
        const std::uint32_t memTypeIdx = findMemoryType(memProps, typeBits);
        if (memTypeIdx == UINT32_MAX) {
            return cleanupFail();
        }

        const off_t fdSize = ::lseek(desc.planes[p].fd, 0, SEEK_END);
        if (fdSize >= 0) {
            (void)::lseek(desc.planes[p].fd, 0, SEEK_SET);
            if (static_cast<std::uint64_t>(fdSize) < memReqs2.memoryRequirements.size) {
                return cleanupFail();
            }
        }

        const int dupFd = ::fcntl(desc.planes[p].fd, F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            return cleanupFail();
        }

        VkMemoryDedicatedAllocateInfo dedAlloc{};
        dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedAlloc.image = image;

        VkImportMemoryFdInfoKHR importInfo{};
        importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        importInfo.pNext = !disjoint ? &dedAlloc : nullptr;
        importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        importInfo.fd = dupFd;

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.pNext = &importInfo;
        allocInfo.allocationSize = memReqs2.memoryRequirements.size;
        allocInfo.memoryTypeIndex = memTypeIdx;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (m_vk.allocateMemory(m_vkDevice, &allocInfo, nullptr, &mem) != VK_SUCCESS || mem == VK_NULL_HANDLE) {
            ::close(dupFd); // Vulkan takes ownership of dupFd only on VK_SUCCESS.
            return cleanupFail();
        }
        memories[memCount++] = mem;
    }

    if (!disjoint) {
        if (m_vk.bindImageMemory(m_vkDevice, image, memories[0], 0) != VK_SUCCESS) {
            return cleanupFail();
        }
    } else {
        std::array<VkBindImagePlaneMemoryInfo, 4> planeInfos{};
        std::array<VkBindImageMemoryInfo, 4> bindInfos{};
        for (std::uint32_t p = 0; p < desc.planeCount; ++p) {
            planeInfos[p].sType = VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO;
            planeInfos[p].planeAspect = static_cast<VkImageAspectFlagBits>(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << p);
            bindInfos[p].sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO;
            bindInfos[p].pNext = &planeInfos[p];
            bindInfos[p].image = image;
            bindInfos[p].memory = memories[p];
            bindInfos[p].memoryOffset = 0;
        }
        if (m_vk.bindImageMemory2(m_vkDevice, desc.planeCount, bindInfos.data()) != VK_SUCCESS) {
            return cleanupFail();
        }
    }

    auto tex = std::unique_ptr<QRhiTexture>(
        m_device->rhi()->newTexture(fmtInfo->qrhiFormat, QSize(desc.width, desc.height), 1));
    if (!tex
        || !tex->createFrom(
            QRhiTexture::NativeTexture{reinterpret_cast<quint64>(image), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL})) {
        return cleanupFail();
    }

    ImportedEntry entry;
    entry.texture = std::move(tex);
    entry.image = image;
    entry.images = {image, VK_NULL_HANDLE, VK_NULL_HANDLE};
    entry.imageCount = 1;
    entry.memories = memories;
    entry.memoryCount = memCount;
    entry.width = desc.width;
    entry.height = desc.height;
    entry.drmFormat = desc.drmFormat;
    entry.modifier = effectiveModifier;
    m_entries[bufferId] = std::move(entry);
    ++m_stats.importedCount;
    return true;
}

void ClientDmabufPool::destroyBuffer(BufferId bufferId, std::uint64_t currentFrameSerial)
{
    m_pendingReleases.erase(std::remove_if(m_pendingReleases.begin(), m_pendingReleases.end(),
                                           [bufferId](const PendingRelease& r) {
                                               return r.bufferId == bufferId;
                                           }),
                            m_pendingReleases.end());

    if (auto capIt = m_captureTargets.find(bufferId); capIt != m_captureTargets.end()) {
        if (m_device) {
            m_device->deferredDestroy().enqueue(std::move(capIt->second.renderTarget), currentFrameSerial);
            m_device->deferredDestroy().enqueue(std::move(capIt->second.renderPassDesc), currentFrameSerial);
            m_device->deferredDestroy().enqueue(std::move(capIt->second.texture), currentFrameSerial);
        }
        const std::array<VkImage, 3> imgs{capIt->second.image, VK_NULL_HANDLE, VK_NULL_HANDLE};
        m_retired.push_back(RetiredVulkanEntry{imgs, capIt->second.image != VK_NULL_HANDLE ? 1u : 0u,
                                               capIt->second.memories, capIt->second.memoryCount, currentFrameSerial,
                                               m_submitSerial});
        m_captureTargets.erase(capIt);
    }

    auto it = m_entries.find(bufferId);
    if (it == m_entries.end()) {
        return;
    }

    if (m_device) {
        m_device->deferredDestroy().enqueue(std::move(it->second.yuvSrb), currentFrameSerial);
        m_device->deferredDestroy().enqueue(std::move(it->second.srb), currentFrameSerial);
        m_device->deferredDestroy().enqueue(std::move(it->second.yuvPlane2Tex), currentFrameSerial);
        m_device->deferredDestroy().enqueue(std::move(it->second.yuvPlane1Tex), currentFrameSerial);
        m_device->deferredDestroy().enqueue(std::move(it->second.texture), currentFrameSerial);
    }
    m_retired.push_back(RetiredVulkanEntry{it->second.images, it->second.imageCount, it->second.memories,
                                           it->second.memoryCount, currentFrameSerial, m_submitSerial});
    m_entries.erase(it);
}

ClientDmabufPool::ImportedEntry* ClientDmabufPool::entry(BufferId bufferId) noexcept
{
    auto it = m_entries.find(bufferId);
    return it == m_entries.end() ? nullptr : &it->second;
}

const ClientDmabufPool::ImportedEntry* ClientDmabufPool::entry(BufferId bufferId) const noexcept
{
    auto it = m_entries.find(bufferId);
    return it == m_entries.end() ? nullptr : &it->second;
}

void ClientDmabufPool::pollCmdSlots() noexcept
{
    if (!m_initialized || m_vkDevice == VK_NULL_HANDLE) {
        return;
    }
    for (CmdSlot& slot : m_cmdSlots) {
        if (slot.inFlight && m_vk.getFenceStatus(m_vkDevice, slot.fence) == VK_SUCCESS) {
            if (m_vk.resetFences(m_vkDevice, 1, &slot.fence) == VK_SUCCESS) {
                slot.inFlight = false;
            }
        }
    }
}

ClientDmabufPool::CmdSlot* ClientDmabufPool::acquireCmdSlot()
{
    CmdSlot& slot = m_cmdSlots[m_nextCmdSlot];
    m_nextCmdSlot = (m_nextCmdSlot + 1) % static_cast<std::uint32_t>(m_cmdSlots.size());
    if (slot.inFlight) {
        if (m_vk.waitForFences(m_vkDevice, 1, &slot.fence, VK_TRUE, std::numeric_limits<std::uint64_t>::max())
            != VK_SUCCESS) {
            return nullptr;
        }
        if (m_vk.resetFences(m_vkDevice, 1, &slot.fence) != VK_SUCCESS) {
            return nullptr;
        }
        slot.inFlight = false;
    }
    if (m_vk.resetCmdBuf(slot.cmdBuf, 0) != VK_SUCCESS) {
        return nullptr;
    }
    return &slot;
}

bool ClientDmabufPool::acquireBuffersForFrame(const std::vector<BufferId>& buffersToSample)
{
    if (!m_initialized || !m_device || buffersToSample.empty()) {
        return true;
    }

    m_toAcquireScratch.clear();
    for (const BufferId bid : buffersToSample) {
        ImportedEntry* const e = entry(bid);
        if (!e || e->image == VK_NULL_HANDLE) {
            continue;
        }
        e->sampledEver = true;
        if (!e->acquired
            && std::find(m_toAcquireScratch.begin(), m_toAcquireScratch.end(), e) == m_toAcquireScratch.end()) {
            m_toAcquireScratch.push_back(e);
        }
    }
    if (m_toAcquireScratch.empty()) {
        return true;
    }

    CmdSlot* const slot = acquireCmdSlot();
    if (!slot) {
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_vk.beginCmdBuf(slot->cmdBuf, &beginInfo) != VK_SUCCESS) {
        return false;
    }

    const std::uint32_t foreignFamily =
        m_device->capabilities().hasQueueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    const std::uint32_t gfxFamily = m_device->graphicsQueueFamily();

    m_acquireBarriersScratch.clear();
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
    m_acquireUnmodifiedScratch.clear();
    const bool hasAcquireUnmodified = m_device->capabilities().hasAcquireUnmodified;
    if (hasAcquireUnmodified) {
        m_acquireUnmodifiedScratch.reserve(m_toAcquireScratch.size() * 3);
    }
#else
    const bool hasAcquireUnmodified = false;
#endif
    std::uint64_t unmodifiedEntries = 0;
    for (ImportedEntry* const e : m_toAcquireScratch) {
        const bool chainUnmodified = hasAcquireUnmodified && e->unmodifiedOnNextAcquire;
        if (chainUnmodified) {
            ++unmodifiedEntries;
        }
        for (std::uint32_t p = 0; p < e->imageCount && p < 3; ++p) {
            if (e->images[p] == VK_NULL_HANDLE) {
                continue;
            }
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
            if (chainUnmodified) {
                VkExternalMemoryAcquireUnmodifiedEXT ext{};
                ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT;
                ext.acquireUnmodifiedMemory = VK_TRUE;
                m_acquireUnmodifiedScratch.push_back(ext);
                b.pNext = &m_acquireUnmodifiedScratch.back();
            }
#endif
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            // Never use UNDEFINED as oldLayout on external dma-bufs (workspace#32: driver may discard contents).
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = foreignFamily;
            b.dstQueueFamilyIndex = gfxFamily;
            b.image = e->images[p];
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            m_acquireBarriersScratch.push_back(b);
        }
    }

    m_vk.cmdPipelineBarrier(slot->cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                            0, nullptr, 0, nullptr, static_cast<std::uint32_t>(m_acquireBarriersScratch.size()),
                            m_acquireBarriersScratch.data());

    if (m_vk.endCmdBuf(slot->cmdBuf) != VK_SUCCESS) {
        return false;
    }

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->cmdBuf;
    if (m_vk.queueSubmit(m_device->graphicsQueue(), 1, &submit, slot->fence) != VK_SUCCESS) {
        return false;
    }
    slot->submitSerial = ++m_submitSerial;
    slot->inFlight = true;

    for (ImportedEntry* const e : m_toAcquireScratch) {
        e->acquired = true;
        e->unmodifiedOnNextAcquire = false;
        if (e->texture) {
            e->texture->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        if (e->yuvPlane1Tex) {
            e->yuvPlane1Tex->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        if (e->yuvPlane2Tex) {
            e->yuvPlane2Tex->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    m_stats.acquireBarriersSubmitted += m_toAcquireScratch.size();
    m_stats.acquireUnmodifiedBarriersSubmitted += unmodifiedEntries;
    return true;
}

bool ClientDmabufPool::releaseForDirectScanout(BufferId bufferId, int& outSyncFd)
{
    outSyncFd = -1;
    ImportedEntry* const e = entry(bufferId);
    if (!e || !e->acquired || e->image == VK_NULL_HANDLE) {
        return true;
    }
    if (!m_initialized || !m_device) {
        return false;
    }
    CmdSlot* const slot = acquireCmdSlot();
    if (!slot) {
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_vk.beginCmdBuf(slot->cmdBuf, &beginInfo) != VK_SUCCESS) {
        return false;
    }

    const std::uint32_t foreignFamily =
        m_device->capabilities().hasQueueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    const std::uint32_t gfxFamily = m_device->graphicsQueueFamily();

    m_releaseBarriersScratch.clear();
    for (std::uint32_t p = 0; p < e->imageCount && p < 3; ++p) {
        if (e->images[p] == VK_NULL_HANDLE) {
            continue;
        }
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = gfxFamily;
        b.dstQueueFamilyIndex = foreignFamily;
        b.image = e->images[p];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        m_releaseBarriersScratch.push_back(b);
    }

    m_vk.cmdPipelineBarrier(slot->cmdBuf, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            0, 0, nullptr, 0, nullptr, static_cast<std::uint32_t>(m_releaseBarriersScratch.size()),
                            m_releaseBarriersScratch.data());
    if (m_vk.endCmdBuf(slot->cmdBuf) != VK_SUCCESS) {
        return false;
    }

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot->cmdBuf;
    const bool signalSem = m_canExportSyncFd && m_exportSemaphore != VK_NULL_HANDLE;
    if (signalSem) {
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &m_exportSemaphore;
    }
    if (m_vk.queueSubmit(m_device->graphicsQueue(), 1, &submit, slot->fence) != VK_SUCCESS) {
        return false;
    }
    slot->submitSerial = ++m_submitSerial;
    slot->inFlight = true;

    bool gpuSynchronized = false;
    bool retireExportSemaphore = false;
    if (signalSem) {
        VkSemaphoreGetFdInfoKHR getFdInfo{};
        getFdInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        getFdInfo.semaphore = m_exportSemaphore;
        getFdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int syncFd = -1;
        if (m_vk.getSemaphoreFd(m_vkDevice, &getFdInfo, &syncFd) == VK_SUCCESS) {
            outSyncFd = syncFd;
            gpuSynchronized = true;
        } else {
            retireExportSemaphore = true;
        }
    }
    if (!gpuSynchronized) {
        if (m_vk.waitForFences && m_vk.waitForFences(m_vkDevice, 1, &slot->fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS) {
            if (m_vk.resetFences && m_vk.resetFences(m_vkDevice, 1, &slot->fence) == VK_SUCCESS) {
                slot->inFlight = false;
            }
            gpuSynchronized = true;
        }
        if (retireExportSemaphore && gpuSynchronized) {
            // Destroy only after slot->fence confirms the signal submit is no longer in flight.
            if (m_vk.destroySemaphore && m_exportSemaphore != VK_NULL_HANDLE) {
                m_vk.destroySemaphore(m_vkDevice, m_exportSemaphore, nullptr);
            }
            m_exportSemaphore = VK_NULL_HANDLE;
            m_canExportSyncFd = false;
        }
    }
    if (!gpuSynchronized) {
        return false;
    }

    e->acquired = false;
    // KMS only reads this buffer; a subsequent re-acquire with no client release
    // sees unmodified memory (workspace#32 section 2).
    e->unmodifiedOnNextAcquire = true;
    if (e->texture) {
        e->texture->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
    }
    if (e->yuvPlane1Tex) {
        e->yuvPlane1Tex->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
    }
    if (e->yuvPlane2Tex) {
        e->yuvPlane2Tex->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
    }
    ++m_stats.directScanoutReleasesSubmitted;
    return true;
}

bool ClientDmabufPool::queueRelease(BufferId bufferId, SyncTimelineId releaseTimeline, std::uint64_t releasePoint,
                                    bool releaseOwnership)
{
    ImportedEntry* const e = entry(bufferId);
    if (!e || !e->sampledEver) {
        ++m_stats.cpuImmediateReleases;
        return false;
    }
    m_pendingReleases.push_back(PendingRelease{bufferId, releaseTimeline, releasePoint, releaseOwnership});
    return true;
}

void ClientDmabufPool::flushPendingReleases(Compositor& compositor)
{
    if (m_pendingReleases.empty()) {
        return;
    }
    m_releaseBatchScratch.assign(m_pendingReleases.begin(), m_pendingReleases.end());
    m_pendingReleases.clear();

    if (!m_initialized || !m_device) {
        for (const PendingRelease& r : m_releaseBatchScratch) {
            compositor.completeDmabufRelease(r.bufferId, -1, r.releaseTimeline, r.releasePoint);
        }
        m_releaseBatchScratch.clear();
        return;
    }

    m_toReleaseScratch.clear();
    for (const PendingRelease& r : m_releaseBatchScratch) {
        if (!r.releaseOwnership) {
            continue;
        }
        if (ImportedEntry* const e = entry(r.bufferId); e && e->acquired && e->image != VK_NULL_HANDLE) {
            if (std::find(m_toReleaseScratch.begin(), m_toReleaseScratch.end(), e) == m_toReleaseScratch.end()) {
                m_toReleaseScratch.push_back(e);
            }
        }
    }

    int batchSyncFd = -1;
    bool gpuSynchronized = false;
    if (CmdSlot* const slot = acquireCmdSlot()) {
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (m_vk.beginCmdBuf(slot->cmdBuf, &beginInfo) == VK_SUCCESS) {
            if (!m_toReleaseScratch.empty()) {
                const std::uint32_t foreignFamily = m_device->capabilities().hasQueueFamilyForeign
                    ? VK_QUEUE_FAMILY_FOREIGN_EXT
                    : VK_QUEUE_FAMILY_EXTERNAL;
                const std::uint32_t gfxFamily = m_device->graphicsQueueFamily();

                m_releaseBarriersScratch.clear();
                for (ImportedEntry* const e : m_toReleaseScratch) {
                    for (std::uint32_t p = 0; p < e->imageCount && p < 3; ++p) {
                        if (e->images[p] == VK_NULL_HANDLE) {
                            continue;
                        }
                        VkImageMemoryBarrier b{};
                        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                        b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                        b.dstAccessMask = 0;
                        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                        b.srcQueueFamilyIndex = gfxFamily;
                        b.dstQueueFamilyIndex = foreignFamily;
                        b.image = e->images[p];
                        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        m_releaseBarriersScratch.push_back(b);
                    }
                }

                m_vk.cmdPipelineBarrier(slot->cmdBuf, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                                        static_cast<std::uint32_t>(m_releaseBarriersScratch.size()),
                                        m_releaseBarriersScratch.data());
            }

            if (m_vk.endCmdBuf(slot->cmdBuf) == VK_SUCCESS) {
                VkSubmitInfo submit{};
                submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &slot->cmdBuf;
                const bool signalSem = m_canExportSyncFd && m_exportSemaphore != VK_NULL_HANDLE;
                if (signalSem) {
                    submit.signalSemaphoreCount = 1;
                    submit.pSignalSemaphores = &m_exportSemaphore;
                }
                if (m_vk.queueSubmit(m_device->graphicsQueue(), 1, &submit, slot->fence) == VK_SUCCESS) {
                    slot->submitSerial = ++m_submitSerial;
                    slot->inFlight = true;
                    if (signalSem) {
                        VkSemaphoreGetFdInfoKHR getFdInfo{};
                        getFdInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
                        getFdInfo.semaphore = m_exportSemaphore;
                        getFdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                        const VkResult fdRes = m_vk.getSemaphoreFd(m_vkDevice, &getFdInfo, &batchSyncFd);
                        if (fdRes == VK_SUCCESS) {
                            // VK_SUCCESS resets m_exportSemaphore; fd == -1 means already signaled.
                            gpuSynchronized = true;
                        } else {
                            // Export failed: m_exportSemaphore may remain signaled, so retire it.
                            batchSyncFd = -1;
                            if (m_vk.waitForFences(m_vkDevice, 1, &slot->fence, VK_TRUE,
                                                   std::numeric_limits<std::uint64_t>::max())
                                == VK_SUCCESS) {
                                if (m_vk.resetFences(m_vkDevice, 1, &slot->fence) == VK_SUCCESS) {
                                    slot->inFlight = false;
                                }
                                gpuSynchronized = true;
                            }
                            m_vk.destroySemaphore(m_vkDevice, m_exportSemaphore, nullptr);
                            m_exportSemaphore = VK_NULL_HANDLE;
                            m_canExportSyncFd = false;
                        }
                    } else {
                        if (m_vk.waitForFences(m_vkDevice, 1, &slot->fence, VK_TRUE,
                                               std::numeric_limits<std::uint64_t>::max())
                            == VK_SUCCESS) {
                            if (m_vk.resetFences(m_vkDevice, 1, &slot->fence) == VK_SUCCESS) {
                                slot->inFlight = false;
                            }
                            gpuSynchronized = true;
                        }
                    }

                    if (gpuSynchronized) {
                        for (ImportedEntry* const e : m_toReleaseScratch) {
                            e->acquired = false;
                            e->unmodifiedOnNextAcquire = false;
                            if (e->texture) {
                                e->texture->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
                            }
                            if (e->yuvPlane1Tex) {
                                e->yuvPlane1Tex->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
                            }
                            if (e->yuvPlane2Tex) {
                                e->yuvPlane2Tex->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
                            }
                        }
                        m_stats.releaseBarriersSubmitted += m_toReleaseScratch.size();
                    }
                }
            }
        }
    }

    if (!gpuSynchronized && m_vk.queueWaitIdle) {
        (void)m_vk.queueWaitIdle(m_device->graphicsQueue());
    }

    for (std::size_t i = 0; i < m_releaseBatchScratch.size(); ++i) {
        if (ImportedEntry* const e = entry(m_releaseBatchScratch[i].bufferId)) {
            // Once released back to the client, the client may overwrite the buffer.
            e->unmodifiedOnNextAcquire = false;
        }
        int fdForEntry = -1;
        if (batchSyncFd >= 0) {
            if (i + 1 == m_releaseBatchScratch.size()) {
                fdForEntry = batchSyncFd;
                batchSyncFd = -1;
            } else {
                fdForEntry = ::fcntl(batchSyncFd, F_DUPFD_CLOEXEC, 0);
                if (fdForEntry < 0) {
                    (void)waitSyncFile(batchSyncFd, 1000);
                }
            }
        }
        compositor.completeDmabufRelease(m_releaseBatchScratch[i].bufferId, fdForEntry,
                                         m_releaseBatchScratch[i].releaseTimeline,
                                         m_releaseBatchScratch[i].releasePoint);
    }
    if (batchSyncFd >= 0) {
        ::close(batchSyncFd);
    }
    m_releaseBatchScratch.clear();
}

void ClientDmabufPool::collectDeferred(std::uint64_t currentFrameSerial, std::uint64_t framesInFlight)
{
    pollCmdSlots();

    std::size_t write = 0;
    for (std::size_t i = 0; i < m_retired.size(); ++i) {
        bool barrierInFlight = false;
        for (const CmdSlot& slot : m_cmdSlots) {
            if (slot.inFlight && slot.submitSerial <= m_retired[i].retireSubmitSerial) {
                barrierInFlight = true;
                break;
            }
        }
        if (!barrierInFlight && currentFrameSerial >= m_retired[i].retireFrameSerial + framesInFlight) {
            freeVulkanEntry(m_retired[i].images, m_retired[i].imageCount, m_retired[i].memories,
                            m_retired[i].memoryCount);
        } else {
            if (write != i) {
                m_retired[write] = m_retired[i];
            }
            ++write;
        }
    }
    m_retired.resize(write);
}

void ClientDmabufPool::collectCompleted(std::uint64_t completedGpuFrameSerial)
{
    pollCmdSlots();

    std::size_t write = 0;
    for (std::size_t i = 0; i < m_retired.size(); ++i) {
        bool barrierInFlight = false;
        for (const CmdSlot& slot : m_cmdSlots) {
            if (slot.inFlight && slot.submitSerial <= m_retired[i].retireSubmitSerial) {
                barrierInFlight = true;
                break;
            }
        }
        if (!barrierInFlight && m_retired[i].retireFrameSerial <= completedGpuFrameSerial) {
            freeVulkanEntry(m_retired[i].images, m_retired[i].imageCount, m_retired[i].memories,
                            m_retired[i].memoryCount);
        } else {
            if (write != i) {
                m_retired[write] = m_retired[i];
            }
            ++write;
        }
    }
    m_retired.resize(write);
}

} // namespace Phosphor
