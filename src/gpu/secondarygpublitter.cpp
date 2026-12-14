// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/SecondaryGpuBlitter.h>

#include <QLoggingCategory>
#include <QScopeGuard>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorMultiGpu, "phosphor.gpu.multigpu")

[[nodiscard]] bool isSwizzled10BitDrmFormat(std::uint32_t drmFormat) noexcept
{
    return drmFormat == DRM_FORMAT_XRGB2101010 || drmFormat == DRM_FORMAT_ARGB2101010;
}

[[nodiscard]] VkFormat drmFormatToVkFormat(std::uint32_t drmFormat) noexcept
{
    switch (drmFormat) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_ARGB2101010:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

[[nodiscard]] std::uint32_t findMemoryType(const VkPhysicalDeviceMemoryProperties& props,
                                           std::uint32_t typeBits) noexcept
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

} // namespace

SecondaryGpuBlitter::~SecondaryGpuBlitter()
{
    shutdown();
}

bool SecondaryGpuBlitter::loadDeviceProcs(GpuDevice& device, VkProcs& outVk) const noexcept
{
    auto instProc = [&](const char* name) {
        return device.getInstanceProcAddr(name);
    };
    auto devProc = [&](const char* name) {
        return device.getDeviceProcAddr(name);
    };

    outVk.getPhysFormatProps2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(instProc("vkGetPhysicalDeviceFormatProperties2"));
    outVk.getPhysImageFormatProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        instProc("vkGetPhysicalDeviceImageFormatProperties2"));
    outVk.getPhysMemProps =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
    outVk.getPhysExtSemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        instProc("vkGetPhysicalDeviceExternalSemaphoreProperties"));

    outVk.createImage = reinterpret_cast<PFN_vkCreateImage>(devProc("vkCreateImage"));
    outVk.destroyImage = reinterpret_cast<PFN_vkDestroyImage>(devProc("vkDestroyImage"));
    outVk.getImageMemReqs2 =
        reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(devProc("vkGetImageMemoryRequirements2"));
    outVk.getMemoryFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(devProc("vkGetMemoryFdPropertiesKHR"));
    outVk.allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(devProc("vkAllocateMemory"));
    outVk.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(devProc("vkFreeMemory"));
    outVk.bindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(devProc("vkBindImageMemory"));
    outVk.createCmdPool = reinterpret_cast<PFN_vkCreateCommandPool>(devProc("vkCreateCommandPool"));
    outVk.destroyCmdPool = reinterpret_cast<PFN_vkDestroyCommandPool>(devProc("vkDestroyCommandPool"));
    outVk.allocCmdBufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(devProc("vkAllocateCommandBuffers"));
    outVk.freeCmdBufs = reinterpret_cast<PFN_vkFreeCommandBuffers>(devProc("vkFreeCommandBuffers"));
    outVk.beginCmdBuf = reinterpret_cast<PFN_vkBeginCommandBuffer>(devProc("vkBeginCommandBuffer"));
    outVk.endCmdBuf = reinterpret_cast<PFN_vkEndCommandBuffer>(devProc("vkEndCommandBuffer"));
    outVk.resetCmdBuf = reinterpret_cast<PFN_vkResetCommandBuffer>(devProc("vkResetCommandBuffer"));
    outVk.cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(devProc("vkCmdPipelineBarrier"));
    outVk.cmdCopyImage = reinterpret_cast<PFN_vkCmdCopyImage>(devProc("vkCmdCopyImage"));
    outVk.cmdBlitImage = reinterpret_cast<PFN_vkCmdBlitImage>(devProc("vkCmdBlitImage"));
    outVk.createFence = reinterpret_cast<PFN_vkCreateFence>(devProc("vkCreateFence"));
    outVk.destroyFence = reinterpret_cast<PFN_vkDestroyFence>(devProc("vkDestroyFence"));
    outVk.getFenceStatus = reinterpret_cast<PFN_vkGetFenceStatus>(devProc("vkGetFenceStatus"));
    outVk.waitForFences = reinterpret_cast<PFN_vkWaitForFences>(devProc("vkWaitForFences"));
    outVk.resetFences = reinterpret_cast<PFN_vkResetFences>(devProc("vkResetFences"));
    outVk.createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(devProc("vkCreateSemaphore"));
    outVk.destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(devProc("vkDestroySemaphore"));
    outVk.importSemaphoreFd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(devProc("vkImportSemaphoreFdKHR"));
    outVk.getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(devProc("vkGetSemaphoreFdKHR"));
    outVk.queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(devProc("vkQueueSubmit"));
    outVk.queueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(devProc("vkQueueWaitIdle"));

    return outVk.getPhysFormatProps2 && outVk.getPhysImageFormatProps2 && outVk.getPhysMemProps && outVk.createImage
        && outVk.destroyImage && outVk.getImageMemReqs2 && outVk.getMemoryFdProps && outVk.allocateMemory
        && outVk.freeMemory && outVk.bindImageMemory && outVk.createCmdPool && outVk.destroyCmdPool
        && outVk.allocCmdBufs && outVk.freeCmdBufs && outVk.beginCmdBuf && outVk.endCmdBuf && outVk.resetCmdBuf
        && outVk.cmdPipelineBarrier && outVk.cmdCopyImage && outVk.cmdBlitImage && outVk.createFence
        && outVk.destroyFence && outVk.getFenceStatus && outVk.waitForFences && outVk.resetFences
        && outVk.createSemaphore && outVk.destroySemaphore && outVk.queueSubmit && outVk.queueWaitIdle;
}

bool SecondaryGpuBlitter::initDeviceContext(DeviceContext& ctx)
{
    if (!ctx.device || !ctx.device->canImportDmabuf() || !ctx.device->canExportDmabuf() || !ctx.device->rhi()) {
        return false;
    }
    if (!loadDeviceProcs(*ctx.device, ctx.vk)) {
        return false;
    }

    ctx.vkDevice = ctx.device->vkDevice();

    VkCommandPoolCreateInfo poolCi{};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCi.queueFamilyIndex = ctx.device->graphicsQueueFamily();
    if (ctx.vk.createCmdPool(ctx.vkDevice, &poolCi, nullptr, &ctx.cmdPool) != VK_SUCCESS) {
        ctx.cmdPool = VK_NULL_HANDLE;
        return false;
    }

    if (ctx.device->capabilities().hasExternalSemaphoreFd && ctx.vk.getPhysExtSemProps) {
        VkPhysicalDeviceExternalSemaphoreInfo extSemInfo{};
        extSemInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        extSemInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalSemaphoreProperties extSemProps{};
        extSemProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        ctx.vk.getPhysExtSemProps(ctx.device->physicalDevice(), &extSemInfo, &extSemProps);
        ctx.canImportSyncFd = ctx.vk.importSemaphoreFd != nullptr
            && (extSemProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0;
        ctx.canExportSyncFd = ctx.vk.getSemaphoreFd != nullptr
            && (extSemProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
    }

    return true;
}

void SecondaryGpuBlitter::destroyImportedBuffer(DeviceContext& devCtx, ImportedPrimaryBuffer& buf) noexcept
{
    if (devCtx.vkDevice != VK_NULL_HANDLE) {
        if (buf.vkImage != VK_NULL_HANDLE && devCtx.vk.destroyImage) {
            devCtx.vk.destroyImage(devCtx.vkDevice, buf.vkImage, nullptr);
        }
        if (buf.vkMemory != VK_NULL_HANDLE && devCtx.vk.freeMemory) {
            devCtx.vk.freeMemory(devCtx.vkDevice, buf.vkMemory, nullptr);
        }
    }
    buf = ImportedPrimaryBuffer{};
}

void SecondaryGpuBlitter::destroyDeviceContext(DeviceContext& ctx)
{
    if (ctx.device && ctx.device->rhi()) {
        ctx.device->rhi()->finish();
    }
    if (ctx.vkDevice != VK_NULL_HANDLE && ctx.device && ctx.device->graphicsQueue() != VK_NULL_HANDLE
        && ctx.vk.queueWaitIdle) {
        (void)ctx.vk.queueWaitIdle(ctx.device->graphicsQueue());
    }
    if (ctx.cmdPool != VK_NULL_HANDLE && ctx.vkDevice != VK_NULL_HANDLE && ctx.vk.destroyCmdPool) {
        ctx.vk.destroyCmdPool(ctx.vkDevice, ctx.cmdPool, nullptr);
        ctx.cmdPool = VK_NULL_HANDLE;
    }
    ctx.vkDevice = VK_NULL_HANDLE;
    ctx.canImportSyncFd = false;
    ctx.canExportSyncFd = false;
    ctx.device = nullptr;
    ctx.ownedDevice.reset();
}

bool SecondaryGpuBlitter::registerExternalDevice(dev_t drmDevId, GpuDevice* device)
{
    if (drmDevId == 0 || !device || !device->canImportDmabuf() || !device->canExportDmabuf() || !device->rhi()) {
        return false;
    }
    unregisterExternalDevice(drmDevId);

    auto ctx = std::make_unique<DeviceContext>();
    ctx->drmDevId = drmDevId;
    ctx->device = device;
    ctx->external = true;
    if (!initDeviceContext(*ctx)) {
        destroyDeviceContext(*ctx);
        return false;
    }
    m_devices.emplace(drmDevId, std::move(ctx));
    return true;
}

void SecondaryGpuBlitter::unregisterExternalDevice(dev_t drmDevId, DmabufSwapchain::RetireFn onRetire,
                                                   void* retireUserData)
{
    std::vector<OutputId> toRemove;
    for (const auto& [outId, outCtx] : m_outputs) {
        if (outCtx && outCtx->drmDevId == drmDevId) {
            toRemove.push_back(outId);
        }
    }
    for (const OutputId outId : toRemove) {
        onOutputRemoved(outId, onRetire, retireUserData);
    }
    if (auto it = m_devices.find(drmDevId); it != m_devices.end()) {
        if (it->second) {
            destroyDeviceContext(*it->second);
        }
        m_devices.erase(it);
    }
}

SecondaryGpuBlitter::DeviceContext* SecondaryGpuBlitter::ensureDeviceContext(dev_t drmDevId, bool enableValidation,
                                                                             bool preferSoftware)
{
    if (drmDevId == 0) {
        return nullptr;
    }
    if (auto it = m_devices.find(drmDevId);
        it != m_devices.end() && it->second && it->second->device && it->second->vkDevice != VK_NULL_HANDLE) {
        return it->second.get();
    }

    auto ctx = std::make_unique<DeviceContext>();
    ctx->drmDevId = drmDevId;
    ctx->ownedDevice = std::make_unique<GpuDevice>();
    if (!ctx->ownedDevice->initVulkan(enableValidation, preferSoftware, drmDevId)) {
        qCWarning(lcPhosphorMultiGpu) << "Failed to initialize secondary Vulkan GpuDevice:"
                                      << ctx->ownedDevice->lastError();
        return nullptr;
    }
    ctx->device = ctx->ownedDevice.get();
    ctx->external = false;
    if (!initDeviceContext(*ctx)) {
        qCWarning(lcPhosphorMultiGpu) << "Secondary GPU lacks required dma-buf export/import Vulkan capabilities";
        destroyDeviceContext(*ctx);
        return nullptr;
    }
    DeviceContext* const raw = ctx.get();
    m_devices[drmDevId] = std::move(ctx);
    return raw;
}

bool SecondaryGpuBlitter::initOutputBlitSlots(OutputContext& outCtx)
{
    if (outCtx.blitSlotsInitialized) {
        return true;
    }
    DeviceContext* const devCtx = outCtx.devCtx;
    if (!devCtx || devCtx->vkDevice == VK_NULL_HANDLE || devCtx->cmdPool == VK_NULL_HANDLE) {
        return false;
    }

    std::array<VkCommandBuffer, DmabufSwapchain::BufferCount> cmdBufs{};
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = devCtx->cmdPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = static_cast<std::uint32_t>(DmabufSwapchain::BufferCount);
    if (devCtx->vk.allocCmdBufs(devCtx->vkDevice, &allocInfo, cmdBufs.data()) != VK_SUCCESS) {
        return false;
    }
    for (std::size_t i = 0; i < DmabufSwapchain::BufferCount; ++i) {
        outCtx.blitSlots[i].cmdBuf = cmdBufs[i];
    }

    VkFenceCreateInfo fenceCi{};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkSemaphoreCreateInfo waitSemCi{};
    waitSemCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkExportSemaphoreCreateInfo exportSemExt{};
    exportSemExt.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    exportSemExt.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkSemaphoreCreateInfo exportSemCi{};
    exportSemCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    exportSemCi.pNext = &exportSemExt;

    for (std::size_t i = 0; i < DmabufSwapchain::BufferCount; ++i) {
        BlitSlot& slot = outCtx.blitSlots[i];
        if (devCtx->vk.createFence(devCtx->vkDevice, &fenceCi, nullptr, &slot.fence) != VK_SUCCESS) {
            destroyOutputBlitSlots(outCtx);
            return false;
        }
        if (devCtx->canImportSyncFd) {
            if (devCtx->vk.createSemaphore(devCtx->vkDevice, &waitSemCi, nullptr, &slot.waitSemaphore) != VK_SUCCESS) {
                slot.waitSemaphore = VK_NULL_HANDLE;
            }
        }
        if (devCtx->canExportSyncFd) {
            if (devCtx->vk.createSemaphore(devCtx->vkDevice, &exportSemCi, nullptr, &slot.exportSemaphore)
                != VK_SUCCESS) {
                slot.exportSemaphore = VK_NULL_HANDLE;
            }
        }
    }

    outCtx.blitSlotsInitialized = true;
    return true;
}

void SecondaryGpuBlitter::waitAndClearBlitSlot(DeviceContext& devCtx, BlitSlot& slot) noexcept
{
    if (!slot.fenceSubmitted || slot.fence == VK_NULL_HANDLE || devCtx.vkDevice == VK_NULL_HANDLE) {
        slot.fenceSubmitted = false;
        slot.readingPrimaryBufferKey = 0;
        return;
    }
    if (devCtx.vk.waitForFences) {
        (void)devCtx.vk.waitForFences(devCtx.vkDevice, 1, &slot.fence, VK_TRUE,
                                      std::numeric_limits<std::uint64_t>::max());
    }
    if (devCtx.vk.resetFences) {
        (void)devCtx.vk.resetFences(devCtx.vkDevice, 1, &slot.fence);
    }
    slot.fenceSubmitted = false;
    slot.readingPrimaryBufferKey = 0;
}

void SecondaryGpuBlitter::waitAllOutputBlits(OutputContext& outCtx) noexcept
{
    if (!outCtx.devCtx) {
        return;
    }
    for (BlitSlot& slot : outCtx.blitSlots) {
        waitAndClearBlitSlot(*outCtx.devCtx, slot);
    }
}

void SecondaryGpuBlitter::destroyOutputBlitSlots(OutputContext& outCtx)
{
    DeviceContext* const devCtx = outCtx.devCtx;
    if (!devCtx || devCtx->vkDevice == VK_NULL_HANDLE) {
        outCtx.blitSlots = {};
        outCtx.blitSlotsInitialized = false;
        return;
    }
    waitAllOutputBlits(outCtx);

    std::array<VkCommandBuffer, DmabufSwapchain::BufferCount> toFree{};
    std::uint32_t freeCount = 0;
    for (BlitSlot& slot : outCtx.blitSlots) {
        if (slot.cmdBuf != VK_NULL_HANDLE) {
            toFree[freeCount++] = slot.cmdBuf;
            slot.cmdBuf = VK_NULL_HANDLE;
        }
        if (slot.waitSemaphore != VK_NULL_HANDLE && devCtx->vk.destroySemaphore) {
            devCtx->vk.destroySemaphore(devCtx->vkDevice, slot.waitSemaphore, nullptr);
            slot.waitSemaphore = VK_NULL_HANDLE;
        }
        if (slot.exportSemaphore != VK_NULL_HANDLE && devCtx->vk.destroySemaphore) {
            devCtx->vk.destroySemaphore(devCtx->vkDevice, slot.exportSemaphore, nullptr);
            slot.exportSemaphore = VK_NULL_HANDLE;
        }
        if (slot.fence != VK_NULL_HANDLE && devCtx->vk.destroyFence) {
            devCtx->vk.destroyFence(devCtx->vkDevice, slot.fence, nullptr);
            slot.fence = VK_NULL_HANDLE;
        }
        slot.fenceSubmitted = false;
        slot.readingPrimaryBufferKey = 0;
    }
    if (freeCount > 0 && devCtx->cmdPool != VK_NULL_HANDLE && devCtx->vk.freeCmdBufs) {
        devCtx->vk.freeCmdBufs(devCtx->vkDevice, devCtx->cmdPool, freeCount, toFree.data());
    }
    outCtx.blitSlotsInitialized = false;
}

bool SecondaryGpuBlitter::ensureOutput(OutputId outputId, dev_t secondaryDrmDev, const QSize& size,
                                       const std::vector<DrmFormatModifier>& preferredFormats,
                                       DmabufSwapchain::RetireFn onRetire, void* retireUserData, bool prefer10Bit,
                                       bool enableValidation, bool preferSoftware)
{
    if (!outputId.isValid() || secondaryDrmDev == 0 || size.isEmpty()) {
        return false;
    }

    DeviceContext* const devCtx = ensureDeviceContext(secondaryDrmDev, enableValidation, preferSoftware);
    if (!devCtx || !devCtx->device) {
        return false;
    }

    auto it = m_outputs.find(outputId);
    if (it != m_outputs.end() && it->second && it->second->drmDevId != secondaryDrmDev) {
        onOutputRemoved(outputId, onRetire, retireUserData);
        it = m_outputs.end();
    }

    OutputContext* outCtx = nullptr;
    if (it == m_outputs.end() || !it->second) {
        auto fresh = std::make_unique<OutputContext>();
        fresh->drmDevId = secondaryDrmDev;
        fresh->devCtx = devCtx;
        outCtx = fresh.get();
        m_outputs[outputId] = std::move(fresh);
    } else {
        outCtx = it->second.get();
    }

    const bool needsResize = !outCtx->swapchain.isValid() || outCtx->swapchain.pixelSize() != size
        || outCtx->swapchain.prefer10Bit() != prefer10Bit || !outCtx->swapchain.forBlitDestination();
    if (needsResize) {
        waitAllOutputBlits(*outCtx);
        if (!outCtx->swapchain.ensureSize(*devCtx->device, size, preferredFormats, onRetire, retireUserData,
                                          prefer10Bit, /*forBlitDestination=*/true)) {
            onOutputRemoved(outputId, onRetire, retireUserData);
            return false;
        }
    }

    if (!initOutputBlitSlots(*outCtx)) {
        onOutputRemoved(outputId, onRetire, retireUserData);
        return false;
    }
    return true;
}

std::vector<DrmFormatModifier> SecondaryGpuBlitter::preferredPrimaryLinearFormats(OutputId outputId) const
{
    std::vector<DrmFormatModifier> formats;
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second || !it->second->swapchain.isValid()) {
        return formats;
    }

    const DmabufSwapchain& sc = it->second->swapchain;
    const auto appendUnique = [&formats](std::uint32_t drmFmt) {
        for (const DrmFormatModifier& existing : formats) {
            if (existing.drmFormat == drmFmt && existing.modifier == DRM_FORMAT_MOD_LINEAR) {
                return;
            }
        }
        formats.push_back(DrmFormatModifier{drmFmt, DRM_FORMAT_MOD_LINEAR});
    };

    // Always prefer the secondary scanout format first so vkCmdCopyImage runs without swizzle.
    const std::uint32_t secFmt = sc.drmFormat();
    if (secFmt != 0) {
        appendUnique(secFmt);
    }
    if (isSwizzled10BitDrmFormat(secFmt)) {
        // DmabufSwapchain backs XRGB2101010/ARGB2101010 with shader-swizzled A2B10G10R10_UNORM_PACK32,
        // so primary linear staging must use the same swizzled 10-bit polarity.
        appendUnique(DRM_FORMAT_XRGB2101010);
        appendUnique(DRM_FORMAT_ARGB2101010);
    } else if (sc.supportsBlitDst()) {
        if (sc.prefer10Bit()) {
            appendUnique(DRM_FORMAT_XBGR2101010);
            appendUnique(DRM_FORMAT_ABGR2101010);
        }
        appendUnique(DRM_FORMAT_XRGB8888);
        appendUnique(DRM_FORMAT_ARGB8888);
        appendUnique(DRM_FORMAT_XBGR8888);
        appendUnique(DRM_FORMAT_ABGR8888);
    }
    return formats;
}

bool SecondaryGpuBlitter::hasOutput(OutputId outputId) const noexcept
{
    const auto it = m_outputs.find(outputId);
    return it != m_outputs.end() && it->second && it->second->swapchain.isValid() && it->second->blitSlotsInitialized;
}

bool SecondaryGpuBlitter::hasFreeScanoutSlot(OutputId outputId, DmabufSwapchain::BusyFn isSecondaryBusy,
                                             void* busyUserData) const noexcept
{
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second) {
        return false;
    }
    return it->second->swapchain.hasFreeSlot(isSecondaryBusy, busyUserData);
}

bool SecondaryGpuBlitter::isPrimarySlotBusy(OutputId outputId, std::uint64_t primaryBufferKey) noexcept
{
    if (primaryBufferKey == 0) {
        return false;
    }
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second || !it->second->devCtx) {
        return false;
    }
    OutputContext& outCtx = *it->second;
    DeviceContext& devCtx = *outCtx.devCtx;
    for (BlitSlot& slot : outCtx.blitSlots) {
        if (!slot.fenceSubmitted || slot.readingPrimaryBufferKey != primaryBufferKey) {
            continue;
        }
        const VkResult status = devCtx.vk.getFenceStatus(devCtx.vkDevice, slot.fence);
        if (status == VK_SUCCESS) {
            (void)devCtx.vk.resetFences(devCtx.vkDevice, 1, &slot.fence);
            slot.fenceSubmitted = false;
            slot.readingPrimaryBufferKey = 0;
        } else if (status == VK_NOT_READY) {
            return true;
        } else {
            // Unblock the slot on device loss or error instead of spinning forever.
            slot.fenceSubmitted = false;
            slot.readingPrimaryBufferKey = 0;
        }
    }
    return false;
}

void SecondaryGpuBlitter::waitPrimarySlot(OutputId outputId, std::uint64_t primaryBufferKey) noexcept
{
    if (primaryBufferKey == 0) {
        return;
    }
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second || !it->second->devCtx) {
        return;
    }
    OutputContext& outCtx = *it->second;
    DeviceContext& devCtx = *outCtx.devCtx;
    for (BlitSlot& slot : outCtx.blitSlots) {
        if (slot.fenceSubmitted && slot.readingPrimaryBufferKey == primaryBufferKey) {
            waitAndClearBlitSlot(devCtx, slot);
        }
    }
}

void SecondaryGpuBlitter::retirePrimaryBuffer(OutputId outputId, std::uint64_t primaryBufferKey)
{
    if (primaryBufferKey == 0) {
        return;
    }
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second || !it->second->devCtx) {
        return;
    }
    waitPrimarySlot(outputId, primaryBufferKey);
    OutputContext& outCtx = *it->second;
    DeviceContext& devCtx = *outCtx.devCtx;
    if (auto bit = outCtx.importedBuffers.find(primaryBufferKey); bit != outCtx.importedBuffers.end()) {
        destroyImportedBuffer(devCtx, bit->second);
        outCtx.importedBuffers.erase(bit);
    }
}

SecondaryGpuBlitter::ImportedPrimaryBuffer*
SecondaryGpuBlitter::ensureImportedPrimary(OutputContext& outCtx, const DmabufExportInfo& primaryExport)
{
    if (!outCtx.devCtx || primaryExport.bufferKey == 0 || primaryExport.width <= 0 || primaryExport.height <= 0
        || primaryExport.planeCount != 1 || primaryExport.planes[0].fd < 0 || primaryExport.planes[0].stride == 0) {
        return nullptr;
    }
    DeviceContext& devCtx = *outCtx.devCtx;

    const std::uint64_t effectiveModifier =
        (primaryExport.modifier == kDrmFormatModInvalid) ? DRM_FORMAT_MOD_LINEAR : primaryExport.modifier;
    if (auto it = outCtx.importedBuffers.find(primaryExport.bufferKey); it != outCtx.importedBuffers.end()) {
        const ImportedPrimaryBuffer& cached = it->second;
        if (cached.vkImage != VK_NULL_HANDLE && cached.width == primaryExport.width
            && cached.height == primaryExport.height && cached.drmFormat == primaryExport.drmFormat
            && cached.modifier == effectiveModifier) {
            return &it->second;
        }
        destroyImportedBuffer(devCtx, it->second);
        outCtx.importedBuffers.erase(it);
    }

    const VkFormat vkFmt = drmFormatToVkFormat(primaryExport.drmFormat);
    if (vkFmt == VK_FORMAT_UNDEFINED) {
        return nullptr;
    }

    // Verify modifier and dma-buf import capability for transfer source.
    VkDrmFormatModifierPropertiesListEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    VkFormatProperties2 fmtProps2{};
    fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    fmtProps2.pNext = &modList;
    devCtx.vk.getPhysFormatProps2(devCtx.device->physicalDevice(), vkFmt, &fmtProps2);
    if (modList.drmFormatModifierCount == 0) {
        return nullptr;
    }
    std::vector<VkDrmFormatModifierPropertiesEXT> rawMods(modList.drmFormatModifierCount);
    modList.pDrmFormatModifierProperties = rawMods.data();
    devCtx.vk.getPhysFormatProps2(devCtx.device->physicalDevice(), vkFmt, &fmtProps2);

    const VkDrmFormatModifierPropertiesEXT* matchedMod = nullptr;
    for (const auto& mp : rawMods) {
        if (mp.drmFormatModifier == effectiveModifier) {
            matchedMod = &mp;
            break;
        }
    }
    if (!matchedMod || matchedMod->drmFormatModifierPlaneCount != 1
        || (matchedMod->drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) == 0) {
        return nullptr;
    }
    const bool supportsBlitSrc = (matchedMod->drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;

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
    qImgInfo.format = vkFmt;
    qImgInfo.type = VK_IMAGE_TYPE_2D;
    qImgInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    qImgInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    VkExternalImageFormatProperties qExtProps{};
    qExtProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 qImgProps{};
    qImgProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    qImgProps.pNext = &qExtProps;

    if (devCtx.vk.getPhysImageFormatProps2(devCtx.device->physicalDevice(), &qImgInfo, &qImgProps) != VK_SUCCESS
        || (qExtProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0
        || static_cast<std::uint32_t>(primaryExport.width) > qImgProps.imageFormatProperties.maxExtent.width
        || static_cast<std::uint32_t>(primaryExport.height) > qImgProps.imageFormatProperties.maxExtent.height) {
        return nullptr;
    }

    VkSubresourceLayout planeLayout{};
    planeLayout.offset = primaryExport.planes[0].offset;
    planeLayout.rowPitch = primaryExport.planes[0].stride;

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
    imgCi.format = vkFmt;
    imgCi.extent = {static_cast<std::uint32_t>(primaryExport.width), static_cast<std::uint32_t>(primaryExport.height),
                    1};
    imgCi.mipLevels = 1;
    imgCi.arrayLayers = 1;
    imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgCi.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    ImportedPrimaryBuffer buf{};
    if (devCtx.vk.createImage(devCtx.vkDevice, &imgCi, nullptr, &buf.vkImage) != VK_SUCCESS
        || buf.vkImage == VK_NULL_HANDLE) {
        return nullptr;
    }

    VkImageMemoryRequirementsInfo2 memReqInfo{};
    memReqInfo.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
    memReqInfo.image = buf.vkImage;
    VkMemoryDedicatedRequirements dedReqs{};
    dedReqs.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 memReqs2{};
    memReqs2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    memReqs2.pNext = &dedReqs;
    devCtx.vk.getImageMemReqs2(devCtx.vkDevice, &memReqInfo, &memReqs2);

    VkMemoryFdPropertiesKHR fdProps{};
    fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if (devCtx.vk.getMemoryFdProps(devCtx.vkDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                   primaryExport.planes[0].fd, &fdProps)
        != VK_SUCCESS) {
        destroyImportedBuffer(devCtx, buf);
        return nullptr;
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    devCtx.vk.getPhysMemProps(devCtx.device->physicalDevice(), &memProps);
    const std::uint32_t typeBits = memReqs2.memoryRequirements.memoryTypeBits & fdProps.memoryTypeBits;
    const std::uint32_t memTypeIdx = findMemoryType(memProps, typeBits);
    if (memTypeIdx == UINT32_MAX) {
        destroyImportedBuffer(devCtx, buf);
        return nullptr;
    }

    const int dupFd = ::fcntl(primaryExport.planes[0].fd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
        destroyImportedBuffer(devCtx, buf);
        return nullptr;
    }

    VkMemoryDedicatedAllocateInfo dedAlloc{};
    dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedAlloc.image = buf.vkImage;

    VkImportMemoryFdInfoKHR importInfo{};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    importInfo.pNext = &dedAlloc;
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    importInfo.fd = dupFd;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &importInfo;
    allocInfo.allocationSize = memReqs2.memoryRequirements.size;
    allocInfo.memoryTypeIndex = memTypeIdx;

    if (devCtx.vk.allocateMemory(devCtx.vkDevice, &allocInfo, nullptr, &buf.vkMemory) != VK_SUCCESS
        || buf.vkMemory == VK_NULL_HANDLE) {
        ::close(dupFd); // Vulkan takes ownership of dupFd only on VK_SUCCESS.
        destroyImportedBuffer(devCtx, buf);
        return nullptr;
    }

    if (devCtx.vk.bindImageMemory(devCtx.vkDevice, buf.vkImage, buf.vkMemory, 0) != VK_SUCCESS) {
        destroyImportedBuffer(devCtx, buf);
        return nullptr;
    }

    buf.vkFormat = vkFmt;
    buf.drmFormat = primaryExport.drmFormat;
    buf.modifier = effectiveModifier;
    buf.width = primaryExport.width;
    buf.height = primaryExport.height;
    buf.supportsBlitSrc = supportsBlitSrc;

    auto [inserted, _] = outCtx.importedBuffers.emplace(primaryExport.bufferKey, buf);
    return &inserted->second;
}

bool SecondaryGpuBlitter::blitAndExport(OutputId outputId, const DmabufExportInfo& primaryExport, int primarySyncFd,
                                        DmabufSwapchain::BusyFn isSecondaryBusy, void* busyUserData,
                                        WaitReleaseFn waitSecondaryRelease, void* waitUserData,
                                        DmabufExportInfo& outSecondaryExport, int& outSecondarySyncFd)
{
    outSecondaryExport = DmabufExportInfo{};
    outSecondarySyncFd = -1;

    auto closePrimaryFdGuard = qScopeGuard([&primarySyncFd]() {
        if (primarySyncFd >= 0) {
            ::close(primarySyncFd);
            primarySyncFd = -1;
        }
    });

    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second || !it->second->devCtx || !it->second->blitSlotsInitialized) {
        return false;
    }

    OutputContext& outCtx = *it->second;
    DeviceContext& devCtx = *outCtx.devCtx;
    if (!devCtx.device || devCtx.vkDevice == VK_NULL_HANDLE || !outCtx.swapchain.isValid()) {
        return false;
    }
    if (primaryExport.width != outCtx.swapchain.pixelSize().width()
        || primaryExport.height != outCtx.swapchain.pixelSize().height()) {
        return false;
    }

    DmabufSwapchain::Slot* const dstSlot = outCtx.swapchain.acquireNext(isSecondaryBusy, busyUserData);
    if (!dstSlot || dstSlot->index >= DmabufSwapchain::BufferCount) {
        return false;
    }
    if (waitSecondaryRelease) {
        waitSecondaryRelease(waitUserData, dstSlot->bufferKey);
    }

    BlitSlot& blitSlot = outCtx.blitSlots[dstSlot->index];
    waitAndClearBlitSlot(devCtx, blitSlot);

    ImportedPrimaryBuffer* const imported = ensureImportedPrimary(outCtx, primaryExport);
    if (!imported || imported->vkImage == VK_NULL_HANDLE) {
        return false;
    }

    const bool srcSwizzled10 = isSwizzled10BitDrmFormat(imported->drmFormat);
    const bool dstSwizzled10 = isSwizzled10BitDrmFormat(outCtx.swapchain.drmFormat());
    if (srcSwizzled10 != dstSwizzled10) {
        return false;
    }

    const VkFormat dstVkFormat = outCtx.swapchain.vkFormat();
    const bool useDirectCopy = (imported->vkFormat == dstVkFormat);
    if (!useDirectCopy && (!imported->supportsBlitSrc || !outCtx.swapchain.supportsBlitDst())) {
        return false;
    }

    if (!outCtx.swapchain.prepareSlotForRender(*devCtx.device, *dstSlot)) {
        return false;
    }

    if (devCtx.vk.resetCmdBuf(blitSlot.cmdBuf, 0) != VK_SUCCESS) {
        return false;
    }
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (devCtx.vk.beginCmdBuf(blitSlot.cmdBuf, &beginInfo) != VK_SUCCESS) {
        return false;
    }

    const std::uint32_t gfxFamily = devCtx.device->graphicsQueueFamily();
    const std::uint32_t foreignFamily =
        devCtx.device->capabilities().hasQueueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    const bool dstHasForeign = devCtx.device->capabilities().hasQueueFamilyForeign;

    // Acquire the primary linear dma-buf image and transition the secondary scanout image to TRANSFER_DST.
    std::array<VkImageMemoryBarrier, 2> preBarriers{};
    preBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBarriers[0].srcAccessMask = 0;
    preBarriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    preBarriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    preBarriers[0].srcQueueFamilyIndex = foreignFamily;
    preBarriers[0].dstQueueFamilyIndex = gfxFamily;
    preBarriers[0].image = imported->vkImage;
    preBarriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    preBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBarriers[1].srcAccessMask = 0;
    preBarriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    preBarriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    preBarriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    preBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarriers[1].image = dstSlot->vkImage;
    preBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    devCtx.vk.cmdPipelineBarrier(blitSlot.cmdBuf,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, preBarriers.data());

    const std::uint32_t w = static_cast<std::uint32_t>(primaryExport.width);
    const std::uint32_t h = static_cast<std::uint32_t>(primaryExport.height);
    if (useDirectCopy) {
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {w, h, 1};
        devCtx.vk.cmdCopyImage(blitSlot.cmdBuf, imported->vkImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               dstSlot->vkImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        VkImageBlit region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.srcOffsets[0] = {0, 0, 0};
        region.srcOffsets[1] = {primaryExport.width, primaryExport.height, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstOffsets[0] = {0, 0, 0};
        region.dstOffsets[1] = {primaryExport.width, primaryExport.height, 1};
        devCtx.vk.cmdBlitImage(blitSlot.cmdBuf, imported->vkImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               dstSlot->vkImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    }

    // Release both images back to foreign ownership in VK_IMAGE_LAYOUT_GENERAL.
    std::array<VkImageMemoryBarrier, 2> postBarriers{};
    postBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBarriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    postBarriers[0].dstAccessMask = 0;
    postBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    postBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postBarriers[0].srcQueueFamilyIndex = gfxFamily;
    postBarriers[0].dstQueueFamilyIndex = foreignFamily;
    postBarriers[0].image = imported->vkImage;
    postBarriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    postBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBarriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    postBarriers[1].dstAccessMask = 0;
    postBarriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    postBarriers[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postBarriers[1].srcQueueFamilyIndex = dstHasForeign ? gfxFamily : VK_QUEUE_FAMILY_IGNORED;
    postBarriers[1].dstQueueFamilyIndex = dstHasForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
    postBarriers[1].image = dstSlot->vkImage;
    postBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    devCtx.vk.cmdPipelineBarrier(blitSlot.cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, postBarriers.data());

    if (devCtx.vk.endCmdBuf(blitSlot.cmdBuf) != VK_SUCCESS) {
        return false;
    }

    // Synchronize on primary GPU render completion via temporary SYNC_FD semaphore import
    // (or CPU sync_file wait fallback if SYNC_FD import is unavailable).
    bool waitOnSemaphore = false;
    if (primarySyncFd >= 0) {
        if (devCtx.canImportSyncFd && blitSlot.waitSemaphore != VK_NULL_HANDLE) {
            VkImportSemaphoreFdInfoKHR importSemInfo{};
            importSemInfo.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
            importSemInfo.semaphore = blitSlot.waitSemaphore;
            importSemInfo.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
            importSemInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            importSemInfo.fd = primarySyncFd;
            if (devCtx.vk.importSemaphoreFd(devCtx.vkDevice, &importSemInfo) == VK_SUCCESS) {
                primarySyncFd = -1; // Vulkan took ownership on VK_SUCCESS.
                waitOnSemaphore = true;
            }
        }
        if (!waitOnSemaphore && primarySyncFd >= 0) {
            (void)waitSyncFile(primarySyncFd, 1000);
            ::close(primarySyncFd);
            primarySyncFd = -1;
        }
    }

    const bool exportSyncFile = (blitSlot.exportSemaphore != VK_NULL_HANDLE && devCtx.vk.getSemaphoreFd != nullptr);
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &blitSlot.cmdBuf;
    if (waitOnSemaphore) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &blitSlot.waitSemaphore;
        submit.pWaitDstStageMask = &waitStage;
    }
    if (exportSyncFile) {
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &blitSlot.exportSemaphore;
    }

    if (devCtx.vk.queueSubmit(devCtx.device->graphicsQueue(), 1, &submit, blitSlot.fence) != VK_SUCCESS) {
        if (waitOnSemaphore && blitSlot.waitSemaphore != VK_NULL_HANDLE) {
            devCtx.vk.destroySemaphore(devCtx.vkDevice, blitSlot.waitSemaphore, nullptr);
            blitSlot.waitSemaphore = VK_NULL_HANDLE;
            VkSemaphoreCreateInfo waitSemCi{};
            waitSemCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            (void)devCtx.vk.createSemaphore(devCtx.vkDevice, &waitSemCi, nullptr, &blitSlot.waitSemaphore);
        }
        return false;
    }

    blitSlot.fenceSubmitted = true;
    blitSlot.readingPrimaryBufferKey = primaryExport.bufferKey;
    outCtx.swapchain.markSlotExportedToForeign(dstSlot->index);
    outCtx.swapchain.markPresented(dstSlot->index);

    if (exportSyncFile) {
        VkSemaphoreGetFdInfoKHR semFdInfo{};
        semFdInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        semFdInfo.semaphore = blitSlot.exportSemaphore;
        semFdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int syncFd = -1;
        if (devCtx.vk.getSemaphoreFd(devCtx.vkDevice, &semFdInfo, &syncFd) == VK_SUCCESS) {
            // SYNC_FD export returns -1 with VK_SUCCESS when the semaphore is already signaled.
            outSecondarySyncFd = syncFd;
        } else {
            // SYNC_FD transference only resets the binary semaphore on success.
            // Wait on the blit fence and drop exportSemaphore so subsequent frames stay on fence-wait.
            waitAndClearBlitSlot(devCtx, blitSlot);
            devCtx.vk.destroySemaphore(devCtx.vkDevice, blitSlot.exportSemaphore, nullptr);
            blitSlot.exportSemaphore = VK_NULL_HANDLE;
        }
    } else {
        waitAndClearBlitSlot(devCtx, blitSlot);
    }

    ++m_totalBlitsSubmitted;
    if (useDirectCopy) {
        ++m_totalCopyBlits;
    } else {
        ++m_totalConvertBlits;
    }

    outSecondaryExport = dstSlot->exportInfo;
    return true;
}

std::uint64_t SecondaryGpuBlitter::lastPresentedBufferKey(OutputId outputId) const noexcept
{
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second) {
        return 0;
    }
    const DmabufSwapchain::Slot* const last = it->second->swapchain.lastPresented();
    return last ? last->bufferKey : 0;
}

bool SecondaryGpuBlitter::readbackLastPresented(OutputId outputId, QImage& outImage)
{
    const auto it = m_outputs.find(outputId);
    if (it == m_outputs.end() || !it->second || !it->second->devCtx || !it->second->devCtx->device) {
        return false;
    }
    waitAllOutputBlits(*it->second);
    return it->second->swapchain.readbackLastPresented(*it->second->devCtx->device, outImage);
}

void SecondaryGpuBlitter::onOutputRemoved(OutputId outputId, DmabufSwapchain::RetireFn onRetire, void* retireUserData)
{
    auto it = m_outputs.find(outputId);
    if (it == m_outputs.end()) {
        return;
    }
    if (it->second) {
        destroyOutputBlitSlots(*it->second);
        if (it->second->devCtx) {
            for (auto& [key, buf] : it->second->importedBuffers) {
                destroyImportedBuffer(*it->second->devCtx, buf);
            }
        }
        it->second->importedBuffers.clear();
        it->second->swapchain.reset(onRetire, retireUserData);
    }
    m_outputs.erase(it);
}

void SecondaryGpuBlitter::resetOutputs(DmabufSwapchain::RetireFn onRetire, void* retireUserData)
{
    std::vector<OutputId> ids;
    ids.reserve(m_outputs.size());
    for (const auto& [outId, _] : m_outputs) {
        ids.push_back(outId);
    }
    for (const OutputId outId : ids) {
        onOutputRemoved(outId, onRetire, retireUserData);
    }
    for (auto& [devId, devCtx] : m_devices) {
        if (!devCtx) {
            continue;
        }
        if (devCtx->vkDevice != VK_NULL_HANDLE && devCtx->device && devCtx->device->graphicsQueue() != VK_NULL_HANDLE
            && devCtx->vk.queueWaitIdle) {
            (void)devCtx->vk.queueWaitIdle(devCtx->device->graphicsQueue());
        }
    }
}

void SecondaryGpuBlitter::shutdown(DmabufSwapchain::RetireFn onRetire, void* retireUserData)
{
    resetOutputs(onRetire, retireUserData);
    for (auto& [devId, devCtx] : m_devices) {
        if (devCtx) {
            destroyDeviceContext(*devCtx);
        }
    }
    m_devices.clear();
    m_totalBlitsSubmitted = 0;
    m_totalCopyBlits = 0;
    m_totalConvertBlits = 0;
}

} // namespace Phosphor
