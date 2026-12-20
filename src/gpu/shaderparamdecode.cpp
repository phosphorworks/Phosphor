// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/ShaderParamDecode.h>

#include <gpu/UserTextureCache.h>

#include <QColor>
#include <QString>

#include <array>
#include <cmath>

namespace Phosphor {

namespace {

struct ParamKeys
{
    std::array<QString, ShaderParamBlock::kParamVectors * ShaderParamBlock::kParamComponents> params;
    std::array<QString, ShaderParamBlock::kColors> colors;
};

const ParamKeys& paramKeys()
{
    static const ParamKeys keys = [] {
        static constexpr std::array<QLatin1StringView, ShaderParamBlock::kParamComponents> kSwizzles{
            QLatin1StringView("x"),
            QLatin1StringView("y"),
            QLatin1StringView("z"),
            QLatin1StringView("w"),
        };
        ParamKeys out;
        for (std::size_t vec = 0; vec < ShaderParamBlock::kParamVectors; ++vec) {
            for (std::size_t comp = 0; comp < ShaderParamBlock::kParamComponents; ++comp) {
                out.params[vec * ShaderParamBlock::kParamComponents + comp] =
                    QStringLiteral("customParams%1_%2").arg(vec + 1).arg(kSwizzles[comp]);
            }
        }
        for (std::size_t idx = 0; idx < ShaderParamBlock::kColors; ++idx) {
            out.colors[idx] = QStringLiteral("customColor%1").arg(idx + 1);
        }
        return out;
    }();
    return keys;
}

} // namespace

ShaderParamBlock decodeShaderParamBlock(const QVariantMap& translated)
{
    ShaderParamBlock block;
    if (translated.isEmpty()) {
        return block;
    }
    const ParamKeys& keys = paramKeys();
    for (std::size_t slot = 0; slot < keys.params.size(); ++slot) {
        const auto it = translated.constFind(keys.params[slot]);
        if (it == translated.constEnd()) {
            continue;
        }
        bool ok = false;
        const float v = it.value().toFloat(&ok);
        if (ok && std::isfinite(v)) {
            block.params[slot / ShaderParamBlock::kParamComponents][slot % ShaderParamBlock::kParamComponents] = v;
            block.paramMask |= std::uint32_t{1} << slot;
        }
    }
    for (std::size_t idx = 0; idx < keys.colors.size(); ++idx) {
        const auto it = translated.constFind(keys.colors[idx]);
        if (it == translated.constEnd()) {
            continue;
        }
        const QColor c = it.value().value<QColor>();
        if (c.isValid()) {
            block.colors[idx] = {
                static_cast<float>(c.redF()),
                static_cast<float>(c.greenF()),
                static_cast<float>(c.blueF()),
                static_cast<float>(c.alphaF()),
            };
            block.colorMask = static_cast<std::uint16_t>(block.colorMask | (std::uint16_t{1} << idx));
        }
    }
    return block;
}

std::uint64_t cachedPackTexture(const UserTextureCache& cache, QHash<QString, std::uint64_t>& handles,
                                const QString& cacheKey)
{
    const auto it = handles.constFind(cacheKey);
    if (it == handles.constEnd()) {
        return 0;
    }
    if (!cache.contains(it.value())) {
        handles.erase(it);
        return 0;
    }
    return it.value();
}

std::uint64_t acquirePackTexture(UserTextureCache& cache, QHash<QString, std::uint64_t>& handles,
                                 const QString& cacheKey, const QString& path, const QString& wrap)
{
    std::uint64_t handle = cachedPackTexture(cache, handles, cacheKey);
    if (handle == 0) {
        handle = cache.acquireFromFile(path, wrap);
        if (handle != 0) {
            handles.insert(cacheKey, handle);
        }
    }
    return handle;
}

} // namespace Phosphor
