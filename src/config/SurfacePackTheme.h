// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/DecorationStyle.h>

#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace Phosphor {

/**
 * @brief Resolves basic server-side decoration parameters (border width, corner
 *        radii, active/inactive colors, drop shadow radius/offset/color) from
 *        installed phosphor-shader-packs surface packs via SurfaceShaderRegistry,
 *        with optional per-pack parameter overrides and built-in defaults.
 */
struct SurfacePackThemeResult
{
    DecorationStyle style{};
    QStringList loadedPacks;
};

[[nodiscard]] SurfacePackThemeResult resolveDecorationStyleFromSurfacePacks(
    const QStringList& extraSearchPaths = {}, const QString& borderPackId = QStringLiteral("border"),
    const QString& shadowPackId = QStringLiteral("shadow"), const QVariantMap& packParameterOverrides = {});

/// Standard search paths for installed surface shader packs (user data dirs + system dirs).
[[nodiscard]] QStringList defaultSurfacePackSearchPaths();

} // namespace Phosphor
