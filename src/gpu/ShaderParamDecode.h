// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ShaderParamBlock.h>

#include <QHash>
#include <QString>
#include <QVariantMap>

#include <cstdint>

namespace Phosphor {

class UserTextureCache;

/// One user texture of a resolved pack stage: the file, the wrap mode, and the key of the two in the
/// handle cache of its controller. Built once when the stage resolves, so a frame builds no string.
/// An empty path binds nothing.
struct PackTextureRef
{
    QString path;
    QString wrap;
    QString cacheKey;

    void set(const QString& filePath, const QString& wrapMode)
    {
        path = filePath;
        wrap = wrapMode;
        cacheKey = filePath.isEmpty() ? QString() : filePath + QLatin1Char('|') + wrapMode;
    }
};

/// Decode the map that a shader registry translates friendly parameters into (keys `customParams<1..8>_<x|y|z|w>`
/// and `customColor<1..16>`) into a ShaderParamBlock. Call it when a stage resolves, never per frame.
[[nodiscard]] ShaderParamBlock decodeShaderParamBlock(const QVariantMap& translated);

/// The handle that @p handles holds for @p cacheKey, or 0. The texture cache evicts its least recently
/// used entries, and a handle of an evicted entry binds nothing: such a handle is dropped here and
/// reads as 0, so the caller loads the file again.
[[nodiscard]] std::uint64_t cachedPackTexture(const UserTextureCache& cache, QHash<QString, std::uint64_t>& handles,
                                              const QString& cacheKey);

/// cachedPackTexture(), and on 0 load @p path into @p cache and remember the new handle. 0 when the
/// file cannot be loaded.
[[nodiscard]] std::uint64_t acquirePackTexture(UserTextureCache& cache, QHash<QString, std::uint64_t>& handles,
                                               const QString& cacheKey, const QString& path, const QString& wrap);

} // namespace Phosphor
