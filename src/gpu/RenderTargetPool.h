// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <gpu/GpuDevice.h>

#include <QSize>

#include <rhi/qrhi.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace Phosphor {

/// Per-(node, output) cache key for mixed-DPI multi-monitor offscreen transformer targets (workspace#116).
struct OffscreenCacheKey
{
    NodeId node;
    OutputId output;

    [[nodiscard]] constexpr bool isValid() const noexcept
    {
        return node.isValid() && output.isValid();
    }

    [[nodiscard]] bool operator==(const OffscreenCacheKey&) const noexcept = default;
};

/**
 * @brief Pooled offscreen render target (QRhiTexture + QRhiTextureRenderTarget
 *        + QRhiRenderPassDescriptor) for the composable frame graph and Phase 7
 *        overlays / Phase 12 transformer captures (workspace#32 section 2 & workspace#116).
 */
struct PooledRenderTarget
{
    std::uint32_t id = 0;
    OffscreenCacheKey cacheKey{};
    QSize pixelSize;
    QRhiTexture::Format format = QRhiTexture::RGBA8;
    std::unique_ptr<QRhiTexture> texture;
    std::unique_ptr<QRhiRenderBuffer> depthStencil;
    std::unique_ptr<QRhiRenderPassDescriptor> renderPassDesc;
    std::unique_ptr<QRhiTextureRenderTarget> renderTarget;
    std::unique_ptr<QRhiRenderPassDescriptor> depthResumeRenderPassDesc;
    std::unique_ptr<QRhiTextureRenderTarget> depthResumeRenderTarget;
    bool inUse = false;
    bool preserveContents = false;
    bool withDepth = false;
    std::uint64_t lastUsedFrame = 0;
};

class RenderTargetPool
{
public:
    using RetireTextureCallback = void (*)(void* userData, QRhiTexture* texture);

    RenderTargetPool() = default;
    ~RenderTargetPool() = default;

    RenderTargetPool(const RenderTargetPool&) = delete;
    RenderTargetPool& operator=(const RenderTargetPool&) = delete;

    /// Acquire an unkeyed pooled target matching @p size and @p format (creates one if none is free).
    /// Never steals a keyed (node, output) resident target.
    [[nodiscard]] PooledRenderTarget* acquire(QRhi* rhi, const QSize& size,
                                              QRhiTexture::Format format = QRhiTexture::RGBA8,
                                              std::uint64_t frameSerial = 0, bool preserveContents = false,
                                              bool withDepth = false);

    /// Acquire a pooled target keyed by @p key (node, output) for mixed-DPI multi-monitor caching.
    /// Keeps separate resident targets per output. Falls back to unkeyed acquire() when @p key is invalid.
    /// When replacing an entry whose size or format changed, retires the old GPU resources through
    /// @p retireCb and @p deferredDestroy so in-flight frames never dereference destroyed textures.
    [[nodiscard]] PooledRenderTarget* acquireKeyed(QRhi* rhi, OffscreenCacheKey key, const QSize& size,
                                                   QRhiTexture::Format format = QRhiTexture::RGBA8,
                                                   std::uint64_t frameSerial = 0, bool preserveContents = false,
                                                   DeferredDestroyQueue* deferredDestroy = nullptr,
                                                   RetireTextureCallback retireCb = nullptr,
                                                   void* retireUserData = nullptr, bool withDepth = false);

    /// Return all acquired targets to the pool at frame end, trimming depth targets unused
    /// this frame and color entries idle for more than @p maxIdleFrames frames.
    void endFrame(std::uint64_t frameSerial, std::uint64_t maxIdleFrames = 60,
                  DeferredDestroyQueue* deferredDestroy = nullptr, RetireTextureCallback retireCb = nullptr,
                  void* retireUserData = nullptr);

    /// Retire all idle depth-attached pooled targets immediately (for direct scanout or idle transitions).
    void evictUnusedDepthTargets(std::uint64_t frameSerial, DeferredDestroyQueue* deferredDestroy = nullptr,
                                 RetireTextureCallback retireCb = nullptr, void* retireUserData = nullptr);

    void clear(RetireTextureCallback retireCb = nullptr, void* retireUserData = nullptr);

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_targets.size();
    }

    [[nodiscard]] std::size_t depthAttachmentCount() const noexcept;
    [[nodiscard]] std::size_t keyedCount() const noexcept;
    [[nodiscard]] bool hasKeyedTarget(OffscreenCacheKey key) const noexcept;
    [[nodiscard]] std::uint64_t allocationCount() const noexcept
    {
        return m_allocationCount;
    }

private:
    static void retireEntryResources(PooledRenderTarget& entry, std::uint64_t frameSerial,
                                     DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                                     void* retireUserData);
    bool createTargetResources(QRhi* rhi, PooledRenderTarget& entry, const QSize& size, QRhiTexture::Format format,
                               bool preserveContents, bool withDepth, std::uint64_t frameSerial,
                               DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                               void* retireUserData);

    std::vector<std::unique_ptr<PooledRenderTarget>> m_targets;
    std::uint32_t m_nextId = 1;
    std::uint64_t m_allocationCount = 0;
};

} // namespace Phosphor
