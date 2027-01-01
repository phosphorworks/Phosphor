// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <gpu/GpuDevice.h>

#include <QSize>

#include <rhi/qrhi.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Phosphor {

/// Estimated bytes of one mip level of a @p size texture in @p format. An unknown format counts 4 bytes a pixel.
[[nodiscard]] std::uint64_t estimatedTextureBytes(const QSize& size, QRhiTexture::Format format) noexcept;

/// Per-(node, output) cache key for mixed-DPI multi-monitor offscreen transformer targets (workspace#116).
struct OffscreenCacheKey
{
    NodeId node;
    OutputId output;
    std::uint8_t variant = 0; ///< Tells apart the targets of a node that has more than one for an output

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
    /// The pool clock (setNowMs) at the last acquire. It wraps, so compare by unsigned difference.
    std::uint32_t lastUsedMs = 0;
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

    /// Return @p target of acquire() to the pool before the frame ends, when no later command of the frame reads its
    /// present contents. Null does nothing.
    static void release(PooledRenderTarget* target) noexcept;

    /// Return all acquired targets to the pool at frame end, trimming depth targets unused
    /// this frame and color entries idle for more than @p maxIdleFrames frames.
    void endFrame(std::uint64_t frameSerial, std::uint64_t maxIdleFrames = 60,
                  DeferredDestroyQueue* deferredDestroy = nullptr, RetireTextureCallback retireCb = nullptr,
                  void* retireUserData = nullptr);

    /// Tell the pool the time of the tick that is about to acquire targets (a wrapping millisecond clock).
    void setNowMs(std::uint32_t nowMs) noexcept
    {
        m_nowMs = nowMs;
    }

    /// The serial of the last scene frame that an output rendered. A capture also moves the frame
    /// serial of the renderer, so the serial alone does not say which targets the scene still uses.
    struct OutputSceneFrame
    {
        OutputId output;
        std::uint64_t frameSerial = 0;
    };

    /// Retire the targets that no output still uses and that are unused for more than @p maxIdleMs.
    /// endFrame() counts rendered frames, so it trims nothing while no frame renders: an idle
    /// compositor calls this from the ticks that render nothing. Returns how many it retired.
    ///
    /// A target is still in use when the last scene frame of an output used it, because the next
    /// frame of that output samples it again. A keyed target answers to the last scene frame of its
    /// own output. An unkeyed target is in use only when the last scene frame of some output is the
    /// frame that used it.
    /// @p frameSerial stamps the retired resources for the deferred destroy.
    std::size_t expireIdle(std::uint32_t nowMs, std::uint32_t maxIdleMs, std::uint64_t frameSerial,
                           std::span<const OutputSceneFrame> lastSceneFrames,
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

    /// Estimated bytes of the color textures and depth buffers of every entry.
    [[nodiscard]] std::uint64_t estimatedBytes() const noexcept;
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
    std::uint32_t m_nowMs = 0;
    std::uint64_t m_allocationCount = 0;
};

} // namespace Phosphor
