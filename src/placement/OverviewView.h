// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <placement/OverlayPart.h>
#include <core/Compositor.h>
#include <core/Handle.h>

#include <QObject>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVariantList>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class QQmlEngine;

namespace Phosphor {

class InProcessOverlayManager;
class PlacementController;

/// What the interface of the overview shows on one output. The QML of the overview reads it.
class OverviewModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(qreal progress READ progress NOTIFY progressChanged)
    /// { x, y, width, height, text, icon, active } for each chip, in the coordinates of the output.
    Q_PROPERTY(QVariantList chips READ chips NOTIFY chipsChanged)
    /// { x, y, width, height, text, current } for each card with a name.
    Q_PROPERTY(QVariantList names READ names NOTIFY namesChanged)
    Q_PROPERTY(QRectF track READ track NOTIFY trackChanged)
    Q_PROPERTY(qreal trackStart READ trackStart NOTIFY trackChanged)
    Q_PROPERTY(qreal trackEnd READ trackEnd NOTIFY trackChanged)
    /// "snapping", "tiling", "scrolling" or "off", for the selected workspace.
    Q_PROPERTY(QString mode READ mode NOTIFY modeChanged)
    /// The modes that can run: the engines that the settings turn on, and "off".
    Q_PROPERTY(QStringList modes READ modes NOTIFY modesChanged)
    Q_PROPERTY(QString renamedText READ renamedText CONSTANT)

public:
    /// The state of one frame as plain data.
    struct State
    {
        qreal progress = 0.0;
        QVariantList chips;
        QVariantList names;
        QRectF track;
        qreal trackStart = 0.0;
        qreal trackEnd = 1.0;
        QString mode;
        QString part; ///< The part of a split output that the mode is for
        QStringList modes;
        QString renamedText;
        WorkspaceId selected;
        WorkspaceId renamed;
    };

    OverviewModel(PlacementController* placement, Compositor* compositor, OutputId output, QObject* parent = nullptr);

    void setState(const State& state);

    [[nodiscard]] qreal progress() const
    {
        return m_state.progress;
    }
    [[nodiscard]] QVariantList chips() const
    {
        return m_state.chips;
    }
    [[nodiscard]] QVariantList names() const
    {
        return m_state.names;
    }
    [[nodiscard]] QRectF track() const
    {
        return m_state.track;
    }
    [[nodiscard]] qreal trackStart() const
    {
        return m_state.trackStart;
    }
    [[nodiscard]] qreal trackEnd() const
    {
        return m_state.trackEnd;
    }
    [[nodiscard]] QString mode() const
    {
        return m_state.mode;
    }
    [[nodiscard]] const QString& part() const
    {
        return m_state.part;
    }
    [[nodiscard]] QStringList modes() const
    {
        return m_state.modes;
    }
    [[nodiscard]] QString renamedText() const
    {
        return m_state.renamedText;
    }

    Q_INVOKABLE void pickMode(const QString& mode);
    Q_INVOKABLE void runAction(const QString& action);
    Q_INVOKABLE void measureChip(const QString& text, qreal width);
    /// Returns false when the workspace cannot have @p name, and the field stays.
    Q_INVOKABLE bool finishRename(const QString& name);
    Q_INVOKABLE void cancelRename();

Q_SIGNALS:
    void progressChanged();
    void chipsChanged();
    void namesChanged();
    void trackChanged();
    void modeChanged();
    void modesChanged();
    void chipMeasured(const QString& text, int width);

private:
    PlacementController* m_placement;
    Compositor* m_compositor;
    OutputId m_output;
    State m_state;
};

/// The interface parts of the workspace overview: the chips, the names, the scroll bar, the placement mode and the
/// actions. The compositor draws the cards and gives the place of each part (Compositor::overviewSections()). The
/// view shows its windows only while the overview is on the screen, and it follows the state of the compositor
/// once in each frame.
class OverviewView final : public QObject
{
    Q_OBJECT

public:
    OverviewView(PlacementController* placement, Compositor* compositor, InProcessOverlayManager* overlays,
                 QObject* parent = nullptr);
    ~OverviewView() override;

    /// Makes the QML engine before the first overview, so that the first frame of it is not late.
    void prepare();
    /// The QML engine of the overlays of the compositor. The window switcher shares it.
    [[nodiscard]] QQmlEngine& engine();
    /// Follows the compositor. The overlay host calls it before it renders the overlays of a frame.
    void sync();

    /// The model of @p output while the overview is on the screen (for tests).
    [[nodiscard]] OverviewModel* model(OutputId output) const;
    /// The global rect of the controls of @p output while the overview is on the screen (for tests).
    [[nodiscard]] RectI controlsGeometry(OutputId output) const;
    /// The theme of the controls. The parts that the compositor draws take their colors from it.
    [[nodiscard]] QObject* theme() const;
    /// The Motion object of the design system, after the first overview.
    [[nodiscard]] QObject* motion() const;

private:
    struct Screen
    {
        OutputId output;
        std::unique_ptr<OverviewModel> model;
        OverlayPart labels;
        OverlayPart controls;
        OverlayPart rename;
    };

    [[nodiscard]] OverviewModel::State stateFor(OutputId output, const OverviewSections& sections) const;
    void syncScreen(Screen& screen);
    void openPart(Screen& screen, OverlayPart& part, const QString& file, bool interactive, bool keyboard,
                  QVariantMap properties = {});
    static void closeScreen(Screen& screen);
    /// Gives the reduced motion of the compositor to the springs of the design system.
    void syncMotion();

    PlacementController* m_placement;
    Compositor* m_compositor;
    InProcessOverlayManager* m_overlays;
    std::unique_ptr<QQmlEngine> m_engine;
    bool m_reducedMotion = false; ///< The value that the engine has
    std::vector<std::unique_ptr<Screen>> m_screens;
    std::unordered_map<std::string, std::int32_t> m_chipWidths;
};

} // namespace Phosphor
