// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/UserTextureCache.h>

#include <PhosphorRendering/ShaderPass.h>

#include <QFileInfo>
#include <QImageReader>

#include <algorithm>
#include <limits>

namespace Phosphor {

namespace {

[[nodiscard]] QString canonicalOrAbsolute(const QString& path)
{
    if (path.isEmpty()) {
        return {};
    }
    const QFileInfo fi(path);
    const QString canon = fi.canonicalFilePath();
    return canon.isEmpty() ? fi.absoluteFilePath() : canon;
}

[[nodiscard]] QImage loadRgbaImage(const QString& path)
{
    QImageReader reader(path);
    reader.setAutoTransform(true);
    QImage img = reader.read();
    if (img.isNull()) {
        return {};
    }
    if (img.format() != QImage::Format_RGBA8888_Premultiplied) {
        img = img.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    }
    return img;
}

} // namespace

UserTextureCache::UserTextureCache(std::size_t maxBytes, std::size_t maxEntries)
    : m_maxBytes(std::max<std::size_t>(1024u, maxBytes))
    , m_maxEntries(std::max<std::size_t>(1u, maxEntries))
{
}

UserTextureCache::~UserTextureCache()
{
    clear();
}

std::uint64_t UserTextureCache::acquireFromFile(const QString& filePath, const QString& wrapMode)
{
    const QString canon = canonicalOrAbsolute(filePath);
    if (canon.isEmpty()) {
        return 0;
    }
    const QString normWrap = PhosphorRendering::ShaderPass::normalizeWrapMode(wrapMode);
    const QString key = QStringLiteral("file:") + canon + QLatin1Char('|') + normWrap;

    if (const auto it = m_keyToHandle.find(key); it != m_keyToHandle.end()) {
        if (const auto eit = m_entries.find(it->second); eit != m_entries.end()) {
            eit->second.lastUsedTick = m_lruClock++;
            return eit->first;
        }
        m_keyToHandle.erase(it);
    }

    QImage img = loadRgbaImage(canon);
    if (img.isNull()) {
        return 0;
    }

    const std::uint64_t handle = m_nextHandle++;
    Entry entry;
    entry.handle = handle;
    entry.key = key;
    entry.filePath = canon;
    entry.wrapMode = normWrap;
    entry.image = std::move(img);
    entry.lastUsedTick = m_lruClock++;
    entry.dirty = true;

    m_keyToHandle.emplace(key, handle);
    m_entries.emplace(handle, std::move(entry));
    return handle;
}

std::uint64_t UserTextureCache::acquireFromImage(const QString& key, const QImage& image, const QString& wrapMode)
{
    if (key.isEmpty() || image.isNull()) {
        return 0;
    }
    const QString normWrap = PhosphorRendering::ShaderPass::normalizeWrapMode(wrapMode);
    const QString fullKey = QStringLiteral("img:") + key + QLatin1Char('|') + normWrap;
    QImage converted = (image.format() == QImage::Format_RGBA8888_Premultiplied)
        ? image
        : image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);

    if (const auto it = m_keyToHandle.find(fullKey); it != m_keyToHandle.end()) {
        if (const auto eit = m_entries.find(it->second); eit != m_entries.end()) {
            eit->second.image = std::move(converted);
            eit->second.dirty = true;
            eit->second.lastUsedTick = m_lruClock++;
            return eit->first;
        }
        m_keyToHandle.erase(it);
    }

    const std::uint64_t handle = m_nextHandle++;
    Entry entry;
    entry.handle = handle;
    entry.key = fullKey;
    entry.wrapMode = normWrap;
    entry.image = std::move(converted);
    entry.lastUsedTick = m_lruClock++;
    entry.dirty = true;

    m_keyToHandle.emplace(fullKey, handle);
    m_entries.emplace(handle, std::move(entry));
    return handle;
}

void UserTextureCache::touch(std::uint64_t handle, std::uint64_t frameSerial)
{
    if (handle == 0) {
        return;
    }
    if (const auto it = m_entries.find(handle); it != m_entries.end()) {
        it->second.lastUsedTick = m_lruClock++;
        if (frameSerial > it->second.lastUsedFrame) {
            it->second.lastUsedFrame = frameSerial;
        }
    }
}

bool UserTextureCache::uploadDirty(QRhi* rhi, QRhiResourceUpdateBatch* batch, std::uint64_t frameSerial,
                                   DeferredDestroyQueue* deferredDestroy, std::uint64_t completedGpuSerial,
                                   const std::function<void(QRhiTexture*)>& onRetired)
{
    if (!rhi || !batch) {
        return false;
    }
    bool uploadedAny = false;
    const int maxTex = std::max(1, rhi->resourceLimit(QRhi::TextureSizeMax));

    for (auto& [handle, entry] : m_entries) {
        if (!entry.dirty && entry.texture && entry.sampler) {
            continue;
        }
        if (entry.image.isNull() && !entry.filePath.isEmpty()) {
            entry.image = loadRgbaImage(entry.filePath);
        }
        if (entry.image.isNull()) {
            entry.dirty = false;
            continue;
        }

        QImage uploadImg = entry.image;
        if (uploadImg.width() > maxTex || uploadImg.height() > maxTex) {
            uploadImg = uploadImg.scaled(std::min(uploadImg.width(), maxTex), std::min(uploadImg.height(), maxTex),
                                         Qt::KeepAspectRatio, Qt::SmoothTransformation);
            if (uploadImg.format() != QImage::Format_RGBA8888_Premultiplied) {
                uploadImg = uploadImg.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
            }
        }

        const QSize sz = uploadImg.size();
        if (!entry.texture || entry.texture->pixelSize() != sz) {
            auto nextTex =
                std::unique_ptr<QRhiTexture>(rhi->newTexture(QRhiTexture::RGBA8, sz, 1, QRhiTexture::Flags{}));
            if (!nextTex || !nextTex->create()) {
                continue;
            }
            if (entry.texture) {
                if (onRetired) {
                    onRetired(entry.texture.get());
                }
                if (deferredDestroy) {
                    deferredDestroy->enqueue(std::move(entry.texture), frameSerial);
                } else {
                    entry.texture.reset();
                }
            }
            if (entry.gpuBytes > 0 && m_residentGpuBytes >= entry.gpuBytes) {
                m_residentGpuBytes -= entry.gpuBytes;
            }
            entry.texture = std::move(nextTex);
            entry.gpuBytes = static_cast<std::size_t>(sz.width()) * static_cast<std::size_t>(sz.height()) * 4u;
            m_residentGpuBytes += entry.gpuBytes;
        }

        if (!entry.sampler) {
            const QRhiSampler::AddressMode addr = PhosphorRendering::ShaderPass::wrapModeToRhiAddress(entry.wrapMode);
            entry.sampler.reset(
                rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None, addr, addr));
            if (!entry.sampler || !entry.sampler->create()) {
                entry.sampler.reset();
                continue;
            }
        }

        batch->uploadTexture(entry.texture.get(), uploadImg);
        entry.dirty = false;
        entry.lastUsedFrame = frameSerial;
        uploadedAny = true;
    }
    if (uploadedAny) {
        evictIfNeeded(frameSerial, completedGpuSerial, deferredDestroy, onRetired);
    }
    return uploadedAny;
}

ResolvedUserTexture UserTextureCache::resolve(std::uint64_t handle, std::uint64_t frameSerial)
{
    if (handle == 0) {
        return {};
    }
    const auto it = m_entries.find(handle);
    if (it == m_entries.end()) {
        return {};
    }
    Entry& entry = it->second;
    entry.lastUsedTick = m_lruClock++;
    if (frameSerial > entry.lastUsedFrame) {
        entry.lastUsedFrame = frameSerial;
    }
    if (!entry.texture || !entry.sampler) {
        return {};
    }
    return ResolvedUserTexture{entry.texture.get(), entry.sampler.get(), entry.texture->pixelSize()};
}

bool UserTextureCache::invalidatePath(const QString& filePath)
{
    const QString canon = canonicalOrAbsolute(filePath);
    if (canon.isEmpty()) {
        return false;
    }
    bool invalidated = false;
    for (auto& [handle, entry] : m_entries) {
        if (entry.filePath == canon) {
            entry.image = QImage{};
            entry.dirty = true;
            invalidated = true;
        }
    }
    return invalidated;
}

void UserTextureCache::onBeforeDeviceReset()
{
    for (auto& [handle, entry] : m_entries) {
        entry.sampler.reset();
        entry.texture.reset();
        entry.gpuBytes = 0;
        entry.dirty = true;
    }
    m_residentGpuBytes = 0;
}

void UserTextureCache::clear()
{
    m_entries.clear();
    m_keyToHandle.clear();
    m_residentGpuBytes = 0;
}

void UserTextureCache::evictIfNeeded(std::uint64_t currentFrameSerial, std::uint64_t completedGpuSerial,
                                     DeferredDestroyQueue* deferredDestroy,
                                     const std::function<void(QRhiTexture*)>& onRetired)
{
    while (m_entries.size() > m_maxEntries || m_residentGpuBytes > m_maxBytes) {
        std::uint64_t victimHandle = 0;
        std::uint64_t oldestTick = std::numeric_limits<std::uint64_t>::max();
        for (const auto& [handle, entry] : m_entries) {
            // Never evict a texture referenced by the current or any still-in-flight GPU frame.
            if (currentFrameSerial != 0 && entry.lastUsedFrame >= currentFrameSerial) {
                continue;
            }
            if (deferredDestroy && entry.lastUsedFrame > completedGpuSerial) {
                continue;
            }
            if (entry.lastUsedTick < oldestTick) {
                oldestTick = entry.lastUsedTick;
                victimHandle = handle;
            }
        }
        if (victimHandle == 0) {
            break;
        }
        const auto vit = m_entries.find(victimHandle);
        if (vit == m_entries.end()) {
            break;
        }
        if (vit->second.texture && onRetired) {
            onRetired(vit->second.texture.get());
        }
        if (deferredDestroy) {
            if (vit->second.texture) {
                deferredDestroy->enqueue(std::move(vit->second.texture), currentFrameSerial);
            }
            if (vit->second.sampler) {
                deferredDestroy->enqueue(std::move(vit->second.sampler), currentFrameSerial);
            }
        }
        if (vit->second.gpuBytes > 0 && m_residentGpuBytes >= vit->second.gpuBytes) {
            m_residentGpuBytes -= vit->second.gpuBytes;
        }
        m_keyToHandle.erase(vit->second.key);
        m_entries.erase(vit);
        ++m_evictionCount;
    }
}

} // namespace Phosphor
