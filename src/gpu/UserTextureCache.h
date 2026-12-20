// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <gpu/GpuDevice.h>

#include <QImage>
#include <QSize>
#include <QString>

// QRhi: Qt ships the rhi/ headers only in its private include directory, and no public API covers them.
#include <rhi/qrhi.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>

namespace Phosphor {

/// Resolved GPU texture binding returned by UserTextureCache::resolve().
struct ResolvedUserTexture
{
    QRhiTexture* texture = nullptr;
    QRhiSampler* sampler = nullptr;
    QSize pixelSize;
};

/**
 * @brief LRU-cached GPU user texture store for custom shader uTexture1..3 slots.
 *
 * Caches decoded images and their QRhiTexture and QRhiSampler pairs under bounded byte and entry limits.
 * Supports hot-reload path invalidation and recovers from device loss via onBeforeDeviceReset() and uploadDirty().
 */
class UserTextureCache
{
public:
    static constexpr std::size_t kDefaultMaxBytes = 32u * 1024u * 1024u;
    static constexpr std::size_t kDefaultMaxEntries = 64u;

    explicit UserTextureCache(std::size_t maxBytes = kDefaultMaxBytes, std::size_t maxEntries = kDefaultMaxEntries);
    ~UserTextureCache();

    UserTextureCache(const UserTextureCache&) = delete;
    UserTextureCache& operator=(const UserTextureCache&) = delete;
    UserTextureCache(UserTextureCache&&) = delete;
    UserTextureCache& operator=(UserTextureCache&&) = delete;

    /// Acquire or reuse a handle for an image file at @p filePath with normalized @p wrapMode ("clamp", "repeat",
    /// "mirror"). Returns 0 if the file cannot be loaded or decoded.
    [[nodiscard]] std::uint64_t acquireFromFile(const QString& filePath,
                                                const QString& wrapMode = QStringLiteral("repeat"));

    /// Acquire or update a handle for an in-memory @p image keyed by @p key.
    /// Returns 0 if @p key is empty or @p image is null.
    [[nodiscard]] std::uint64_t acquireFromImage(const QString& key, const QImage& image,
                                                 const QString& wrapMode = QStringLiteral("clamp"));

    /// Pin @p handle as used in @p frameSerial before uploadDirty() so active textures are never evicted.
    void touch(std::uint64_t handle, std::uint64_t frameSerial);

    /// Create and upload dirty entries onto @p rhi using @p batch.
    /// Retires replaced or evicted GPU resources through @p deferredDestroy when non-null and notifies @p onRetired.
    bool uploadDirty(QRhi* rhi, QRhiResourceUpdateBatch* batch, std::uint64_t frameSerial,
                     DeferredDestroyQueue* deferredDestroy = nullptr, std::uint64_t completedGpuSerial = 0,
                     const std::function<void(QRhiTexture*)>& onRetired = nullptr);

    /// Resolve a live GPU texture and sampler for @p handle, updating LRU recency.
    /// Never allocates on hit. Returns empty ResolvedUserTexture if unavailable or not uploaded yet.
    [[nodiscard]] ResolvedUserTexture resolve(std::uint64_t handle, std::uint64_t frameSerial);

    /// Mark any file-backed entry matching @p filePath dirty so it reloads from disk.
    bool invalidatePath(const QString& filePath);

    /// Release all QRhiTexture and QRhiSampler resources before QRhi destruction while preserving keys for recovery.
    void onBeforeDeviceReset();

    /// Clear every entry and release all CPU and GPU storage.
    void clear();

    [[nodiscard]] std::size_t entryCount() const noexcept
    {
        return m_entries.size();
    }
    /// True while @p handle names an entry. The cache evicts its least recently used entries, so a
    /// holder of a handle asks this before it trusts the handle, and acquires again on false.
    [[nodiscard]] bool contains(std::uint64_t handle) const noexcept
    {
        return m_entries.find(handle) != m_entries.end();
    }
    [[nodiscard]] std::size_t residentGpuBytes() const noexcept
    {
        return m_residentGpuBytes;
    }
    [[nodiscard]] std::uint64_t evictionCount() const noexcept
    {
        return m_evictionCount;
    }

private:
    struct Entry
    {
        std::uint64_t handle = 0;
        QString key;
        QString filePath;
        QString wrapMode;
        QImage image;
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiSampler> sampler;
        std::size_t gpuBytes = 0;
        std::uint64_t lastUsedTick = 0;
        std::uint64_t lastUsedFrame = 0;
        bool dirty = true;
    };

    void evictIfNeeded(std::uint64_t currentFrameSerial, std::uint64_t completedGpuSerial,
                       DeferredDestroyQueue* deferredDestroy, const std::function<void(QRhiTexture*)>& onRetired);

    std::size_t m_maxBytes = kDefaultMaxBytes;
    std::size_t m_maxEntries = kDefaultMaxEntries;
    std::size_t m_residentGpuBytes = 0;
    std::uint64_t m_nextHandle = 1;
    std::uint64_t m_lruClock = 1;
    std::uint64_t m_evictionCount = 0;

    std::unordered_map<std::uint64_t, Entry> m_entries;
    std::unordered_map<QString, std::uint64_t> m_keyToHandle;
};

} // namespace Phosphor
