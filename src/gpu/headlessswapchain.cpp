// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/HeadlessSwapchain.h>

#include <cstring>

namespace Phosphor {

bool HeadlessSwapchain::ensureSize(QRhi* rhi, const QSize& size)
{
    if (!rhi || size.isEmpty()) {
        return false;
    }
    if (m_pixelSize == size && isValid()) {
        return true;
    }

    reset();

    for (std::size_t i = 0; i < BufferCount; ++i) {
        auto tex = std::unique_ptr<QRhiTexture>(rhi->newTexture(
            QRhiTexture::RGBA8, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!tex || !tex->create()) {
            reset();
            return false;
        }

        QRhiTextureRenderTargetDescription rtDesc;
        rtDesc.setColorAttachments({QRhiColorAttachment(tex.get())});
        auto rt = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(rtDesc));
        if (!rt) {
            reset();
            return false;
        }
        // Critical for partial-damage redraws: preserve undamaged pixels in each slot.
        rt->setFlags(QRhiTextureRenderTarget::PreserveColorContents);

        auto rpDesc = std::unique_ptr<QRhiRenderPassDescriptor>(rt->newCompatibleRenderPassDescriptor());
        if (!rpDesc) {
            reset();
            return false;
        }
        rt->setRenderPassDescriptor(rpDesc.get());
        if (!rt->create()) {
            reset();
            return false;
        }

        m_slots[i].index = i;
        m_slots[i].bufferKey = m_nextBufferKey++;
        m_slots[i].texture = std::move(tex);
        m_slots[i].renderPassDesc = std::move(rpDesc);
        m_slots[i].renderTarget = std::move(rt);
    }

    m_pixelSize = size;
    m_nextAcquire = 0;
    m_lastPresented = 0;
    m_hasPresented = false;
    return true;
}

void HeadlessSwapchain::reset()
{
    for (auto& slot : m_slots) {
        slot.renderTarget.reset();
        slot.renderPassDesc.reset();
        slot.texture.reset();
        slot.bufferKey = 0;
        slot.index = 0;
    }
    m_pixelSize = QSize();
    m_nextAcquire = 0;
    m_lastPresented = 0;
    m_hasPresented = false;
}

HeadlessSwapchain::Slot* HeadlessSwapchain::acquireNext() noexcept
{
    if (!isValid()) {
        return nullptr;
    }
    Slot* slot = &m_slots[m_nextAcquire];
    m_nextAcquire = (m_nextAcquire + 1) % BufferCount;
    return slot;
}

void HeadlessSwapchain::markPresented(std::size_t slotIndex) noexcept
{
    if (slotIndex >= BufferCount) {
        return;
    }
    m_lastPresented = slotIndex;
    m_hasPresented = true;
}

const HeadlessSwapchain::Slot* HeadlessSwapchain::lastPresented() const noexcept
{
    if (!isValid() || !m_hasPresented) {
        return nullptr;
    }
    return &m_slots[m_lastPresented];
}

bool HeadlessSwapchain::readbackLastPresented(QRhi* rhi, QImage& outImage) const
{
    const Slot* slot = lastPresented();
    if (!rhi || !slot || !slot->texture) {
        return false;
    }

    QRhiReadbackResult result;
    bool completed = false;
    result.completed = [&completed]() {
        completed = true;
    };

    QRhiCommandBuffer* cb = nullptr;
    if (rhi->beginOffscreenFrame(&cb) != QRhi::FrameOpSuccess || !cb) {
        return false;
    }
    QRhiResourceUpdateBatch* batch = rhi->nextResourceUpdateBatch();
    batch->readBackTexture(QRhiReadbackDescription(slot->texture.get()), &result);
    cb->resourceUpdate(batch);
    rhi->endOffscreenFrame();
    rhi->finish();

    if (!completed || result.pixelSize.isEmpty()) {
        return false;
    }

    const int width = result.pixelSize.width();
    const int height = result.pixelSize.height();
    const qsizetype rowBytes = static_cast<qsizetype>(width) * 4;
    if (result.data.size() < rowBytes * height) {
        return false;
    }

    QImage img(width, height, QImage::Format_RGBA8888_Premultiplied);
    const char* src = result.data.constData();
    const bool flipY = rhi->isYUpInFramebuffer();
    for (int y = 0; y < height; ++y) {
        const int srcRow = flipY ? (height - 1 - y) : y;
        std::memcpy(img.scanLine(y), src + static_cast<qsizetype>(srcRow) * rowBytes,
                    static_cast<std::size_t>(rowBytes));
    }

    outImage = std::move(img);
    return true;
}

} // namespace Phosphor
