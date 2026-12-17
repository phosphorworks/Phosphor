// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/DecorationStyle.h>

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>
#include <vector>

namespace Phosphor {

/// 9-slice border insets in logical pixels for SVG titlebar / frame assets.
struct NineSliceInsets
{
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;

    [[nodiscard]] constexpr bool isEmpty() const noexcept
    {
        return left <= 0 && top <= 0 && right <= 0 && bottom <= 0;
    }
};

/// State-specific SVG payloads for one window button inside a decoration theme pack.
struct DecorationButtonSvgs
{
    QByteArray normal;
    QByteArray hover;
    QByteArray pressed;
    QByteArray inactive;
};

/// Corner ornament SVG payloads rendered at the four outer corners of a decorated window.
struct DecorationCornerOrnaments
{
    QByteArray topLeft;
    QByteArray topRight;
    QByteArray bottomLeft;
    QByteArray bottomRight;
    std::int32_t sizePx = 16; ///< Clamped to [4, 128] logical px

    [[nodiscard]] bool isEmpty() const noexcept
    {
        return topLeft.isEmpty() && topRight.isEmpty() && bottomLeft.isEmpty() && bottomRight.isEmpty();
    }
};

/// Loaded data-driven SVG window decoration theme pack (workspace#119).
struct DecorationThemePack
{
    QString id;
    QString name;
    QString description;
    QString author;
    QString version;
    QString rootDir;

    std::optional<std::int32_t> titleBarHeight;
    std::optional<std::int32_t> cornerRadius;
    QString surfaceShaderPack;

    QByteArray titlebarActiveSvg;
    QByteArray titlebarInactiveSvg;
    NineSliceInsets titlebarNineSlice{};

    /// Optional 9-slice SVG window frame border assets (active and inactive states).
    QByteArray frameActiveSvg;
    QByteArray frameInactiveSvg;
    NineSliceInsets frameNineSlice{};

    /// Optional corner ornament SVG assets.
    DecorationCornerOrnaments cornerOrnaments{};

    /// Manifest titlebar padding and button hit-test / layout geometry.
    DecorationThemeLayoutMetrics layoutMetrics{};

    /// Keyed by SsdButton canonical name ("minimize", "maximize", "close", "pin", "shade").
    QMap<QString, DecorationButtonSvgs> buttons;

    /// Fallback hex colors ("accent", "surface", "text", "muted", "border", "danger", "titleBg")
    /// used when style.themeFollowsPalette is false.
    QMap<QString, QString> paletteDefaults;

    [[nodiscard]] bool hasFrameChrome() const noexcept
    {
        return !frameActiveSvg.isEmpty() || !frameInactiveSvg.isEmpty() || !cornerOrnaments.isEmpty();
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return !id.isEmpty();
    }
};

/// Default search directories for data-driven SVG decoration theme packs.
[[nodiscard]] QStringList defaultDecorationThemeSearchPaths();

/// Discover all valid decoration theme packs across default + extra directories.
[[nodiscard]] std::vector<DecorationThemePack> discoverDecorationThemePacks(const QStringList& extraPaths = {});

/// Load a specific decoration theme pack by ID (or direct directory path), returning std::nullopt if absent/invalid.
[[nodiscard]] std::optional<DecorationThemePack> loadDecorationThemePack(const QString& themeId,
                                                                         const QStringList& extraPaths = {});

/// Load a decoration theme pack directly from a pack directory containing manifest.json.
[[nodiscard]] std::optional<DecorationThemePack> loadDecorationThemePackFromDir(const QString& packDir);

/// Substitute {{accent}}, {{surface}}, {{text}}, {{muted}}, {{border}}, {{danger}}, {{titleBg}}
/// placeholders in an SVG payload using either the active DecorationStyle palette or the pack's defaults.
[[nodiscard]] QByteArray resolveDecorationThemeSvgTokens(const QByteArray& rawSvg, const DecorationThemePack& pack,
                                                         const DecorationStyle& style, float focusFade);

} // namespace Phosphor
