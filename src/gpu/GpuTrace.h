// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Trace.h>

#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

#include <cstdint>
#include <vulkan/vulkan.h>

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
#ifndef TRACY_VK_USE_SYMBOL_TABLE
#define TRACY_VK_USE_SYMBOL_TABLE
#endif
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#include <tracy/TracyVulkan.hpp>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

namespace Phosphor {

class GpuDevice;
class GpuTraceScope;

/**
 * @brief Opt-in Vulkan GPU timestamp profiling context backed by TracyVulkan (workspace#116).
 *
 * When PHOSPHOR_TRACY is OFF, all methods are zero-overhead no-ops and
 * PHOSPHOR_GPU_ZONE expands to nothing. When PHOSPHOR_TRACY is ON, initializes
 * one TracyVkCtx on GpuDevice's graphics queue (when timestamp queries are
 * supported) and records pass-level timestamps through QRhiCommandBuffer
 * beginExternal()/endExternal() so timestamps execute in command-list order
 * around deferred QRhi render passes.
 */
class GpuTraceContext
{
public:
    GpuTraceContext() = default;
    ~GpuTraceContext();

    GpuTraceContext(const GpuTraceContext&) = delete;
    GpuTraceContext& operator=(const GpuTraceContext&) = delete;

    /// Initialize Tracy Vulkan GPU context on @p device. Returns true when active.
    bool init(GpuDevice& device);

    /// Finish pending GPU work on the owning device and destroy the Tracy Vulkan context.
    void shutdown(GpuDevice* device = nullptr);

    /// Collect completed GPU timestamp queries on @p cb. Call outside any render pass.
    void collect(QRhiCommandBuffer* cb);

    [[nodiscard]] bool isActive() const noexcept
    {
#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
        return m_ctx != nullptr && m_vkCmdWriteTimestamp != nullptr;
#else
        return false;
#endif
    }

    [[nodiscard]] std::uint64_t emittedZoneCount() const noexcept
    {
        return m_emittedZoneCount;
    }

private:
    friend class GpuTraceScope;

    [[nodiscard]] static VkCommandBuffer commandBufferFrom(QRhiCommandBuffer* cb) noexcept
    {
        if (!cb) {
            return VK_NULL_HANDLE;
        }
        const auto* const handles = static_cast<const QRhiVulkanCommandBufferNativeHandles*>(cb->nativeHandles());
        return handles ? handles->commandBuffer : VK_NULL_HANDLE;
    }

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
    [[nodiscard]] TracyVkCtx tracyCtx() const noexcept
    {
        return m_ctx;
    }

    void writeTimestamp(VkCommandBuffer vkCb, VkPipelineStageFlagBits stage, std::uint32_t queryId) const noexcept
    {
        if (m_ctx && m_vkCmdWriteTimestamp && vkCb != VK_NULL_HANDLE) {
            m_vkCmdWriteTimestamp(vkCb, stage, m_ctx->GetQueryPool(), queryId);
        }
    }

    void recordEmittedZone() noexcept
    {
        ++m_emittedZoneCount;
    }

    TracyVkCtx m_ctx = nullptr;
    GpuDevice* m_device = nullptr;
    std::uint64_t m_deviceGeneration = 0;
    PFN_vkCmdWriteTimestamp m_vkCmdWriteTimestamp = nullptr;
#endif
    std::uint64_t m_emittedZoneCount = 0;
};

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
/**
 * @brief RAII Vulkan GPU zone ordered with deferred QRhiCommandBuffer passes.
 *
 * Uses QRhiCommandBuffer::beginExternal()/endExternal() on entry and exit so
 * both vkCmdWriteTimestamp calls execute as ordered secondary command buffers
 * outside the bracketed render pass.
 */
class GpuTraceScope
{
public:
    GpuTraceScope(GpuTraceContext& ctx, QRhiCommandBuffer* cb, const tracy::SourceLocationData* srcloc) noexcept;
    ~GpuTraceScope() noexcept;

    GpuTraceScope(const GpuTraceScope&) = delete;
    GpuTraceScope& operator=(const GpuTraceScope&) = delete;

private:
    GpuTraceContext* m_ctx = nullptr;
    QRhiCommandBuffer* m_cb = nullptr;
#ifdef TRACY_ON_DEMAND
    std::uint64_t m_connectionId = 0;
#endif
    bool m_active = false;
};
#endif

} // namespace Phosphor

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
#define PHOSPHOR_GPU_ZONE_CONCAT_IMPL(a, b) a##b
#define PHOSPHOR_GPU_ZONE_CONCAT(a, b) PHOSPHOR_GPU_ZONE_CONCAT_IMPL(a, b)
#define PHOSPHOR_GPU_ZONE(gpuTrace, cb, name)                                                                          \
    static constexpr tracy::SourceLocationData PHOSPHOR_GPU_ZONE_CONCAT(_phosphorGpuSrcLoc_, __LINE__){                \
        name, TracyFunction, TracyFile, static_cast<std::uint32_t>(TracyLine), 0};                                     \
    ::Phosphor::GpuTraceScope PHOSPHOR_GPU_ZONE_CONCAT(_phosphorGpuZone_, __LINE__)(                                   \
        gpuTrace, cb, &PHOSPHOR_GPU_ZONE_CONCAT(_phosphorGpuSrcLoc_, __LINE__))
#else
#define PHOSPHOR_GPU_ZONE(gpuTrace, cb, name) ((void)0)
#endif
