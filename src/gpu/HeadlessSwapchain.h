// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <gpu/GpuDevice.h>

#include <QImage>
#include <QSize>

#include <rhi/qrhi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace Phosphor {

/**
 * @brief Three-buffer headless output swapchain backed by QRhiTexture render
 *        targets with PreserveColorContents (workspace#32 section 2).
 *
 * Each slot has a monotonic non-zero bufferKey so OutputDamageRing tracks
 * per-buffer damage accurately across triple-buffered partial redraws and
 * automatically triggers full repaint after any resize.
 *
 * Depth attachments allocate lazily only when a 3D pass requires depth testing
 * and retire cleanly when the output returns to 2D compositing.
 */
class HeadlessSwapchain
{
public:
    static constexpr std::size_t BufferCount = 3;

    struct Slot
    {
        std::size_t index = 0;
        std::uint64_t bufferKey = 0;
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiRenderPassDescriptor> renderPassDesc;
        std::unique_ptr<QRhiTextureRenderTarget> renderTarget;
        std::unique_ptr<QRhiRenderBuffer> depthStencil;
        std::unique_ptr<QRhiRenderPassDescriptor> depthRenderPassDesc;
        std::unique_ptr<QRhiTextureRenderTarget> depthRenderTarget;
        std::unique_ptr<QRhiRenderPassDescriptor> depthResumeRenderPassDesc;
        std::unique_ptr<QRhiTextureRenderTarget> depthResumeRenderTarget;
    };

    HeadlessSwapchain() = default;
    ~HeadlessSwapchain() = default;

    HeadlessSwapchain(const HeadlessSwapchain&) = delete;
    HeadlessSwapchain& operator=(const HeadlessSwapchain&) = delete;

    /// Ensure the 3 swapchain slots exist with @p size. Returns false on failure.
    [[nodiscard]] bool ensureSize(QRhi* rhi, const QSize& size);

    /// Lazily allocate a depth-stencil buffer and depth-attached render target for @p slot.
    /// When @p withResume is true, also allocate a depth-preserving resume target for live-blur splits.
    [[nodiscard]] bool ensureSlotDepth(QRhi* rhi, Slot& slot, bool withResume = false);

    /// Retire depth resources for @p slot through @p deferredDestroy (or reset immediately when null).
    void releaseSlotDepth(Slot& slot, DeferredDestroyQueue* deferredDestroy, std::uint64_t frameSerial);

    /// Retire depth resources across all slots (called when returning to 2D rendering or direct scanout).
    void releaseAllDepth(DeferredDestroyQueue* deferredDestroy, std::uint64_t frameSerial);

    /// Number of swapchain slots currently holding an active depth-stencil attachment.
    [[nodiscard]] std::size_t activeDepthAttachmentCount() const noexcept;

    /// Release all GPU resources held by this swapchain.
    void reset();

    [[nodiscard]] bool isValid() const noexcept
    {
        return !m_pixelSize.isEmpty() && m_slots[0].renderTarget != nullptr;
    }

    [[nodiscard]] QSize pixelSize() const noexcept
    {
        return m_pixelSize;
    }

    /// Acquire the next swapchain slot in round-robin order.
    [[nodiscard]] Slot* acquireNext() noexcept;

    /// Record @p slotIndex as the most recently presented slot.
    void markPresented(std::size_t slotIndex) noexcept;

    [[nodiscard]] const Slot* lastPresented() const noexcept;

    /// Read the most recently presented slot back into a CPU QImage
    /// (Format_RGBA8888_Premultiplied, top-left origin).
    [[nodiscard]] bool readbackLastPresented(QRhi* rhi, QImage& outImage) const;

private:
    std::array<Slot, BufferCount> m_slots{};
    QSize m_pixelSize;
    std::size_t m_nextAcquire = 0;
    std::size_t m_lastPresented = 0;
    bool m_hasPresented = false;
    std::uint64_t m_nextBufferKey = 1;
};

} // namespace Phosphor
