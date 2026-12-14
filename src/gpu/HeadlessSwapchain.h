// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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
    };

    HeadlessSwapchain() = default;
    ~HeadlessSwapchain() = default;

    HeadlessSwapchain(const HeadlessSwapchain&) = delete;
    HeadlessSwapchain& operator=(const HeadlessSwapchain&) = delete;

    /// Ensure the 3 swapchain slots exist with @p size. Returns false on failure.
    [[nodiscard]] bool ensureSize(QRhi* rhi, const QSize& size);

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
