// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/DecorationStyle.h>
#include <core/Handle.h>
#include <gpu/DecorationThemePack.h>

#include <QFont>
#include <QImage>
#include <QString>

// QRhi: Qt ships the rhi/ headers only in its private include directory, and no public API covers them.
#include <rhi/qrhi.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;
class Renderer;

/// One tab entry rendered inside an integrated SSD titlebar tab strip (TabStrip.qml).
struct SsdTitlebarTabItem
{
    QString title;
    QImage icon;
    bool urgent = false;
    bool closable = true;
};

/// Dynamic per-window visual state passed to SsdChromeCache::rasterizeTitlebar.
struct SsdTitlebarState
{
    bool urgent = false;
    bool maximized = false;
    bool pinned = false;
    bool shaded = false;
    std::uint16_t topRadius = DecorationStyle::kDefaultFloatingCornerRadius;
    std::vector<SsdTitlebarTabItem> tabs;
    int currentTabIndex = 0;
    int hoveredTabIndex = -1;
    bool hoveredTabClose = false;
};

/**
 * @brief Rasterizes and caches design-language SSD title bars and chips-mode tab indicators.
 *
 * Implements the formal Phosphor Window Chrome specification (ChromeSpec.qml, WindowFrame.qml,
 * TitleBar.qml, WindowButton.qml, TabStrip.qml) using Qt6::Gui QPainter only.
 * Re-rasterizes a surface texture only when its state, icon, title, tabs, size, scale, or theme changes.
 */
class SsdChromeCache
{
public:
    static constexpr double kPressScale = 0.90; ///< Metrics.pressScaleSmall

    SsdChromeCache();
    ~SsdChromeCache();

    SsdChromeCache(const SsdChromeCache&) = delete;
    SsdChromeCache& operator=(const SsdChromeCache&) = delete;
    SsdChromeCache(SsdChromeCache&&) = delete;
    SsdChromeCache& operator=(SsdChromeCache&&) = delete;

    /// Synchronize cached title bar and chips-mode tab indicator textures for all visible entries.
    /// @p tiledByView holds Compositor::isViewTiled() of the mapped views when the caller has it.
    void sync(Compositor& compositor, Renderer& renderer,
              const std::unordered_map<ViewId, bool>* tiledByView = nullptr);

    /// Release all GPU textures (call before GPU device reset, detach, or renderer shutdown).
    /// When @p deferDestroy is true and the renderer device is active, textures retire via DeferredDestroyQueue.
    void releaseGpuResources(Compositor* compositor, Renderer* renderer, bool deferDestroy = false);

    /// Render one design-language (or active SVG theme pack) SSD title bar into an RGBA8888 premultiplied QImage.
    [[nodiscard]] static QImage
    rasterizeTitlebar(std::int32_t logicalWidth, std::int32_t logicalHeight, double scale, const QString& title,
                      const QImage& iconImage, float focusFade, SsdButton hoveredButton, SsdButton pressedButton,
                      bool showButtons, const DecorationStyle& style, const DecorationThemePack* themePack = nullptr,
                      const QString& preferredFontFamily = {}, const SsdTitlebarState* state = nullptr);

    /// The icon of a window, at 16 px times @p scale: the one that the client gave, or the one of its app. Null
    /// without one.
    [[nodiscard]] static QImage windowIcon(const Compositor& compositor, ViewId viewId, double scale);
    /// How long windowIcon() keeps the answer that an app has no icon, because the user can install one.
    static constexpr std::chrono::milliseconds kMissingIconAge{2000};
    /// Replaces kMissingIconAge, so that a test does not depend on the speed of the machine.
    static void setMissingIconAge(std::chrono::milliseconds age);
    /// The icon that the client gave its window, at 16 px times @p scale. Null when it gave none.
    [[nodiscard]] static QImage decodeToplevelIcon(const Compositor& compositor, ViewId viewId, double scale);
    /// Render an active SVG theme pack's 9-slice frame border and four corner ornaments with a transparent
    /// client-surface interior cutout into an RGBA8888 premultiplied QImage.
    [[nodiscard]] static QImage rasterizeFrameOverlay(std::int32_t outerWidth, std::int32_t outerHeight,
                                                      std::int32_t borderWidth, std::int32_t titleBarHeight,
                                                      double scale, float focusFade, const DecorationStyle& style,
                                                      const DecorationThemePack& themePack);

    /// Render a chips-mode tab indicator strip into an ARGB32 premultiplied QImage.
    [[nodiscard]] static QImage rasterizeTabChips(const RectI& barRectLogical,
                                                  const std::vector<RectI>& segmentRectsLogical,
                                                  const std::vector<QString>& titles, int currentIndex,
                                                  const std::vector<bool>& urgentFlags, double scale,
                                                  const TabIndicatorConfig& config, const DecorationStyle& style,
                                                  const QString& preferredFontFamily = {});

    [[nodiscard]] std::uint64_t titlebarRasterizeCount() const noexcept
    {
        return m_titlebarRasterizeCount;
    }
    [[nodiscard]] std::uint64_t tabChipRasterizeCount() const noexcept
    {
        return m_tabChipRasterizeCount;
    }
    [[nodiscard]] std::uint64_t frameOverlayRasterizeCount() const noexcept
    {
        return m_frameOverlayRasterizeCount;
    }
    [[nodiscard]] std::size_t cachedTitlebarCount() const noexcept
    {
        return m_titlebars.size();
    }
    [[nodiscard]] std::size_t cachedFrameOverlayCount() const noexcept
    {
        return m_frames.size();
    }
    [[nodiscard]] std::size_t cachedTabChipCount() const noexcept
    {
        return m_tabChips.size();
    }

    /// The two weights of the type scale of Phosphor.Design.
    enum class UiTextWeight {
        Body,
        Strong,
    };
    // The font of a title: the selected family, or the font of the design when it is not available.
    [[nodiscard]] static QFont resolveUiFont(int pixelSize, UiTextWeight weight, const QString& preferredFamily = {});

private:
    struct TitlebarKey
    {
        std::int32_t pixelWidth = 0;
        std::int32_t pixelHeight = 0;
        std::int32_t scaleMilli = 1000;
        std::uint64_t titlebarRevision = 0;
        std::uint64_t iconRevision = 0;
        std::uint64_t themeRevision = 0;
        std::uint64_t tabStripRevision = 0;
        std::uint8_t focusFadeByte = 0;
        std::uint16_t topRadius = 0;
        SsdButton hovered = SsdButton::None;
        SsdButton pressed = SsdButton::None;
        std::int16_t hoveredTabIndex = -1;
        bool hoveredTabClose = false;
        bool showButtons = false;
        bool urgent = false;
        bool maximized = false;
        bool pinned = false;
        bool shaded = false;

        [[nodiscard]] bool operator==(const TitlebarKey&) const noexcept = default;
    };

    struct TabChipKey
    {
        std::int32_t pixelWidth = 0;
        std::int32_t pixelHeight = 0;
        std::int32_t scaleMilli = 1000;
        std::uint64_t indicatorRevision = 0;
        std::uint64_t themeRevision = 0;
        TabIndicatorStyle style = TabIndicatorStyle::Bar;
        TabIndicatorEdge edge = TabIndicatorEdge::Left;

        [[nodiscard]] bool operator==(const TabChipKey&) const noexcept = default;
    };

    struct FrameKey
    {
        std::int32_t pixelWidth = 0;
        std::int32_t pixelHeight = 0;
        std::int32_t borderWidth = 0;
        std::int32_t titleBarHeight = 0;
        std::int32_t scaleMilli = 1000;
        std::uint64_t themeRevision = 0;
        std::uint8_t focusFadeByte = 0;

        [[nodiscard]] bool operator==(const FrameKey&) const noexcept = default;
    };

    struct CachedTextureEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::uint64_t externalId = 0;
        TitlebarKey titleKey{};
        FrameKey frameKey{};
        TabChipKey tabKey{};
    };

    struct PendingUpload
    {
        QRhiTexture* texture = nullptr;
        QImage rgbaImage;
    };

    const DecorationThemePack* resolveActiveThemePack(const DecorationStyle& style);
    bool prepareEntryTexture(Renderer& renderer, CachedTextureEntry& entry, const QImage& image,
                             std::vector<PendingUpload>& outUploads);

    std::unordered_map<ViewId, CachedTextureEntry> m_titlebars;
    std::unordered_map<ViewId, CachedTextureEntry> m_frames;
    std::unordered_map<TabGroupId, CachedTextureEntry> m_tabChips;
    // The appearance strings as QString, converted again only when their source changes: sync() runs
    // on every frame tick.
    std::optional<std::string> m_interfaceFontSource;
    std::optional<std::string> m_iconThemeSource;
    QString m_uiFontFamily;
    QString m_iconTheme;
    std::string m_loadedThemeId;
    std::string m_loadedThemeSurfacePack; ///< surfaceShaderPack of m_loadedThemePack, converted once
    std::uint64_t m_loadedThemeRevision = 0;
    std::optional<DecorationThemePack> m_loadedThemePack;
    std::uint64_t m_titlebarRasterizeCount = 0;
    std::uint64_t m_frameOverlayRasterizeCount = 0;
    std::uint64_t m_tabChipRasterizeCount = 0;
};

} // namespace Phosphor
