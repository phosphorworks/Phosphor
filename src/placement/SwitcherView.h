// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <placement/OverlayPart.h>

#include <QAbstractListModel>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <vector>

namespace Phosphor {

class InProcessOverlayManager;
class OverviewView;

/// The windows of the switcher, with the last used window first. The QML of the switcher reads it.
class SwitcherModel final : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int current READ current NOTIFY currentChanged)
    Q_PROPERTY(QString currentTitle READ currentTitle NOTIFY currentTitleChanged)

public:
    enum Role {
        TitleRole = Qt::UserRole + 1,
        AppIdRole,
        PictureRole,
        IconRole,
        MinimizedRole,
        UrgentRole,
    };

    struct Window
    {
        ViewId view;
        QString title;
        QString appId; ///< The name of the window when it has no title
        QString picture;
        QString icon;
        bool minimized = false;
        bool urgent = false;
        std::uint64_t contentSerial = 0; ///< The content that the picture shows
        qint64 takenMs = 0; ///< The time of the picture

        /// Whether the switcher shows the two in the same way.
        [[nodiscard]] bool showsLike(const Window& other) const
        {
            return title == other.title && appId == other.appId && picture == other.picture && icon == other.icon
                && minimized == other.minimized && urgent == other.urgent;
        }
    };

    using QAbstractListModel::QAbstractListModel;

    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

    void setWindows(std::vector<Window> windows, int current);
    [[nodiscard]] const std::vector<Window>& windows() const
    {
        return m_windows;
    }
    [[nodiscard]] int current() const
    {
        return m_current;
    }
    /// The text for the selected window: its title, or its application id when it has none.
    [[nodiscard]] QString currentTitle() const;

    /// The user presses the window at @p index.
    Q_INVOKABLE void pick(int index)
    {
        Q_EMIT picked(index);
    }

Q_SIGNALS:
    void currentChanged();
    void currentTitleChanged();
    /// A different window is the selected one, also when it took the place of a window that closed.
    void currentWindowChanged();
    void picked(int index);

private:
    std::vector<Window> m_windows;
    int m_current = -1;
};

/// The window switcher of Alt+Tab. The compositor owns the choice (Compositor::windowSwitch()), and this view shows it
/// when the user holds the key for longer than a fast press.
class SwitcherView final : public QObject
{
    Q_OBJECT

public:
    /// A switch that ends before this time shows nothing.
    static constexpr int kShowDelayMs = 120;
    /// The most new pictures of one frame for the windows that have one. Each picture is a full pass of the GPU.
    static constexpr int kPicturesPerFrame = 2;

    SwitcherView(Compositor* compositor, InProcessOverlayManager* overlays, OverviewView* overview,
                 QObject* parent = nullptr);
    ~SwitcherView() override;

    /// Follows the switch of the compositor, and takes new pictures of the windows while it shows.
    void sync();

    /// Replaces kShowDelayMs, so that a test does not depend on the speed of the machine.
    void setShowDelay(int ms)
    {
        m_delay.setInterval(ms);
    }

    /// The windows on the screen, or null while no switcher shows (for tests).
    [[nodiscard]] const SwitcherModel* model() const;
    /// The global rect of the switcher while it shows (for tests).
    [[nodiscard]] RectI geometry() const
    {
        return m_part.geometry;
    }

private:
    void show();
    void hide();
    void updateWindows(const WindowSwitch& run);
    /// Puts the switcher in the center of its output.
    void placePanel();

    Compositor* m_compositor;
    InProcessOverlayManager* m_overlays;
    OverviewView* m_overview;
    SwitcherModel m_model;
    OverlayPart m_part;
    QTimer m_delay;
};

} // namespace Phosphor
