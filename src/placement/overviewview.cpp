// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <placement/ThemeDecorations.h>
#include <placement/WindowIconProvider.h>

#include <PhosphorEngine/PlacementModeRegistry.h>
#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorLayoutApi/ModeId.h>

#include <QLocale>
#include <QLoggingCategory>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <utility>

static void ensureOverviewResources()
{
    Q_INIT_RESOURCE(phosphor_overview);
}

namespace Phosphor {

Q_LOGGING_CATEGORY(lcPhosphorOverview, "phosphor.overview", QtInfoMsg)

namespace {

/// Canonical modeId running on @p part (or @p output when @p part is empty), "off" when placement is off while
/// modes are loaded, or empty when no placement mode plugins are loaded.
QString runningMode(const PlacementController& placement, WorkspaceId workspace, OutputId output, const QString& part)
{
    const QString modeId =
        part.isEmpty() ? placement.runningModeId(workspace, output) : placement.runningModeId(workspace, part);
    if (!modeId.isEmpty()) {
        return modeId;
    }
    const auto* const runtime = placement.runtime();
    const bool hasModes = runtime && runtime->modeRegistry() && !runtime->modeRegistry()->isEmpty();
    return hasModes ? QStringLiteral("off") : QString();
}

// The measures of the title of a window in the large workspace, as in the design language.
constexpr std::int32_t kEdgeWidth = 2; ///< Of the selected window
constexpr std::int32_t kRenameHeight = 30;
// About how many items a small workspace has. A frame of the opening makes no more than kItemsOfFrame of them on all
// outputs together, but one workspace on each side at least.
constexpr int kItemsOfWorkspace = 12;
constexpr int kItemsOfWindow = 7;
constexpr int kItemsOfFrame = 165;
/// The dot of a window is at this distance from its right edge, and it has the size kDotSize.
constexpr qreal kDotMargin = 12.0;
constexpr qreal kCardDotMargin = 4.0;
constexpr qreal kDotSize = 8.0;

/// @p rect has @p scale pixels for each logical one. The result is logical, relative to @p x and @p y.
QVariantMap rectMap(const RectI& rect, double scale, double x, double y)
{
    return {{QStringLiteral("x"), rect.x / scale - x},
            {QStringLiteral("y"), rect.y / scale - y},
            {QStringLiteral("width"), rect.width / scale},
            {QStringLiteral("height"), rect.height / scale}};
}

QRectF localRect(const RectI& rect, const RectI& output)
{
    return QRectF(rect.x - output.x, rect.y - output.y, rect.width, rect.height);
}

QVariantMap mark(const QString& title, qreal from, qreal to)
{
    return {{QStringLiteral("title"), title}, {QStringLiteral("from"), from}, {QStringLiteral("to"), to}};
}

/// A client can put line breaks in the title, and the overview has one line for it.
QString titleOf(const Compositor& compositor, ViewId view)
{
    const ViewCold* const cold = compositor.views().cold(view);
    return cold ? QString::fromStdString(cold->title).simplified() : QString();
}

/// The title for a screen reader. A window with no title has its application id, or a text that tells so.
QString spokenTitleOf(const Compositor& compositor, ViewId view)
{
    const QString title = titleOf(compositor, view);
    const ViewCold* const cold = compositor.views().cold(view);
    if (!title.isEmpty()) {
        return title;
    }
    const QString appId = cold ? QString::fromStdString(cold->appId).simplified() : QString();
    return appId.isEmpty() ? OverviewModel::tr("Window with no title") : appId;
}

bool isUrgent(const Compositor& compositor, ViewId view)
{
    const ViewHot* const hot = compositor.views().hot(view);
    return hot && hot->urgent;
}

/// The tabs of the group of @p view, or none when it has no other tab.
std::vector<ViewId> tabsOf(const Compositor& compositor, ViewId view)
{
    const ViewHot* const hot = compositor.views().hot(view);
    const TabGroupCold* const group =
        hot && hot->tabGroup.isValid() ? compositor.tabGroups().cold(hot->tabGroup) : nullptr;
    return group && group->views.size() > 1 ? group->views : std::vector<ViewId>{};
}

} // namespace

// ── OverviewModel ────────────────────────────────────────────────────────────

OverviewModel::OverviewModel(PlacementController* placement, Compositor* compositor, OutputId output, QObject* parent)
    : QObject(parent)
    , m_placement(placement)
    , m_compositor(compositor)
    , m_output(output)
{
}

QVariantMap OverviewModel::Bar::toMap() const
{
    return {{QStringLiteral("place"), place},
            {QStringLiteral("start"), start},
            {QStringLiteral("end"), end},
            {QStringLiteral("vertical"), vertical},
            {QStringLiteral("marks"), marks}};
}

bool OverviewModel::hasRefusalFor(const State& next) const
{
    return !m_refusal.isEmpty() && placeOf(next) == m_refusedAt;
}

void OverviewModel::setState(const State& state)
{
    const State old = std::exchange(m_state, state);
    if (old.progress != m_state.progress || old.stageOrigin != m_state.stageOrigin
        || old.stageScale != m_state.stageScale || old.stripOffset != m_state.stripOffset) {
        Q_EMIT stageChanged();
    }
    if (old.picture != m_state.picture || old.column != m_state.column || old.card != m_state.card
        || old.cardStep != m_state.cardStep || old.isUpright != m_state.isUpright
        || old.columnOffset != m_state.columnOffset || old.isMessageBeside != m_state.isMessageBeside) {
        Q_EMIT placesChanged();
    }
    if (!m_refusal.isEmpty() && placeOf(m_state) != m_refusedAt) {
        // The reason is about another place, or the mode changed in another way.
        setRefusal({});
    }
    if (old.stripBar != m_state.stripBar || old.columnBar != m_state.columnBar) {
        Q_EMIT barsChanged();
    }
    if (old.chips != m_state.chips) {
        Q_EMIT chipsChanged();
    }
    // A tab has its title in the list, and two tabs can have the same title.
    if (old.windows != m_state.windows || old.windowIds != m_state.windowIds || old.tabIds != m_state.tabIds) {
        Q_EMIT windowsChanged();
    }
    if (old.zones != m_state.zones) {
        Q_EMIT zonesChanged();
    }
    if (old.cards != m_state.cards) {
        Q_EMIT cardsChanged();
    }
    if (old.cardRow != m_state.cardRow || old.cardWidth != m_state.cardWidth || old.cardPitch != m_state.cardPitch
        || old.cardOffset != m_state.cardOffset || old.cardArrows != m_state.cardArrows) {
        Q_EMIT cardRowChanged();
    }
    if (old.workspaces != m_state.workspaces) {
        Q_EMIT workspacesChanged();
    }
    if (old.columnReach != m_state.columnReach) {
        Q_EMIT columnReachChanged();
    }
    if (old.selected != m_state.selected || old.hovered != m_state.hovered || old.target != m_state.target
        || old.renamed != m_state.renamed || old.hasCursor != m_state.hasCursor
        || old.isKeyOutput != m_state.isKeyOutput || old.zoneAt != m_state.zoneAt || old.dragged != m_state.dragged
        || old.isDraggedAsTab != m_state.isDraggedAsTab) {
        Q_EMIT marksChanged();
    }
    if (old.hasControlsFocus != m_state.hasControlsFocus || old.isControlsFromEnd != m_state.isControlsFromEnd) {
        Q_EMIT controlsFocusChanged();
    }
    if (old.mode != m_state.mode) {
        Q_EMIT modeChanged();
    }
    if (old.modes != m_state.modes) {
        Q_EMIT modesChanged();
    }
    if (old.menu != m_state.menu) {
        Q_EMIT menuChanged();
    }
    // The name can be new after the user typed one.
    const bool isOtherWorkspace = old.selectedId != m_state.selectedId || old.isKeyOutput != m_state.isKeyOutput
        || (old.renamed >= 0 && m_state.renamed < 0);
    const bool leftControls =
        (old.hasControlsFocus && !m_state.hasControlsFocus) || (old.menuView.isValid() && !m_state.menuView.isValid());
    if (m_state.isKeyOutput && (isOtherWorkspace || leftControls || old.selectedView != m_state.selectedView)) {
        Q_EMIT selectionChanged(isOtherWorkspace);
    }
}

void OverviewModel::closeMenu()
{
    // The menu can be on another output already.
    if (m_compositor->workspaceStream().overviewMenuOutput == m_output) {
        m_compositor->closeOverviewMenu();
    }
}

void OverviewModel::openMenuWindow()
{
    m_compositor->openFromOverview(m_state.selectedId, m_output, m_state.menuView);
}

void OverviewModel::moveMenuWindow(int index)
{
    if (index < 0 || std::cmp_greater_equal(index, m_state.workspaceIds.size())) {
        return;
    }
    const WorkspaceId workspace = m_state.workspaceIds[static_cast<std::size_t>(index)];
    if (workspace != m_state.selectedId && m_compositor->views().alive(m_state.menuView)) {
        (void)m_compositor->moveViewToWorkspace(m_state.menuView, workspace);
    }
}

void OverviewModel::placeMenuWindow(int index)
{
    m_compositor->placeInOverviewZone(m_output, m_state.menuView, index);
}

void OverviewModel::openWindow(int index)
{
    if (index >= 0 && std::cmp_less(index, m_state.windowIds.size())) {
        m_compositor->openFromOverview(m_state.selectedId, m_output,
                                       m_state.windowIds[static_cast<std::size_t>(index)]);
    }
}

void OverviewModel::openTab(int index, int tab)
{
    if (index < 0 || std::cmp_greater_equal(index, m_state.tabIds.size())) {
        return;
    }
    const std::vector<ViewId>& tabs = m_state.tabIds[static_cast<std::size_t>(index)];
    if (tab >= 0 && std::cmp_less(tab, tabs.size())) {
        m_compositor->openFromOverview(m_state.selectedId, m_output, tabs[static_cast<std::size_t>(tab)]);
    }
}

void OverviewModel::openCard(int index)
{
    if (index >= 0 && std::cmp_less(index, m_state.cardIds.size())) {
        m_compositor->openFromOverview(m_state.selectedId, m_output, m_state.cardIds[static_cast<std::size_t>(index)]);
    }
}

void OverviewModel::stepCards(int by)
{
    m_compositor->stepOverviewCards(m_output, by < 0 ? -1 : 1);
}

void OverviewModel::fillZone(int index)
{
    if (index < 0 || index >= m_state.zones.size()
        || m_state.zones.at(index).toMap().value(QStringLiteral("occupied")).toBool()
        || !m_state.zones.at(index).toMap().value(QStringLiteral("fillable")).toBool()) {
        return;
    }
    m_compositor->placeInOverviewZone(m_output, m_state.selectedView, index);
}

void OverviewModel::placeTabs(const QVariantList& places)
{
    std::vector<OverviewTab> tabs;
    for (const QVariant& value : places) {
        const QVariantMap entry = value.toMap();
        const auto number = [&entry](QLatin1StringView key) {
            return static_cast<std::int32_t>(std::lround(entry.value(key).toDouble()));
        };
        const auto window = static_cast<std::size_t>(number(QLatin1StringView("window")));
        const auto tab = static_cast<std::size_t>(number(QLatin1StringView("tab")));
        // The state can be newer than the items that tell their places.
        if (window < m_state.tabIds.size() && tab < m_state.tabIds[window].size()) {
            tabs.push_back({.output = m_output,
                            .window = m_state.windowIds[window],
                            .view = m_state.tabIds[window][tab],
                            .place = RectI{number(QLatin1StringView("x")), number(QLatin1StringView("y")),
                                           number(QLatin1StringView("width")), number(QLatin1StringView("height"))}});
        }
    }
    m_compositor->setOverviewTabs(m_output, std::move(tabs));
}

void OverviewModel::selectWorkspace(int index)
{
    if (index >= 0 && std::cmp_less(index, m_state.workspaceIds.size())) {
        m_compositor->selectOverviewWorkspace(m_state.workspaceIds[static_cast<std::size_t>(index)]);
    }
}

void OverviewModel::pickMode(const QString& mode)
{
    const QString requested = mode == QLatin1String("tiling") ? QString(PhosphorLayout::ModeId::Autotile) : mode;
    const auto chosen = m_placement->chooseModeIdOn(m_state.selectedId, m_output, m_state.part, requested);
    const QString running = runningMode(*m_placement, m_state.selectedId, m_output, m_state.part);
    const bool isAutotile = requested == PhosphorLayout::ModeId::Autotile;
    QString text;
    if (!chosen) {
        text = m_placement->layoutModeFaultTextForModeId(chosen.error(), requested);
    } else if (isAutotile
               && m_placement->lacksAlgorithm(m_state.selectedId,
                                              m_state.part.isEmpty() ? m_placement->screenIdForOutput(m_output)
                                                                     : m_state.part)) {
        // The mode is saved, but no window tiles.
        text = m_placement->layoutModeFaultTextForModeId(PlacementController::LayoutModeFault::NoLayout, requested);
    }
    m_refusedAt = {m_state.selectedId, m_state.part, running};
    setRefusal(text);
    if (!text.isEmpty()) {
        Q_EMIT refused(text);
    }
    // The control shows its own choice after a press. It returns to the mode that runs when the choice does not.
    if (running != requested) {
        Q_EMIT modeChanged();
    }
}

std::tuple<WorkspaceId, QString, QString> OverviewModel::placeOf(const State& state)
{
    return {state.selectedId, state.part, state.mode};
}

void OverviewModel::setRefusal(const QString& text)
{
    if (std::exchange(m_refusal, text) != text) {
        Q_EMIT refusalChanged();
    }
}

void OverviewModel::dismissRefusal()
{
    setRefusal({});
}

void OverviewModel::dismiss()
{
    m_compositor->dismissOverview();
}

void OverviewModel::runAction(const QString& action)
{
    // The engine works on the workspace that the output shows.
    if (m_compositor->activeWorkspaceForOutput(m_output) != m_state.selectedId
        && !m_compositor->activateWorkspace(m_state.selectedId, m_output)) {
        return;
    }
    // The action is for the window that the user selected with the keys.
    if (const ViewId view = m_compositor->overviewSections(m_output).selectedView;
        view.isValid() && view != m_compositor->activeView()) {
        m_compositor->focusView(view);
    }
    if (action == QLatin1String("edit-layout")) {
        if (m_placement->runPlacementAction(action, m_output, m_state.part)) {
            setRefusal({});
            m_compositor->setWorkspaceOverview(false);
        } else {
            const QString text = tr("Mullion is missing or cannot start");
            m_refusedAt = placeOf(m_state);
            setRefusal(text);
            Q_EMIT refused(text);
        }
        return;
    }
    m_placement->runPlacementAction(action, m_output, m_state.part);
}

void OverviewModel::measureChip(const QString& text, qreal width)
{
    Q_EMIT chipMeasured(text, static_cast<int>(std::ceil(width)));
}

void OverviewModel::measureControls(qreal modesWidth, qreal actionsWidth, qreal height, qreal messageHeight,
                                    qreal nameHeight)
{
    const auto whole = [](qreal length) {
        return static_cast<std::int32_t>(std::ceil(length));
    };
    if (modesWidth >= 0.0 && actionsWidth >= 0.0 && height >= 0.0 && nameHeight > 0.0) {
        m_compositor->setOverviewMeasures({.modesWidth = whole(modesWidth),
                                           .actionsWidth = whole(actionsWidth),
                                           .controlsHeight = whole(height),
                                           .messageHeight = whole(messageHeight),
                                           .nameHeight = whole(nameHeight)});
    }
}

bool OverviewModel::finishRename(const QString& name)
{
    if (m_compositor->workspaces().alive(m_state.renamedId)
        && !m_compositor->setWorkspaceName(m_state.renamedId, name.trimmed().toStdString())) {
        return false;
    }
    m_compositor->setOverviewRenamedWorkspace({});
    return true;
}

void OverviewModel::cancelRename()
{
    m_compositor->setOverviewRenamedWorkspace({});
}

bool OverviewModel::passKey(int key, int modifiers)
{
    // A shortcut with one of these keys is not for the overview, as when the windows have the keyboard.
    const bool isPlain = (modifiers & ~static_cast<int>(Qt::KeypadModifier)) == 0;
    std::uint32_t keysym = 0;
    switch (key) {
    case Qt::Key_Escape:
        keysym = XKB_KEY_Escape;
        break;
    case Qt::Key_Left:
        keysym = XKB_KEY_Left;
        break;
    case Qt::Key_Right:
        keysym = XKB_KEY_Right;
        break;
    case Qt::Key_Up:
        keysym = XKB_KEY_Up;
        break;
    case Qt::Key_Down:
        keysym = XKB_KEY_Down;
        break;
    case Qt::Key_PageUp:
        keysym = XKB_KEY_Prior;
        break;
    case Qt::Key_PageDown:
        keysym = XKB_KEY_Next;
        break;
    case Qt::Key_F2:
        if (!isPlain) {
            return false;
        }
        keysym = XKB_KEY_F2;
        break;
    case Qt::Key_Menu:
        if (!isPlain) {
            return false;
        }
        keysym = XKB_KEY_Menu;
        break;
    default:
        if (!isPlain || key < Qt::Key_1 || key > Qt::Key_9) {
            return false;
        }
        keysym = XKB_KEY_1 + static_cast<std::uint32_t>(key - Qt::Key_1);
    }
    return m_compositor->handleOverviewKey(0, keysym, 0);
}

void OverviewModel::leaveControls()
{
    m_compositor->setOverviewControlsFocus({});
}

namespace {

/// A state with one entry of each kind, for the items of OverviewView::prepare().
OverviewModel::State sampleState(const QVariantList& modes)
{
    const auto place = [](qreal width, qreal height) {
        return QVariantMap{{QStringLiteral("x"), 0.0},
                           {QStringLiteral("y"), 0.0},
                           {QStringLiteral("width"), width},
                           {QStringLiteral("height"), height}};
    };
    const QString text = QStringLiteral("Phosphor");
    OverviewModel::State state;
    state.picture = QRectF(0, 0, 640, 360);
    state.column = QRectF(0, 0, 200, 360);
    state.card = QSizeF(200, 130);
    state.cardStep = 140;
    state.selected = 0;
    state.mode = modes.isEmpty() ? QString() : QStringLiteral("off");
    state.modes = modes;

    QVariantMap chip = place(80, 24);
    chip.insert(QStringLiteral("text"), text);
    chip.insert(QStringLiteral("icon"), QStringLiteral("tag"));
    chip.insert(QStringLiteral("active"), true);
    state.chips.append(chip);

    QVariantMap window = place(320, 200);
    window.insert(QStringLiteral("title"), text);
    window.insert(QStringLiteral("spokenTitle"), text);
    window.insert(QStringLiteral("icon"), QString());
    window.insert(QStringLiteral("selected"), true);
    window.insert(QStringLiteral("edge"), 2.0);
    window.insert(QStringLiteral("urgent"), false);
    window.insert(QStringLiteral("onStrip"), false);
    window.insert(QStringLiteral("header"), QVariantList{place(320, 63)});
    window.insert(QStringLiteral("tabs"),
                  QVariantList{QVariantMap{{QStringLiteral("title"), text},
                                           {QStringLiteral("spokenTitle"), text},
                                           {QStringLiteral("current"), true},
                                           {QStringLiteral("urgent"), false}}});
    state.windows.append(window);

    QVariantMap zone = place(320, 200);
    zone.insert(QStringLiteral("number"), 1);
    zone.insert(QStringLiteral("occupied"), false);
    zone.insert(QStringLiteral("fillable"), true);
    zone.insert(QStringLiteral("hovered"), false);
    zone.insert(QStringLiteral("parts"), QVariantList{place(320, 200)});
    state.zones.append(zone);

    state.cardRow = QRectF(0, 0, 200, 48);
    state.cardWidth = 180;
    state.cardPitch = 190;
    state.cards.append(QVariantMap{{QStringLiteral("title"), text},
                                   {QStringLiteral("spokenTitle"), text},
                                   {QStringLiteral("app"), text},
                                   {QStringLiteral("icon"), QString()},
                                   {QStringLiteral("selected"), false},
                                   {QStringLiteral("hovered"), false},
                                   {QStringLiteral("urgent"), false}});

    state.workspaces.append(QVariantMap{{QStringLiteral("name"), text},
                                        {QStringLiteral("urgent"), false},
                                        {QStringLiteral("windows"),
                                         QVariantList{QVariantMap{{QStringLiteral("x"), 0.0},
                                                                  {QStringLiteral("y"), 0.0},
                                                                  {QStringLiteral("w"), 0.5},
                                                                  {QStringLiteral("h"), 1.0},
                                                                  {QStringLiteral("focused"), true},
                                                                  {QStringLiteral("appIcon"), QString()}}}},
                                        {QStringLiteral("looseIcons"), QStringList()}});
    return state;
}

/// About how many items come when OverviewModel::columnReach() becomes one more than @p reach.
int itemsAtReach(const OverviewModel& model, int reach)
{
    const QVariantList workspaces = model.workspaces();
    const auto itemsAt = [&workspaces](int index) {
        if (index < 0 || index >= workspaces.size()) {
            return 0;
        }
        const QVariantMap workspace = workspaces.at(index).toMap();
        return kItemsOfWorkspace
            + kItemsOfWindow * static_cast<int>(workspace.value(QStringLiteral("windows")).toList().size())
            + static_cast<int>(workspace.value(QStringLiteral("looseIcons")).toStringList().size());
    };
    return itemsAt(model.selected() - reach) + (reach > 0 ? itemsAt(model.selected() + reach) : 0);
}

} // namespace

// ── OverviewView ─────────────────────────────────────────────────────────────

OverviewView::OverviewView(PlacementController* placement, Compositor* compositor, InProcessOverlayManager* overlays,
                           QObject* parent)
    : QObject(parent)
    , m_placement(placement)
    , m_compositor(compositor)
    , m_overlays(overlays)
{
    ensureOverviewResources();
}

QQmlEngine& OverviewView::engine()
{
    makeEngine();
    syncMotion();
    return *m_engine;
}

QObject* OverviewView::theme() const
{
    return m_engine->singletonInstance<QObject*>("Phosphor.Design", "Theme");
}

QObject* OverviewView::motion() const
{
    return m_engine->singletonInstance<QObject*>("Phosphor.Design", "Motion");
}

void OverviewView::syncMotion()
{
    const bool reduced = m_compositor->isReducedMotion();
    if (std::exchange(m_reducedMotion, reduced) == reduced) {
        return;
    }
    if (QObject* const object = motion()) {
        object->setProperty("reduced", reduced);
    }
}

OverviewView::~OverviewView()
{
    // The engine goes with this view, so nothing that it made can stay.
    for (const auto& screen : m_screens) {
        screen->labels.destroy();
        screen->controls.destroy();
        screen->rename.destroy();
        screen->menu.destroy();
    }
}

void OverviewView::makeEngine()
{
    if (m_engine) {
        return;
    }
    m_engine = std::make_unique<QQmlEngine>();
    m_overlays->configureOverlayQmlEngine(*m_engine);
    m_engine->addImageProvider(WindowIconProvider::kId, new WindowIconProvider(m_compositor));
    if (QObject* const colors = theme()) {
        new ThemeDecorations(colors, m_compositor);
    }
    // The engine keeps the compiled files, so the first overview only makes the items.
    for (const char* const file :
         {"OverviewLabels.qml", "OverviewControls.qml", "OverviewRename.qml", "OverviewMenu.qml"}) {
        const QQmlComponent component(m_engine.get(),
                                      QUrl(QLatin1String("qrc:/phosphor/overview/") + QLatin1String(file)));
        if (component.isError()) {
            qCWarning(lcPhosphorOverview) << "The overview has no" << file << component.errors();
        }
    }
}

void OverviewView::prepare()
{
    makeEngine();
    // The first item of each type takes much longer than the next ones: the engine sets the type up, and Qt loads the
    // fonts. One item of each kind does that here.
    OverviewModel model(m_placement, m_compositor, OutputId{});
    model.setState(sampleState(m_placement->overviewModes()));
    for (const char* const file : {"OverviewControls.qml", "OverviewLabels.qml"}) {
        QQmlComponent component(m_engine.get(), QUrl(QLatin1String("qrc:/phosphor/overview/") + QLatin1String(file)));
        const std::unique_ptr<QObject> items(component.createWithInitialProperties(
            {{QStringLiteral("overview"), QVariant::fromValue<QObject*>(&model)}}));
    }
}

void OverviewView::forgetOldChipWidths()
{
    const float textScale = m_compositor->decorationStyle().textScale;
    if (m_chipFont == m_compositor->interfaceFont() && m_chipTextScale == textScale) {
        return;
    }
    m_chipFont = m_compositor->interfaceFont();
    m_chipTextScale = textScale;
    std::erase_if(m_chipWidths, [this](const auto& chip) {
        const QString text = QString::fromStdString(chip.first);
        return std::ranges::none_of(m_screens, [&text](const std::unique_ptr<Screen>& screen) {
            return std::ranges::any_of(screen->model->chips(), [&text](const QVariant& shown) {
                return shown.toMap().value(QStringLiteral("text")).toString() == text;
            });
        });
    });
    m_compositor->setOverviewChipWidths(m_chipWidths);
}

void OverviewView::sync()
{
    const bool shown =
        m_compositor->workspaceStream().mode == WorkspaceStreamMode::Overview && !m_compositor->isSessionLocked();
    const auto closed = std::erase_if(m_screens, [this, shown](const std::unique_ptr<Screen>& screen) {
        const OutputHot* const oh = m_compositor->outputs().hot(screen->output);
        if (shown && oh && oh->enabled) {
            return false;
        }
        closeScreen(*screen);
        m_compositor->setOverviewTabs(screen->output, {});
        return true;
    });
    if (closed > 0) {
        // The pointer can be on a part that went away. It did not move, so it takes no focus from the chosen window.
        m_compositor->refreshPointerOverOverlay(/*mayMoveFocus=*/false);
    }
    const bool isActive = shown && m_compositor->isWorkspaceOverview();
    if (!std::exchange(m_wasActive, isActive) && isActive) {
        // The user opened the overview again before it closed.
        for (const auto& screen : m_screens) {
            screen->model->dismissRefusal();
        }
    }
    if (!shown) {
        m_compositor->setOverviewStrips({});
        m_compositor->setOverviewZones({});
        m_appsWithoutFile.clear();
        return;
    }
    makeEngine();
    syncMotion();
    forgetOldChipWidths();
    syncPlacement();
    for (const OutputId output : m_compositor->outputs().ids()) {
        const OutputHot* const oh = m_compositor->outputs().hot(output);
        if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty() || model(output)) {
            continue;
        }
        auto screen = std::make_unique<Screen>();
        screen->output = output;
        screen->model = std::make_unique<OverviewModel>(m_placement, m_compositor, output);
        connect(screen->model.get(), &OverviewModel::chipMeasured, this, [this](const QString& text, int width) {
            const auto [it, added] = m_chipWidths.try_emplace(text.toStdString(), width);
            if (added || it->second != width) {
                it->second = width;
                m_isStateOld = true;
                m_compositor->setOverviewChipWidths(m_chipWidths);
            }
        });
        m_screens.push_back(std::move(screen));
    }
    growColumns();
    const auto syncScreens = [this] {
        m_isStateOld = false;
        for (const auto& screen : m_screens) {
            syncScreen(*screen);
        }
    };
    syncScreens();
    if (m_isStateOld) {
        // A chip told its width, or a menu gave the pointer back. This frame shows it already, on each output.
        syncScreens();
    }
    bool hasNewScreen = false;
    bool partsWait = false;
    for (const auto& screen : m_screens) {
        hasNewScreen |= !std::exchange(screen->hadFrame, true);
        partsWait |= screen->columnReach < OverviewModel::kWholeColumn;
    }
    if (hasNewScreen) {
        // The controls can come below a pointer that does not move.
        m_compositor->refreshPointerOverOverlay(/*mayMoveFocus=*/false);
    }
    if (partsWait) {
        // A gesture can rest after its first step, and the other parts must come then too.
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_compositor->damageAllOutputs();
            },
            Qt::QueuedConnection);
    }
}

void OverviewView::growColumns()
{
    const auto reach = [](const std::unique_ptr<Screen>& screen) {
        return screen->labels.window ? screen->columnReach : OverviewModel::kWholeColumn;
    };
    for (int items = 0; !m_screens.empty();) {
        Screen& screen = **std::ranges::min_element(m_screens, {}, reach);
        if (!screen.labels.window || screen.columnReach == OverviewModel::kWholeColumn) {
            return;
        }
        const int added = itemsAtReach(*screen.model, screen.columnReach);
        if (items > 0 && items + added > kItemsOfFrame) {
            return;
        }
        items += added;
        ++screen.columnReach;
        const int count = static_cast<int>(screen.model->workspaces().size());
        const int selected = screen.model->selected();
        if (screen.columnReach > std::max(selected, count - 1 - selected)) {
            screen.columnReach = OverviewModel::kWholeColumn;
        }
    }
}

OverviewModel* OverviewView::model(OutputId output) const
{
    const auto it = std::find_if(m_screens.cbegin(), m_screens.cend(), [output](const std::unique_ptr<Screen>& screen) {
        return screen->output == output;
    });
    return it == m_screens.cend() ? nullptr : (*it)->model.get();
}

RectI OverviewView::controlsGeometry(OutputId output) const
{
    const auto it = std::find_if(m_screens.cbegin(), m_screens.cend(), [output](const std::unique_ptr<Screen>& screen) {
        return screen->output == output;
    });
    if (it == m_screens.cend() || !(*it)->controls.window
        || (*it)->controls.window->flags().testFlag(Qt::WindowTransparentForInput)) {
        return RectI{};
    }
    return (*it)->controls.geometry;
}

void OverviewView::syncPlacement()
{
    std::vector<OverviewStrip> strips;
    std::vector<OverviewZones> zones;
    for (const OutputId output : m_compositor->outputs().ids()) {
        if (const OutputHot* const oh = m_compositor->outputs().hot(output); oh && oh->enabled) {
            m_placement->collectOverviewStrips(output, strips);
            m_placement->collectOverviewZones(output, zones);
        }
    }
    m_compositor->setOverviewStrips(std::move(strips));
    m_compositor->setOverviewZones(std::move(zones));
}

OverviewModel::State OverviewView::stateFor(OutputId output, const OverviewSections& sections) const
{
    const RectI bounds = m_compositor->outputs().hot(output)->logicalGeometry;
    const WorkspaceStreamState& stream = m_compositor->workspaceStream();
    const OverviewLayout& layout = sections.layout;
    const auto indexOf = [&sections](WorkspaceId workspace) {
        const auto it = std::ranges::find(sections.workspaces, workspace);
        return it == sections.workspaces.end() ? -1 : static_cast<int>(it - sections.workspaces.begin());
    };

    OverviewModel::State state;
    state.progress = std::clamp<qreal>(stream.overviewProgress, 0.0, 1.0);
    state.picture = localRect(layout.picture, bounds);
    state.column = localRect(layout.column, bounds);
    state.card = QSizeF(layout.card.width, layout.card.height);
    state.cardStep = layout.step;
    state.isUpright = layout.upright;
    state.columnOffset = sections.columnOffset;
    state.isMessageBeside = sections.layout.messageBeside;
    if (sections.selected < sections.workspaces.size()) {
        state.selected = static_cast<int>(sections.selected);
        state.selectedId = sections.workspaces[sections.selected];
    }
    state.hovered = indexOf(stream.overviewHoveredWorkspace);
    const OverviewDragState& drag = m_compositor->overviewDrag();
    const bool isDragHere = drag.dragging && drag.hoverOutput == output;
    if (isDragHere && drag.hoverWorkspace != state.selectedId) {
        state.target = indexOf(drag.hoverWorkspace);
    }
    if (isDragHere && drag.hoverTag.empty()) {
        state.dragged = spokenTitleOf(*m_compositor, drag.draggedView);
        state.zoneAt = drag.hoverZone;
        state.isDraggedAsTab = m_compositor->overviewDragMakesTab();
    }
    if (stream.overviewRenamedOutput == output) {
        state.renamed = indexOf(stream.overviewRenamedWorkspace);
    }
    state.hasControlsFocus = stream.overviewControlsOutput == output;
    state.isControlsFromEnd = state.hasControlsFocus && stream.overviewControlsFromEnd;
    // Not while the overview closes, so that a screen reader hears nothing about it then.
    state.isKeyOutput = stream.overviewActive && m_compositor->overviewCursorOutput() == output;
    state.hasCursor = state.isKeyOutput && stream.overviewShowsCursor && !stream.overviewControlsOutput.isValid()
        && state.renamed < 0 && !stream.overviewMenuView.isValid();
    state.selectedView = sections.selectedView;
    state.workspaceIds.assign(sections.workspaces.begin(), sections.workspaces.end());
    if (state.renamed >= 0) {
        state.renamedId = stream.overviewRenamedWorkspace;
        state.renamedText = QString::fromStdString(m_compositor->workspaces().cold(state.renamedId)->name);
    }

    std::vector<WorkspaceStreamTile> tiles;
    m_compositor->computeOverviewTiles(output, sections, tiles);
    if (!tiles.empty() && !layout.picture.isEmpty()) {
        const WorkspaceStreamTile& large = tiles.front();
        const auto zoom = static_cast<qreal>(large.zoomScale);
        const qreal fullZoom = static_cast<qreal>(layout.picture.width) / layout.area.width;
        state.stageScale = zoom / fullZoom;
        state.stageOrigin =
            QPointF(large.dstRect.x - bounds.x + static_cast<qreal>(large.insetX) + (layout.area.x - bounds.x) * zoom,
                    large.dstRect.y - bounds.y + static_cast<qreal>(large.insetY) + (layout.area.y - bounds.y) * zoom);
        // The strip moves by whole pixels, so its titles do too.
        const double scale = m_compositor->outputs().hot(output)->fractionalScale;
        const double pictureScale = scale * static_cast<double>(overviewLargeTile(bounds, layout, 1.0f).zoomScale);
        const auto whole = [&](std::int32_t offset) {
            return overviewPixel(offset, 0, pictureScale) / scale;
        };
        state.stripOffset = QPointF(whole(sections.stripX), whole(sections.stripY));
        describeWindows(state, output, sections);
        describeCards(state, output, bounds, sections);
        describeBars(state, bounds, sections);
        describeMenu(state, output, bounds, sections);
    }

    // The user presses the controls with the pointer, so its place there does not name a part.
    const OverviewModel* const shown = model(output);
    const QStringList parts = m_placement->partsOf(output);
    const bool isChosen = sections.selectedView.isValid() && sections.selectedView == stream.overviewSelectedView;
    const ViewId last = isChosen ? sections.selectedView : m_compositor->lastFocusedView(state.selectedId, output);
    if (const QString held = last.isValid() ? m_placement->engineScreenForView(last) : QString();
        parts.contains(held)) {
        state.part = held;
    } else if (shown && parts.contains(shown->part())
               && controlsGeometry(output).contains(
                   static_cast<std::int32_t>(std::floor(m_compositor->input().pointerX())),
                   static_cast<std::int32_t>(std::floor(m_compositor->input().pointerY())))) {
        state.part = shown->part();
    } else {
        state.part = m_placement->partInUse(state.selectedId, output);
    }
    state.modes = m_placement->overviewModes();
    state.mode = runningMode(*m_placement, state.selectedId, output, state.part);

    const auto addChip = [&state, &bounds](const RectI& rect, const std::string& text, const char* icon, bool active) {
        QVariantMap chip = rectMap(rect, 1.0, bounds.x, bounds.y);
        chip.insert(QStringLiteral("text"), QString::fromStdString(text));
        chip.insert(QStringLiteral("icon"), QString::fromLatin1(icon));
        chip.insert(QStringLiteral("active"), active);
        state.chips.append(chip);
    };
    if (!sections.projectChip.isEmpty()) {
        addChip(sections.projectChip, std::string(m_compositor->activeProjectName()), "layers", false);
    }
    const std::vector<std::string> activeTags = m_compositor->activeTagsForOutput(output);
    for (const OverviewTagPill& pill : sections.pills) {
        addChip(pill.rect, pill.tag, "tag",
                std::find(activeTags.begin(), activeTags.end(), pill.tag) != activeTags.end());
    }
    return state;
}

void OverviewView::describeWindows(OverviewModel::State& state, OutputId output, const OverviewSections& sections) const
{
    const OverviewLayout& layout = sections.layout;
    const OutputHot& screen = *m_compositor->outputs().hot(output);
    const RectI& bounds = screen.logicalGeometry;
    const double scale = screen.fractionalScale;
    // A place of the screen in the large workspace, in the pixels of the output. In the open overview, the compositor
    // puts the picture and the windows at the same pixels, so a title ends where the edge starts. The titles fade in
    // with the zoom, and QML only scales these places until its end.
    const WorkspaceStreamTile large = overviewLargeTile(bounds, layout, 1.0f);
    const double pictureScale = scale * static_cast<double>(large.zoomScale);
    const std::int32_t pictureX =
        overviewPixel(large.dstRect.x, bounds.x, scale) + static_cast<std::int32_t>(std::lround(large.insetX * scale));
    const std::int32_t pictureY =
        overviewPixel(large.dstRect.y, bounds.y, scale) + static_cast<std::int32_t>(std::lround(large.insetY * scale));
    const auto pictured = [&](const RectI& rect) {
        return overviewPixels(rect, bounds, pictureScale).translated(pictureX, pictureY);
    };
    // From the pixels of the output to the picture.
    const auto entryOf = [&](const RectI& rect) {
        return rectMap(rect, scale, layout.picture.x - bounds.x, layout.picture.y - bounds.y);
    };

    // The places without the scroll position of the strip, so that a scroll changes no title.
    std::vector<RectI> places;
    places.reserve(sections.windows.size());
    for (const OverviewWindow& window : sections.windows) {
        places.push_back(pictured(window.frame));
    }
    const std::int32_t stripX = static_cast<std::int32_t>(std::lround(state.stripOffset.x() * scale));
    const std::int32_t stripY = static_cast<std::int32_t>(std::lround(state.stripOffset.y() * scale));
    // The parts of @p rect that no window from @p first on covers, relative to @p rect.
    const auto uncovered = [&](const RectI& rect, const RectI& part, bool onStrip, std::size_t first) {
        RectRegion region;
        region.add(part);
        for (std::size_t above = first; above < places.size(); ++above) {
            const int by = static_cast<int>(onStrip) - static_cast<int>(sections.windows[above].onStrip);
            region.subtract(places[above].translated(by * stripX, by * stripY));
        }
        QVariantList parts;
        for (const RectI& piece : region.rects()) {
            parts.append(rectMap(piece, scale, rect.x / scale, rect.y / scale));
        }
        return parts;
    };
    for (std::size_t i = 0; i < sections.windows.size(); ++i) {
        const OverviewWindow& window = sections.windows[i];
        const std::vector<ViewId> tabs = tabsOf(*m_compositor, window.view);
        RectI headerRect = places[i];
        const std::int32_t headerHeight = kEdgeWidth + kOverviewTitleHeight + (tabs.empty() ? 0 : kOverviewTabsHeight);
        headerRect.height = std::min(headerRect.height, static_cast<std::int32_t>(std::lround(headerHeight * scale)));
        // The interface draws above all windows, so it leaves out what a higher window covers.
        const QVariantList parts = uncovered(places[i], headerRect, window.onStrip, i + 1);
        QVariantList tabList;
        for (const ViewId tab : tabs) {
            tabList.append(QVariantMap{{QStringLiteral("title"), titleOf(*m_compositor, tab)},
                                       {QStringLiteral("spokenTitle"), spokenTitleOf(*m_compositor, tab)},
                                       {QStringLiteral("current"), tab == window.view},
                                       {QStringLiteral("urgent"), tab != window.view && isUrgent(*m_compositor, tab)}});
        }
        QVariantMap entry = entryOf(places[i]);
        entry.insert(QStringLiteral("title"), titleOf(*m_compositor, window.view));
        entry.insert(QStringLiteral("spokenTitle"), spokenTitleOf(*m_compositor, window.view));
        entry.insert(QStringLiteral("icon"), WindowIconProvider::urlOf(*m_compositor, window.view));
        entry.insert(QStringLiteral("selected"), window.view == sections.selectedView);
        // As wide as the compositor draws the edge, in whole pixels of the output.
        const bool isWide = window.view == sections.selectedView
            || (!m_compositor->overviewDrag().dragging
                && m_compositor->workspaceStream().overviewHoveredView == window.view);
        entry.insert(QStringLiteral("edge"), std::max(1.0, std::round((isWide ? 2.0 : 1.0) * scale)) / scale);
        entry.insert(QStringLiteral("urgent"), isUrgent(*m_compositor, window.view));
        entry.insert(QStringLiteral("onStrip"), window.onStrip);
        entry.insert(QStringLiteral("header"), parts);
        entry.insert(QStringLiteral("tabs"), tabList);
        state.windows.append(entry);
        state.windowIds.push_back(window.view);
        state.tabIds.push_back(tabs);
    }
    for (const OverviewZone& zone : sections.zones) {
        const RectI place = pictured(zone.frame);
        QVariantMap entry = entryOf(place);
        entry.insert(QStringLiteral("number"), zone.number);
        entry.insert(QStringLiteral("occupied"), zone.occupied);
        entry.insert(QStringLiteral("fillable"), !zone.occupied && m_compositor->canFillOverviewZone(sections));
        entry.insert(QStringLiteral("hovered"),
                     m_compositor->workspaceStream().overviewHoveredOutput == output
                         && state.zones.size() == m_compositor->workspaceStream().overviewHoveredZone);
        entry.insert(QStringLiteral("parts"), zone.occupied ? QVariantList{} : uncovered(place, place, false, 0));
        state.zones.append(entry);
    }

    std::vector<OverviewWindow> windows;
    std::vector<OverviewWindow> cards;
    for (std::size_t i = 0; i < sections.workspaces.size(); ++i) {
        const WorkspaceId workspace = sections.workspaces[i];
        const bool isLarge = i == sections.selected;
        if (isLarge) {
            windows = sections.windows;
            cards = sections.cards;
        } else {
            m_compositor->overviewWindows(output, workspace, windows, &cards);
        }
        // The whole strip fits in the small picture.
        const RectI content = isLarge ? sections.content : Compositor::overviewContent(layout.area, windows);
        QVariantList pictures;
        for (const OverviewWindow& window : windows) {
            const RectI frame = window.frame.intersected(content);
            if (frame.isEmpty()) {
                continue;
            }
            pictures.append(
                QVariantMap{{QStringLiteral("x"), static_cast<qreal>(frame.x - content.x) / content.width},
                            {QStringLiteral("y"), static_cast<qreal>(frame.y - content.y) / content.height},
                            {QStringLiteral("w"), static_cast<qreal>(frame.width) / content.width},
                            {QStringLiteral("h"), static_cast<qreal>(frame.height) / content.height},
                            {QStringLiteral("focused"), isLarge && window.view == sections.selectedView},
                            {QStringLiteral("appIcon"), WindowIconProvider::urlOf(*m_compositor, window.view)}});
        }
        // With no window at a place, the picture shows the icons of the windows in no zone, and it does not look empty.
        QStringList looseIcons;
        if (pictures.isEmpty()) {
            for (const OverviewWindow& card : cards) {
                looseIcons.append(WindowIconProvider::urlOf(*m_compositor, card.view));
            }
        }
        const bool asks = std::ranges::any_of(m_compositor->views().ids(), [&](ViewId view) {
            return isUrgent(*m_compositor, view) && m_compositor->isViewOnWorkspace(view, workspace);
        });
        const WorkspaceCold* const cold = m_compositor->workspaces().cold(workspace);
        state.workspaces.append(QVariantMap{
            {QStringLiteral("name"), cold ? QString::fromStdString(cold->name) : QString()},
            {QStringLiteral("urgent"), asks},
            {QStringLiteral("windows"), pictures},
            {QStringLiteral("looseIcons"), looseIcons},
        });
    }
}

QString OverviewView::appNameOf(const QString& appId) const
{
    if (appId.isEmpty() || appId.contains(QLatin1Char('/'))) {
        return appId;
    }
    if (m_appsWithoutFile.contains(appId)) {
        return appId;
    }
    if (const auto known = m_appNames.constFind(appId); known != m_appNames.cend()) {
        return *known;
    }
    const QString file =
        QStandardPaths::locate(QStandardPaths::ApplicationsLocation, appId + QLatin1String(".desktop"));
    QString name;
    if (!file.isEmpty()) {
        const QSettings entry(file, QSettings::IniFormat);
        const QString locale = QLocale().name();
        for (const QString& key :
             {QStringLiteral("Name[%1]").arg(locale),
              QStringLiteral("Name[%1]").arg(locale.section(QLatin1Char('_'), 0, 0)), QStringLiteral("Name")}) {
            // A name with a comma comes as a list.
            name = entry.value(QLatin1String("Desktop Entry/") + key)
                       .toStringList()
                       .join(QLatin1String(", "))
                       .simplified();
            if (!name.isEmpty()) {
                break;
            }
        }
    }
    if (name.isEmpty()) {
        // The user can install the file later, so this entry goes away when the overview closes.
        m_appsWithoutFile.insert(appId);
        return appId;
    }
    return *m_appNames.insert(appId, name);
}

void OverviewView::describeCards(OverviewModel::State& state, OutputId output, const RectI& bounds,
                                 const OverviewSections& sections) const
{
    const auto asks = [this](ViewId view) {
        return isUrgent(*m_compositor, view) || std::ranges::any_of(tabsOf(*m_compositor, view), [this](ViewId tab) {
                   return isUrgent(*m_compositor, tab);
               });
    };
    // A window that the user drags is on the pointer, and not below it.
    const ViewId hovered =
        m_compositor->overviewDrag().dragging ? ViewId{} : m_compositor->workspaceStream().overviewHoveredView;
    for (const OverviewWindow& card : sections.cards) {
        const ViewCold* const cold = m_compositor->views().cold(card.view);
        const QString app = cold ? QString::fromStdString(cold->appId).simplified() : QString();
        state.cards.append(QVariantMap{
            {QStringLiteral("title"), titleOf(*m_compositor, card.view)},
            {QStringLiteral("spokenTitle"), spokenTitleOf(*m_compositor, card.view)},
            {QStringLiteral("app"), appNameOf(app)},
            {QStringLiteral("icon"), WindowIconProvider::urlOf(*m_compositor, card.view)},
            {QStringLiteral("selected"), card.view == sections.selectedView},
            {QStringLiteral("hovered"), card.view == hovered},
            {QStringLiteral("urgent"), asks(card.view)},
        });
        state.cardIds.push_back(card.view);
    }
    const OverviewCardRow& row = sections.cardRow;
    state.cardRow = localRect(row.view, bounds);
    state.cardWidth = row.width;
    state.cardPitch = row.step;
    state.cardOffset = sections.cardOffset;
    if (row.maxOffset() == 0) {
        return;
    }
    for (const int by : {-1, 1}) {
        QStringList asking;
        for (const std::size_t card : m_compositor->askingOverviewCards(sections, by)) {
            asking.append(spokenTitleOf(*m_compositor, sections.cards[card].view));
        }
        state.cardArrows.append(QVariantMap{
            {QStringLiteral("place"), localRect(by < 0 ? row.before : row.after, bounds)},
            {QStringLiteral("shown"), by < 0 ? sections.cardOffset > 0 : sections.cardOffset < row.maxOffset()},
            {QStringLiteral("hovered"),
             m_compositor->workspaceStream().overviewHoveredOutput == output
                 && by == m_compositor->workspaceStream().overviewHoveredArrow},
            {QStringLiteral("asking"), asking}});
    }
}

void OverviewView::describeMenu(OverviewModel::State& state, OutputId output, const RectI& bounds,
                                const OverviewSections& sections) const
{
    const WorkspaceStreamState& stream = m_compositor->workspaceStream();
    const ViewId view = stream.overviewMenuView;
    if (stream.overviewMenuOutput != output
        || !(std::ranges::contains(state.windowIds, view) || std::ranges::contains(state.cardIds, view))) {
        return;
    }
    QStringList names;
    for (const QVariant& workspace : std::as_const(state.workspaces)) {
        names.append(workspace.toMap().value(QStringLiteral("name")).toString());
    }
    QVariantList zones;
    if (!m_compositor->isOverviewDialog(view)) {
        for (const OverviewZone& zone : sections.zones) {
            const bool isShared = std::ranges::any_of(sections.zones, [&zone](const OverviewZone& other) {
                return other.number == zone.number && other.screen != zone.screen;
            });
            const QString screen = QString::fromStdString(zone.screen);
            zones.append(
                QVariantMap{{QStringLiteral("number"), zone.number},
                            {QStringLiteral("screen"), screen},
                            {QStringLiteral("part"), isShared ? m_placement->partName(output, screen) : QString()},
                            {QStringLiteral("current"), m_placement->isInZone(view, zone)}});
        }
    }
    state.menuView = view;
    state.menu = {{QStringLiteral("x"), stream.overviewMenuX - bounds.x},
                  {QStringLiteral("y"), stream.overviewMenuY - bounds.y},
                  {QStringLiteral("title"), spokenTitleOf(*m_compositor, view)},
                  {QStringLiteral("workspaces"), names},
                  {QStringLiteral("workspace"), state.selected},
                  {QStringLiteral("zones"), zones}};
}

void OverviewView::describeBars(OverviewModel::State& state, const RectI& bounds,
                                const OverviewSections& sections) const
{
    const OverviewLayout& layout = sections.layout;
    if (sections.stripScrolls()) {
        // Along the strip: the start and the length of the strip, of the screen and of each window.
        const bool vertical = sections.stripIsVertical();
        const auto start = [vertical](const RectI& rect) {
            return static_cast<qreal>(vertical ? rect.y : rect.x);
        };
        const auto length = [vertical](const RectI& rect) {
            return static_cast<qreal>(vertical ? rect.height : rect.width);
        };
        const qreal whole = length(sections.content);
        const qreal origin = start(sections.content);
        const qreal from = start(layout.area) - origin + (vertical ? sections.stripY : sections.stripX);
        const qreal pixel = static_cast<qreal>(layout.area.width) / layout.picture.width;
        state.stripBar = {.place = localRect(layout.stripTrack, bounds),
                          .start = from / whole,
                          .end = (from + length(layout.area)) / whole};
        for (const OverviewWindow& window : sections.windows) {
            if (!window.onStrip) {
                continue;
            }
            const qreal left = start(window.frame) - origin;
            const qreal right = left + length(window.frame);
            if (isUrgent(*m_compositor, window.view)) {
                // The dot in the title is at the right end of the window.
                const qreal dotEnd = vertical ? left + (kDotMargin + kDotSize) * pixel : right - kDotMargin * pixel;
                state.stripBar.marks.append(mark(spokenTitleOf(*m_compositor, window.view),
                                                 (dotEnd - kDotSize * pixel) / whole, dotEnd / whole));
            }
            for (const ViewId tab : tabsOf(*m_compositor, window.view)) {
                if (tab != window.view && isUrgent(*m_compositor, tab)) {
                    state.stripBar.marks.append(mark(spokenTitleOf(*m_compositor, tab), left / whole, right / whole));
                }
            }
        }
    }
    if (layout.maxOffset() > 0) {
        const qreal whole = layout.length;
        state.columnBar = {.place = localRect(layout.columnTrack, bounds),
                           .start = sections.columnOffset / whole,
                           .end = (sections.columnOffset + layout.view()) / whole,
                           .vertical = !layout.upright};
        for (qsizetype i = 0; i < state.workspaces.size(); ++i) {
            const QVariantMap workspace = state.workspaces.at(i).toMap();
            if (i == state.selected || !workspace.value(QStringLiteral("urgent")).toBool()) {
                continue;
            }
            // The dot of a small workspace is at its top right corner.
            const qreal from = static_cast<qreal>(i) * layout.step
                + (layout.upright ? layout.card.width - kCardDotMargin - kDotSize : kCardDotMargin);
            const QString name = workspace.value(QStringLiteral("name")).toString();
            state.columnBar.marks.append(mark(name.isEmpty() ? OverviewModel::tr("Workspace %1").arg(i + 1) : name,
                                              from / whole, (from + kDotSize) / whole));
        }
    }
}

void OverviewView::syncScreen(Screen& screen)
{
    const RectI bounds = m_compositor->outputs().hot(screen.output)->logicalGeometry;
    if (!screen.controls.window) {
        // The controls tell their size when they come, and it depends on the modes.
        screen.model->setState(stateFor(screen.output, m_compositor->overviewSections(screen.output)));
    }
    openPart(screen, screen.controls, QStringLiteral("OverviewControls.qml"), true, false);
    const OverviewSections sections = m_compositor->overviewSections(screen.output);
    OverviewModel::State state = stateFor(screen.output, sections);
    // The first frame of the zoom makes the controls, the second one the labels, and the next ones the small
    // workspaces, so the time for all items is not in one frame. The labels are almost transparent in the first frame.
    // They are below the name field and the menu, and the name field is in a small workspace.
    const bool isWhole = !screen.hadFrame && (state.progress >= 1.0 || m_compositor->isReducedMotion());
    if (isWhole || state.renamed >= 0) {
        screen.columnReach = OverviewModel::kWholeColumn;
    } else if (screen.columnReach < OverviewModel::kWholeColumn && state.selected != screen.model->selected()) {
        // The workspaces near the new selection come next. Those that have their items keep them.
        screen.columnReach = 0;
    }
    state.columnReach = screen.columnReach;
    const bool hasEnabledMode = std::ranges::any_of(state.modes, [](const QVariant& entry) {
        return entry.toMap().value(QStringLiteral("enabled")).toBool();
    });
    const bool controlsHaveContent = hasEnabledMode || screen.model->hasRefusalFor(state);
    if (!controlsHaveContent && state.hasControlsFocus) {
        m_compositor->setOverviewControlsFocus({});
        state.hasControlsFocus = false;
        state.isControlsFromEnd = false;
        const WorkspaceStreamState& stream = m_compositor->workspaceStream();
        state.hasCursor = state.isKeyOutput && stream.overviewShowsCursor && !stream.overviewControlsOutput.isValid()
            && state.renamed < 0 && !stream.overviewMenuView.isValid();
    }
    screen.model->setState(state);
    if (screen.hadFrame || isWhole || state.renamed >= 0 || !state.menu.isEmpty()) {
        openPart(screen, screen.labels, QStringLiteral("OverviewLabels.qml"), false, false);
        screen.labels.place(*m_compositor, screen.output, bounds);
        if (!screen.labels.window) {
            // Nothing can follow.
            screen.columnReach = OverviewModel::kWholeColumn;
        }
    }

    if (screen.controls.item) {
        // The window has the size of the controls, so a press beside them closes the overview.
        const int width = std::max(1, static_cast<int>(std::ceil(screen.controls.item->implicitWidth())));
        const int height = std::max(1, static_cast<int>(std::ceil(screen.controls.item->implicitHeight())));
        // The message of a refused mode is in the same window, so the controls are not always at its corner.
        const QPoint start = screen.controls.item->property("controlsAt").toPoint();
        const RectI& controls = sections.layout.controls;
        if (screen.controls.window) {
            const bool wantTransparent = !controlsHaveContent;
            if (screen.controls.window->flags().testFlag(Qt::WindowTransparentForInput) != wantTransparent) {
                screen.controls.window->setFlag(Qt::WindowTransparentForInput, wantTransparent);
                m_compositor->refreshPointerOverOverlay(/*mayMoveFocus=*/false);
            }
        }
        screen.controls.place(*m_compositor, screen.output,
                              RectI{controls.x - start.x(), controls.y - start.y(), width, height});
        screen.controls.setKeyboard(controlsHaveContent && state.hasControlsFocus && state.renamed < 0);
    }
    syncMenu(screen, bounds);

    if (state.renamed < 0) {
        screen.rename.close();
        return;
    }
    openPart(screen, screen.rename, QStringLiteral("OverviewRename.qml"), true, true,
             {{QStringLiteral("fieldHeight"), kRenameHeight}});
    if (!screen.rename.item) {
        return;
    }
    // The field is at the bottom of the small workspace, inside its padding.
    const int renameHeight = static_cast<int>(std::ceil(screen.rename.item->implicitHeight()));
    const int ringRoom = screen.rename.item->property("ringRoom").toInt();
    const RectI card = sections.card(static_cast<std::size_t>(state.renamed));
    screen.rename.place(*m_compositor, screen.output,
                        RectI{card.x + kOverviewCardPadding - ringRoom,
                              card.bottom() - kOverviewCardPadding - kRenameHeight - ringRoom,
                              card.width - 2 * kOverviewCardPadding + 2 * ringRoom, renameHeight});
}

void OverviewView::syncMenu(Screen& screen, const RectI& bounds)
{
    if (screen.model->menu().isEmpty()) {
        if (m_compositor->workspaceStream().overviewMenuOutput == screen.output) {
            // The window went away, or it is on another workspace now.
            m_compositor->closeOverviewMenu();
            m_isStateOld = true;
        }
        if (screen.menu.item && screen.menu.item->property("busy").toBool()) {
            // The menu fades out, and the overview has the input again.
            if (!screen.menu.window->flags().testFlag(Qt::WindowTransparentForInput)) {
                screen.menu.window->setFlag(Qt::WindowTransparentForInput, true);
                screen.menu.setKeyboard(false);
                m_compositor->refreshPointerOverOverlay();
                m_isStateOld = true;
            }
        } else if (screen.menu.window) {
            const bool hadInput = !screen.menu.window->flags().testFlag(Qt::WindowTransparentForInput);
            screen.menu.close();
            if (hadInput) {
                m_compositor->refreshPointerOverOverlay();
                m_isStateOld = true;
            }
        }
        return;
    }
    if (screen.menu.window && screen.menu.window->flags().testFlag(Qt::WindowTransparentForInput)) {
        screen.menu.close();
    }
    openPart(screen, screen.menu, QStringLiteral("OverviewMenu.qml"), true, true);
    screen.menu.place(*m_compositor, screen.output, bounds);
}

void OverviewView::openPart(Screen& screen, OverlayPart& part, const QString& file, bool interactive, bool keyboard,
                            QVariantMap properties)
{
    properties.insert(QStringLiteral("overview"), QVariant::fromValue<QObject*>(screen.model.get()));
    (void)part.open(*m_compositor, *m_overlays, *m_engine, QUrl(QLatin1String("qrc:/phosphor/overview/") + file),
                    properties,
                    {.output = screen.output,
                     .scope = QStringLiteral("phosphor-overview"),
                     .interactive = interactive,
                     .keyboard = keyboard});
}

void OverviewView::closeScreen(Screen& screen)
{
    screen.labels.close();
    screen.controls.close();
    screen.rename.close();
    screen.menu.close();
    // The items read the model until their windows go.
    screen.model.release()->deleteLater();
}

} // namespace Phosphor
