// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/RenderTargetPool.h>

namespace Phosphor {

PooledRenderTarget* RenderTargetPool::acquire(QRhi* rhi, const QSize& size, QRhiTexture::Format format,
                                              std::uint64_t frameSerial, bool preserveContents)
{
    if (!rhi || size.width() <= 0 || size.height() <= 0) {
        return nullptr;
    }

    for (auto& entry : m_targets) {
        if (!entry->inUse && entry->pixelSize == size && entry->format == format
            && entry->preserveContents == preserveContents) {
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            return entry.get();
        }
    }

    auto entry = std::make_unique<PooledRenderTarget>();
    entry->id = m_nextId++;
    entry->pixelSize = size;
    entry->format = format;
    entry->preserveContents = preserveContents;
    entry->texture.reset(
        rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!entry->texture || !entry->texture->create()) {
        return nullptr;
    }

    QRhiTextureRenderTargetDescription desc{QRhiColorAttachment(entry->texture.get())};
    // Pooled offscreen targets clear to each pass's clearColor on beginPass()
    // unless PreserveColorContents is enabled via preserveContents.
    entry->renderTarget.reset(rhi->newTextureRenderTarget(desc));
    if (preserveContents) {
        entry->renderTarget->setFlags(QRhiTextureRenderTarget::PreserveColorContents);
    }
    entry->renderPassDesc.reset(entry->renderTarget->newCompatibleRenderPassDescriptor());
    entry->renderTarget->setRenderPassDescriptor(entry->renderPassDesc.get());
    if (!entry->renderTarget->create()) {
        return nullptr;
    }

    entry->inUse = true;
    entry->lastUsedFrame = frameSerial;
    PooledRenderTarget* const ptr = entry.get();
    m_targets.push_back(std::move(entry));
    return ptr;
}

void RenderTargetPool::endFrame(std::uint64_t frameSerial, std::uint64_t maxIdleFrames)
{
    std::size_t write = 0;
    for (std::size_t i = 0; i < m_targets.size(); ++i) {
        m_targets[i]->inUse = false;
        if (frameSerial > m_targets[i]->lastUsedFrame + maxIdleFrames) {
            m_targets[i].reset();
        } else {
            if (write != i) {
                m_targets[write] = std::move(m_targets[i]);
            }
            ++write;
        }
    }
    m_targets.resize(write);
}

void RenderTargetPool::clear()
{
    m_targets.clear();
}

} // namespace Phosphor
