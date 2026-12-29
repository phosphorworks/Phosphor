// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <placement/OverlayPart.h>
#include <core/Compositor.h>
#include <core/Handle.h>

#include <QHash>
#include <QSet>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QSizeF>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <limits>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

class QQmlEngine;

namespace Phosphor {

class InProcessOverlayManager;
class PlacementController;

/// What the interface of the overview shows on one output. The QML of the overview reads it. All places are in the
/// coordinates of the output.
class OverviewModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(qreal progress READ progress NOTIFY stageChanged)
    /// The top left corner of the picture of the large workspace, and its scale while the overview opens or closes.
    Q_PROPERTY(QPointF stageOrigin READ stageOrigin NOTIFY stageChanged)
    Q_PROPERTY(qreal stageScale READ stageScale NOTIFY stageChanged)
    /// How far the user moved the strip, in the pixels of the picture.
    Q_PROPERTY(QPointF stripOffset READ stripOffset NOTIFY stageChanged)
    Q_PROPERTY(QRectF picture READ picture NOTIFY placesChanged)
    Q_PROPERTY(QRectF column READ column NOTIFY placesChanged)
    Q_PROPERTY(QSizeF card READ card NOTIFY placesChanged)
    /// From one small workspace to the next.
    Q_PROPERTY(qreal cardStep READ cardStep NOTIFY placesChanged)
    /// The small workspaces are a row and not a column.
    Q_PROPERTY(bool upright READ isUpright NOTIFY placesChanged)
    Q_PROPERTY(qreal columnOffset READ columnOffset NOTIFY placesChanged)
    /// { place, start, end, vertical, marks }. A bar without a width does not show.
    Q_PROPERTY(QVariantMap stripBar READ stripBar NOTIFY barsChanged)
    Q_PROPERTY(QVariantMap columnBar READ columnBar NOTIFY barsChanged)
    /// { x, y, width, height, text, icon, active } for each chip.
    Q_PROPERTY(QVariantList chips READ chips NOTIFY chipsChanged)
    /// { x, y, width, height, title, spokenTitle, icon, selected, urgent, onStrip, header, tabs } for each window of
    /// the large workspace, from the lowest one to the highest one, in the pixels of its picture. `header` has the
    /// parts of the title that no window covers. `spokenTitle` is for a screen reader, and a window with no title has
    /// one too.
    Q_PROPERTY(QVariantList windows READ windows NOTIFY windowsChanged)
    /// { x, y, width, height, number, occupied, fillable, hovered, parts } for each zone of the large workspace.
    /// `parts` has the parts of a zone with no window that no window covers.
    Q_PROPERTY(QVariantList zones READ zones NOTIFY zonesChanged)
    /// { title, spokenTitle, app, icon, selected, hovered, urgent } for each window of the large workspace in no zone.
    Q_PROPERTY(QVariantList cards READ cards NOTIFY cardsChanged)
    /// The part of the output that shows the cards, the width of a card, and the distance from one card to the next.
    Q_PROPERTY(QRectF cardRow READ cardRow NOTIFY cardRowChanged)
    Q_PROPERTY(qreal cardWidth READ cardWidth NOTIFY cardRowChanged)
    Q_PROPERTY(qreal cardPitch READ cardPitch NOTIFY cardRowChanged)
    Q_PROPERTY(qreal cardOffset READ cardOffset NOTIFY cardRowChanged)
    /// { place, shown, hovered, asking } for the arrow before the cards and the one after them. `asking` has the titles
    /// of the windows there that want attention.
    Q_PROPERTY(QVariantList cardArrows READ cardArrows NOTIFY cardRowChanged)
    /// { name, urgent, windows } for each workspace. The places of the windows are from 0 to 1.
    Q_PROPERTY(QVariantList workspaces READ workspaces NOTIFY workspacesChanged)
    /// A small workspace has its items when it is less than this number of places from the selected one.
    Q_PROPERTY(int columnReach READ columnReach NOTIFY columnReachChanged)
    /// Indexes into `workspaces`, or -1.
    Q_PROPERTY(int selected READ selected NOTIFY marksChanged)
    Q_PROPERTY(int hovered READ hovered NOTIFY marksChanged)
    Q_PROPERTY(int target READ target NOTIFY marksChanged)
    Q_PROPERTY(int renamed READ renamed NOTIFY marksChanged)
    /// The index into `zones` below the dragged window, or -1.
    Q_PROPERTY(int zoneAt READ zoneAt NOTIFY marksChanged)
    /// The title of the dragged window, or empty.
    Q_PROPERTY(QString dragged READ dragged NOTIFY marksChanged)
    /// The dragged window becomes a tab of the window below it.
    Q_PROPERTY(bool draggedAsTab READ isDraggedAsTab NOTIFY marksChanged)
    /// The selected window shows the keyboard cursor, or the large workspace when it has no window.
    Q_PROPERTY(bool cursor READ hasCursor NOTIFY marksChanged)
    /// The keys of the overview are for this output.
    Q_PROPERTY(bool keyOutput READ isKeyOutput NOTIFY marksChanged)
    /// The controls have the keyboard.
    Q_PROPERTY(bool controlsFocused READ hasControlsFocus NOTIFY controlsFocusChanged)
    /// The keyboard came to the controls from their end, with Shift+Tab.
    Q_PROPERTY(bool controlsFromEnd READ isControlsFromEnd NOTIFY controlsFocusChanged)
    /// Canonical modeId running on the selected workspace ("snapping", "autotile", "scrolling", custom plugin id),
    /// "off" when placement is off with modes loaded, or empty when no placement mode plugins are loaded.
    Q_PROPERTY(QString mode READ mode NOTIFY modeChanged)
    /// Ordered loaded placement modes from PlacementModeRegistry:
    /// [{ id, name, icon, enabled, overviewActions: [{ id, icon, label }] }].
    Q_PROPERTY(QVariantList modes READ modes NOTIFY modesChanged)
    /// Reason why a chosen mode or action does not run, or empty.
    Q_PROPERTY(QString refusal READ refusal NOTIFY refusalChanged)
    /// The place of that message is beside the controls, and not above them.
    Q_PROPERTY(bool messageBeside READ isMessageBeside NOTIFY placesChanged)
    Q_PROPERTY(int messageWidth READ messageWidth CONSTANT)
    Q_PROPERTY(QString renamedText READ renamedText CONSTANT)
    /// The open menu of a window, or empty: { x, y, title, workspaces, workspace, zones }. `workspaces` has the names,
    /// and `workspace` is the index of the one that has the window. A zone is { number, current, screen, part }. `part`
    /// is the name of the part of a split output, when another part has a zone with the same number.
    Q_PROPERTY(QVariantMap menu READ menu NOTIFY menuChanged)

public:
    /// A bar that shows a part of something longer.
    struct Bar
    {
        QRectF place;
        qreal start = 0.0;
        qreal end = 1.0;
        bool vertical = false;
        /// { title, from, to } for each window out of view that wants attention. The title is for a screen reader.
        QVariantList marks{};

        [[nodiscard]] QVariantMap toMap() const;
        [[nodiscard]] bool operator==(const Bar&) const = default;
    };

    /// The columnReach() with which all small workspaces have their items.
    static constexpr int kWholeColumn = std::numeric_limits<int>::max();

    /// The state of one frame as plain data.
    struct State
    {
        qreal progress = 0.0;
        QPointF stageOrigin;
        qreal stageScale = 1.0;
        QPointF stripOffset;
        QRectF picture;
        QRectF column;
        QSizeF card;
        qreal cardStep = 0.0;
        bool isUpright = false;
        qreal columnOffset = 0.0;
        bool isMessageBeside = false;
        Bar stripBar;
        Bar columnBar;
        QVariantList chips;
        QVariantList windows;
        QVariantList zones;
        QVariantList cards;
        QRectF cardRow;
        qreal cardWidth = 0.0;
        qreal cardPitch = 0.0;
        qreal cardOffset = 0.0;
        QVariantList cardArrows;
        QVariantList workspaces;
        int columnReach = kWholeColumn;
        int selected = -1;
        int hovered = -1;
        int target = -1;
        int renamed = -1;
        int zoneAt = -1;
        QString dragged;
        bool isDraggedAsTab = false;
        bool hasCursor = false;
        bool isKeyOutput = false;
        bool hasControlsFocus = false;
        bool isControlsFromEnd = false;
        QString mode;
        QString part; ///< The part of a split output that the mode is for
        QVariantList modes;
        QString renamedText;
        WorkspaceId selectedId;
        ViewId selectedView;
        std::vector<ViewId> windowIds; ///< Of `windows`
        std::vector<std::vector<ViewId>> tabIds; ///< Of the tabs of each entry of `windows`
        std::vector<ViewId> cardIds; ///< Of `cards`
        std::vector<WorkspaceId> workspaceIds; ///< Of `workspaces`
        WorkspaceId renamedId;
        QVariantMap menu;
        ViewId menuView;
    };

    OverviewModel(PlacementController* placement, Compositor* compositor, OutputId output, QObject* parent = nullptr);

    void setState(const State& state);

    [[nodiscard]] qreal progress() const
    {
        return m_state.progress;
    }
    [[nodiscard]] QPointF stageOrigin() const
    {
        return m_state.stageOrigin;
    }
    [[nodiscard]] qreal stageScale() const
    {
        return m_state.stageScale;
    }
    [[nodiscard]] QPointF stripOffset() const
    {
        return m_state.stripOffset;
    }
    [[nodiscard]] QRectF picture() const
    {
        return m_state.picture;
    }
    [[nodiscard]] QRectF column() const
    {
        return m_state.column;
    }
    [[nodiscard]] QSizeF card() const
    {
        return m_state.card;
    }
    [[nodiscard]] qreal cardStep() const
    {
        return m_state.cardStep;
    }
    [[nodiscard]] bool isUpright() const
    {
        return m_state.isUpright;
    }
    [[nodiscard]] qreal columnOffset() const
    {
        return m_state.columnOffset;
    }
    [[nodiscard]] QVariantMap stripBar() const
    {
        return m_state.stripBar.toMap();
    }
    [[nodiscard]] QVariantMap columnBar() const
    {
        return m_state.columnBar.toMap();
    }
    [[nodiscard]] QVariantList chips() const
    {
        return m_state.chips;
    }
    [[nodiscard]] QVariantList windows() const
    {
        return m_state.windows;
    }
    [[nodiscard]] QVariantList zones() const
    {
        return m_state.zones;
    }
    [[nodiscard]] QVariantList cards() const
    {
        return m_state.cards;
    }
    [[nodiscard]] QRectF cardRow() const
    {
        return m_state.cardRow;
    }
    [[nodiscard]] qreal cardWidth() const
    {
        return m_state.cardWidth;
    }
    [[nodiscard]] qreal cardPitch() const
    {
        return m_state.cardPitch;
    }
    [[nodiscard]] qreal cardOffset() const
    {
        return m_state.cardOffset;
    }
    [[nodiscard]] QVariantList cardArrows() const
    {
        return m_state.cardArrows;
    }
    [[nodiscard]] QVariantList workspaces() const
    {
        return m_state.workspaces;
    }
    [[nodiscard]] int columnReach() const
    {
        return m_state.columnReach;
    }
    [[nodiscard]] int selected() const
    {
        return m_state.selected;
    }
    [[nodiscard]] int hovered() const
    {
        return m_state.hovered;
    }
    [[nodiscard]] int target() const
    {
        return m_state.target;
    }
    [[nodiscard]] int renamed() const
    {
        return m_state.renamed;
    }
    [[nodiscard]] int zoneAt() const
    {
        return m_state.zoneAt;
    }
    [[nodiscard]] QString dragged() const
    {
        return m_state.dragged;
    }
    [[nodiscard]] bool isDraggedAsTab() const
    {
        return m_state.isDraggedAsTab;
    }
    [[nodiscard]] bool hasCursor() const
    {
        return m_state.hasCursor;
    }
    [[nodiscard]] bool isKeyOutput() const
    {
        return m_state.isKeyOutput;
    }
    [[nodiscard]] bool hasControlsFocus() const
    {
        return m_state.hasControlsFocus;
    }
    [[nodiscard]] bool isControlsFromEnd() const
    {
        return m_state.isControlsFromEnd;
    }
    [[nodiscard]] QString mode() const
    {
        return m_state.mode;
    }
    [[nodiscard]] const QString& part() const
    {
        return m_state.part;
    }
    [[nodiscard]] QVariantList modes() const
    {
        return m_state.modes;
    }
    [[nodiscard]] const QString& refusal() const
    {
        return m_refusal;
    }
    [[nodiscard]] bool hasRefusalFor(const State& next) const;
    [[nodiscard]] bool isMessageBeside() const
    {
        return m_state.isMessageBeside;
    }
    [[nodiscard]] int messageWidth() const
    {
        return kOverviewMessageWidth;
    }
    [[nodiscard]] QString renamedText() const
    {
        return m_state.renamedText;
    }

    [[nodiscard]] QVariantMap menu() const
    {
        return m_state.menu;
    }

    Q_INVOKABLE void closeMenu();
    /// Goes to the window of the menu and closes the overview.
    Q_INVOKABLE void openMenuWindow();
    /// Moves the window of the menu to the workspace at @p index of `workspaces`. The overview stays.
    Q_INVOKABLE void moveMenuWindow(int index);
    /// Puts the window of the menu in the zone at @p index of `zones`. The overview stays.
    Q_INVOKABLE void placeMenuWindow(int index);
    /// Goes to the window at @p index of `windows` and closes the overview.
    Q_INVOKABLE void openWindow(int index);
    /// Goes to the tab at @p tab of the window at @p index of `windows` and closes the overview.
    Q_INVOKABLE void openTab(int index, int tab);
    /// Goes to the window at @p index of `cards` and closes the overview.
    Q_INVOKABLE void openCard(int index);
    /// Shows the cards before the ones in view (-1) or after them (1).
    Q_INVOKABLE void stepCards(int by);
    /// Puts the selected window in the zone at @p index of `zones`, when no window is in it.
    Q_INVOKABLE void fillZone(int index);
    /// Tells where the tabs of the windows are: { window, tab, x, y, width, height }. `window` and `tab` are indexes,
    /// and the place is relative to the window.
    Q_INVOKABLE void placeTabs(const QVariantList& places);
    /// Shows the workspace at @p index of `workspaces` in the large picture.
    Q_INVOKABLE void selectWorkspace(int index);
    Q_INVOKABLE void pickMode(const QString& mode);
    Q_INVOKABLE void dismissRefusal();
    /// Closes the overview, as a press beside the workspaces does.
    Q_INVOKABLE void dismiss();
    Q_INVOKABLE void runAction(const QString& action);
    Q_INVOKABLE void measureChip(const QString& text, qreal width);
    /// Tells the size of the mode control and of the longest row of actions, the height of the message of a refused
    /// mode and the height of the name of a workspace.
    Q_INVOKABLE void measureControls(qreal modesWidth, qreal actionsWidth, qreal height, qreal messageHeight,
                                     qreal nameHeight);
    /// Returns false when the workspace cannot have @p name, and the field stays.
    Q_INVOKABLE bool finishRename(const QString& name);
    Q_INVOKABLE void cancelRename();
    /// Gives the overview a key that the controls do not use. False when the overview does not use it too.
    Q_INVOKABLE bool passKey(int key, int modifiers);
    /// Tab left the controls, so the windows get the keyboard.
    Q_INVOKABLE void leaveControls();

Q_SIGNALS:
    void stageChanged();
    void placesChanged();
    void barsChanged();
    void chipsChanged();
    void windowsChanged();
    void zonesChanged();
    void cardsChanged();
    void cardRowChanged();
    void workspacesChanged();
    void columnReachChanged();
    void marksChanged();
    /// The keys now work on another window or workspace, or on the windows again after the controls, the name field
    /// or the menu.
    /// It comes after the other signals of the same state.
    void selectionChanged(bool isOtherWorkspace);
    void controlsFocusChanged();
    void modeChanged();
    void modesChanged();
    void refusalChanged();
    /// Emits when a chosen mode or action does not run, even if `refusal` already holds the same text.
    void refused(const QString& text);
    void menuChanged();
    void chipMeasured(const QString& text, int width);

private:
    void setRefusal(const QString& text);
    /// The workspace, the part and the mode that @p state shows.
    [[nodiscard]] static std::tuple<WorkspaceId, QString, QString> placeOf(const State& state);

    PlacementController* m_placement;
    Compositor* m_compositor;
    OutputId m_output;
    State m_state;
    QString m_refusal;
    std::tuple<WorkspaceId, QString, QString> m_refusedAt; ///< placeOf() when m_refusal came
};

/// The interface parts of the workspace overview: the chips, the titles of the windows, the small workspaces, the
/// scroll bars, the placement mode and the actions. The compositor draws the windows of the large workspace and gives
/// the place of each part (Compositor::overviewSections()). The view shows its windows only while the overview is on
/// the screen, and it follows the state of the compositor once in each frame.
class OverviewView final : public QObject
{
    Q_OBJECT

public:
    OverviewView(PlacementController* placement, Compositor* compositor, InProcessOverlayManager* overlays,
                 QObject* parent = nullptr);
    ~OverviewView() override;

    /// Makes the QML engine and one set of the items before the first overview, so that its first frames are not late.
    /// The items go again at once.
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
        OverlayPart menu;
        bool hadFrame = false; ///< A sync() made its first parts
        int columnReach = 0; ///< OverviewModel::columnReach(), which growColumns() raises
    };

    /// Makes the engine when there is none.
    void makeEngine();
    [[nodiscard]] OverviewModel::State stateFor(OutputId output, const OverviewSections& sections) const;
    /// The windows of the large workspace and of the small ones.
    void describeWindows(OverviewModel::State& state, OutputId output, const OverviewSections& sections) const;
    void describeCards(OverviewModel::State& state, OutputId output, const RectI& bounds,
                       const OverviewSections& sections) const;
    /// The name of the app in its desktop file, or @p appId.
    [[nodiscard]] QString appNameOf(const QString& appId) const;
    void describeMenu(OverviewModel::State& state, OutputId output, const RectI& bounds,
                      const OverviewSections& sections) const;
    void describeBars(OverviewModel::State& state, const RectI& bounds, const OverviewSections& sections) const;
    /// Lets more small workspaces have their items, the nearest ones first. All outputs share the limit of a frame.
    void growColumns();
    void syncScreen(Screen& screen);
    void syncMenu(Screen& screen, const RectI& bounds);
    /// Gives the compositor the places of the windows on the strips.
    void syncPlacement();
    void openPart(Screen& screen, OverlayPart& part, const QString& file, bool interactive, bool keyboard,
                  QVariantMap properties = {});
    static void closeScreen(Screen& screen);
    /// Forgets the width of each chip that does not show, after a change of the font or the text size. Only a chip that
    /// shows measures itself again.
    void forgetOldChipWidths();
    /// Gives the reduced motion of the compositor to the springs of the design system.
    void syncMotion();

    PlacementController* m_placement;
    Compositor* m_compositor;
    InProcessOverlayManager* m_overlays;
    std::unique_ptr<QQmlEngine> m_engine;
    bool m_reducedMotion = false; ///< The value that the engine has
    bool m_wasActive = false; ///< The overview was open at the last sync(), and did not close already
    mutable QHash<QString, QString> m_appNames; ///< Of the apps that have a desktop file
    mutable QSet<QString> m_appsWithoutFile;
    std::vector<std::unique_ptr<Screen>> m_screens;
    std::unordered_map<std::string, std::int32_t> m_chipWidths;
    std::string m_chipFont; ///< The font and the text size of m_chipWidths
    float m_chipTextScale = 1.0f;
    bool m_isStateOld = false; ///< A chip width or a mark is newer than the state of the models
};

} // namespace Phosphor
