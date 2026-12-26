// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>
#include <gpu/SsdChromeCache.h>

#include <QIcon>
#include <QByteArray>
#include <QImage>
#include <QQuickImageProvider>
#include <QString>

#include <algorithm>

namespace Phosphor {

/// Gives the icon of a window: the one that the client set, or the one of its app.
class WindowIconProvider final : public QQuickImageProvider
{
public:
    static constexpr QLatin1StringView kId{"phosphor-window-icon"};

    /// The source of the icon of @p view for an Image in QML. It changes with the icon and the app of the window,
    /// because QML keeps the image of a source.
    [[nodiscard]] static QString urlOf(const Compositor& compositor, ViewId view)
    {
        const ViewHot* const hot = compositor.views().hot(view);
        const ViewCold* const cold = compositor.views().cold(view);
        const QByteArray app = cold ? QByteArray::fromStdString(cold->appId).toPercentEncoding() : QByteArray();
        return QLatin1String("image://") + kId + QLatin1Char('/') + QString::number(view.raw) + QLatin1Char('/')
            + QString::number(hot ? hot->iconRevision : 0) + QLatin1Char('/') + QLatin1StringView(app);
    }

    explicit WindowIconProvider(const Compositor* compositor)
        : QQuickImageProvider(QQmlImageProviderBase::Image)
        , m_compositor(compositor)
    {
    }

    QImage requestImage(const QString& id, QSize* size, const QSize& requested) override
    {
        const ViewId view{id.section(QLatin1Char('/'), 0, 0).toULongLong()};
        const ViewCold* const cold = m_compositor->views().cold(view);
        const int px = std::max(requested.width(), 16);
        QImage image;
        if (cold) {
            image = SsdChromeCache::windowIcon(*m_compositor, view, px / 16.0);
            if (image.isNull()) {
                image =
                    QIcon::fromTheme(QStringLiteral("application-x-executable")).pixmap(QSize(px, px), 1.0).toImage();
            }
        }
        if (image.isNull()) {
            image = QImage(px, px, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
        }
        if (size) {
            *size = image.size();
        }
        return image;
    }

private:
    const Compositor* m_compositor;
};

} // namespace Phosphor
