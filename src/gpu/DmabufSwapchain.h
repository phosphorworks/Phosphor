// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <gpu/GpuDevice.h>

#include <QImage>
#include <QSize>

#include <rhi/qrhi.h>
#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace Phosphor {

/**
 * @brief Three-buffer Vulkan-exported dma-buf output swapchain (workspace#32
 *        section 10, Phase 3b).
 *
 * Allocates exportable VkImages with negotiated DRM format modifiers, wraps
 * them in QRhiTexture::createFrom() + QRhiTextureRenderTarget with
 * PreserveColorContents, and handles:
 *   - Post-render foreign-queue release barrier + sync_file export via
 *     VK_KHR_external_semaphore_fd (zero per-frame Vulkan object allocations).
 *   - Pre-render host read-fence wait (DMA_BUF_IOCTL_EXPORT_SYNC_FILE) +
 *     foreign-queue acquire barrier so Vulkan writes never race host reads.
 *   - Optional CPU readback (readbackLastPresented) for test.capture.
 *
 * Allocation uses Vulkan VK_EXT_image_drm_format_modifier directly, with a
 * DRM_FORMAT_MOD_LINEAR fallback when a host advertises only implicit modifiers.
 * Phosphor omits a libgbm gbm_bo_create_with_modifiers2() path because every
 * supported Vulkan driver exports dma-buf modifiers directly without libgbm.
 */
class DmabufSwapchain
{
public:
    static constexpr std::size_t BufferCount = 3;

    struct Slot
    {
        std::size_t index = 0;
        std::uint64_t bufferKey = 0;

        VkImage vkImage = VK_NULL_HANDLE;
        VkDeviceMemory vkMemory = VK_NULL_HANDLE;
        int ownedFd = -1;
        DmabufExportInfo exportInfo{};

        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiRenderPassDescriptor> renderPassDesc;
        std::unique_ptr<QRhiTextureRenderTarget> renderTarget;

        VkCommandBuffer exportCmdBuf = VK_NULL_HANDLE;
        VkFence exportFence = VK_NULL_HANDLE;
        VkSemaphore exportSemaphore = VK_NULL_HANDLE;
        VkCommandBuffer acquireCmdBuf = VK_NULL_HANDLE;
        VkFence acquireFence = VK_NULL_HANDLE;

        bool exportFenceSubmitted = false;
        bool acquireFenceSubmitted = false;
        bool exportedToForeign = false;
    };

    using BusyFn = bool (*)(void* userData, std::uint64_t bufferKey) noexcept;
    using RetireFn = void (*)(void* userData, std::uint64_t bufferKey);

    DmabufSwapchain() = default;
    ~DmabufSwapchain();

    DmabufSwapchain(const DmabufSwapchain&) = delete;
    DmabufSwapchain& operator=(const DmabufSwapchain&) = delete;

    /// Allocate or resize the 3 dma-buf swapchain slots using @p preferredFormats
    /// intersected with Vulkan's exportable DRM format modifiers. When @p prefer10Bit
    /// is true (HDR output), 10-bit 2101010 formats are tried before 8-bit formats.
    /// When @p forBlitDestination is true (secondary GPU scanout swapchain), images
    /// also request VK_IMAGE_USAGE_TRANSFER_DST_BIT and VK_FORMAT_FEATURE_TRANSFER_DST_BIT.
    [[nodiscard]] bool ensureSize(GpuDevice& device, const QSize& size,
                                  const std::vector<DrmFormatModifier>& preferredFormats, RetireFn onRetire = nullptr,
                                  void* retireUserData = nullptr, bool prefer10Bit = false,
                                  bool forBlitDestination = false);

    /// Release all GPU and dma-buf resources held by this swapchain.
    void reset(RetireFn onRetire = nullptr, void* retireUserData = nullptr);

    [[nodiscard]] bool isValid() const noexcept
    {
        return !m_pixelSize.isEmpty() && m_slots[0].renderTarget != nullptr;
    }

    [[nodiscard]] QSize pixelSize() const noexcept
    {
        return m_pixelSize;
    }

    [[nodiscard]] std::uint32_t drmFormat() const noexcept
    {
        return m_drmFormat;
    }

    [[nodiscard]] VkFormat vkFormat() const noexcept
    {
        return m_vkFormat;
    }

    [[nodiscard]] bool supportsBlitDst() const noexcept
    {
        return m_supportsBlitDst;
    }

    [[nodiscard]] bool forBlitDestination() const noexcept
    {
        return m_forBlitDestination;
    }

    [[nodiscard]] std::uint64_t drmModifier() const noexcept
    {
        return isValid() ? m_slots[0].exportInfo.modifier : kDrmFormatModInvalid;
    }

    [[nodiscard]] QRhiTexture::Format qrhiFormat() const noexcept
    {
        return m_qrhiFormat;
    }

    [[nodiscard]] bool prefer10Bit() const noexcept
    {
        return m_prefer10Bit;
    }

    /// Returns true if at least one swapchain slot is not reported busy by @p isBusy.
    [[nodiscard]] bool hasFreeSlot(BusyFn isBusy = nullptr, void* busyUserData = nullptr) const noexcept;

    /// Acquire the next swapchain slot that is not reported busy by @p isBusy.
    /// Returns nullptr if all slots are currently held by the host.
    [[nodiscard]] Slot* acquireNext(BusyFn isBusy = nullptr, void* busyUserData = nullptr) noexcept;

    /// The buffer that acquireNext() tries first. A host that takes newer frames gives it back.
    [[nodiscard]] std::uint64_t oldestBufferKey() const noexcept
    {
        return m_slots[m_nextAcquire].bufferKey;
    }

    /// Wait until the GPU work on that buffer is over, at most one second for a read of the host. acquireNext() skips
    /// a buffer until then, also when the host gave it back.
    void waitForOldestBuffer() noexcept;

    /// Wait on host implicit read fences (DMA_BUF_IOCTL_EXPORT_SYNC_FILE) and
    /// re-acquire queue ownership from VK_QUEUE_FAMILY_FOREIGN_EXT before QRhi
    /// renders into @p slot.
    [[nodiscard]] bool prepareSlotForRender(GpuDevice& device, Slot& slot);

    /// Release @p slot to VK_QUEUE_FAMILY_FOREIGN_EXT (when supported) after
    /// QRhi's endOffscreenFrame() and export a render-done sync_file fd into
    /// @p outSyncFd (-1 if sync_file export is unavailable, in which case the
    /// queue submission is awaited before returning).
    [[nodiscard]] bool exportSlotAfterRender(GpuDevice& device, Slot& slot, int& outSyncFd);

    /// Record that an external GPU command (such as SecondaryGpuBlitter) transitioned
    /// @p slotIndex to VK_IMAGE_LAYOUT_GENERAL and released it to foreign ownership.
    void markSlotExportedToForeign(std::size_t slotIndex) noexcept;

    void markPresented(std::size_t slotIndex) noexcept;
    [[nodiscard]] const Slot* lastPresented() const noexcept;

    /// Acquire the most recently presented slot's QRhiTexture for GPU-side sampling
    /// (such as zero-readback dma-buf screen capture), restoring foreign queue
    /// ownership afterwards with releaseLastPresentedAfterSample().
    [[nodiscard]] QRhiTexture* acquireLastPresentedForSample(GpuDevice& device, bool& outWasForeign);
    void releaseLastPresentedAfterSample(GpuDevice& device, bool wasForeign);

    /// Read the most recently presented slot back into a CPU QImage
    /// (Format_RGBA8888_Premultiplied, top-left origin).
    [[nodiscard]] bool readbackLastPresented(GpuDevice& device, QImage& outImage);

    [[nodiscard]] std::uint64_t acquireUnmodifiedBarriersSubmitted() const noexcept
    {
        return m_acquireUnmodifiedBarriers;
    }

    [[nodiscard]] bool consumeDeviceLost() noexcept
    {
        const bool lost = m_deviceLost;
        m_deviceLost = false;
        return lost;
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
        PFN_vkGetImageMemoryRequirements getImageMemReqs = nullptr;
        PFN_vkAllocateMemory allocateMemory = nullptr;
        PFN_vkFreeMemory freeMemory = nullptr;
        PFN_vkBindImageMemory bindImageMemory = nullptr;
        PFN_vkGetImageSubresourceLayout getImageSubresourceLayout = nullptr;
        PFN_vkGetImageDrmFormatModifierPropertiesEXT getImageDrmModProps = nullptr;
        PFN_vkGetMemoryFdKHR getMemoryFd = nullptr;
        PFN_vkCreateCommandPool createCmdPool = nullptr;
        PFN_vkDestroyCommandPool destroyCmdPool = nullptr;
        PFN_vkAllocateCommandBuffers allocCmdBufs = nullptr;
        PFN_vkBeginCommandBuffer beginCmdBuf = nullptr;
        PFN_vkEndCommandBuffer endCmdBuf = nullptr;
        PFN_vkResetCommandBuffer resetCmdBuf = nullptr;
        PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
        PFN_vkCreateFence createFence = nullptr;
        PFN_vkDestroyFence destroyFence = nullptr;
        PFN_vkGetFenceStatus getFenceStatus = nullptr;
        PFN_vkWaitForFences waitForFences = nullptr;
        PFN_vkResetFences resetFences = nullptr;
        PFN_vkCreateSemaphore createSemaphore = nullptr;
        PFN_vkDestroySemaphore destroySemaphore = nullptr;
        PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
        PFN_vkQueueSubmit queueSubmit = nullptr;
        PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
    };

    [[nodiscard]] bool loadProcs(GpuDevice& device);
    [[nodiscard]] bool allocateSlot(GpuDevice& device, Slot& slot, const QSize& size, std::uint32_t drmFormat,
                                    VkFormat vkFormat, QRhiTexture::Format qrhiFormat, VkImageUsageFlags imageUsage,
                                    const std::vector<std::uint64_t>& candidateModifiers,
                                    const std::vector<VkDrmFormatModifierPropertiesEXT>& modProps);
    void destroySlot(Slot& slot);
    [[nodiscard]] bool isSlotReadyForRender(Slot& slot) noexcept;
    [[nodiscard]] bool isSlotReadyReadOnly(const Slot& slot) const noexcept;
    [[nodiscard]] bool waitForSlotReadyBlocking(Slot& slot) noexcept;

    GpuDevice* m_device = nullptr;
    VkDevice m_vkDevice = VK_NULL_HANDLE;
    VkProcs m_vk{};
    VkCommandPool m_cmdPool = VK_NULL_HANDLE;

    std::array<Slot, BufferCount> m_slots{};
    QSize m_pixelSize;
    std::uint32_t m_drmFormat = 0;
    VkFormat m_vkFormat = VK_FORMAT_UNDEFINED;
    QRhiTexture::Format m_qrhiFormat = QRhiTexture::BGRA8;
    std::size_t m_nextAcquire = 0;
    std::size_t m_lastPresented = 0;
    bool m_hasPresented = false;
    bool m_prefer10Bit = false;
    bool m_forBlitDestination = false;
    bool m_supportsBlitDst = false;
    std::uint64_t m_acquireUnmodifiedBarriers = 0;
    mutable bool m_deviceLost = false;
    static inline std::atomic<std::uint64_t> s_nextBufferKey{1};
};

} // namespace Phosphor
