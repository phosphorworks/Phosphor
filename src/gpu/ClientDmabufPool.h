// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <core/Handle.h>
#include <gpu/GpuDevice.h>

#include <rhi/qrhi.h>

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>

namespace Phosphor {

class Compositor;

/**
 * @brief Vulkan + QRhi client dma-buf importer and ownership-transfer barrier
 *        manager (workspace#32 section 2).
 *
 * - Imports client dma-bufs at zwp_linux_buffer_params_v1::create time and
 *   caches the VkImage, VkDeviceMemory, QRhiTexture, and SRB on BufferId.
 * - Acquires a buffer once (FOREIGN -> graphics, GENERAL -> SHADER_READ_ONLY_OPTIMAL)
 *   before the first frame that samples it.
 * - Releases a buffer once (graphics -> FOREIGN, SHADER_READ_ONLY_OPTIMAL -> GENERAL)
 *   in the frame after replacement (or in a release-only submit when no output
 *   frame is due) and exports a SYNC_FD render-done fence for wl_buffer.release
 *   and wp_linux_drm_syncobj_v1 release timelines.
 * - Defers VkImage / VkDeviceMemory / QRhiTexture destruction across in-flight frames
 *   and barrier command-buffer fences.
 */
class ClientDmabufPool
{
public:
    struct ImportedEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiTexture> yuvPlane1Tex;
        std::unique_ptr<QRhiTexture> yuvPlane2Tex;
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        std::unique_ptr<QRhiShaderResourceBindings> yuvSrb;
        VkImage image = VK_NULL_HANDLE;
        std::array<VkImage, 3> images{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        std::uint32_t imageCount = 0;
        std::array<VkDeviceMemory, 4> memories{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        std::uint32_t memoryCount = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint32_t drmFormat = 0;
        std::uint64_t modifier = kDrmFormatModInvalid;
        std::uint64_t srbUboGeneration = 0;
        std::uint64_t yuvSrbUboGeneration = 0;
        bool isYuv = false;
        bool acquired = false;
        bool sampledEver = false;
        bool unmodifiedOnNextAcquire = false;
    };

    struct CaptureTargetEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiRenderPassDescriptor> renderPassDesc;
        std::unique_ptr<QRhiTextureRenderTarget> renderTarget;
        VkImage image = VK_NULL_HANDLE;
        std::array<VkDeviceMemory, 4> memories{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        std::uint32_t memoryCount = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint32_t drmFormat = 0;
        std::uint64_t modifier = kDrmFormatModInvalid;
    };

    struct Stats
    {
        std::uint64_t importedCount = 0;
        std::uint64_t importFailures = 0;
        std::uint64_t acquireBarriersSubmitted = 0;
        std::uint64_t acquireUnmodifiedBarriersSubmitted = 0;
        std::uint64_t releaseBarriersSubmitted = 0;
        std::uint64_t directScanoutReleasesSubmitted = 0;
        std::uint64_t cpuImmediateReleases = 0;
        std::uint64_t captureTargetsImported = 0;
        std::uint64_t captureTargetBlits = 0;
    };

    ClientDmabufPool() = default;
    ~ClientDmabufPool();

    ClientDmabufPool(const ClientDmabufPool&) = delete;
    ClientDmabufPool& operator=(const ClientDmabufPool&) = delete;

    [[nodiscard]] bool init(GpuDevice* device);
    void shutdown();

    [[nodiscard]] bool isInitialized() const noexcept
    {
        return m_initialized;
    }

    /// Query all QRhi-wrappable (drmFormat, modifier) pairs importable on this Vulkan device.
    [[nodiscard]] std::vector<DrmFormatModifier> queryImportableFormats() const;

    /// Query all (drmFormat, modifier) pairs usable as GPU capture destinations
    /// for ext_image_copy_capture_v1 (color attachment + transfer dst + zwp_linux_dmabuf_v1 importable).
    [[nodiscard]] std::vector<DrmFormatModifier> queryCaptureDestinationFormats() const;

    /// Import (or reuse cached) a client dma-buf as a writable QRhi render target for
    /// ext_image_copy_capture_v1. Does not take ownership of the fds in @p desc.
    [[nodiscard]] CaptureTargetEntry* ensureCaptureTarget(BufferId bufferId, const ClientDmabufDesc& desc);

    /// Wait on implicit kernel fences and acquire queue ownership into the graphics queue
    /// before writing captured pixels into @p target.
    [[nodiscard]] bool acquireCaptureTarget(CaptureTargetEntry& target, const ClientDmabufDesc& desc);

    /// Release queue ownership of @p target back to the external/foreign queue after GPU
    /// capture rendering and wait for completion so external readers see finished pixels.
    [[nodiscard]] bool releaseCaptureTargetAndWait(CaptureTargetEntry& target, bool countBlit = true);

    /// Import a client dma-buf and cache it on @p bufferId.
    /// Does not take ownership of the fds in @p desc.
    [[nodiscard]] bool importBuffer(BufferId bufferId, const ClientDmabufDesc& desc);

    /// Defer destruction of the GPU resources cached for @p bufferId.
    void destroyBuffer(BufferId bufferId, std::uint64_t currentFrameSerial);

    /// Lookup imported entry by BufferId (nullptr if not imported).
    [[nodiscard]] ImportedEntry* entry(BufferId bufferId) noexcept;
    [[nodiscard]] const ImportedEntry* entry(BufferId bufferId) const noexcept;

    /// Submit one batched Vulkan acquire barrier for all listed BufferIds not yet acquired.
    [[nodiscard]] bool acquireBuffersForFrame(const std::vector<BufferId>& buffersToSample);

    /// Queue a GPU release barrier (or fence-only signal when @p releaseOwnership is false)
    /// for a previously sampled buffer. Returns false if the buffer was never sampled
    /// (caller may release immediately on CPU).
    [[nodiscard]] bool queueRelease(BufferId bufferId, SyncTimelineId releaseTimeline, std::uint64_t releasePoint,
                                    bool releaseOwnership = true);

    [[nodiscard]] bool hasPendingReleases() const noexcept
    {
        return !m_pendingReleases.empty();
    }

    /// Submit one batched Vulkan release barrier for all queued releases, export a
    /// SYNC_FD render-done fence, and notify @p compositor.
    void flushPendingReleases(Compositor& compositor);

    /// Release queue ownership of an acquired client dma-buf to the foreign queue
    /// before KMS direct scanout without returning it to the client. Marks the
    /// entry so a subsequent re-acquire without a new client write chains
    /// VkExternalMemoryAcquireUnmodifiedEXT when supported.
    [[nodiscard]] bool releaseForDirectScanout(BufferId bufferId, int& outSyncFd);

    /// Free deferred Vulkan resources whose retireFrameSerial + framesInFlight <= currentFrameSerial.
    void collectDeferred(std::uint64_t currentFrameSerial, std::uint64_t framesInFlight = 2);

    /// Free deferred Vulkan resources retired on or before @p completedGpuFrameSerial
    /// once both render-done and barrier fences have signaled.
    void collectCompleted(std::uint64_t completedGpuFrameSerial);

    [[nodiscard]] const Stats& stats() const noexcept
    {
        return m_stats;
    }

    void resetStats() noexcept
    {
        m_stats = Stats{};
    }

    [[nodiscard]] std::size_t importedBufferCount() const noexcept
    {
        return m_entries.size();
    }

private:
    struct PendingRelease
    {
        BufferId bufferId;
        SyncTimelineId releaseTimeline;
        std::uint64_t releasePoint = 0;
        bool releaseOwnership = true;
    };

    struct RetiredVulkanEntry
    {
        std::array<VkImage, 3> images{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        std::uint32_t imageCount = 0;
        std::array<VkDeviceMemory, 4> memories{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        std::uint32_t memoryCount = 0;
        std::uint64_t retireFrameSerial = 0;
        std::uint64_t retireSubmitSerial = 0;
    };

    struct CmdSlot
    {
        VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        std::uint64_t submitSerial = 0;
        bool inFlight = false;
    };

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
        PFN_vkBindImageMemory2 bindImageMemory2 = nullptr;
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
    [[nodiscard]] bool importYuvBuffer(BufferId bufferId, const ClientDmabufDesc& desc);
    [[nodiscard]] CmdSlot* acquireCmdSlot();
    void pollCmdSlots() noexcept;
    void freeVulkanEntry(const std::array<VkImage, 3>& images, std::uint32_t imageCount,
                         const std::array<VkDeviceMemory, 4>& memories, std::uint32_t memCount) noexcept;

    GpuDevice* m_device = nullptr;
    VkDevice m_vkDevice = VK_NULL_HANDLE;
    VkProcs m_vk{};
    VkCommandPool m_cmdPool = VK_NULL_HANDLE;
    std::array<CmdSlot, 4> m_cmdSlots{};
    std::uint32_t m_nextCmdSlot = 0;
    std::uint64_t m_submitSerial = 0;
    VkSemaphore m_exportSemaphore = VK_NULL_HANDLE;
    bool m_canExportSyncFd = false;

    std::unordered_map<BufferId, ImportedEntry> m_entries;
    std::unordered_map<BufferId, CaptureTargetEntry> m_captureTargets;
    std::vector<PendingRelease> m_pendingReleases;
    std::vector<PendingRelease> m_releaseBatchScratch;
    std::vector<ImportedEntry*> m_toAcquireScratch;
    std::vector<VkImageMemoryBarrier> m_acquireBarriersScratch;
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
    std::vector<VkExternalMemoryAcquireUnmodifiedEXT> m_acquireUnmodifiedScratch;
#endif
    std::vector<ImportedEntry*> m_toReleaseScratch;
    std::vector<VkImageMemoryBarrier> m_releaseBarriersScratch;
    std::vector<RetiredVulkanEntry> m_retired;
    Stats m_stats{};
    bool m_initialized = false;
};

} // namespace Phosphor
