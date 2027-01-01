// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/RenderTargetPool.h>

#include <algorithm>

namespace Phosphor {

std::uint64_t estimatedTextureBytes(const QSize& size, QRhiTexture::Format format) noexcept
{
    if (size.width() <= 0 || size.height() <= 0) {
        return 0;
    }
    std::uint64_t bytesPerPixel = 4;
    switch (format) {
    case QRhiTexture::R8:
    case QRhiTexture::RED_OR_ALPHA8:
        bytesPerPixel = 1;
        break;
    case QRhiTexture::RG8:
    case QRhiTexture::R16:
    case QRhiTexture::R16F:
    case QRhiTexture::D16:
        bytesPerPixel = 2;
        break;
    case QRhiTexture::RGBA16F:
        bytesPerPixel = 8;
        break;
    case QRhiTexture::RGBA32F:
        bytesPerPixel = 16;
        break;
    default:
        break;
    }
    return static_cast<std::uint64_t>(size.width()) * static_cast<std::uint64_t>(size.height()) * bytesPerPixel;
}

void RenderTargetPool::retireEntryResources(PooledRenderTarget& entry, std::uint64_t frameSerial,
                                            DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                                            void* retireUserData)
{
    if (retireCb && entry.texture) {
        retireCb(retireUserData, entry.texture.get());
    }
    entry.withDepth = false;
    if (deferredDestroy) {
        // Retire resume and primary targets, descriptors, depthStencil, then texture in dependency order.
        if (entry.depthResumeRenderTarget) {
            deferredDestroy->enqueue(std::move(entry.depthResumeRenderTarget), frameSerial);
        }
        if (entry.depthResumeRenderPassDesc) {
            deferredDestroy->enqueue(std::move(entry.depthResumeRenderPassDesc), frameSerial);
        }
        if (entry.renderTarget) {
            deferredDestroy->enqueue(std::move(entry.renderTarget), frameSerial);
        }
        if (entry.renderPassDesc) {
            deferredDestroy->enqueue(std::move(entry.renderPassDesc), frameSerial);
        }
        if (entry.depthStencil) {
            deferredDestroy->enqueue(std::move(entry.depthStencil), frameSerial);
        }
        if (entry.texture) {
            deferredDestroy->enqueue(std::move(entry.texture), frameSerial);
        }
        return;
    }
    entry.depthResumeRenderTarget.reset();
    entry.depthResumeRenderPassDesc.reset();
    entry.renderTarget.reset();
    entry.renderPassDesc.reset();
    entry.depthStencil.reset();
    entry.texture.reset();
}

bool RenderTargetPool::createTargetResources(QRhi* rhi, PooledRenderTarget& entry, const QSize& size,
                                             QRhiTexture::Format format, bool preserveContents, bool withDepth,
                                             std::uint64_t frameSerial, DeferredDestroyQueue* deferredDestroy,
                                             RetireTextureCallback retireCb, void* retireUserData)
{
    auto texture = std::unique_ptr<QRhiTexture>(
        rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!texture || !texture->create()) {
        return false;
    }

    std::unique_ptr<QRhiRenderBuffer> depthStencil;
    QRhiTextureRenderTargetDescription desc{QRhiColorAttachment(texture.get())};
    if (withDepth) {
        depthStencil.reset(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, size, 1));
        if (!depthStencil || !depthStencil->create()) {
            return false;
        }
        desc.setDepthStencilBuffer(depthStencil.get());
    }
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

    std::unique_ptr<QRhiTextureRenderTarget> depthResumeRenderTarget;
    std::unique_ptr<QRhiRenderPassDescriptor> depthResumeRenderPassDesc;
    if (withDepth && preserveContents) {
        depthResumeRenderTarget.reset(rhi->newTextureRenderTarget(desc));
        if (!depthResumeRenderTarget) {
            return false;
        }
        depthResumeRenderTarget->setFlags(QRhiTextureRenderTarget::PreserveColorContents
                                          | QRhiTextureRenderTarget::PreserveDepthStencilContents);
        depthResumeRenderPassDesc.reset(depthResumeRenderTarget->newCompatibleRenderPassDescriptor());
        if (!depthResumeRenderPassDesc) {
            return false;
        }
        depthResumeRenderTarget->setRenderPassDescriptor(depthResumeRenderPassDesc.get());
        if (!depthResumeRenderTarget->create()) {
            return false;
        }
    }

    retireEntryResources(entry, frameSerial, deferredDestroy, retireCb, retireUserData);
    entry.pixelSize = size;
    entry.format = format;
    entry.preserveContents = preserveContents;
    entry.withDepth = withDepth;
    entry.depthResumeRenderTarget = std::move(depthResumeRenderTarget);
    entry.depthResumeRenderPassDesc = std::move(depthResumeRenderPassDesc);
    entry.renderTarget = std::move(renderTarget);
    entry.renderPassDesc = std::move(renderPassDesc);
    entry.depthStencil = std::move(depthStencil);
    entry.texture = std::move(texture);
    ++m_allocationCount;
    return true;
}

PooledRenderTarget* RenderTargetPool::acquire(QRhi* rhi, const QSize& size, QRhiTexture::Format format,
                                              std::uint64_t frameSerial, bool preserveContents, bool withDepth)
{
    if (!rhi || size.width() <= 0 || size.height() <= 0) {
        return nullptr;
    }

    for (auto& entry : m_targets) {
        if (!entry->inUse && !entry->cacheKey.isValid() && entry->pixelSize == size && entry->format == format
            && entry->preserveContents == preserveContents && entry->withDepth == withDepth) {
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            entry->lastUsedMs = m_nowMs;
            return entry.get();
        }
    }

    auto entry = std::make_unique<PooledRenderTarget>();
    entry->id = m_nextId++;
    if (!createTargetResources(rhi, *entry, size, format, preserveContents, withDepth, frameSerial, nullptr, nullptr,
                               nullptr)) {
        return nullptr;
    }

    entry->inUse = true;
    entry->lastUsedFrame = frameSerial;
    entry->lastUsedMs = m_nowMs;
    PooledRenderTarget* const ptr = entry.get();
    m_targets.push_back(std::move(entry));
    return ptr;
}

PooledRenderTarget* RenderTargetPool::acquireKeyed(QRhi* rhi, OffscreenCacheKey key, const QSize& size,
                                                   QRhiTexture::Format format, std::uint64_t frameSerial,
                                                   bool preserveContents, DeferredDestroyQueue* deferredDestroy,
                                                   RetireTextureCallback retireCb, void* retireUserData, bool withDepth)
{
    if (!rhi || size.width() <= 0 || size.height() <= 0) {
        return nullptr;
    }
    if (!key.isValid()) {
        return acquire(rhi, size, format, frameSerial, preserveContents, withDepth);
    }

    // Pass 1: Look for an exact unused match for this (node, output) key.
    for (auto& entry : m_targets) {
        if (!entry->inUse && entry->cacheKey == key && entry->pixelSize == size && entry->format == format
            && entry->preserveContents == preserveContents && entry->withDepth == withDepth) {
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            entry->lastUsedMs = m_nowMs;
            return entry.get();
        }
    }

    // Pass 2: When the same (node, output) changes size, format, or depth attachment, reallocate in place.
    for (auto& entry : m_targets) {
        if (!entry->inUse && entry->cacheKey == key) {
            if (!createTargetResources(rhi, *entry, size, format, preserveContents, withDepth, frameSerial,
                                       deferredDestroy, retireCb, retireUserData)) {
                return nullptr;
            }
            entry->inUse = true;
            entry->lastUsedFrame = frameSerial;
            entry->lastUsedMs = m_nowMs;
            return entry.get();
        }
    }

    auto entry = std::make_unique<PooledRenderTarget>();
    entry->id = m_nextId++;
    entry->cacheKey = key;
    if (!createTargetResources(rhi, *entry, size, format, preserveContents, withDepth, frameSerial, deferredDestroy,
                               retireCb, retireUserData)) {
        return nullptr;
    }

    entry->inUse = true;
    entry->lastUsedFrame = frameSerial;
    entry->lastUsedMs = m_nowMs;
    PooledRenderTarget* const ptr = entry.get();
    m_targets.push_back(std::move(entry));
    return ptr;
}

void RenderTargetPool::release(PooledRenderTarget* target) noexcept
{
    if (target) {
        target->inUse = false;
    }
}

void RenderTargetPool::endFrame(std::uint64_t frameSerial, std::uint64_t maxIdleFrames,
                                DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                                void* retireUserData)
{
    std::size_t write = 0;
    for (std::size_t i = 0; i < m_targets.size(); ++i) {
        m_targets[i]->inUse = false;
        const bool idleDepth = m_targets[i]->withDepth && (frameSerial > m_targets[i]->lastUsedFrame);
        const bool expiredColor = frameSerial > m_targets[i]->lastUsedFrame + maxIdleFrames;
        if (idleDepth || expiredColor) {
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

std::size_t RenderTargetPool::expireIdle(std::uint32_t nowMs, std::uint32_t maxIdleMs, std::uint64_t frameSerial,
                                         std::span<const OutputSceneFrame> lastSceneFrames,
                                         DeferredDestroyQueue* deferredDestroy, RetireTextureCallback retireCb,
                                         void* retireUserData)
{
    // A target of the last scene frame of an output is still current: the next frame of that output
    // can sample it again. With no scene frame on record, only the idle time counts.
    const auto isCurrent = [&](const PooledRenderTarget& entry) {
        return std::any_of(lastSceneFrames.begin(), lastSceneFrames.end(), [&](const OutputSceneFrame& scene) {
            // A keyed target is the cache of one node on one output. It is current when the last
            // scene frame of its output used it, and also when a later frame did (">="): the only
            // later user is a capture of the same output, which draws the same scene, so the next
            // scene frame takes the target back as it is. "==" would retire it and make the next
            // frame render the node again for nothing.
            // An unkeyed target is current only for the exact frame that used it: a target of a
            // frame between two scene frames, or of a capture after them, has no user left.
            return entry.cacheKey.isValid()
                ? scene.output == entry.cacheKey.output && entry.lastUsedFrame >= scene.frameSerial
                : entry.lastUsedFrame == scene.frameSerial;
        });
    };
    std::size_t write = 0;
    for (std::size_t i = 0; i < m_targets.size(); ++i) {
        PooledRenderTarget& entry = *m_targets[i];
        const bool usedByLastFrame = isCurrent(entry);
        const bool idleTooLong = static_cast<std::uint32_t>(nowMs - entry.lastUsedMs) > maxIdleMs;
        if (!entry.inUse && !usedByLastFrame && idleTooLong) {
            retireEntryResources(entry, frameSerial, deferredDestroy, retireCb, retireUserData);
            m_targets[i].reset();
        } else {
            if (write != i) {
                m_targets[write] = std::move(m_targets[i]);
            }
            ++write;
        }
    }
    const std::size_t retired = m_targets.size() - write;
    m_targets.resize(write);
    return retired;
}

void RenderTargetPool::evictUnusedDepthTargets(std::uint64_t frameSerial, DeferredDestroyQueue* deferredDestroy,
                                               RetireTextureCallback retireCb, void* retireUserData)
{
    std::size_t write = 0;
    for (std::size_t i = 0; i < m_targets.size(); ++i) {
        if (!m_targets[i]->inUse && m_targets[i]->withDepth) {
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

std::uint64_t RenderTargetPool::estimatedBytes() const noexcept
{
    std::uint64_t bytes = 0;
    for (const auto& entry : m_targets) {
        if (!entry || !entry->texture) {
            continue;
        }
        bytes += estimatedTextureBytes(entry->pixelSize, entry->format);
        if (entry->depthStencil) {
            bytes += estimatedTextureBytes(entry->pixelSize, QRhiTexture::D24S8);
        }
    }
    return bytes;
}

std::size_t RenderTargetPool::depthAttachmentCount() const noexcept
{
    std::size_t count = 0;
    for (const auto& entry : m_targets) {
        if (entry && entry->withDepth && entry->depthStencil) {
            ++count;
        }
    }
    return count;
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
