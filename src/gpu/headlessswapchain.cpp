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

bool HeadlessSwapchain::ensureSlotDepth(QRhi* rhi, Slot& slot, bool withResume)
{
    if (!rhi || !slot.texture || m_pixelSize.isEmpty()) {
        return false;
    }

    if (!slot.depthStencil || !slot.depthRenderPassDesc || !slot.depthRenderTarget) {
        auto depth =
            std::unique_ptr<QRhiRenderBuffer>(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, m_pixelSize, 1));
        if (!depth || !depth->create()) {
            return false;
        }

        QRhiTextureRenderTargetDescription rtDesc;
        rtDesc.setColorAttachments({QRhiColorAttachment(slot.texture.get())});
        rtDesc.setDepthStencilBuffer(depth.get());
        auto rt = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(rtDesc));
        if (!rt) {
            return false;
        }
        // Preserve color for partial damage while letting beginPass() clear depth to 1.0.
        rt->setFlags(QRhiTextureRenderTarget::PreserveColorContents);

        auto rpDesc = std::unique_ptr<QRhiRenderPassDescriptor>(rt->newCompatibleRenderPassDescriptor());
        if (!rpDesc) {
            return false;
        }
        rt->setRenderPassDescriptor(rpDesc.get());
        if (!rt->create()) {
            return false;
        }

        slot.depthResumeRenderTarget.reset();
        slot.depthResumeRenderPassDesc.reset();
        slot.depthStencil = std::move(depth);
        slot.depthRenderPassDesc = std::move(rpDesc);
        slot.depthRenderTarget = std::move(rt);
    }

    if (withResume && (!slot.depthResumeRenderTarget || !slot.depthResumeRenderPassDesc)) {
        QRhiTextureRenderTargetDescription resumeDesc;
        resumeDesc.setColorAttachments({QRhiColorAttachment(slot.texture.get())});
        resumeDesc.setDepthStencilBuffer(slot.depthStencil.get());
        auto resumeRt = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(resumeDesc));
        if (!resumeRt) {
            return false;
        }
        resumeRt->setFlags(QRhiTextureRenderTarget::PreserveColorContents
                           | QRhiTextureRenderTarget::PreserveDepthStencilContents);

        auto resumeRpDesc = std::unique_ptr<QRhiRenderPassDescriptor>(resumeRt->newCompatibleRenderPassDescriptor());
        if (!resumeRpDesc) {
            return false;
        }
        resumeRt->setRenderPassDescriptor(resumeRpDesc.get());
        if (!resumeRt->create()) {
            return false;
        }

        slot.depthResumeRenderPassDesc = std::move(resumeRpDesc);
        slot.depthResumeRenderTarget = std::move(resumeRt);
    }

    return true;
}

void HeadlessSwapchain::releaseSlotDepth(Slot& slot, DeferredDestroyQueue* deferredDestroy, std::uint64_t frameSerial)
{
    if (!slot.depthResumeRenderTarget && !slot.depthResumeRenderPassDesc && !slot.depthRenderTarget
        && !slot.depthRenderPassDesc && !slot.depthStencil) {
        return;
    }
    if (deferredDestroy) {
        if (slot.depthResumeRenderTarget) {
            deferredDestroy->enqueue(std::move(slot.depthResumeRenderTarget), frameSerial);
        }
        if (slot.depthResumeRenderPassDesc) {
            deferredDestroy->enqueue(std::move(slot.depthResumeRenderPassDesc), frameSerial);
        }
        if (slot.depthRenderTarget) {
            deferredDestroy->enqueue(std::move(slot.depthRenderTarget), frameSerial);
        }
        if (slot.depthRenderPassDesc) {
            deferredDestroy->enqueue(std::move(slot.depthRenderPassDesc), frameSerial);
        }
        if (slot.depthStencil) {
            deferredDestroy->enqueue(std::move(slot.depthStencil), frameSerial);
        }
        return;
    }
    slot.depthResumeRenderTarget.reset();
    slot.depthResumeRenderPassDesc.reset();
    slot.depthRenderTarget.reset();
    slot.depthRenderPassDesc.reset();
    slot.depthStencil.reset();
}

void HeadlessSwapchain::releaseAllDepth(DeferredDestroyQueue* deferredDestroy, std::uint64_t frameSerial)
{
    for (auto& slot : m_slots) {
        releaseSlotDepth(slot, deferredDestroy, frameSerial);
    }
}

std::size_t HeadlessSwapchain::activeDepthAttachmentCount() const noexcept
{
    std::size_t count = 0;
    for (const auto& slot : m_slots) {
        if (slot.depthStencil) {
            ++count;
        }
    }
    return count;
}

void HeadlessSwapchain::reset()
{
    for (auto& slot : m_slots) {
        slot.depthResumeRenderTarget.reset();
        slot.depthResumeRenderPassDesc.reset();
        slot.depthRenderTarget.reset();
        slot.depthRenderPassDesc.reset();
        slot.depthStencil.reset();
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
