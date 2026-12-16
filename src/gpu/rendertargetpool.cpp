// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/RenderTargetPool.h>

namespace Phosphor {

void RenderTargetPool::retireEntryResources(PooledRenderTarget& entry, std::uint64_t frameSerial,
                                            DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                                            void* retireUserData)
{
    if (retireCb && entry.texture) {
        retireCb(retireUserData, entry.texture.get());
    }
    if (deferredDestroy) {
        // Retire renderTarget, renderPassDesc, then texture in dependency order.
        if (entry.renderTarget) {
            deferredDestroy->enqueue(std::move(entry.renderTarget), frameSerial);
        }
        if (entry.renderPassDesc) {
            deferredDestroy->enqueue(std::move(entry.renderPassDesc), frameSerial);
        }
        if (entry.texture) {
            deferredDestroy->enqueue(std::move(entry.texture), frameSerial);
        }
        return;
    }
    entry.renderTarget.reset();
    entry.renderPassDesc.reset();
    entry.texture.reset();
}

bool RenderTargetPool::createTargetResources(QRhi* rhi, PooledRenderTarget& entry, const QSize& size,
                                             QRhiTexture::Format format, bool preserveContents,
                                             std::uint64_t frameSerial, DeferredDestroyQueue* deferredDestroy,
                                             RetireTextureCallback retireCb, void* retireUserData)
{
    auto texture = std::unique_ptr<QRhiTexture>(
        rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!texture || !texture->create()) {
        return false;
    }

    QRhiTextureRenderTargetDescription desc{QRhiColorAttachment(texture.get())};
    // Pooled offscreen targets clear to each pass's clearColor on beginPass()
    // unless PreserveColorContents is enabled via preserveContents.
    auto renderTarget = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(desc));
    if (!renderTarget) {
        return false;
    }
    if (preserveContents) {
        renderTarget->setFlags(QRhiTextureRenderTarget::PreserveColorContents);
    }
    auto renderPassDesc = std::unique_ptr<QRhiRenderPassDescriptor>(renderTarget->newCompatibleRenderPassDescriptor());
    if (!renderPassDesc) {
        return false;
    }
    renderTarget->setRenderPassDescriptor(renderPassDesc.get());
    if (!renderTarget->create()) {
        return false;
    }

    retireEntryResources(entry, frameSerial, deferredDestroy, retireCb, retireUserData);
    entry.pixelSize = size;
    entry.format = format;
    entry.preserveContents = preserveContents;
    entry.renderTarget = std::move(renderTarget);
    entry.renderPassDesc = std::move(renderPassDesc);
    entry.texture = std::move(texture);
    ++m_allocationCount;
    return true;
}

PooledRenderTarget* RenderTargetPool::acquire(QRhi* rhi, const QSize& size, QRhiTexture::Format format,
                                              std::uint64_t frameSerial, bool preserveContents)
{
    if (!rhi || size.width() <= 0 || size.height() <= 0) {
        return nullptr;
    }

    for (auto& entry : m_targets) {
        if (!entry->inUse && !entry->cacheKey.isValid() && entry->pixelSize == size && entry->format == format
            && entry->preserveContents == preserveContents) {
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            return entry.get();
        }
    }

    auto entry = std::make_unique<PooledRenderTarget>();
    entry->id = m_nextId++;
    if (!createTargetResources(rhi, *entry, size, format, preserveContents, frameSerial, nullptr, nullptr, nullptr)) {
        return nullptr;
    }

    entry->inUse = true;
    entry->lastUsedFrame = frameSerial;
    PooledRenderTarget* const ptr = entry.get();
    m_targets.push_back(std::move(entry));
    return ptr;
}

PooledRenderTarget* RenderTargetPool::acquireKeyed(QRhi* rhi, OffscreenCacheKey key, const QSize& size,
                                                   QRhiTexture::Format format, std::uint64_t frameSerial,
                                                   bool preserveContents, DeferredDestroyQueue* deferredDestroy,
                                                   RetireTextureCallback retireCb, void* retireUserData)
{
    if (!rhi || size.width() <= 0 || size.height() <= 0) {
        return nullptr;
    }
    if (!key.isValid()) {
        return acquire(rhi, size, format, frameSerial, preserveContents);
    }

    // Pass 1: Look for an exact unused match for this (node, output) key.
    for (auto& entry : m_targets) {
        if (!entry->inUse && entry->cacheKey == key && entry->pixelSize == size && entry->format == format
            && entry->preserveContents == preserveContents) {
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            return entry.get();
        }
    }

    // Pass 2: When the same (node, output) changes size or format, reallocate in place without leaking another slot.
    for (auto& entry : m_targets) {
        if (!entry->inUse && entry->cacheKey == key) {
            if (!createTargetResources(rhi, *entry, size, format, preserveContents, frameSerial, deferredDestroy,
                                       retireCb, retireUserData)) {
                return nullptr;
            }
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            return entry.get();
        }
    }

    auto entry = std::make_unique<PooledRenderTarget>();
    entry->id = m_nextId++;
    entry->cacheKey = key;
    if (!createTargetResources(rhi, *entry, size, format, preserveContents, frameSerial, deferredDestroy, retireCb,
                               retireUserData)) {
        return nullptr;
    }

    entry->inUse = true;
    entry->lastUsedFrame = frameSerial;
    PooledRenderTarget* const ptr = entry.get();
    m_targets.push_back(std::move(entry));
    return ptr;
}

void RenderTargetPool::endFrame(std::uint64_t frameSerial, std::uint64_t maxIdleFrames,
                                DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                                void* retireUserData)
{
    std::size_t write = 0;
    for (std::size_t i = 0; i < m_targets.size(); ++i) {
        m_targets[i]->inUse = false;
        if (frameSerial > m_targets[i]->lastUsedFrame + maxIdleFrames) {
            retireEntryResources(*m_targets[i], frameSerial, deferredDestroy, retireCb, retireUserData);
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

void RenderTargetPool::clear(RetireTextureCallback retireCb, void* retireUserData)
{
    if (retireCb) {
        for (auto& entry : m_targets) {
            if (entry && entry->texture) {
                retireCb(retireUserData, entry->texture.get());
            }
        }
    }
    m_targets.clear();
}

std::size_t RenderTargetPool::keyedCount() const noexcept
{
    std::size_t count = 0;
    for (const auto& entry : m_targets) {
        if (entry && entry->cacheKey.isValid()) {
            ++count;
        }
    }
    return count;
}

bool RenderTargetPool::hasKeyedTarget(OffscreenCacheKey key) const noexcept
{
    if (!key.isValid()) {
        return false;
    }
    for (const auto& entry : m_targets) {
        if (entry && entry->cacheKey == key) {
            return true;
        }
    }
    return false;
}

} // namespace Phosphor
