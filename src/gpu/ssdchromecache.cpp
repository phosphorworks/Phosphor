// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/SsdChromeCache.h>

#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>

#include <QColor>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QIcon>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QSvgRenderer>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace Phosphor {

namespace {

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

void drawWindowButtonGlyph(QPainter& p, SsdButton btn, const QRectF& rect, const QColor& glyphColor,
                           const QColor& hoverFill, bool hovered, bool pressed, float focusFade,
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

    if (hovered || pressed) {
        p.setPen(Qt::NoPen);
        p.setBrush(hoverFill);
        p.drawRoundedRect(rect, 10.0, 10.0);
    }

    // 1.7 stroke on the 24-unit icon grid scaled to 16 px icon box inside the 28 px target.
    QPen pen(glyphColor, 1.7 * (16.0 / 24.0), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    if (btn == SsdButton::Minimize) {
        p.drawLine(QPointF(center.x() - 4.5, center.y()), QPointF(center.x() + 4.5, center.y()));
    } else if (btn == SsdButton::Maximize) {
        p.drawRoundedRect(QRectF(center.x() - 4.5, center.y() - 4.5, 9.0, 9.0), 1.5, 1.5);
    } else if (btn == SsdButton::Close) {
        p.drawLine(QPointF(center.x() - 4.2, center.y() - 4.2), QPointF(center.x() + 4.2, center.y() + 4.2));
        p.drawLine(QPointF(center.x() + 4.2, center.y() - 4.2), QPointF(center.x() - 4.2, center.y() + 4.2));
    } else if (btn == SsdButton::Pin) {
        p.drawEllipse(center, 3.8, 3.8);
        p.drawLine(QPointF(center.x(), center.y() + 3.8), QPointF(center.x(), center.y() + 6.2));
    } else if (btn == SsdButton::Shade) {
        p.drawLine(QPointF(center.x() - 4.2, center.y() + 1.5), QPointF(center.x(), center.y() - 2.8));
        p.drawLine(QPointF(center.x(), center.y() - 2.8), QPointF(center.x() + 4.2, center.y() + 1.5));
    }
    p.restore();
}

} // namespace

SsdChromeCache::SsdChromeCache() = default;

SsdChromeCache::~SsdChromeCache() = default;

QFont SsdChromeCache::resolveUiFont(int pixelSize, QFont::Weight weight, const QString& preferredFamily)
{
    static const QString kResolvedFamily = []() -> QString {
        const QStringList families = QFontDatabase::families();
        for (const QString& candidate :
             {QStringLiteral("Manrope"), QStringLiteral("Inter"), QStringLiteral("Noto Sans")}) {
            if (families.contains(candidate, Qt::CaseInsensitive)) {
                return candidate;
            }
        }
        return QString();
    }();

    QFont font;
    const QString trimmedPref = preferredFamily.trimmed();
    if (!trimmedPref.isEmpty()) {
        font.setFamily(trimmedPref);
    } else if (!kResolvedFamily.isEmpty()) {
        font.setFamily(kResolvedFamily);
    }
    font.setPixelSize(pixelSize);
    font.setWeight(weight);
    return font;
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
            QImage raw(best->pixels.data(), best->width, best->height, rowStride, fmt);
            return raw.convertToFormat(QImage::Format_ARGB32_Premultiplied);
        }
    }

    if (!icon.name.empty()) {
        const QIcon themed = QIcon::fromTheme(QString::fromStdString(icon.name));
        if (!themed.isNull()) {
            return themed.pixmap(targetPx, targetPx).toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied);
        }
    }
    return {};
}

const DecorationThemePack* SsdChromeCache::resolveActiveThemePack(const DecorationStyle& style)
{
    if (style.decorationTheme.empty()) {
        m_loadedThemeId.clear();
        m_loadedThemeRevision = style.themeRevision;
        m_loadedThemePack.reset();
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
    return m_loadedThemePack ? &(*m_loadedThemePack) : nullptr;
}

QImage SsdChromeCache::rasterizeTitlebar(std::int32_t logicalWidth, std::int32_t logicalHeight, double scale,
                                         const QString& title, const QImage& iconImage, float focusFade,
                                         SsdButton hoveredButton, SsdButton pressedButton, bool showButtons,
                                         const DecorationStyle& style, const DecorationThemePack* themePack,
                                         const QString& preferredFontFamily)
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

    // Surface background fill (or 9-slice SVG titlebar asset from active decoration theme pack).
    const QRectF fullRect(0.0, 0.0, static_cast<qreal>(logicalWidth), static_cast<qreal>(logicalHeight));
    bool renderedThemeBg = false;
    if (themePack) {
        const QByteArray& rawBg = (focusFade < 0.5f && !themePack->titlebarInactiveSvg.isEmpty())
            ? themePack->titlebarInactiveSvg
            : themePack->titlebarActiveSvg;
        if (!rawBg.isEmpty()) {
            const QByteArray resolved = resolveDecorationThemeSvgTokens(rawBg, *themePack, style, focusFade);
            renderedThemeBg = renderNineSliceSvg(p, resolved, fullRect, themePack->titlebarNineSlice, effScale);
        }
    }
    if (!renderedThemeBg) {
        const QColor bg = lerpColor(style.inactiveTitleColor, style.activeTitleColor, focusFade);
        p.fillRect(fullRect, bg);
    }

    const QColor textCol = lerpColor(style.mutedTextColor, style.textColor, focusFade);
    const QColor hoverFill = colorFromRgba(style.hoverFillColor);

    std::int32_t titleLeftInt = std::clamp<std::int32_t>(style.themeLayout.paddingLeft, 0, std::max(0, logicalWidth));
    std::int32_t titleRightInt = std::max<std::int32_t>(
        titleLeftInt, logicalWidth - std::clamp<std::int32_t>(style.themeLayout.paddingRight, 0, 128));
    const SsdButtonLayout btnSlots = showButtons
        ? computeSsdButtonLayout(logicalWidth, logicalHeight, style, titleLeftInt, titleRightInt)
        : SsdButtonLayout{};

    // Leading 16 px toplevel icon placed after any left-side titlebar buttons.
    qreal titleLeft = static_cast<qreal>(titleLeftInt);
    if (!iconImage.isNull()) {
        const qreal iconSize = 16.0;
        const qreal iconX = titleLeft;
        const qreal iconY = (static_cast<qreal>(logicalHeight) - iconSize) * 0.5;
        p.drawImage(QRectF(iconX, iconY, iconSize, iconSize), iconImage);
        titleLeft = iconX + iconSize + 10.0;
    }

    for (const SsdButtonSlot& slot : btnSlots) {
        const QRectF btnRect(slot.localRect.x, slot.localRect.y, slot.localRect.width, slot.localRect.height);
        drawWindowButtonGlyph(p, slot.button, btnRect, textCol, hoverFill, hoveredButton == slot.button,
                              pressedButton == slot.button, focusFade, style, themePack);
    }

    // 12 px DemiBold elided title (Metrics.textLabel = 12, Metrics.weightStrong = Font.DemiBold).
    const qreal titleRight = static_cast<qreal>(titleRightInt);
    const qreal availW = titleRight - titleLeft;
    if (!title.isEmpty() && availW > 8.0) {
        const QFont uiFont = resolveUiFont(12, QFont::DemiBold, preferredFontFamily);
        p.setFont(uiFont);
        p.setPen(textCol);
        const QFontMetricsF fm(uiFont);
        const QString elided = fm.elidedText(title, Qt::ElideRight, availW);
        p.drawText(QRectF(titleLeft, 0.0, availW, static_cast<qreal>(logicalHeight)),
                   Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, elided);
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
    const QFont chipFont = resolveUiFont(12, QFont::DemiBold, preferredFontFamily);
    const QFontMetricsF fm(chipFont);

    const QColor accentCol = colorFromRgba(style.accentColor);
    const QColor dangerCol = colorFromRgba(style.dangerColor);
    const QColor shellCol = colorFromRgba(style.shellSurfaceColor);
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

        const QColor fill = isUrgent ? dangerCol : (isCurrent ? accentCol : shellCol);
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

void SsdChromeCache::sync(Compositor& compositor, Renderer& renderer)
{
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
        compositor.setActiveDecorationThemeRuntime(activeThemePack->layoutMetrics,
                                                   activeThemePack->surfaceShaderPack.toStdString());
    } else {
        compositor.setActiveDecorationThemeRuntime(DecorationThemeLayoutMetrics{}, {});
    }
    const DecorationStyle& style = compositor.decorationStyle();
    const QString uiFontFamily = QString::fromStdString(compositor.appearanceConfig().interfaceFont);
    const QString iconTheme = QString::fromStdString(compositor.appearanceConfig().iconTheme).trimmed();
    if (!iconTheme.isEmpty() && QIcon::themeName() != iconTheme) {
        QIcon::setThemeName(iconTheme);
    }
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
            const float focusVal =
                std::clamp(vh->focusFadeActive ? vh->focusFade : (isActive ? 1.0f : 0.0f), 0.0f, 1.0f);

            TitlebarKey key;
            key.pixelWidth = pxW;
            key.pixelHeight = pxH;
            key.scaleMilli = static_cast<std::int32_t>(std::lround(scale * 1000.0));
            key.titlebarRevision = vh->titlebarCacheRevision;
            key.iconRevision = vh->iconRevision;
            key.themeRevision = style.themeRevision;
            key.focusFadeByte = static_cast<std::uint8_t>(std::lround(focusVal * 255.0f));
            key.hovered = vh->hoveredSsdButton;
            key.pressed = vh->pressedSsdButton;
            key.showButtons = vh->ssdButtonsVisible;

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
            const QImage iconImg = decodeToplevelIcon(compositor, vid, scale);
            const QImage rendered =
                rasterizeTitlebar(vh->geometry.width, tbH, scale, title, iconImg, focusVal, vh->hoveredSsdButton,
                                  vh->pressedSsdButton, vh->ssdButtonsVisible, style, activeThemePack, uiFontFamily);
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
            const std::int32_t bw = isActive ? std::clamp<std::int32_t>(style.borderWidth, 0, 20)
                                             : std::clamp<std::int32_t>(style.inactiveBorderWidth, 0, 20);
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
        if (!wantChips || !compositor.tabGroups().alive(gid)) {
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
            if (!gh || !gc || gc->views.size() < 2) {
                continue;
            }
            RectI barRect;
            if (!compositor.computeTabIndicatorLayout(gid, barRect, segments)) {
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
