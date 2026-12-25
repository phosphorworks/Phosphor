// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/SwitcherView.h>

#include <gpu/SsdChromeCache.h>
#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>

#include <QDateTime>
#include <QIcon>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <utility>

static void ensureSwitcherResources()
{
    Q_INIT_RESOURCE(phosphor_switcher);
}

namespace Phosphor {

namespace {

constexpr auto kIconProviderId = "phosphor-window-icon";
constexpr int kMarginPx = 48; ///< The least space beside the switcher
constexpr qint64 kPictureIntervalMs = 100;
constexpr qint64 kPictureMaxAgeMs = 500; ///< For a change that the main surface of the window does not have

/// Gives the icon of a window: the one that the client set, or the one of its app.
class WindowIconProvider final : public QQuickImageProvider
{
public:
    explicit WindowIconProvider(const Compositor* compositor)
        : QQuickImageProvider(QQmlImageProviderBase::Image)
        , m_compositor(compositor)
    {
    }

    QImage requestImage(const QString& id, QSize* size, const QSize& requested) override
    {
        const ViewId view{id.toULongLong()};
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

} // namespace

// ── SwitcherModel ────────────────────────────────────────────────────────────

int SwitcherModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_windows.size());
}

QVariant SwitcherModel::data(const QModelIndex& index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid)) {
        return {};
    }
    const Window& window = m_windows[static_cast<std::size_t>(index.row())];
    switch (role) {
    case TitleRole:
        return window.title;
    case AppIdRole:
        return window.appId;
    case PictureRole:
        return window.picture;
    case IconRole:
        return window.icon;
    case MinimizedRole:
        return window.minimized;
    case UrgentRole:
        return window.urgent;
    default:
        return {};
    }
}

QHash<int, QByteArray> SwitcherModel::roleNames() const
{
    return {{TitleRole, "title"}, {AppIdRole, "appId"},         {PictureRole, "picture"},
            {IconRole, "icon"},   {MinimizedRole, "minimized"}, {UrgentRole, "urgent"}};
}

QString SwitcherModel::currentTitle() const
{
    return m_current >= 0 && m_current < rowCount() ? m_windows[static_cast<std::size_t>(m_current)].title : QString();
}

void SwitcherModel::setWindows(std::vector<Window> windows, int current)
{
    const QString oldTitle = currentTitle();
    const int oldCurrent = m_current;
    const auto currentView = [this] {
        return m_current >= 0 && m_current < rowCount() ? m_windows[static_cast<std::size_t>(m_current)].view
                                                        : ViewId{};
    };
    const ViewId oldView = currentView();
    // A window that closes takes only its row away, so a press on a different window goes on.
    for (int row = rowCount() - 1; row >= 0; --row) {
        const ViewId view = m_windows[static_cast<std::size_t>(row)].view;
        if (std::none_of(windows.cbegin(), windows.cend(), [view](const Window& window) {
                return window.view == view;
            })) {
            beginRemoveRows({}, row, row);
            m_windows.erase(m_windows.begin() + row);
            endRemoveRows();
        }
    }
    const bool sameViews = std::equal(windows.cbegin(), windows.cend(), m_windows.cbegin(), m_windows.cend(),
                                      [](const Window& a, const Window& b) {
                                          return a.view == b.view;
                                      });
    if (sameViews) {
        for (std::size_t i = 0; i < windows.size(); ++i) {
            const bool same = windows[i].showsLike(m_windows[i]);
            m_windows[i] = std::move(windows[i]);
            if (!same) {
                const QModelIndex row = index(static_cast<int>(i));
                Q_EMIT dataChanged(row, row);
            }
        }
    } else {
        beginResetModel();
        m_windows = std::move(windows);
        endResetModel();
    }
    m_current = current;
    if (m_current != oldCurrent) {
        Q_EMIT currentChanged();
    }
    if (currentTitle() != oldTitle) {
        Q_EMIT currentTitleChanged();
    }
    if (currentView() != oldView) {
        Q_EMIT currentWindowChanged();
    }
}

// ── SwitcherView ─────────────────────────────────────────────────────────────

SwitcherView::SwitcherView(Compositor* compositor, InProcessOverlayManager* overlays, OverviewView* overview,
                           QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_overlays(overlays)
    , m_overview(overview)
{
    ensureSwitcherResources();
    m_delay.setSingleShot(true);
    m_delay.setInterval(kShowDelayMs);
    connect(&m_delay, &QTimer::timeout, this, &SwitcherView::show);
    connect(&m_model, &SwitcherModel::picked, this, [this](int index) {
        if (index < 0 || index >= m_model.rowCount()) {
            return;
        }
        m_compositor->selectWindowSwitch(m_model.windows()[static_cast<std::size_t>(index)].view);
        // The end of the switch takes this window away and finds the pointer target, so the press must be over first.
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_compositor->endWindowSwitch(true);
            },
            Qt::QueuedConnection);
    });
    connect(overlays, &InProcessOverlayManager::deviceResetting, this, [this] {
        m_compositor->endWindowSwitch(false);
    });
}

SwitcherView::~SwitcherView()
{
    // The engine of the overview goes next, so the window cannot wait for an event.
    const QPointer<QQuickWindow> window = m_part.window;
    hide();
    const std::unique_ptr<QQuickWindow> made(window);
}

const SwitcherModel* SwitcherView::model() const
{
    return m_part.window ? &m_model : nullptr;
}

void SwitcherView::sync()
{
    const WindowSwitch& run = m_compositor->windowSwitch();
    if (!run.active) {
        hide();
    } else if (m_part.window) {
        updateWindows(run);
    } else if (!m_delay.isActive()) {
        m_delay.start();
    }
}

void SwitcherView::show()
{
    const WindowSwitch& run = m_compositor->windowSwitch();
    const OutputHot* const output = run.active ? m_compositor->outputs().hot(run.output) : nullptr;
    if (!output || m_part.window) {
        return;
    }
    QQmlEngine& engine = m_overview->engine();
    if (!std::exchange(m_iconsReady, true)) {
        engine.addImageProvider(QString::fromLatin1(kIconProviderId), new WindowIconProvider(m_compositor));
    }
    updateWindows(run);
    // The overlay layer is over a fullscreen window.
    (void)m_part.open(*m_compositor, *m_overlays, engine, QUrl(QStringLiteral("qrc:/phosphor/switcher/Switcher.qml")),
                      {{QStringLiteral("windows"), QVariant::fromValue<QObject*>(&m_model)},
                       {QStringLiteral("room"), output->logicalGeometry.width - 2 * kMarginPx}},
                      {.output = run.output,
                       .layer = PhosphorLayer::Layer::Overlay,
                       .scope = QStringLiteral("phosphor-switcher"),
                       .interactive = true});
    if (m_part.item) {
        // The row has its size only after the polish of the scene.
        connect(m_part.item, &QQuickItem::implicitWidthChanged, this, &SwitcherView::placePanel, Qt::QueuedConnection);
        connect(m_part.item, &QQuickItem::implicitHeightChanged, this, &SwitcherView::placePanel, Qt::QueuedConnection);
    }
    placePanel();
    m_compositor->refreshPointerOverOverlay();
}

void SwitcherView::hide()
{
    m_delay.stop();
    if (!m_part.window) {
        return;
    }
    m_part.close();
    for (const SwitcherModel::Window& window : m_model.windows()) {
        m_overlays->dropViewPicture(window.view);
    }
    m_model.setWindows({}, -1);
}

void SwitcherView::updateWindows(const WindowSwitch& run)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    std::vector<SwitcherModel::Window> windows;
    windows.reserve(run.views.size());
    std::vector<std::size_t> aged; // The windows that have an old picture
    const auto take = [this, now](SwitcherModel::Window& window, std::uint64_t serial) {
        if (const QString url = m_overlays->captureViewPicture(window.view); !url.isEmpty()) {
            window.picture = url;
        }
        window.contentSerial = serial;
        window.takenMs = now;
    };
    const auto serialOf = [this](ViewId view) {
        const SurfaceHot* const surface = m_compositor->surfaces().hot(m_compositor->views().hot(view)->surface);
        return surface ? surface->committed.contentSerial : std::uint64_t{0};
    };
    for (const ViewId view : run.views) {
        const ViewHot* const hot = m_compositor->views().hot(view);
        const ViewCold* const cold = m_compositor->views().cold(view);
        if (!hot || !cold) {
            continue;
        }
        const auto& shown = m_model.windows();
        const auto old = std::find_if(shown.cbegin(), shown.cend(), [view](const SwitcherModel::Window& window) {
            return window.view == view;
        });
        SwitcherModel::Window window;
        if (old != shown.cend()) {
            window = *old;
        }
        window.view = view;
        // A client can put line breaks in the title, and the switcher has one line for it.
        window.title = QString::fromStdString(cold->title).simplified();
        window.appId = QString::fromStdString(cold->appId);
        window.minimized = hot->minimized;
        window.urgent = hot->urgent;
        window.icon =
            QLatin1String("image://") + QLatin1String(kIconProviderId) + QLatin1Char('/') + QString::number(view.raw);

        const std::uint64_t serial = serialOf(view);
        const qint64 age = now - window.takenMs;
        const bool changed = serial != window.contentSerial && age >= kPictureIntervalMs;
        if (window.takenMs == 0) {
            take(window, serial);
        } else if (changed || (age >= kPictureMaxAgeMs && !window.minimized)) {
            aged.push_back(windows.size());
        }
        windows.push_back(std::move(window));
    }
    // The oldest pictures go first, so each window gets its turn.
    std::stable_sort(aged.begin(), aged.end(), [&windows](std::size_t a, std::size_t b) {
        return windows[a].takenMs < windows[b].takenMs;
    });
    aged.resize(std::min<std::size_t>(aged.size(), kPicturesPerFrame));
    for (const std::size_t i : aged) {
        take(windows[i], serialOf(windows[i].view));
    }
    for (const SwitcherModel::Window& old : m_model.windows()) {
        if (std::find(run.views.cbegin(), run.views.cend(), old.view) == run.views.cend()) {
            m_overlays->dropViewPicture(old.view);
        }
    }
    m_model.setWindows(std::move(windows), static_cast<int>(run.current));
    placePanel();
}

void SwitcherView::placePanel()
{
    const WindowSwitch& run = m_compositor->windowSwitch();
    const OutputHot* const output = run.active ? m_compositor->outputs().hot(run.output) : nullptr;
    if (!m_part.item || !output) {
        return;
    }
    const RectI bounds = output->logicalGeometry;
    const int width = std::max(1, static_cast<int>(std::ceil(m_part.item->implicitWidth())));
    const int height = std::max(1, static_cast<int>(std::ceil(m_part.item->implicitHeight())));
    m_part.place(*m_compositor, run.output,
                 RectI{bounds.x + (bounds.width - width) / 2, bounds.y + (bounds.height - height) / 2, width, height});
}

} // namespace Phosphor
