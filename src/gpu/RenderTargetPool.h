// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QSize>

#include <rhi/qrhi.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace Phosphor {

/**
 * @brief Pooled offscreen render target (QRhiTexture + QRhiTextureRenderTarget
 *        + QRhiRenderPassDescriptor) for the minimal frame graph and Phase 7
 *        overlays / Phase 12 transformer captures (workspace#32 section 2).
 */
struct PooledRenderTarget
{
    std::uint32_t id = 0;
    QSize pixelSize;
    QRhiTexture::Format format = QRhiTexture::RGBA8;
    std::unique_ptr<QRhiTexture> texture;
    std::unique_ptr<QRhiRenderPassDescriptor> renderPassDesc;
    std::unique_ptr<QRhiTextureRenderTarget> renderTarget;
    bool inUse = false;
    bool preserveContents = false;
    std::uint64_t lastUsedFrame = 0;
};

class RenderTargetPool
{
public:
    RenderTargetPool() = default;
    ~RenderTargetPool() = default;

    RenderTargetPool(const RenderTargetPool&) = delete;
    RenderTargetPool& operator=(const RenderTargetPool&) = delete;

    /// Acquire a pooled target matching @p size and @p format (creates one if none is free).
    [[nodiscard]] PooledRenderTarget* acquire(QRhi* rhi, const QSize& size,
                                              QRhiTexture::Format format = QRhiTexture::RGBA8,
                                              std::uint64_t frameSerial = 0, bool preserveContents = false);

    /// Return all acquired targets to the pool at frame end, trimming entries idle
    /// for more than @p maxIdleFrames frames.
    void endFrame(std::uint64_t frameSerial, std::uint64_t maxIdleFrames = 60);

    void clear();

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_targets.size();
    }

private:
    std::vector<std::unique_ptr<PooledRenderTarget>> m_targets;
    std::uint32_t m_nextId = 1;
};

} // namespace Phosphor
