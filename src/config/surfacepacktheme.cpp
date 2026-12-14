// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/SurfacePackTheme.h>

#include <PhosphorSurface/SurfaceShaderEffect.h>
#include <PhosphorSurface/SurfaceShaderRegistry.h>

#include <QColor>
#include <QDir>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>

namespace Phosphor {

namespace {

[[nodiscard]] QVariant paramValue(const PhosphorSurfaceShaders::SurfaceShaderEffect& effect,
                                  const QVariantMap& packOverrides, const QVariantMap& flatOverrides,
                                  const QString& paramId)
{
    if (packOverrides.contains(paramId)) {
        return packOverrides.value(paramId);
    }
    if (flatOverrides.contains(paramId) && flatOverrides.value(paramId).metaType().id() != QMetaType::QVariantMap) {
        return flatOverrides.value(paramId);
    }
    for (const auto& p : effect.parameters) {
        if (p.id == paramId) {
            return p.defaultValue;
        }
    }
    return {};
}

[[nodiscard]] bool extractQColor(const QVariant& value, QColor& outColor)
{
    if (value.metaType().id() == QMetaType::QColor) {
        outColor = value.value<QColor>();
    } else if (value.metaType().id() == QMetaType::QString) {
        outColor = QColor(value.toString());
    } else {
        return false;
    }
    return outColor.isValid();
}

[[nodiscard]] bool parseColorRgba(const QVariant& value, std::array<float, 4>& outPremulRgba)
{
    QColor c;
    if (!extractQColor(value, c)) {
        return false;
    }
    const float a = static_cast<float>(c.alphaF());
    outPremulRgba = {
        static_cast<float>(c.redF()) * a,
        static_cast<float>(c.greenF()) * a,
        static_cast<float>(c.blueF()) * a,
        a,
    };
    return true;
}

} // namespace

QStringList defaultSurfacePackSearchPaths()
{
    QStringList dirs;
    const QStringList dataLocations = QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
    for (const QString& base : dataLocations) {
        const QString candidate = QDir(base).filePath(QStringLiteral("phosphor-works/shaders/surface"));
        if (QDir(candidate).exists() && !dirs.contains(candidate)) {
            dirs.append(candidate);
        }
    }
    return dirs;
}

SurfacePackThemeResult resolveDecorationStyleFromSurfacePacks(const QStringList& extraSearchPaths,
                                                              const QString& borderPackId, const QString& shadowPackId,
                                                              const QVariantMap& packParameterOverrides)
{
    SurfacePackThemeResult result;
    DecorationStyle& style = result.style;

    // WatchedDirectorySet::addSearchPaths defaults to LowestPriorityFirst:
    // build [sys-lowest, ..., user, extra...] so user packs override system packs
    // and explicit extraSearchPaths override both.
    QStringList searchPaths = defaultSurfacePackSearchPaths();
    std::reverse(searchPaths.begin(), searchPaths.end());
    for (const QString& p : extraSearchPaths) {
        if (!p.isEmpty() && QDir(p).exists() && !searchPaths.contains(p)) {
            searchPaths.append(p);
        }
    }

    if (searchPaths.isEmpty()) {
        return result;
    }

    PhosphorSurfaceShaders::SurfaceShaderRegistry registry;
    registry.addSearchPaths(searchPaths, PhosphorFsLoader::LiveReload::Off);

    if (!borderPackId.isEmpty() && registry.hasEffect(borderPackId)) {
        const auto borderEff = registry.effect(borderPackId);
        const QVariantMap overrides = packParameterOverrides.value(borderPackId).toMap();
        result.loadedPacks.append(borderPackId);

        if (const QVariant v = paramValue(borderEff, overrides, packParameterOverrides, QStringLiteral("borderWidth"));
            v.isValid()) {
            style.borderWidth = std::clamp<std::int32_t>(v.toInt(), 0, 32);
        }
        bool roundBottom = true;
        if (const QVariant v =
                paramValue(borderEff, overrides, packParameterOverrides, QStringLiteral("roundBottomCorners"));
            v.isValid()) {
            roundBottom = v.toBool();
        }
        if (const QVariant v = paramValue(borderEff, overrides, packParameterOverrides, QStringLiteral("cornerRadius"));
            v.isValid()) {
            const auto r = static_cast<std::uint16_t>(std::clamp<int>(v.toInt(), 0, 64));
            style.cornerRadii = {r, r, roundBottom ? r : static_cast<std::uint16_t>(0),
                                 roundBottom ? r : static_cast<std::uint16_t>(0)};
        }
        if (const QVariant v = paramValue(borderEff, overrides, packParameterOverrides, QStringLiteral("activeColor"));
            v.isValid()) {
            std::array<float, 4> rgba{};
            if (parseColorRgba(v, rgba)) {
                style.activeBorderColor = rgba;
            }
        }
        if (const QVariant v =
                paramValue(borderEff, overrides, packParameterOverrides, QStringLiteral("inactiveColor"));
            v.isValid()) {
            std::array<float, 4> rgba{};
            if (parseColorRgba(v, rgba)) {
                style.inactiveBorderColor = rgba;
            }
        }
    }

    if (!shadowPackId.isEmpty() && registry.hasEffect(shadowPackId)) {
        const auto shadowEff = registry.effect(shadowPackId);
        const QVariantMap overrides = packParameterOverrides.value(shadowPackId).toMap();
        result.loadedPacks.append(shadowPackId);

        if (const QVariant v = paramValue(shadowEff, overrides, packParameterOverrides, QStringLiteral("shadowSize"));
            v.isValid()) {
            style.shadowRadius = std::clamp<std::int32_t>(v.toInt(), 0, 128);
            style.shadowEnabled = (style.shadowRadius > 0);
        }
        if (const QVariant v = paramValue(shadowEff, overrides, packParameterOverrides, QStringLiteral("offsetX"));
            v.isValid()) {
            style.shadowOffsetX = std::clamp<std::int32_t>(v.toInt(), -64, 64);
        }
        if (const QVariant v = paramValue(shadowEff, overrides, packParameterOverrides, QStringLiteral("offsetY"));
            v.isValid()) {
            style.shadowOffsetY = std::clamp<std::int32_t>(v.toInt(), -64, 64);
        }
        float strength = 0.45f;
        if (const QVariant v =
                paramValue(shadowEff, overrides, packParameterOverrides, QStringLiteral("shadowStrength"));
            v.isValid()) {
            const float raw = static_cast<float>(v.toDouble());
            if (std::isfinite(raw)) {
                strength = std::clamp(raw * 0.5f, 0.0f, 1.0f);
            }
        }
        std::array<float, 4> sRgba{0.0f, 0.0f, 0.0f, strength};
        if (const QVariant v = paramValue(shadowEff, overrides, packParameterOverrides, QStringLiteral("shadowColor"));
            v.isValid()) {
            QColor c;
            if (extractQColor(v, c)) {
                const float a = std::clamp(static_cast<float>(c.alphaF()) * strength, 0.0f, 1.0f);
                sRgba = {
                    static_cast<float>(c.redF()) * a,
                    static_cast<float>(c.greenF()) * a,
                    static_cast<float>(c.blueF()) * a,
                    a,
                };
            }
        }
        style.shadowColor = sRgba;
    }

    return result;
}

} // namespace Phosphor
