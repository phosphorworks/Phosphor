// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <core/Handle.h>
#include <gpu/DmabufSwapchain.h>
#include <gpu/GpuDevice.h>

#include <QImage>
#include <QSize>

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <memory>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/**
 * @brief Cross-GPU linear-copy and scanout-blit manager (workspace#32).
 *
 * The compositor renders the scene only on the primary GPU. An output attached
 * to a secondary GPU renders into a primary-GPU DRM_FORMAT_MOD_LINEAR staging
 * swapchain. SecondaryGpuBlitter owns one secondary GpuDevice per distinct
 * secondary DRM device and imports the primary linear dma-bufs with zero
 * per-frame Vulkan allocations. It copies or blits into each secondary output's
 * scanout DmabufSwapchain and exports a render-done SYNC_FD for presentation.
 */
class SecondaryGpuBlitter
{
public:
    using WaitReleaseFn = void (*)(void* userData, std::uint64_t bufferKey);

    SecondaryGpuBlitter() = default;
    ~SecondaryGpuBlitter();

    SecondaryGpuBlitter(const SecondaryGpuBlitter&) = delete;
    SecondaryGpuBlitter& operator=(const SecondaryGpuBlitter&) = delete;

    /// Register a caller-owned secondary GpuDevice for @p drmDevId (used by
    /// tests to exercise the full cross-device linear copy/blit pipeline on
    /// single-GPU or software Vulkan runners). Must be unregistered or shut
    /// down before the caller destroys @p device.
    [[nodiscard]] bool registerExternalDevice(dev_t drmDevId, GpuDevice* device);
    void unregisterExternalDevice(dev_t drmDevId, DmabufSwapchain::RetireFn onRetire = nullptr,
                                  void* retireUserData = nullptr);

    /// Ensure a secondary GpuDevice and scanout DmabufSwapchain exist for @p outputId.
    [[nodiscard]] bool ensureOutput(OutputId outputId, dev_t secondaryDrmDev, const QSize& size,
                                    const std::vector<DrmFormatModifier>& preferredFormats,
                                    DmabufSwapchain::RetireFn onRetire = nullptr, void* retireUserData = nullptr,
                                    bool prefer10Bit = false, bool enableValidation = true,
                                    bool preferSoftware = false);

    /// Return the DRM_FORMAT_MOD_LINEAR format candidates for the primary GPU
    /// staging swapchain of @p outputId. The secondary scanout format comes
    /// first so vkCmdCopyImage runs without format conversion.
    [[nodiscard]] std::vector<DrmFormatModifier> preferredPrimaryLinearFormats(OutputId outputId) const;

    [[nodiscard]] bool hasOutput(OutputId outputId) const noexcept;
    [[nodiscard]] bool hasFreeScanoutSlot(OutputId outputId, DmabufSwapchain::BusyFn isSecondaryBusy = nullptr,
                                          void* busyUserData = nullptr) const noexcept;

    /// Returns true while a secondary GPU blit command buffer is still reading
    /// @p primaryBufferKey. Polls and resets completed blit fences.
    [[nodiscard]] bool isPrimarySlotBusy(OutputId outputId, std::uint64_t primaryBufferKey) noexcept;

    /// Block until any in-flight secondary GPU blit reading @p primaryBufferKey
    /// finishes so the primary GPU can safely overwrite the linear staging buffer.
    void waitPrimarySlot(OutputId outputId, std::uint64_t primaryBufferKey) noexcept;

    /// Retire a cached primary linear dma-buf import after waiting for any
    /// in-flight blit reading it.
    void retirePrimaryBuffer(OutputId outputId, std::uint64_t primaryBufferKey);

    /// Copy or blit @p primaryExport (DRM_FORMAT_MOD_LINEAR) onto @p outputId's
    /// secondary GPU scanout swapchain and export the resulting scanout dma-buf
    /// and render-done sync_file fd. Always takes ownership of @p primarySyncFd.
    [[nodiscard]] bool blitAndExport(OutputId outputId, const DmabufExportInfo& primaryExport, int primarySyncFd,
                                     DmabufSwapchain::BusyFn isSecondaryBusy, void* busyUserData,
                                     WaitReleaseFn waitSecondaryRelease, void* waitUserData,
                                     DmabufExportInfo& outSecondaryExport, int& outSecondarySyncFd);

    /// Return the bufferKey of the most recently presented secondary scanout slot
    /// for @p outputId, or 0 if none has been presented yet.
    [[nodiscard]] std::uint64_t lastPresentedBufferKey(OutputId outputId) const noexcept;

    /// Read back the most recently presented secondary scanout buffer into @p outImage.
    [[nodiscard]] bool readbackLastPresented(OutputId outputId, QImage& outImage);

    void onOutputRemoved(OutputId outputId, DmabufSwapchain::RetireFn onRetire = nullptr,
                         void* retireUserData = nullptr);

    /// Reset all outputs and secondary devices, retiring secondary scanout
    /// buffers through @p onRetire. resetOutputs() preserves registered
    /// external device pointers. shutdown() clears everything.
    void resetOutputs(DmabufSwapchain::RetireFn onRetire = nullptr, void* retireUserData = nullptr);
    void shutdown(DmabufSwapchain::RetireFn onRetire = nullptr, void* retireUserData = nullptr);

    [[nodiscard]] std::size_t secondaryDeviceCount() const noexcept
    {
        return m_devices.size();
    }

    [[nodiscard]] std::size_t outputCount() const noexcept
    {
        return m_outputs.size();
    }

    [[nodiscard]] std::uint64_t totalBlitsSubmitted() const noexcept
    {
        return m_totalBlitsSubmitted;
    }

    [[nodiscard]] std::uint64_t totalCopyBlits() const noexcept
    {
        return m_totalCopyBlits;
    }

    [[nodiscard]] std::uint64_t totalConvertBlits() const noexcept
    {
        return m_totalConvertBlits;
    }

private:
    struct VkProcs
    {
        PFN_vkGetPhysicalDeviceFormatProperties2 getPhysFormatProps2 = nullptr;
        PFN_vkGetPhysicalDeviceImageFormatProperties2 getPhysImageFormatProps2 = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties getPhysMemProps = nullptr;
        PFN_vkGetPhysicalDeviceExternalSemaphoreProperties getPhysExtSemProps = nullptr;
        PFN_vkCreateImage createImage = nullptr;
        PFN_vkDestroyImage destroyImage = nullptr;
        PFN_vkGetImageMemoryRequirements2 getImageMemReqs2 = nullptr;
        PFN_vkGetMemoryFdPropertiesKHR getMemoryFdProps = nullptr;
        PFN_vkAllocateMemory allocateMemory = nullptr;
        PFN_vkFreeMemory freeMemory = nullptr;
        PFN_vkBindImageMemory bindImageMemory = nullptr;
        PFN_vkCreateCommandPool createCmdPool = nullptr;
        PFN_vkDestroyCommandPool destroyCmdPool = nullptr;
        PFN_vkAllocateCommandBuffers allocCmdBufs = nullptr;
        PFN_vkFreeCommandBuffers freeCmdBufs = nullptr;
        PFN_vkBeginCommandBuffer beginCmdBuf = nullptr;
        PFN_vkEndCommandBuffer endCmdBuf = nullptr;
        PFN_vkResetCommandBuffer resetCmdBuf = nullptr;
        PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
        PFN_vkCmdCopyImage cmdCopyImage = nullptr;
        PFN_vkCmdBlitImage cmdBlitImage = nullptr;
        PFN_vkCreateFence createFence = nullptr;
        PFN_vkDestroyFence destroyFence = nullptr;
        PFN_vkGetFenceStatus getFenceStatus = nullptr;
        PFN_vkWaitForFences waitForFences = nullptr;
        PFN_vkResetFences resetFences = nullptr;
        PFN_vkCreateSemaphore createSemaphore = nullptr;
        PFN_vkDestroySemaphore destroySemaphore = nullptr;
        PFN_vkImportSemaphoreFdKHR importSemaphoreFd = nullptr;
        PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
        PFN_vkQueueSubmit queueSubmit = nullptr;
        PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
    };

    struct ImportedPrimaryBuffer
    {
        VkImage vkImage = VK_NULL_HANDLE;
        VkDeviceMemory vkMemory = VK_NULL_HANDLE;
        VkFormat vkFormat = VK_FORMAT_UNDEFINED;
        std::uint32_t drmFormat = 0;
        std::uint64_t modifier = kDrmFormatModInvalid;
        std::int32_t width = 0;
        std::int32_t height = 0;
        bool supportsBlitSrc = false;
    };

    struct DeviceContext
    {
        dev_t drmDevId = 0;
        std::unique_ptr<GpuDevice> ownedDevice;
        GpuDevice* device = nullptr;
        bool external = false;
        VkDevice vkDevice = VK_NULL_HANDLE;
        VkProcs vk{};
        VkCommandPool cmdPool = VK_NULL_HANDLE;
        bool canImportSyncFd = false;
        bool canExportSyncFd = false;
    };

    struct BlitSlot
    {
        VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore waitSemaphore = VK_NULL_HANDLE;
        VkSemaphore exportSemaphore = VK_NULL_HANDLE;
        bool fenceSubmitted = false;
        std::uint64_t readingPrimaryBufferKey = 0;
    };

    struct OutputContext
    {
        dev_t drmDevId = 0;
        DeviceContext* devCtx = nullptr;
        DmabufSwapchain swapchain;
        std::array<BlitSlot, DmabufSwapchain::BufferCount> blitSlots{};
        std::unordered_map<std::uint64_t, ImportedPrimaryBuffer> importedBuffers;
        bool blitSlotsInitialized = false;
    };

    [[nodiscard]] bool loadDeviceProcs(GpuDevice& device, VkProcs& outVk) const noexcept;
    [[nodiscard]] bool initDeviceContext(DeviceContext& ctx);
    void destroyDeviceContext(DeviceContext& ctx);
    [[nodiscard]] DeviceContext* ensureDeviceContext(dev_t drmDevId, bool enableValidation, bool preferSoftware);
    [[nodiscard]] bool initOutputBlitSlots(OutputContext& outCtx);
    void waitAllOutputBlits(OutputContext& outCtx) noexcept;
    void destroyOutputBlitSlots(OutputContext& outCtx);
    void destroyImportedBuffer(DeviceContext& devCtx, ImportedPrimaryBuffer& buf) noexcept;
    [[nodiscard]] ImportedPrimaryBuffer* ensureImportedPrimary(OutputContext& outCtx,
                                                               const DmabufExportInfo& primaryExport);
    void waitAndClearBlitSlot(DeviceContext& devCtx, BlitSlot& slot) noexcept;

    std::unordered_map<dev_t, std::unique_ptr<DeviceContext>> m_devices;
    std::unordered_map<OutputId, std::unique_ptr<OutputContext>> m_outputs;
    std::uint64_t m_totalBlitsSubmitted = 0;
    std::uint64_t m_totalCopyBlits = 0;
    std::uint64_t m_totalConvertBlits = 0;
};

} // namespace Phosphor
