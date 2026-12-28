// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/SsdChromeCache.h>

#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>

#include <PhosphorDesign/Fonts.h>

#include <QColor>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QHash>
#include <QIcon>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPolygonF>
#include <QSettings>
#include <QStandardPaths>
#include <QSvgRenderer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <vector>

namespace Phosphor {

namespace {

/// The icon with the name @p name in the icon theme. A name that is a path would make Qt open that file.
QIcon themedIcon(const QString& name)
{
    return name.isEmpty() || name.contains(QLatin1Char('/')) ? QIcon() : QIcon::fromTheme(name);
}

/// The icon of the app @p appId: the one of the icon theme with its name, or the one of its desktop file. Null without
/// one.
QIcon iconOfApp(const QString& appId)
{
    if (appId.isEmpty() || appId.contains(QLatin1Char('/'))) {
        return {};
    }
    // For the name "a-b", fromTheme() also gives the icon "a". The desktop file is a better source than that one.
    if (QIcon::hasThemeIcon(appId)) {
        return themedIcon(appId);
    }
    const QString file =
        QStandardPaths::locate(QStandardPaths::ApplicationsLocation, appId + QLatin1String(".desktop"));
    if (!file.isEmpty()) {
        const QString name =
            QSettings(file, QSettings::IniFormat).value(QStringLiteral("Desktop Entry/Icon")).toString();
        if (QIcon icon = QFileInfo(name).isAbsolute() ? QIcon(name) : themedIcon(name); !icon.isNull()) {
            return icon;
        }
    }
    return themedIcon(appId);
}

/// @p icon in the middle of a square of @p px pixels. Null when the icon is null.
QImage squareImage(const QIcon& icon, int px)
{
    // The size is in pixels of the output, so the ratio of the application does not apply.
    const QImage image = icon.pixmap(QSize(px, px), 1.0).toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied);
    if (image.isNull() || image.size() == QSize(px, px)) {
        return image;
    }
    QImage square(px, px, QImage::Format_ARGB32_Premultiplied);
    square.fill(Qt::transparent);
    QPainter p(&square);
    p.drawImage(QPoint((px - image.width()) / 2, (px - image.height()) / 2), image);
    return square;
}

[[nodiscard]] QColor colorFromRgba(const std::array<float, 4>& c) noexcept
{
    return QColor::fromRgbF(std::clamp(c[0], 0.0f, 1.0f), std::clamp(c[1], 0.0f, 1.0f), std::clamp(c[2], 0.0f, 1.0f),
                            std::clamp(c[3], 0.0f, 1.0f));
}

[[nodiscard]] QColor lerpColor(const std::array<float, 4>& a, const std::array<float, 4>& b, float t) noexcept
{
    const float u = std::clamp(t, 0.0f, 1.0f);
    return QColor::fromRgbF(
        std::clamp(a[0] + (b[0] - a[0]) * u, 0.0f, 1.0f), std::clamp(a[1] + (b[1] - a[1]) * u, 0.0f, 1.0f),
        std::clamp(a[2] + (b[2] - a[2]) * u, 0.0f, 1.0f), std::clamp(a[3] + (b[3] - a[3]) * u, 0.0f, 1.0f));
}

[[nodiscard]] double outputScaleForView(const Compositor& compositor, const ViewHot& vh) noexcept
{
    if (vh.output.isValid()) {
        if (const OutputHot* const oh = compositor.outputs().hot(vh.output);
            oh && std::isfinite(oh->fractionalScale) && oh->fractionalScale > 0.01) {
            return oh->fractionalScale;
        }
    }
    for (const OutputId oid : compositor.outputs().ids()) {
        if (const OutputHot* const oh = compositor.outputs().hot(oid); oh && oh->enabled
            && oh->logicalGeometry.intersects(vh.geometry) && std::isfinite(oh->fractionalScale)
            && oh->fractionalScale > 0.01) {
            return oh->fractionalScale;
        }
    }
    return 1.0;
}

[[nodiscard]] bool renderNineSliceSvg(QPainter& p, const QByteArray& svgBytes, const QRectF& targetRect,
                                      const NineSliceInsets& insets, double scale)
{
    if (svgBytes.isEmpty() || targetRect.isEmpty()) {
        return false;
    }
    QSvgRenderer svg(svgBytes);
    if (!svg.isValid()) {
        return false;
    }
    if (insets.isEmpty()) {
        svg.render(&p, targetRect);
        return true;
    }
    constexpr int kMaxNineSliceRasterPx = 4096;
    const QSize defSize = svg.defaultSize();
    const int srcLogW = std::clamp(std::max(defSize.width(), insets.left + insets.right + 2), 1, kMaxNineSliceRasterPx);
    const int srcLogH =
        std::clamp(std::max(defSize.height(), insets.top + insets.bottom + 2), 1, kMaxNineSliceRasterPx);
    const double clampedScale = std::clamp(scale, 0.1, 8.0);
    const int srcPxW = std::clamp(static_cast<int>(std::lround(static_cast<double>(srcLogW) * clampedScale)), 1,
                                  kMaxNineSliceRasterPx);
    const int srcPxH = std::clamp(static_cast<int>(std::lround(static_cast<double>(srcLogH) * clampedScale)), 1,
                                  kMaxNineSliceRasterPx);
    QImage srcImg(srcPxW, srcPxH, QImage::Format_RGBA8888_Premultiplied);
    if (srcImg.isNull()) {
        return false;
    }
    srcImg.fill(Qt::transparent);
    {
        QPainter sp(&srcImg);
        svg.render(&sp, QRectF(0.0, 0.0, static_cast<qreal>(srcPxW), static_cast<qreal>(srcPxH)));
    }

    const qreal l = std::min<qreal>(insets.left, targetRect.width() * 0.5);
    const qreal r = std::min<qreal>(insets.right, targetRect.width() * 0.5);
    const qreal t = std::min<qreal>(insets.top, targetRect.height() * 0.5);
    const qreal b = std::min<qreal>(insets.bottom, targetRect.height() * 0.5);
    const qreal sl = std::clamp<qreal>(insets.left * clampedScale, 0.0, srcPxW * 0.5);
    const qreal sr = std::clamp<qreal>(insets.right * clampedScale, 0.0, srcPxW * 0.5);
    const qreal st = std::clamp<qreal>(insets.top * clampedScale, 0.0, srcPxH * 0.5);
    const qreal sb = std::clamp<qreal>(insets.bottom * clampedScale, 0.0, srcPxH * 0.5);

    const qreal dx[4] = {targetRect.left(), targetRect.left() + l, targetRect.right() - r, targetRect.right()};
    const qreal dy[4] = {targetRect.top(), targetRect.top() + t, targetRect.bottom() - b, targetRect.bottom()};
    const qreal sx[4] = {0.0, sl, static_cast<qreal>(srcPxW) - sr, static_cast<qreal>(srcPxW)};
    const qreal sy[4] = {0.0, st, static_cast<qreal>(srcPxH) - sb, static_cast<qreal>(srcPxH)};

    for (int row = 0; row < 3; ++row) {
        const qreal dh = dy[row + 1] - dy[row];
        const qreal sh = sy[row + 1] - sy[row];
        if (dh <= 0.0 || sh <= 0.0) {
            continue;
        }
        for (int col = 0; col < 3; ++col) {
            const qreal dw = dx[col + 1] - dx[col];
            const qreal sw = sx[col + 1] - sx[col];
            if (dw <= 0.0 || sw <= 0.0) {
                continue;
            }
            p.drawImage(QRectF(dx[col], dy[row], dw, dh), srcImg, QRectF(sx[col], sy[row], sw, sh));
        }
    }
    return true;
}

[[nodiscard]] QColor withAlpha(const QColor& c, qreal alpha) noexcept
{
    QColor out = c;
    out.setAlphaF(static_cast<float>(std::clamp<qreal>(alpha, 0.0, 1.0)));
    return out;
}

[[nodiscard]] bool isDarkSurface(const QColor& c) noexcept
{
    const double luma = 0.2126 * c.redF() + 0.7152 * c.greenF() + 0.0722 * c.blueF();
    return luma < 0.5;
}

void drawWindowButtonGlyph(QPainter& p, SsdButton btn, const QRectF& rect, bool hovered, bool pressed, float focusFade,
                           bool isCompactBar, bool isDark, bool maximized, bool pinned, bool shaded,
                           const DecorationStyle& style, const DecorationThemePack* themePack)
{
    p.save();
    const QPointF center = rect.center();
    if (pressed) {
        p.translate(center);
        p.scale(SsdChromeCache::kPressScale, SsdChromeCache::kPressScale);
        p.translate(-center);
    }

    if (themePack) {
        const QString btnKey = QString::fromLatin1(ssdButtonName(btn));
        if (const auto it = themePack->buttons.constFind(btnKey); it != themePack->buttons.constEnd()) {
            const DecorationButtonSvgs& svgs = it.value();
            const QByteArray* chosen = nullptr;
            if (pressed && !svgs.pressed.isEmpty()) {
                chosen = &svgs.pressed;
            } else if (hovered && !svgs.hover.isEmpty()) {
                chosen = &svgs.hover;
            } else if (focusFade < 0.5f && !svgs.inactive.isEmpty()) {
                chosen = &svgs.inactive;
            } else if (!svgs.normal.isEmpty()) {
                chosen = &svgs.normal;
            }
            if (chosen) {
                const QByteArray resolved = resolveDecorationThemeSvgTokens(*chosen, *themePack, style, focusFade);
                QSvgRenderer svg(resolved);
                if (svg.isValid()) {
                    svg.render(&p, rect);
                    p.restore();
                    return;
                }
            }
        }
    }

    const QColor textCol = colorFromRgba(style.textColor);
    const QColor mutedCol = colorFromRgba(style.mutedTextColor);
    const QColor accentCol = colorFromRgba(style.accentColor);
    const QColor dangerCol = colorFromRgba(style.dangerColor);
    const QColor inkCol = colorFromRgba(style.inkColor);
    const QColor hoverFill = colorFromRgba(style.hoverFillColor);

    const bool isClose = (btn == SsdButton::Close);
    const bool isActiveToggle = (btn == SsdButton::Pin && pinned) || (btn == SsdButton::Shade && shaded);

    // WindowButton.qml: quiet at rest. Neutral Theme.hover on non-close, Theme.danger tint on close hover/press only.
    QColor bgFill(Qt::transparent);
    if (isClose) {
        if (pressed) {
            bgFill = dangerCol;
        } else if (hovered) {
            bgFill = withAlpha(dangerCol, isDark ? 0.22 : 0.16);
        }
    } else {
        if (pressed) {
            bgFill = withAlpha(textCol, isDark ? 0.16 : 0.14);
        } else if (hovered) {
            bgFill = hoverFill;
        } else if (isActiveToggle) {
            bgFill = withAlpha(accentCol, isDark ? 0.20 : 0.15);
        }
    }

    const qreal btnRadius = static_cast<qreal>(ssdButtonCornerRadius(isCompactBar));
    if (bgFill.alpha() > 0) {
        p.setPen(Qt::NoPen);
        p.setBrush(bgFill);
        p.drawRoundedRect(rect, btnRadius, btnRadius);
    }

    // Glyph color: quiet muted at rest (58% opacity when unfocused), text on neutral hover, danger/ink on close.
    const qreal restAlpha = static_cast<qreal>(DecorationStyle::kUnfocusedButtonOpacity)
        + (1.0 - static_cast<qreal>(DecorationStyle::kUnfocusedButtonOpacity)) * std::clamp(focusFade, 0.0f, 1.0f);
    QColor glyphCol = withAlpha(mutedCol, mutedCol.alphaF() * restAlpha);
    if (isClose && pressed) {
        glyphCol = inkCol;
    } else if (isClose && hovered) {
        glyphCol = dangerCol;
    } else if (hovered || pressed) {
        glyphCol = textCol;
    } else if (isActiveToggle) {
        glyphCol = accentCol;
    }

    // Exact 24-unit icon grid with 1.7 stroke scaled to 14 px comfortable / 12 px compact (WindowButton.qml).
    const qreal iconSize = isCompactBar ? 12.0 : 14.0;
    const qreal iconScale = iconSize / 24.0;
    p.translate(center.x() - iconSize * 0.5, center.y() - iconSize * 0.5);
    p.scale(iconScale, iconScale);

    QPen pen(glyphCol, 1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    if (btn == SsdButton::Minimize) {
        // M6 12 H18
        p.drawLine(QPointF(6.0, 12.0), QPointF(18.0, 12.0));
    } else if (btn == SsdButton::Maximize) {
        if (maximized) {
            // Restore: M9 6.5 H17.5 V15 M6.5 9 H15 V17.5 H6.5 Z
            QPainterPath back;
            back.moveTo(9.0, 6.5);
            back.lineTo(17.5, 6.5);
            back.lineTo(17.5, 15.0);
            p.drawPath(back);
            p.drawRect(QRectF(6.5, 9.0, 8.5, 8.5));
        } else {
            // Maximize: M6.5 6.5 H17.5 V17.5 H6.5 Z
            p.drawRect(QRectF(6.5, 6.5, 11.0, 11.0));
        }
    } else if (btn == SsdButton::Close) {
        // M7 7 L17 17 M17 7 L7 17
        p.drawLine(QPointF(7.0, 7.0), QPointF(17.0, 17.0));
        p.drawLine(QPointF(17.0, 7.0), QPointF(7.0, 17.0));
    } else if (btn == SsdButton::Pin) {
        // M8.5 5.5 H15.5 L14.5 11.5 L17 14 H7 L9.5 11.5 Z M12 14 V19
        QPolygonF head;
        head << QPointF(8.5, 5.5) << QPointF(15.5, 5.5) << QPointF(14.5, 11.5) << QPointF(17.0, 14.0)
             << QPointF(7.0, 14.0) << QPointF(9.5, 11.5);
        p.drawPolygon(head);
        p.drawLine(QPointF(12.0, 14.0), QPointF(12.0, 19.0));
    } else if (btn == SsdButton::Shade) {
        QPainterPath chev;
        if (shaded) {
            chev.moveTo(7.0, 10.0);
            chev.lineTo(12.0, 15.0);
            chev.lineTo(17.0, 10.0);
        } else {
            chev.moveTo(7.0, 14.5);
            chev.lineTo(12.0, 9.5);
            chev.lineTo(17.0, 14.5);
        }
        p.drawPath(chev);
    }
    p.restore();
}

void drawIntegratedTabStrip(QPainter& p, std::int32_t logicalWidth, std::int32_t logicalHeight, float focusFade,
                            bool isCompactBar, bool isDark, const DecorationStyle& style, const SsdTitlebarState& state,
                            const QFont& strongFont, const QFont& bodyFont, const QFont& captionFont)
{
    const SsdTitlebarTabStripLayout layout =
        computeSsdTitlebarTabStripLayout(logicalWidth, logicalHeight, state.tabs.size(), state.currentTabIndex, style);
    if (layout.tabs.empty()) {
        return;
    }

    const bool focused = (focusFade >= 0.5f);
    const QColor textCol = colorFromRgba(style.textColor);
    const QColor mutedCol = colorFromRgba(style.mutedTextColor);
    const QColor accentCol = colorFromRgba(style.accentColor);
    const QColor dangerCol = colorFromRgba(style.dangerColor);
    const QColor lineCol = colorFromRgba(style.inactiveBorderColor);
    const QColor hoverFill = colorFromRgba(style.hoverFillColor);
    const qreal tabRadius = static_cast<qreal>(ssdButtonCornerRadius(isCompactBar));
    const qreal contentOpacity = focused ? 1.0 : static_cast<qreal>(DecorationStyle::kUnfocusedTitleOpacity);

    p.save();
    p.setClipRect(QRectF(layout.stripRect.x, layout.stripRect.y, layout.stripRect.width, layout.stripRect.height));

    for (const SsdTabSlot& slot : layout.tabs) {
        if (slot.tabIndex >= state.tabs.size()) {
            continue;
        }
        const SsdTitlebarTabItem& tab = state.tabs[slot.tabIndex];
        const bool isCurrent = (static_cast<int>(slot.tabIndex) == state.currentTabIndex);
        const bool isHovered = (static_cast<int>(slot.tabIndex) == state.hoveredTabIndex);
        const bool showClose = !slot.closeButtonRect.isEmpty() && tab.closable && (isCurrent || isHovered);

        const QRectF tabRect(slot.tabRect.x, slot.tabRect.y, slot.tabRect.width, slot.tabRect.height);

        // Tab background & active border (TabStrip.qml lines 80-94).
        QColor tabFill(Qt::transparent);
        if (isCurrent) {
            tabFill = focused ? withAlpha(accentCol, isDark ? 0.16 : 0.12) : withAlpha(textCol, isDark ? 0.08 : 0.06);
        } else if (isHovered) {
            tabFill = hoverFill;
        }
        if (tabFill.alpha() > 0 || isCurrent) {
            p.setBrush(tabFill);
            if (isCurrent) {
                const QColor tabBorder = focused ? withAlpha(accentCol, 0.36) : lineCol;
                p.setPen(QPen(tabBorder, 1.0));
                p.drawRoundedRect(tabRect.adjusted(0.5, 0.5, -0.5, -0.5), tabRadius, tabRadius);
            } else {
                p.setPen(Qt::NoPen);
                p.drawRoundedRect(tabRect, tabRadius, tabRadius);
            }
        }

        // Bottom 2 px accent bar marks the active tab inside the integrated strip (TabStrip.qml lines 100-108).
        if (isCurrent) {
            const qreal barW = std::min(tabRect.width() - 4.0, std::max(12.0, tabRect.width() - 16.0));
            if (barW > 2.0) {
                const QRectF barRect(tabRect.center().x() - barW * 0.5, tabRect.bottom() - 2.0, barW, 2.0);
                p.setPen(Qt::NoPen);
                p.setBrush(tab.urgent ? dangerCol : (focused ? accentCol : mutedCol));
                p.drawRoundedRect(barRect, 1.0, 1.0);
            }
        }

        p.save();
        p.setClipRect(tabRect, Qt::IntersectClip);

        // Leading marks: optional 6 px urgent dot + optional 14/12 px icon (TabStrip.qml lines 117-142).
        const qreal textRight =
            showClose ? (static_cast<qreal>(slot.closeButtonRect.x) - 4.0) : (tabRect.right() - 6.0);
        qreal curX = tabRect.left() + 8.0;
        bool drewLeading = false;
        if (tab.urgent && curX + 6.0 <= textRight) {
            const qreal dotD = 6.0;
            p.setPen(Qt::NoPen);
            p.setBrush(dangerCol);
            p.drawEllipse(QRectF(curX, tabRect.center().y() - dotD * 0.5, dotD, dotD));
            curX += dotD + 6.0;
            drewLeading = true;
        }
        if (!tab.icon.isNull()) {
            const qreal iconSz = isCompactBar ? 12.0 : 14.0;
            if (curX + iconSz <= textRight) {
                p.save();
                p.setOpacity(tab.urgent ? 1.0 : contentOpacity);
                p.drawImage(QRectF(curX, tabRect.center().y() - iconSz * 0.5, iconSz, iconSz), tab.icon);
                p.restore();
                curX += iconSz + 6.0;
                drewLeading = true;
            }
        }
        const qreal textLeft = drewLeading ? curX : (tabRect.left() + 8.0);
        const qreal availW = textRight - textLeft;

        // Elided tab title (TabStrip.qml lines 144-162).
        if (availW > 6.0 && !tab.title.isEmpty()) {
            const QFont& f = isCurrent ? strongFont : bodyFont;
            const QFontMetricsF fm(f);
            const QColor baseTxt = (isCurrent && focused) ? textCol : mutedCol;
            p.setFont(f);
            p.setPen(withAlpha(baseTxt, baseTxt.alphaF() * contentOpacity));
            const QString elided = fm.elidedText(tab.title, Qt::ElideRight, availW);
            p.drawText(QRectF(textLeft, tabRect.top(), availW, tabRect.height()),
                       Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, elided);
        }

        // Inline per-tab close button (TabStrip.qml lines 164-219).
        if (showClose) {
            const QRectF cRect(slot.closeButtonRect.x, slot.closeButtonRect.y, slot.closeButtonRect.width,
                               slot.closeButtonRect.height);
            const bool closeHovered = isHovered && state.hoveredTabClose;
            if (closeHovered) {
                p.setPen(Qt::NoPen);
                p.setBrush(withAlpha(dangerCol, 0.20));
                p.drawRoundedRect(cRect, 5.0, 5.0);
            }
            p.save();
            const qreal xSz = 10.0;
            const qreal xScale = xSz / 24.0;
            p.translate(cRect.center().x() - xSz * 0.5, cRect.center().y() - xSz * 0.5);
            p.scale(xScale, xScale);
            p.setPen(QPen(closeHovered ? dangerCol : mutedCol, 1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawLine(QPointF(7.0, 7.0), QPointF(17.0, 17.0));
            p.drawLine(QPointF(17.0, 7.0), QPointF(7.0, 17.0));
            p.restore();
        }
        p.restore();
    }

    // Overflow chip "+N" when a tabbed column holds more windows than fit (TabStrip.qml lines 224-244).
    if (layout.overflowCount > 0 && !layout.overflowChipRect.isEmpty()) {
        const QRectF chipRect(layout.overflowChipRect.x, layout.overflowChipRect.y, layout.overflowChipRect.width,
                              layout.overflowChipRect.height);
        const QColor fieldCol = isDark ? QColor(0x10, 0x1A, 0x36, 230) : QColor(0xEA, 0xEF, 0xF7, 230);
        p.setBrush(fieldCol);
        p.setPen(QPen(lineCol, 1.0));
        p.drawRoundedRect(chipRect.adjusted(0.5, 0.5, -0.5, -0.5), tabRadius, tabRadius);
        // The chip of a narrow strip has less width, so a large count gets the largest size that fits.
        const QString count = QStringLiteral("+%1").arg(layout.overflowCount);
        QFont countFont = captionFont;
        while (countFont.pixelSize() > 1
               && QFontMetricsF(countFont).horizontalAdvance(count) > chipRect.width() - 2.0) {
            countFont.setPixelSize(countFont.pixelSize() - 1);
        }
        p.setFont(countFont);
        p.setPen(mutedCol);
        p.drawText(chipRect, Qt::AlignCenter | Qt::TextSingleLine, count);
    }

    p.restore();
}

// The fonts that Qt knows changed: the family that a title resolves to can differ now.
std::atomic<std::uint64_t> s_fontDatabaseGeneration{0};

struct ResolvedUiFont
{
    QString selected;
    QString family;
    QFont::Weight strong = QFont::DemiBold;
    std::uint64_t generation = 0;
    bool valid = false;
};

// A title rasters on each frame of a focus fade, and the font database takes about 0.1 ms for one answer.
const ResolvedUiFont& resolvedUiFont(const QString& selected)
{
    static const QMetaObject::Connection connection =
        QObject::connect(qGuiApp, &QGuiApplication::fontDatabaseChanged, qGuiApp, []() {
            s_fontDatabaseGeneration.fetch_add(1, std::memory_order_relaxed);
        });
    Q_UNUSED(connection)
    thread_local ResolvedUiFont font;
    const std::uint64_t generation = s_fontDatabaseGeneration.load(std::memory_order_relaxed);
    if (!font.valid || font.generation != generation || font.selected != selected) {
        font.selected = selected;
        font.family = PhosphorDesign::uiFontFamily(selected);
        font.strong = QFont::Weight(PhosphorDesign::strongFontWeight(font.family));
        font.generation = generation;
        font.valid = true;
    }
    return font;
}

} // namespace

SsdChromeCache::SsdChromeCache() = default;

SsdChromeCache::~SsdChromeCache() = default;

QFont SsdChromeCache::resolveUiFont(int pixelSize, UiTextWeight weight, const QString& preferredFamily)
{
    // The font and the weights of Phosphor.Design, so a title has the face of the text in the overlays.
    const ResolvedUiFont& resolved = resolvedUiFont(preferredFamily.trimmed());
    QFont font(resolved.family);
    font.setPixelSize(pixelSize);
    font.setWeight(weight == UiTextWeight::Strong ? resolved.strong : QFont::Medium);
    return font;
}

namespace {
std::chrono::milliseconds s_missingIconAge = SsdChromeCache::kMissingIconAge;
} // namespace

void SsdChromeCache::setMissingIconAge(std::chrono::milliseconds age)
{
    s_missingIconAge = age;
}

QImage SsdChromeCache::windowIcon(const Compositor& compositor, ViewId viewId, double scale)
{
    QImage icon = decodeToplevelIcon(compositor, viewId, scale);
    const ViewCold* const cold = compositor.views().cold(viewId);
    if (!icon.isNull() || !cold) {
        return icon;
    }
    // A title bar is drawn again on each step of a fade, and the lookup reads files.
    struct Found
    {
        QImage image;
        std::chrono::steady_clock::time_point at;
    };
    static QHash<QString, Found> images;
    static QString theme;
    constexpr qsizetype kMostImages = 128;
    if (theme != QIcon::themeName() || images.size() >= kMostImages) {
        theme = QIcon::themeName();
        images.clear();
    }
    const int px = std::max(16, static_cast<int>(std::lround(16.0 * scale)));
    const QString appId = QString::fromStdString(cold->appId);
    const QString key = QString::number(px) + QLatin1Char('/') + appId;
    if (const auto found = images.constFind(key); found != images.cend()
        && (!found->image.isNull() || std::chrono::steady_clock::now() - found->at < s_missingIconAge)) {
        return found->image;
    }
    icon = squareImage(iconOfApp(appId), px);
    images.insert(key, Found{icon, std::chrono::steady_clock::now()});
    return icon;
}

QImage SsdChromeCache::decodeToplevelIcon(const Compositor& compositor, ViewId viewId, double scale)
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->toplevel.isValid()) {
        return {};
    }
    const XdgToplevelCold* const tlc = compositor.xdgToplevels().cold(vh->toplevel);
    if (!tlc) {
        return {};
    }
    const ToplevelIconData& icon = tlc->icon;
    const std::int32_t targetPx = std::max<std::int32_t>(16, static_cast<std::int32_t>(std::lround(16.0 * scale)));

    if (!icon.buffers.empty()) {
        const ToplevelIconBufferEntry* best = nullptr;
        std::int32_t bestScore = std::numeric_limits<std::int32_t>::max();
        for (const ToplevelIconBufferEntry& buf : icon.buffers) {
            const std::int32_t rowStride = buf.stride > 0 ? buf.stride : (buf.width * 4);
            if (buf.width <= 0 || buf.height <= 0 || rowStride < buf.width * 4
                || buf.pixels.size() < static_cast<std::size_t>(rowStride) * static_cast<std::size_t>(buf.height)) {
                continue;
            }
            const std::int32_t edge = std::max(buf.width, buf.height);
            const std::int32_t diff = edge - targetPx;
            const std::int32_t score = (diff >= 0) ? diff : (10000 - diff);
            if (score < bestScore) {
                bestScore = score;
                best = &buf;
            }
        }
        if (best) {
            const std::int32_t rowStride = best->stride > 0 ? best->stride : (best->width * 4);
            QImage::Format fmt = QImage::Format_ARGB32_Premultiplied;
            if (best->shmFormat == 1u /* WL_SHM_FORMAT_XRGB8888 */) {
                fmt = QImage::Format_RGB32;
            } else if (best->shmFormat == 0x34324258u /* WL_SHM_FORMAT_XBGR8888 */) {
                fmt = QImage::Format_RGBX8888;
            } else if (best->shmFormat == 0x34324241u /* WL_SHM_FORMAT_ABGR8888 */) {
                fmt = QImage::Format_RGBA8888_Premultiplied;
            }
            const QImage raw(best->pixels.data(), best->width, best->height, rowStride, fmt);
            // The client can replace the pixels while the image is in use, and a conversion to the same format keeps
            // them.
            return fmt == QImage::Format_ARGB32_Premultiplied
                ? raw.copy()
                : raw.convertToFormat(QImage::Format_ARGB32_Premultiplied);
        }
    }

    if (!icon.name.empty()) {
        return squareImage(themedIcon(QString::fromStdString(icon.name)), targetPx);
    }
    return {};
}

const DecorationThemePack* SsdChromeCache::resolveActiveThemePack(const DecorationStyle& style)
{
    if (isBuiltinPhosphorTheme(style.decorationTheme)) {
        m_loadedThemeId.clear();
        m_loadedThemeRevision = style.themeRevision;
        m_loadedThemePack.reset();
        m_loadedThemeSurfacePack.clear();
        return nullptr;
    }
    if (m_loadedThemeId == style.decorationTheme && m_loadedThemeRevision == style.themeRevision) {
        return m_loadedThemePack ? &(*m_loadedThemePack) : nullptr;
    }
    m_loadedThemeId = style.decorationTheme;
    m_loadedThemeRevision = style.themeRevision;
    QStringList extraPaths;
    extraPaths.reserve(static_cast<qsizetype>(style.themeSearchPaths.size()));
    for (const std::string& p : style.themeSearchPaths) {
        extraPaths.append(QString::fromStdString(p));
    }
    m_loadedThemePack = loadDecorationThemePack(QString::fromStdString(style.decorationTheme), extraPaths);
    m_loadedThemeSurfacePack = m_loadedThemePack ? m_loadedThemePack->surfaceShaderPack.toStdString() : std::string();
    return m_loadedThemePack ? &(*m_loadedThemePack) : nullptr;
}

QImage SsdChromeCache::rasterizeTitlebar(std::int32_t logicalWidth, std::int32_t logicalHeight, double scale,
                                         const QString& title, const QImage& iconImage, float focusFade,
                                         SsdButton hoveredButton, SsdButton pressedButton, bool showButtons,
                                         const DecorationStyle& style, const DecorationThemePack* themePack,
                                         const QString& preferredFontFamily, const SsdTitlebarState* state)
{
    const double effScale = (std::isfinite(scale) && scale > 0.01) ? scale : 1.0;
    const int pxW = std::max(1, static_cast<int>(std::lround(static_cast<double>(logicalWidth) * effScale)));
    const int pxH = std::max(1, static_cast<int>(std::lround(static_cast<double>(logicalHeight) * effScale)));

    QImage img(pxW, pxH, QImage::Format_RGBA8888_Premultiplied);
    img.fill(Qt::transparent);

    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.scale(static_cast<qreal>(pxW) / static_cast<qreal>(std::max(1, logicalWidth)),
            static_cast<qreal>(pxH) / static_cast<qreal>(std::max(1, logicalHeight)));

    const SsdTitlebarState defaultState{};
    const SsdTitlebarState& st = state ? *state : defaultState;
    const float clampedFocus = std::clamp(focusFade, 0.0f, 1.0f);
    const bool isCompactBar = (logicalHeight <= DecorationStyle::kCompactTitleBarHeight) || style.compact;
    const QColor activeBg = colorFromRgba(style.activeTitleColor);
    const bool isDark = isDarkSurface(activeBg);
    const QColor textCol = colorFromRgba(style.textColor);
    const QColor accentCol = colorFromRgba(style.accentColor);
    const QColor dangerCol = colorFromRgba(style.dangerColor);
    const QColor inkCol = colorFromRgba(style.inkColor);
    const QColor lineCol = colorFromRgba(style.inactiveBorderColor);

    // Surface background fill (or 9-slice SVG titlebar asset from active decoration theme pack).
    const QRectF fullRect(0.0, 0.0, static_cast<qreal>(logicalWidth), static_cast<qreal>(logicalHeight));
    bool renderedThemeBg = false;
    if (themePack) {
        const QByteArray& rawBg = (clampedFocus < 0.5f && !themePack->titlebarInactiveSvg.isEmpty())
            ? themePack->titlebarInactiveSvg
            : themePack->titlebarActiveSvg;
        if (!rawBg.isEmpty()) {
            const QByteArray resolved = resolveDecorationThemeSvgTokens(rawBg, *themePack, style, clampedFocus);
            renderedThemeBg = renderNineSliceSvg(p, resolved, fullRect, themePack->titlebarNineSlice, effScale);
        }
    }
    if (!renderedThemeBg) {
        // 1. Active/inactive luminance ladder fill (Theme.card -> Theme.surface).
        const QColor bg = lerpColor(style.inactiveTitleColor, style.activeTitleColor, clampedFocus);
        p.fillRect(fullRect, bg);

        // 2. Subtle atmospheric top sheen echoing Lambent shell chrome (TitleBar.qml lines 71-86).
        const QColor sheenFocused = withAlpha(accentCol, isDark ? 0.08 : 0.07);
        const QColor sheenUnfocused = withAlpha(textCol, 0.03);
        const QColor sheenTop = QColor::fromRgbF(
            sheenUnfocused.redF() + (sheenFocused.redF() - sheenUnfocused.redF()) * clampedFocus,
            sheenUnfocused.greenF() + (sheenFocused.greenF() - sheenUnfocused.greenF()) * clampedFocus,
            sheenUnfocused.blueF() + (sheenFocused.blueF() - sheenUnfocused.blueF()) * clampedFocus,
            sheenUnfocused.alphaF() + (sheenFocused.alphaF() - sheenUnfocused.alphaF()) * clampedFocus);
        QLinearGradient sheen(0.0, 0.0, 0.0, static_cast<qreal>(logicalHeight));
        sheen.setColorAt(0.0, sheenTop);
        sheen.setColorAt(1.0, QColor(0, 0, 0, 0));
        p.fillRect(fullRect, sheen);

        // 3. Calm danger wash when urgent (no text pills or badges inside titlebars).
        if (st.urgent) {
            p.fillRect(fullRect, withAlpha(dangerCol, isDark ? 0.14 : 0.10));
        }

        // 4. Subtle top inner hairline specular highlight (TitleBar.qml lines 98-106).
        const qreal rimInset = st.maximized ? 0.0 : std::max<qreal>(0.0, static_cast<qreal>(st.topRadius) * 0.45);
        if (static_cast<qreal>(logicalWidth) > 2.0 * rimInset) {
            QColor topRimCol;
            if (st.urgent) {
                topRimCol = withAlpha(dangerCol, 0.72);
            } else if (isDark) {
                topRimCol = withAlpha(textCol, 0.05 + (0.16 - 0.05) * static_cast<qreal>(clampedFocus));
            } else {
                const QColor lightRimBase = isDarkSurface(inkCol) ? QColor(255, 255, 255) : inkCol;
                topRimCol = withAlpha(lightRimBase, 0.42 + (0.82 - 0.42) * static_cast<qreal>(clampedFocus));
            }
            p.setPen(QPen(topRimCol, 1.0));
            p.drawLine(QPointF(rimInset, 0.5), QPointF(static_cast<qreal>(logicalWidth) - rimInset, 0.5));
        }

        // 5. Bottom 1 px separator hairline between header chrome and application viewport (TitleBar.qml lines
        // 109-115).
        if (logicalHeight >= 2) {
            const QColor sepCol = st.urgent
                ? withAlpha(dangerCol, 0.45)
                : withAlpha(lineCol, lineCol.alphaF() * (0.70 + 0.30 * static_cast<qreal>(clampedFocus)));
            p.setPen(QPen(sepCol, 1.0));
            p.drawLine(QPointF(0.0, static_cast<qreal>(logicalHeight) - 0.5),
                       QPointF(static_cast<qreal>(logicalWidth), static_cast<qreal>(logicalHeight) - 0.5));
        }
    }

    std::int32_t titleLeftInt = std::clamp<std::int32_t>(style.themeLayout.paddingLeft, 0, std::max(0, logicalWidth));
    std::int32_t titleRightInt = std::max<std::int32_t>(
        titleLeftInt, logicalWidth - std::clamp<std::int32_t>(style.themeLayout.paddingRight, 0, 128));
    const SsdButtonLayout btnSlots = showButtons
        ? computeSsdButtonLayout(logicalWidth, logicalHeight, style, titleLeftInt, titleRightInt)
        : SsdButtonLayout{};

    for (const SsdButtonSlot& slot : btnSlots) {
        const QRectF btnRect(slot.localRect.x, slot.localRect.y, slot.localRect.width, slot.localRect.height);
        drawWindowButtonGlyph(p, slot.button, btnRect, hoveredButton == slot.button, pressedButton == slot.button,
                              clampedFocus, isCompactBar, isDark, st.maximized, st.pinned, st.shaded, style, themePack);
    }

    const bool hasTabs = st.tabs.size() >= 2;
    // The strip of the tabs has a space of 3 px above and below.
    const std::int32_t textBox = hasTabs ? logicalHeight - 6 : logicalHeight;
    const QFont strongFont = resolveUiFont(style.textPx(12, textBox), UiTextWeight::Strong, preferredFontFamily);
    if (hasTabs) {
        // Integrated TabStrip replaces single-window title when a column holds multiple tabbed windows.
        const QFont bodyFont = resolveUiFont(style.textPx(12, textBox), UiTextWeight::Body, preferredFontFamily);
        const QFont captionFont = resolveUiFont(style.textPx(11, textBox), UiTextWeight::Strong, preferredFontFamily);
        drawIntegratedTabStrip(p, logicalWidth, logicalHeight, clampedFocus, isCompactBar, isDark, style, st,
                               strongFont, bodyFont, captionFont);
    } else {
        // Single-window title area: optional 6 px urgent dot (pill-free), optional icon, and elided title.
        const qreal titleRight = static_cast<qreal>(titleRightInt);
        if (titleRight > static_cast<qreal>(titleLeftInt)) {
            p.save();
            p.setClipRect(QRectF(static_cast<qreal>(titleLeftInt), 0.0, titleRight - static_cast<qreal>(titleLeftInt),
                                 static_cast<qreal>(logicalHeight)));
            qreal curX = static_cast<qreal>(titleLeftInt);
            bool hasLeadingMark = false;
            bool drewIcon = false;
            if (st.urgent && curX + 6.0 <= titleRight) {
                constexpr qreal kDotSize = 6.0;
                const qreal dotY = (static_cast<qreal>(logicalHeight) - kDotSize) * 0.5;
                p.setPen(Qt::NoPen);
                p.setBrush(dangerCol);
                p.drawEllipse(QRectF(curX, dotY, kDotSize, kDotSize));
                curX += kDotSize + 6.0;
                hasLeadingMark = true;
            }
            if (!iconImage.isNull()) {
                const qreal iconSize = isCompactBar ? 14.0 : 16.0;
                if (curX + iconSize <= titleRight) {
                    const qreal iconY = (static_cast<qreal>(logicalHeight) - iconSize) * 0.5;
                    const qreal iconOpacity = (st.urgent || clampedFocus >= 0.5f)
                        ? 1.0
                        : static_cast<qreal>(DecorationStyle::kUnfocusedTitleOpacity);
                    p.save();
                    p.setOpacity(iconOpacity);
                    p.drawImage(QRectF(curX, iconY, iconSize, iconSize), iconImage);
                    p.restore();
                    curX += iconSize;
                    hasLeadingMark = true;
                    drewIcon = true;
                }
            }
            const qreal titleLeft = hasLeadingMark ? (curX + (drewIcon ? 10.0 : 4.0)) : curX;

            // Strong elided title, 12 px at the text size of the design: full Theme.text on focus, 65% Theme.muted when
            // unfocused.
            const qreal availW = titleRight - titleLeft;
            if (!title.isEmpty() && availW > 8.0) {
                const qreal titleOpacity = static_cast<qreal>(DecorationStyle::kUnfocusedTitleOpacity)
                    + (1.0 - static_cast<qreal>(DecorationStyle::kUnfocusedTitleOpacity)) * clampedFocus;
                const QColor blendedTitle = lerpColor(style.mutedTextColor, style.textColor, clampedFocus);
                p.setFont(strongFont);
                p.setPen(withAlpha(blendedTitle, blendedTitle.alphaF() * titleOpacity));
                const QFontMetricsF fm(strongFont);
                const QString elided = fm.elidedText(title, Qt::ElideRight, availW);
                p.drawText(QRectF(titleLeft, 0.0, availW, static_cast<qreal>(logicalHeight)),
                           Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, elided);
            }
            p.restore();
        }
    }

    p.end();
    return img;
}

QImage SsdChromeCache::rasterizeFrameOverlay(std::int32_t outerWidth, std::int32_t outerHeight,
                                             std::int32_t borderWidth, std::int32_t titleBarHeight, double scale,
                                             float focusFade, const DecorationStyle& style,
                                             const DecorationThemePack& themePack)
{
    if (outerWidth <= 0 || outerHeight <= 0 || !themePack.hasFrameChrome()) {
        return {};
    }
    constexpr int kMaxFrameRasterPx = 4096;
    const double effScale = (std::isfinite(scale) && scale > 0.01) ? std::clamp(scale, 0.1, 8.0) : 1.0;
    const int pxW =
        std::clamp(static_cast<int>(std::lround(static_cast<double>(outerWidth) * effScale)), 1, kMaxFrameRasterPx);
    const int pxH =
        std::clamp(static_cast<int>(std::lround(static_cast<double>(outerHeight) * effScale)), 1, kMaxFrameRasterPx);

    QImage img(pxW, pxH, QImage::Format_RGBA8888_Premultiplied);
    if (img.isNull()) {
        return {};
    }
    img.fill(Qt::transparent);

    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.scale(static_cast<qreal>(pxW) / static_cast<qreal>(outerWidth),
            static_cast<qreal>(pxH) / static_cast<qreal>(outerHeight));

    const QRectF fullRect(0.0, 0.0, static_cast<qreal>(outerWidth), static_cast<qreal>(outerHeight));
    const QByteArray& rawFrame = (focusFade < 0.5f && !themePack.frameInactiveSvg.isEmpty())
        ? themePack.frameInactiveSvg
        : themePack.frameActiveSvg;
    if (!rawFrame.isEmpty()) {
        const QByteArray resolved = resolveDecorationThemeSvgTokens(rawFrame, themePack, style, focusFade);
        (void)renderNineSliceSvg(p, resolved, fullRect, themePack.frameNineSlice, effScale);
    }

    // Punch a transparent interior cutout for both titlebar and client surface so opaque frame borders never obscure
    // the SSD titlebar (title, icon, buttons) or client content, leaving only the outer border ring + corner ornaments.
    const std::int32_t bw = std::max<std::int32_t>(0, borderWidth);
    (void)titleBarHeight;
    const std::int32_t innerW = outerWidth - 2 * bw;
    const std::int32_t innerH = outerHeight - 2 * bw;
    if (innerW > 0 && innerH > 0) {
        p.save();
        p.setCompositionMode(QPainter::CompositionMode_Clear);
        p.fillRect(QRectF(static_cast<qreal>(bw), static_cast<qreal>(bw), static_cast<qreal>(innerW),
                          static_cast<qreal>(innerH)),
                   Qt::transparent);
        p.restore();
    }

    // Draw corner ornaments at the four outer corners of the frame.
    const qreal ornSz =
        std::min<qreal>(static_cast<qreal>(std::clamp<std::int32_t>(themePack.cornerOrnaments.sizePx, 4, 128)),
                        std::min<qreal>(static_cast<qreal>(outerWidth) * 0.5, static_cast<qreal>(outerHeight) * 0.5));
    auto drawOrnament = [&](const QByteArray& rawSvg, const QRectF& dst) {
        if (rawSvg.isEmpty() || dst.isEmpty()) {
            return;
        }
        const QByteArray resolved = resolveDecorationThemeSvgTokens(rawSvg, themePack, style, focusFade);
        QSvgRenderer svg(resolved);
        if (svg.isValid()) {
            svg.render(&p, dst);
        }
    };
    if (ornSz > 0.0) {
        drawOrnament(themePack.cornerOrnaments.topLeft, QRectF(0.0, 0.0, ornSz, ornSz));
        drawOrnament(themePack.cornerOrnaments.topRight,
                     QRectF(static_cast<qreal>(outerWidth) - ornSz, 0.0, ornSz, ornSz));
        drawOrnament(themePack.cornerOrnaments.bottomLeft,
                     QRectF(0.0, static_cast<qreal>(outerHeight) - ornSz, ornSz, ornSz));
        drawOrnament(
            themePack.cornerOrnaments.bottomRight,
            QRectF(static_cast<qreal>(outerWidth) - ornSz, static_cast<qreal>(outerHeight) - ornSz, ornSz, ornSz));
    }

    p.end();
    return img;
}

QImage SsdChromeCache::rasterizeTabChips(const RectI& barRectLogical, const std::vector<RectI>& segmentRectsLogical,
                                         const std::vector<QString>& titles, int currentIndex,
                                         const std::vector<bool>& urgentFlags, double scale,
                                         const TabIndicatorConfig& config, const DecorationStyle& style,
                                         const QString& preferredFontFamily)
{
    const double effScale = (std::isfinite(scale) && scale > 0.01) ? scale : 1.0;
    const int pxW = std::max(1, static_cast<int>(std::lround(static_cast<double>(barRectLogical.width) * effScale)));
    const int pxH = std::max(1, static_cast<int>(std::lround(static_cast<double>(barRectLogical.height) * effScale)));

    QImage img(pxW, pxH, QImage::Format_RGBA8888_Premultiplied);
    img.fill(Qt::transparent);

    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.scale(static_cast<qreal>(pxW) / static_cast<qreal>(std::max(1, barRectLogical.width)),
            static_cast<qreal>(pxH) / static_cast<qreal>(std::max(1, barRectLogical.height)));

    const bool vertical = (config.edge == TabIndicatorEdge::Left);
    const qreal radius = static_cast<qreal>(config.chipRadiusPx);
    const QFont chipFont = resolveUiFont(style.textPx(12, vertical ? barRectLogical.width : barRectLogical.height),
                                         UiTextWeight::Strong, preferredFontFamily);
    const QFontMetricsF fm(chipFont);

    const QColor accentCol = colorFromRgba(style.accentColor);
    const QColor dangerCol = colorFromRgba(style.dangerColor);
    const QColor chipCol = colorFromRgba(style.chipColor);
    const QColor lineCol = colorFromRgba(style.inactiveBorderColor);
    const QColor inkCol = colorFromRgba(style.inkColor);
    const QColor mutedCol = colorFromRgba(style.mutedTextColor);

    const std::size_t count = std::min(segmentRectsLogical.size(), titles.size());
    for (std::size_t i = 0; i < count; ++i) {
        const RectI& seg = segmentRectsLogical[i];
        const QRectF localRect(static_cast<qreal>(seg.x - barRectLogical.x),
                               static_cast<qreal>(seg.y - barRectLogical.y), static_cast<qreal>(seg.width),
                               static_cast<qreal>(seg.height));
        const bool isCurrent = (static_cast<int>(i) == currentIndex);
        const bool isUrgent = (i < urgentFlags.size() && urgentFlags[i]);

        const QColor fill = isUrgent ? dangerCol : (isCurrent ? accentCol : chipCol);
        p.setBrush(fill);
        if (!isCurrent && !isUrgent) {
            p.setPen(QPen(lineCol, 1.0));
            p.drawRoundedRect(localRect.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        } else {
            p.setPen(Qt::NoPen);
            p.drawRoundedRect(localRect, radius, radius);
        }

        const qreal textExtent = (vertical ? localRect.height() : localRect.width()) - 16.0;
        if (textExtent > 6.0 && !titles[i].isEmpty()) {
            p.save();
            p.setFont(chipFont);
            p.setPen((isCurrent || isUrgent) ? inkCol : mutedCol);
            const QString elided = fm.elidedText(titles[i], Qt::ElideRight, textExtent);
            p.translate(localRect.center());
            if (vertical) {
                p.rotate(-90.0);
            }
            const qreal thickness = vertical ? localRect.width() : localRect.height();
            p.drawText(QRectF(-textExtent * 0.5, -thickness * 0.5, textExtent, thickness),
                       Qt::AlignCenter | Qt::TextSingleLine, elided);
            p.restore();
        }
    }

    p.end();
    return img;
}

bool SsdChromeCache::prepareEntryTexture(Renderer& renderer, CachedTextureEntry& entry, const QImage& image,
                                         std::vector<PendingUpload>& outUploads)
{
    if (!renderer.isInitialized() || !renderer.device() || !renderer.device()->rhi() || image.isNull()) {
        return false;
    }
    QRhi* const rhi = renderer.device()->rhi();
    const QSize imgSize = image.size();
    const bool needCreate = (!entry.texture || entry.texture->pixelSize() != imgSize);
    if (needCreate) {
        if (entry.externalId != 0) {
            renderer.unregisterExternalTexture(entry.externalId);
            entry.externalId = 0;
        }
        if (entry.texture) {
            renderer.device()->deferredDestroy().enqueue(std::move(entry.texture), renderer.frameSerial());
        }
        entry.texture.reset(rhi->newTexture(QRhiTexture::RGBA8, imgSize, 1, QRhiTexture::UsedAsTransferSource));
        if (!entry.texture || !entry.texture->create()) {
            entry.texture.reset();
            return false;
        }
        entry.externalId = renderer.registerExternalTexture(entry.texture.get(), /*yInverted=*/false);
        if (entry.externalId == 0) {
            entry.texture.reset();
            return false;
        }
    }

    QImage rgba = (image.format() == QImage::Format_RGBA8888_Premultiplied)
        ? image
        : image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    outUploads.push_back(PendingUpload{entry.texture.get(), std::move(rgba)});
    return true;
}

void SsdChromeCache::sync(Compositor& compositor, Renderer& renderer,
                          const std::unordered_map<ViewId, bool>* tiledByView)
{
    const auto viewTiled = [&](ViewId vid) {
        if (tiledByView) {
            if (const auto it = tiledByView->find(vid); it != tiledByView->end()) {
                return it->second;
            }
        }
        return compositor.isViewTiled(vid);
    };
    if (!renderer.isInitialized() || !renderer.device() || !renderer.device()->rhi()) {
        return;
    }
    QRhi* const rhi = renderer.device()->rhi();
    if (rhi->isRecordingFrame()) {
        return;
    }

    std::vector<PendingUpload> pendingUploads;
    std::vector<std::pair<ViewId, TitlebarKey>> updatedTitlebars;
    std::vector<std::pair<ViewId, FrameKey>> updatedFrames;
    std::vector<std::pair<TabGroupId, TabChipKey>> updatedTabChips;

    const DecorationStyle& initialStyle = compositor.decorationStyle();
    const DecorationThemePack* const activeThemePack = resolveActiveThemePack(initialStyle);
    if (activeThemePack) {
        compositor.setActiveDecorationThemeRuntime(activeThemePack->layoutMetrics, m_loadedThemeSurfacePack);
    } else {
        compositor.setActiveDecorationThemeRuntime(DecorationThemeLayoutMetrics{}, {});
    }
    // The call above moves themeRevision when the runtime values change. The pack is the one that
    // was just loaded, so do not load it from disk again for the new revision.
    m_loadedThemeRevision = compositor.decorationStyle().themeRevision;
    const DecorationStyle& style = compositor.decorationStyle();
    const AppearanceConfig& appearance = compositor.appearanceConfig();
    if (m_interfaceFontSource != compositor.interfaceFont()) {
        m_interfaceFontSource = compositor.interfaceFont();
        m_uiFontFamily = QString::fromStdString(compositor.interfaceFont());
    }
    if (m_iconThemeSource != appearance.iconTheme) {
        m_iconThemeSource = appearance.iconTheme;
        m_iconTheme = QString::fromStdString(appearance.iconTheme).trimmed();
        if (!m_iconTheme.isEmpty() && QIcon::themeName() != m_iconTheme) {
            QIcon::setThemeName(m_iconTheme);
        }
    }
    const QString& uiFontFamily = m_uiFontFamily;
    const std::int32_t tbH = style.resolvedTitleBarHeight();

    // 1. Synchronize cached SSD title bars for all mapped SSD views.
    std::vector<ViewId> staleViews;
    for (const auto& [vid, entry] : m_titlebars) {
        const ViewHot* const vh = compositor.views().hot(vid);
        const bool keep = vh && style.enabled && vh->serverDecorations && vh->mapped && !vh->noBorder
            && !compositor.isViewFullscreen(vid) && tbH > 0 && vh->geometry.width > 0;
        if (!keep) {
            staleViews.push_back(vid);
        }
    }
    for (const ViewId vid : staleViews) {
        auto it = m_titlebars.find(vid);
        if (it == m_titlebars.end()) {
            continue;
        }
        compositor.setViewTitlebarTexture(vid, 0);
        if (it->second.externalId != 0) {
            renderer.unregisterExternalTexture(it->second.externalId);
        }
        if (it->second.texture) {
            renderer.device()->deferredDestroy().enqueue(std::move(it->second.texture), renderer.frameSerial());
        }
        m_titlebars.erase(it);
    }

    if (style.enabled && tbH > 0) {
        for (const ViewId vid : compositor.views().ids()) {
            const ViewHot* const vh = compositor.views().hot(vid);
            if (!vh || !vh->serverDecorations || !vh->mapped || vh->noBorder || compositor.isViewFullscreen(vid)
                || vh->geometry.width <= 0) {
                continue;
            }
            const double scale = outputScaleForView(compositor, *vh);
            const std::int32_t pxW =
                std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(vh->geometry.width * scale)));
            const std::int32_t pxH = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(tbH * scale)));
            const bool isActive = (compositor.activeView() == vid);
            const bool isMaximized = compositor.isViewMaximized(vid);
            const bool isTiled = viewTiled(vid);
            const bool isPinned = vh->sticky || vh->keepAbove;
            const std::array<std::uint16_t, 4> resolvedRadii =
                style.resolvedBorder(vh->borderRule, isTiled, isActive, isMaximized, vh->urgent).frameRadii;
            const std::uint16_t topRad = std::max(resolvedRadii[0], resolvedRadii[1]);
            const float focusVal =
                std::clamp(vh->focusFadeActive ? vh->focusFade : (isActive ? 1.0f : 0.0f), 0.0f, 1.0f);

            const bool integratedTabs = compositor.hasIntegratedSsdTabStrip(vid);
            std::uint64_t tabStripRev = 0;
            bool anyTabUrgent = vh->urgent;
            if (integratedTabs && vh->tabGroup.isValid()) {
                if (const TabGroupHot* const gh = compositor.tabGroups().hot(vh->tabGroup)) {
                    tabStripRev = gh->indicatorCacheRevision;
                }
                if (const TabGroupCold* const gc = compositor.tabGroups().cold(vh->tabGroup)) {
                    for (const ViewId tabVid : gc->views) {
                        if (const ViewHot* const tvh = compositor.views().hot(tabVid); tvh && tvh->urgent) {
                            anyTabUrgent = true;
                            break;
                        }
                    }
                }
            }

            TitlebarKey key;
            key.pixelWidth = pxW;
            key.pixelHeight = pxH;
            key.scaleMilli = static_cast<std::int32_t>(std::lround(scale * 1000.0));
            key.titlebarRevision = vh->titlebarCacheRevision;
            key.iconRevision = vh->iconRevision;
            key.themeRevision = style.themeRevision;
            key.tabStripRevision = tabStripRev;
            key.focusFadeByte = static_cast<std::uint8_t>(std::lround(focusVal * 255.0f));
            key.topRadius = topRad;
            key.hovered = vh->hoveredSsdButton;
            key.pressed = vh->pressedSsdButton;
            key.hoveredTabIndex = integratedTabs ? vh->hoveredTabIndex : std::int16_t{-1};
            key.hoveredTabClose = integratedTabs && vh->hoveredTabClose;
            key.showButtons = vh->ssdButtonsVisible;
            key.urgent = anyTabUrgent;
            key.maximized = isMaximized;
            key.pinned = isPinned;
            key.shaded = vh->shaded;

            CachedTextureEntry& entry = m_titlebars[vid];
            if (entry.externalId != 0 && entry.texture && entry.titleKey == key) {
                if (vh->titlebarTextureId != entry.externalId) {
                    compositor.setViewTitlebarTexture(vid, entry.externalId);
                }
                continue;
            }

            QString title;
            if (const ViewCold* const vc = compositor.views().cold(vid)) {
                title = QString::fromStdString(vc->title.empty() ? vc->appId : vc->title);
            }
            SsdTitlebarState tbState;
            tbState.urgent = anyTabUrgent;
            tbState.maximized = isMaximized;
            tbState.pinned = isPinned;
            tbState.shaded = vh->shaded;
            tbState.topRadius = topRad;
            tbState.hoveredTabIndex = integratedTabs ? static_cast<int>(vh->hoveredTabIndex) : -1;
            tbState.hoveredTabClose = integratedTabs && vh->hoveredTabClose;

            QImage iconImg;
            if (integratedTabs && vh->tabGroup.isValid()) {
                const TabGroupHot* const gh = compositor.tabGroups().hot(vh->tabGroup);
                const TabGroupCold* const gc = compositor.tabGroups().cold(vh->tabGroup);
                if (gh && gc && gc->views.size() >= 2) {
                    tbState.tabs.reserve(gc->views.size());
                    for (std::size_t i = 0; i < gc->views.size(); ++i) {
                        const ViewId tabVid = gc->views[i];
                        if (tabVid == gh->activeView) {
                            tbState.currentTabIndex = static_cast<int>(i);
                        }
                        SsdTitlebarTabItem item;
                        if (const ViewCold* const tvc = compositor.views().cold(tabVid)) {
                            item.title = QString::fromStdString(tvc->title.empty() ? tvc->appId : tvc->title);
                        }
                        if (const ViewHot* const tvh = compositor.views().hot(tabVid)) {
                            item.urgent = tvh->urgent;
                        }
                        item.icon = windowIcon(compositor, tabVid, scale);
                        tbState.tabs.push_back(std::move(item));
                    }
                }
            } else {
                iconImg = windowIcon(compositor, vid, scale);
            }

            const QImage rendered = rasterizeTitlebar(vh->geometry.width, tbH, scale, title, iconImg, focusVal,
                                                      vh->hoveredSsdButton, vh->pressedSsdButton, vh->ssdButtonsVisible,
                                                      style, activeThemePack, uiFontFamily, &tbState);
            if (prepareEntryTexture(renderer, entry, rendered, pendingUploads)) {
                updatedTitlebars.emplace_back(vid, key);
            }
        }
    }

    // 1b. Synchronize cached 9-slice SVG frame borders and corner ornaments when provided by the active theme pack.
    const bool wantFrames = style.enabled && activeThemePack && activeThemePack->hasFrameChrome();
    std::vector<ViewId> staleFrames;
    for (const auto& [vid, entry] : m_frames) {
        const ViewHot* const vh = compositor.views().hot(vid);
        const bool keep = wantFrames && vh && vh->serverDecorations && vh->mapped && !vh->noBorder
            && !compositor.isViewFullscreen(vid) && !compositor.isViewMaximized(vid) && vh->geometry.width > 0;
        if (!keep) {
            staleFrames.push_back(vid);
        }
    }
    for (const ViewId vid : staleFrames) {
        auto it = m_frames.find(vid);
        if (it == m_frames.end()) {
            continue;
        }
        compositor.setViewFrameTexture(vid, 0);
        if (it->second.externalId != 0) {
            renderer.unregisterExternalTexture(it->second.externalId);
        }
        if (it->second.texture) {
            renderer.device()->deferredDestroy().enqueue(std::move(it->second.texture), renderer.frameSerial());
        }
        m_frames.erase(it);
    }

    if (wantFrames) {
        for (const ViewId vid : compositor.views().ids()) {
            const ViewHot* const vh = compositor.views().hot(vid);
            if (!vh || !vh->serverDecorations || !vh->mapped || vh->noBorder || compositor.isViewFullscreen(vid)
                || compositor.isViewMaximized(vid) || vh->geometry.width <= 0) {
                continue;
            }
            const bool isActive = (compositor.activeView() == vid);
            const bool isTiled = viewTiled(vid);
            const std::int32_t bw =
                style.resolvedBorder(vh->borderRule, isTiled, isActive, /*maximized=*/false, vh->urgent).outside;
            const std::int32_t bodyH = vh->shaded ? 0 : vh->geometry.height;
            const std::int32_t outerW = vh->geometry.width + 2 * bw;
            const std::int32_t outerH = bodyH + tbH + 2 * bw;
            if (outerW <= 0 || outerH <= 0) {
                continue;
            }
            const double scale = outputScaleForView(compositor, *vh);
            const std::int32_t pxW = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(outerW * scale)));
            const std::int32_t pxH = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(outerH * scale)));
            const float focusVal =
                std::clamp(vh->focusFadeActive ? vh->focusFade : (isActive ? 1.0f : 0.0f), 0.0f, 1.0f);

            FrameKey key;
            key.pixelWidth = pxW;
            key.pixelHeight = pxH;
            key.borderWidth = bw;
            key.titleBarHeight = tbH;
            key.scaleMilli = static_cast<std::int32_t>(std::lround(scale * 1000.0));
            key.themeRevision = style.themeRevision;
            key.focusFadeByte = static_cast<std::uint8_t>(std::lround(focusVal * 255.0f));

            CachedTextureEntry& entry = m_frames[vid];
            if (entry.externalId != 0 && entry.texture && entry.frameKey == key) {
                if (vh->frameTextureId != entry.externalId) {
                    compositor.setViewFrameTexture(vid, entry.externalId);
                }
                continue;
            }

            const QImage rendered =
                rasterizeFrameOverlay(outerW, outerH, bw, tbH, scale, focusVal, style, *activeThemePack);
            if (prepareEntryTexture(renderer, entry, rendered, pendingUploads)) {
                updatedFrames.emplace_back(vid, key);
            }
        }
    }

    // 2. Synchronize cached chips-mode scroll tab indicator textures.
    const TabIndicatorConfig& tabCfg = compositor.tabIndicatorConfig();
    const bool wantChips = tabCfg.enabled && tabCfg.style == TabIndicatorStyle::Chips;
    std::vector<TabGroupId> staleGroups;
    for (const auto& [gid, entry] : m_tabChips) {
        const TabGroupHot* const gh = compositor.tabGroups().hot(gid);
        const bool integrated = gh && compositor.hasIntegratedSsdTabStrip(gh->activeView);
        if (!wantChips || !compositor.tabGroups().alive(gid) || integrated) {
            staleGroups.push_back(gid);
        }
    }
    for (const TabGroupId gid : staleGroups) {
        auto it = m_tabChips.find(gid);
        if (it == m_tabChips.end()) {
            continue;
        }
        if (compositor.tabGroups().alive(gid)) {
            compositor.setTabGroupIndicatorTexture(gid, 0);
        }
        if (it->second.externalId != 0) {
            renderer.unregisterExternalTexture(it->second.externalId);
        }
        if (it->second.texture) {
            renderer.device()->deferredDestroy().enqueue(std::move(it->second.texture), renderer.frameSerial());
        }
        m_tabChips.erase(it);
    }

    if (wantChips) {
        std::vector<RectI> segments;
        for (const TabGroupId gid : compositor.tabGroups().ids()) {
            const TabGroupHot* const gh = compositor.tabGroups().hot(gid);
            const TabGroupCold* const gc = compositor.tabGroups().cold(gid);
            if (!gh || !gc || gc->views.size() < 2 || compositor.hasIntegratedSsdTabStrip(gh->activeView)) {
                continue;
            }
            RectI barRect;
            if (!compositor.computeTabIndicatorLayout(gid, barRect, segments,
                                                      /*anyWorkspace=*/compositor.isWorkspaceStreamActive())) {
                continue;
            }
            const ViewHot* const activeVh = compositor.views().hot(gh->activeView);
            const double scale = activeVh ? outputScaleForView(compositor, *activeVh) : 1.0;
            const std::int32_t pxW =
                std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(barRect.width * scale)));
            const std::int32_t pxH =
                std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(barRect.height * scale)));

            TabChipKey key;
            key.pixelWidth = pxW;
            key.pixelHeight = pxH;
            key.scaleMilli = static_cast<std::int32_t>(std::lround(scale * 1000.0));
            key.indicatorRevision = gh->indicatorCacheRevision;
            key.themeRevision = style.themeRevision;
            key.style = tabCfg.style;
            key.edge = tabCfg.edge;

            CachedTextureEntry& entry = m_tabChips[gid];
            if (entry.externalId != 0 && entry.texture && entry.tabKey == key) {
                if (gh->indicatorTextureId != entry.externalId) {
                    compositor.setTabGroupIndicatorTexture(gid, entry.externalId);
                }
                continue;
            }

            std::vector<QString> titles;
            std::vector<bool> urgentFlags;
            titles.reserve(gc->views.size());
            urgentFlags.reserve(gc->views.size());
            int currentIdx = 0;
            for (std::size_t i = 0; i < gc->views.size(); ++i) {
                const ViewId tabVid = gc->views[i];
                if (tabVid == gh->activeView) {
                    currentIdx = static_cast<int>(i);
                }
                const ViewHot* const tvh = compositor.views().hot(tabVid);
                urgentFlags.push_back(tvh && tvh->urgent);
                QString label;
                if (const ViewCold* const tvc = compositor.views().cold(tabVid)) {
                    label = QString::fromStdString(tvc->title.empty() ? tvc->appId : tvc->title);
                }
                titles.push_back(label);
            }

            const QImage rendered = rasterizeTabChips(barRect, segments, titles, currentIdx, urgentFlags, scale, tabCfg,
                                                      style, uiFontFamily);
            if (prepareEntryTexture(renderer, entry, rendered, pendingUploads)) {
                updatedTabChips.emplace_back(gid, key);
            }
        }
    }

    if (pendingUploads.empty()) {
        return;
    }

    // Batch all dirty titlebar and tab-chip uploads into a single QRhi offscreen submission.
    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            renderer.markDeviceLost();
        }
        return;
    }
    QRhiResourceUpdateBatch* const batch = rhi->nextResourceUpdateBatch();
    if (!batch) {
        (void)rhi->endOffscreenFrame();
        return;
    }
    for (const PendingUpload& up : pendingUploads) {
        if (up.texture && !up.rgbaImage.isNull()) {
            batch->uploadTexture(up.texture, up.rgbaImage);
        }
    }
    cb->resourceUpdate(batch);
    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
    if (endRes != QRhi::FrameOpSuccess) {
        if (endRes == QRhi::FrameOpDeviceLost) {
            renderer.markDeviceLost();
        }
        return;
    }

    for (const auto& [vid, key] : updatedTitlebars) {
        if (auto it = m_titlebars.find(vid); it != m_titlebars.end() && it->second.externalId != 0) {
            it->second.titleKey = key;
            ++m_titlebarRasterizeCount;
            compositor.setViewTitlebarTexture(vid, it->second.externalId);
        }
    }
    for (const auto& [vid, key] : updatedFrames) {
        if (auto it = m_frames.find(vid); it != m_frames.end() && it->second.externalId != 0) {
            it->second.frameKey = key;
            ++m_frameOverlayRasterizeCount;
            compositor.setViewFrameTexture(vid, it->second.externalId);
        }
    }
    for (const auto& [gid, key] : updatedTabChips) {
        if (auto it = m_tabChips.find(gid); it != m_tabChips.end() && it->second.externalId != 0) {
            it->second.tabKey = key;
            ++m_tabChipRasterizeCount;
            compositor.setTabGroupIndicatorTexture(gid, it->second.externalId);
        }
    }
}

void SsdChromeCache::releaseGpuResources(Compositor* compositor, Renderer* renderer, bool deferDestroy)
{
    const bool canDefer = deferDestroy && renderer && renderer->isInitialized() && renderer->device() != nullptr;
    for (auto& [vid, entry] : m_titlebars) {
        if (compositor && compositor->views().alive(vid)) {
            compositor->setViewTitlebarTexture(vid, 0);
        }
        if (renderer && entry.externalId != 0) {
            renderer->unregisterExternalTexture(entry.externalId);
        }
        entry.externalId = 0;
        if (entry.texture) {
            if (canDefer) {
                renderer->device()->deferredDestroy().enqueue(std::move(entry.texture), renderer->frameSerial());
            } else {
                entry.texture.reset();
            }
        }
    }
    m_titlebars.clear();

    for (auto& [vid, entry] : m_frames) {
        if (compositor && compositor->views().alive(vid)) {
            compositor->setViewFrameTexture(vid, 0);
        }
        if (renderer && entry.externalId != 0) {
            renderer->unregisterExternalTexture(entry.externalId);
        }
        entry.externalId = 0;
        if (entry.texture) {
            if (canDefer) {
                renderer->device()->deferredDestroy().enqueue(std::move(entry.texture), renderer->frameSerial());
            } else {
                entry.texture.reset();
            }
        }
    }
    m_frames.clear();

    for (auto& [gid, entry] : m_tabChips) {
        if (compositor && compositor->tabGroups().alive(gid)) {
            compositor->setTabGroupIndicatorTexture(gid, 0);
        }
        if (renderer && entry.externalId != 0) {
            renderer->unregisterExternalTexture(entry.externalId);
        }
        entry.externalId = 0;
        if (entry.texture) {
            if (canDefer) {
                renderer->device()->deferredDestroy().enqueue(std::move(entry.texture), renderer->frameSerial());
            } else {
                entry.texture.reset();
            }
        }
    }
    m_tabChips.clear();
}

} // namespace Phosphor
