// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArrayList>
#include <QString>
#include <QVulkanInstance>

#include <rhi/qrhi.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <sys/types.h>
#include <vector>

#include <vulkan/vulkan.h>

namespace Phosphor {

/**
 * @brief Deferred GPU resource destruction queue (workspace#32 rule 9).
 *
 * Keeps retired QRhiResource objects alive across in-flight frames
 * (QVK_FRAMES_IN_FLIGHT = 2) before freeing them on the main thread.
 */
class DeferredDestroyQueue
{
public:
    void enqueue(std::unique_ptr<QRhiResource> resource, std::uint64_t retireFrameSerial)
    {
        if (!resource) {
            return;
        }
        m_entries.push_back(Entry{std::move(resource), retireFrameSerial});
    }

    /// Release all entries whose retireFrameSerial + framesInFlight <= currentFrameSerial.
    void collect(std::uint64_t currentFrameSerial, std::uint64_t framesInFlight = 2)
    {
        std::size_t write = 0;
        for (std::size_t i = 0; i < m_entries.size(); ++i) {
            if (currentFrameSerial >= m_entries[i].retireFrameSerial + framesInFlight) {
                m_entries[i].resource.reset();
            } else {
                if (write != i) {
                    m_entries[write] = std::move(m_entries[i]);
                }
                ++write;
            }
        }
        m_entries.resize(write);
    }

    /// Release all entries retired on or before @p completedGpuFrameSerial,
    /// where completion is verified by a signaled GPU render-done fence.
    void collectCompleted(std::uint64_t completedGpuFrameSerial)
    {
        std::size_t write = 0;
        for (std::size_t i = 0; i < m_entries.size(); ++i) {
            if (m_entries[i].retireFrameSerial <= completedGpuFrameSerial) {
                m_entries[i].resource.reset();
            } else {
                if (write != i) {
                    m_entries[write] = std::move(m_entries[i]);
                }
                ++write;
            }
        }
        m_entries.resize(write);
    }

    void flushAll()
    {
        m_entries.clear();
    }

    [[nodiscard]] std::size_t pendingCount() const noexcept
    {
        return m_entries.size();
    }

private:
    struct Entry
    {
        std::unique_ptr<QRhiResource> resource;
        std::uint64_t retireFrameSerial = 0;
    };

    std::vector<Entry> m_entries;
};

struct GpuDeviceCapabilities
{
    bool hasExternalMemoryFd = false;
    bool hasExternalMemoryDmabuf = false;
    bool hasDrmFormatModifier = false;
    bool hasImageFormatList = false;
    bool hasQueueFamilyForeign = false;
    bool hasExternalSemaphoreFd = false;
    bool hasAcquireUnmodified = false;
    bool hasPhysicalDeviceDrm = false;
    bool validationEnabled = false;
    bool validationRequested = false; ///< The caller asked for the layers (they load only when installed)
    dev_t drmPrimaryNodeDev = 0;
    dev_t drmRenderNodeDev = 0;
    QString drmRenderNodePath;
    QString deviceName;
    VkPhysicalDeviceType deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
};

/**
 * @brief Owns QVulkanInstance, Phosphor's own VkDevice, and the QRhi instance
 *        wrapped around it via QRhiVulkanNativeHandles (workspace#32 sec 2 & 9).
 *
 * Destruction order is strictly enforced:
 *   1. DeferredDestroyQueue (all QRhi resources)
 *   2. QRhi (does not destroy imported VkDevice)
 *   3. VkDevice
 *   4. QVulkanInstance
 */
class GpuDevice
{
public:
    GpuDevice() = default;
    ~GpuDevice();

    GpuDevice(const GpuDevice&) = delete;
    GpuDevice& operator=(const GpuDevice&) = delete;

    /// Initialize Vulkan device + QRhi::Vulkan. Requires QGuiApplication on the
    /// `phosphor` QPA plugin. Enables Khronos validation layer when
    /// @p enableValidation is true (or in Debug builds when available).
    /// When @p requiredDrmDev is non-zero (DRM backend), selects the physical
    /// device matching that KMS primary or render node via
    /// VK_EXT_physical_device_drm.
    [[nodiscard]] bool initVulkan(bool enableValidation = true, bool preferSoftware = false, dev_t requiredDrmDev = 0);

    /// Initialize QRhi::Null (no Vulkan device) for headless logic tests.
    [[nodiscard]] bool initNull();

    /// Recreate VkDevice and QRhi with the last initialization parameters
    /// (used for QRhi::FrameOpDeviceLost recovery).
    [[nodiscard]] bool recreate();

    void shutdown();

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_rhi != nullptr;
    }

    [[nodiscard]] bool isVulkan() const noexcept
    {
        return m_isVulkan;
    }

    /// Monotonic counter incremented on every successful initVulkan() or initNull().
    [[nodiscard]] std::uint64_t deviceGeneration() const noexcept
    {
        return m_deviceGeneration;
    }

    [[nodiscard]] QRhi* rhi() const noexcept
    {
        return m_rhi.get();
    }

    [[nodiscard]] QVulkanInstance* vulkanInstance() noexcept
    {
        return m_vkInstance.get();
    }

    [[nodiscard]] VkPhysicalDevice physicalDevice() const noexcept
    {
        return m_physicalDevice;
    }

    [[nodiscard]] VkDevice vkDevice() const noexcept
    {
        return m_vkDevice;
    }

    [[nodiscard]] std::uint32_t graphicsQueueFamily() const noexcept
    {
        return m_graphicsQueueFamily;
    }

    [[nodiscard]] VkQueue graphicsQueue() const noexcept
    {
        return m_graphicsQueue;
    }

    [[nodiscard]] PFN_vkVoidFunction getDeviceProcAddr(const char* name) const noexcept;
    [[nodiscard]] PFN_vkVoidFunction getInstanceProcAddr(const char* name) const noexcept;
    [[nodiscard]] PFN_vkGetInstanceProcAddr vkGetInstanceProcAddrFn() const noexcept;
    [[nodiscard]] PFN_vkGetDeviceProcAddr vkGetDeviceProcAddrFn() const noexcept
    {
        return m_vkGetDeviceProcAddr;
    }

    [[nodiscard]] bool canExportDmabuf() const noexcept
    {
        return m_isVulkan && m_vkDevice != VK_NULL_HANDLE && m_graphicsQueue != VK_NULL_HANDLE
            && m_caps.hasExternalMemoryFd && m_caps.hasExternalMemoryDmabuf && m_caps.hasDrmFormatModifier;
    }

    [[nodiscard]] bool canImportDmabuf() const noexcept
    {
        return m_isVulkan && m_vkDevice != VK_NULL_HANDLE && m_graphicsQueue != VK_NULL_HANDLE
            && m_caps.hasExternalMemoryFd && m_caps.hasExternalMemoryDmabuf && m_caps.hasDrmFormatModifier;
    }

    [[nodiscard]] const GpuDeviceCapabilities& capabilities() const noexcept
    {
        return m_caps;
    }

    [[nodiscard]] DeferredDestroyQueue& deferredDestroy() noexcept
    {
        return m_deferredDestroy;
    }

    /// Poll signaled render-done fences non-blockingly and return the highest
    /// frame serial proven complete on the graphics queue.
    std::uint64_t pollCompletedFrameSerial() noexcept;

    /// Return the highest frame serial currently known complete on the GPU.
    [[nodiscard]] std::uint64_t completedGpuFrameSerial() const noexcept
    {
        return m_completedGpuFrameSerial;
    }

    /// Return true if fewer than @p maxFramesInFlight GPU frames are still executing
    /// so starting QRhi::beginOffscreenFrame() will not stall on the main thread.
    [[nodiscard]] bool canStartNextFrame(std::uint64_t maxFramesInFlight = 2) noexcept;

    /// Submit a zero-command render-done fence on the graphics queue for @p frameSerial
    /// right after QRhi::endOffscreenFrame(). Non-blocking.
    bool submitFrameDoneFence(std::uint64_t frameSerial) noexcept;

    /// Record that an explicit GPU wait (such as rhi->finish() during capture readback)
    /// completed all work up through @p frameSerial.
    void markGpuCompletedUpTo(std::uint64_t frameSerial) noexcept;

    [[nodiscard]] std::uint64_t inFlightFrameCount() const noexcept;

    [[nodiscard]] bool isDeviceLost() const noexcept
    {
        return m_deviceLost;
    }

    [[nodiscard]] bool consumeDeviceLost() noexcept
    {
        const bool lost = m_deviceLost;
        m_deviceLost = false;
        return lost;
    }

    [[nodiscard]] std::uint64_t validationErrorCount() const noexcept
    {
        return m_validationErrors.load(std::memory_order_acquire);
    }

    void resetValidationErrorCount() noexcept
    {
        m_validationErrors.store(0, std::memory_order_release);
    }

    [[nodiscard]] QString lastError() const
    {
        return m_lastError;
    }

private:
    static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                        VkDebugUtilsMessageTypeFlagsEXT type,
                                                        const VkDebugUtilsMessengerCallbackDataEXT* callbackData,
                                                        void* userData);

    struct RenderDoneFenceSlot
    {
        VkFence fence = VK_NULL_HANDLE;
        std::uint64_t frameSerial = 0;
        bool inFlight = false;
    };

    void destroyFrameDoneFences() noexcept;

    // Declared in strict teardown order (reverse of destruction):
    // QVulkanInstance outlives VkDevice, which outlives QRhi, which outlives
    // DeferredDestroyQueue. shutdown() also tears them down explicitly in order.
    std::unique_ptr<QVulkanInstance> m_vkInstance;
    VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
    VkDevice m_vkDevice = VK_NULL_HANDLE;
    VkQueue m_graphicsQueue = VK_NULL_HANDLE;
    std::uint32_t m_graphicsQueueFamily = 0;
    VkDebugUtilsMessengerEXT m_debugMessenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT m_destroyDebugMessenger = nullptr;
    PFN_vkGetDeviceProcAddr m_vkGetDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice m_vkDestroyDevice = nullptr;
    PFN_vkDeviceWaitIdle m_vkDeviceWaitIdle = nullptr;
    PFN_vkCreateFence m_vkCreateFence = nullptr;
    PFN_vkDestroyFence m_vkDestroyFence = nullptr;
    PFN_vkGetFenceStatus m_vkGetFenceStatus = nullptr;
    PFN_vkResetFences m_vkResetFences = nullptr;
    PFN_vkQueueSubmit m_vkQueueSubmit = nullptr;

    std::array<RenderDoneFenceSlot, 4> m_frameDoneFences{};
    std::uint64_t m_completedGpuFrameSerial = 0;
    bool m_deviceLost = false;

    std::unique_ptr<QRhi> m_rhi;
    DeferredDestroyQueue m_deferredDestroy;
    GpuDeviceCapabilities m_caps;
    std::atomic<std::uint64_t> m_validationErrors{0};
    QString m_lastError;
    std::uint64_t m_deviceGeneration = 0;
    bool m_isVulkan = false;
    bool m_lastInitWasVulkan = false;
    bool m_lastEnableValidation = true;
    bool m_lastPreferSoftware = false;
    dev_t m_lastRequiredDrmDev = 0;
};

} // namespace Phosphor
