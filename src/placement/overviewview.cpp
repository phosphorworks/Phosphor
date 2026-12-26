// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <placement/ThemeDecorations.h>
#include <placement/WindowIconProvider.h>

#include <QLoggingCategory>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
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

QString modeText(WorkspaceLayoutMode mode)
{
    switch (mode) {
    case WorkspaceLayoutMode::Scroll:
        return QStringLiteral("scrolling");
    case WorkspaceLayoutMode::Snap:
        return QStringLiteral("snapping");
    case WorkspaceLayoutMode::Autotile:
    case WorkspaceLayoutMode::Luau:
        return QStringLiteral("tiling");
    case WorkspaceLayoutMode::Default:
    case WorkspaceLayoutMode::Off:
        break;
    }
    return QStringLiteral("off");
}

/// The mode of @p part, or of the whole @p output when it has no parts.
QString runningMode(const PlacementController& placement, WorkspaceId workspace, OutputId output, const QString& part)
{
    return modeText(part.isEmpty() ? placement.runningLayoutMode(workspace, output)
                                   : placement.runningLayoutMode(workspace, part));
}

// The measures of the title of a window in the large workspace, as in the design language.
constexpr std::int32_t kEdgeWidth = 2; ///< Of the selected window
constexpr std::int32_t kRenameHeight = 30;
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

void OverviewModel::setState(const State& state)
{
    const State old = std::exchange(m_state, state);
    if (old.progress != m_state.progress || old.stageOrigin != m_state.stageOrigin
        || old.stageScale != m_state.stageScale || old.stripOffset != m_state.stripOffset) {
        Q_EMIT stageChanged();
    }
    if (old.picture != m_state.picture || old.column != m_state.column || old.card != m_state.card
        || old.cardStep != m_state.cardStep || old.isUpright != m_state.isUpright
        || old.columnOffset != m_state.columnOffset) {
        Q_EMIT placesChanged();
    }
    if (old.stripBar != m_state.stripBar || old.columnBar != m_state.columnBar) {
        Q_EMIT barsChanged();
    }
    if (old.chips != m_state.chips) {
        Q_EMIT chipsChanged();
    }
    if (old.windows != m_state.windows) {
        Q_EMIT windowsChanged();
    }
    if (old.zones != m_state.zones) {
        Q_EMIT zonesChanged();
    }
    if (old.workspaces != m_state.workspaces) {
        Q_EMIT workspacesChanged();
    }
    if (old.selected != m_state.selected || old.hovered != m_state.hovered || old.target != m_state.target
        || old.renamed != m_state.renamed || old.hasCursor != m_state.hasCursor
        || old.isKeyOutput != m_state.isKeyOutput) {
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
    // The name can be new after the user typed one.
    const bool isOtherWorkspace = old.selectedId != m_state.selectedId || old.isKeyOutput != m_state.isKeyOutput
        || (old.renamed >= 0 && m_state.renamed < 0);
    const bool leftControls = old.hasControlsFocus && !m_state.hasControlsFocus;
    if (m_state.isKeyOutput && (isOtherWorkspace || leftControls || old.selectedView != m_state.selectedView)) {
        Q_EMIT selectionChanged(isOtherWorkspace);
    }
}

void OverviewModel::openWindow(int index)
{
    if (index >= 0 && std::cmp_less(index, m_state.windowIds.size())) {
        m_compositor->openFromOverview(m_state.selectedId, m_output,
                                       m_state.windowIds[static_cast<std::size_t>(index)]);
    }
}

void OverviewModel::selectWorkspace(int index)
{
    if (index >= 0 && std::cmp_less(index, m_state.workspaceIds.size())) {
        m_compositor->selectOverviewWorkspace(m_state.workspaceIds[static_cast<std::size_t>(index)]);
    }
}

void OverviewModel::pickMode(const QString& mode)
{
    WorkspaceLayoutMode next = WorkspaceLayoutMode::Off;
    if (mode == QLatin1String("snapping")) {
        next = WorkspaceLayoutMode::Snap;
    } else if (mode == QLatin1String("tiling")) {
        next = WorkspaceLayoutMode::Autotile;
    } else if (mode == QLatin1String("scrolling")) {
        next = WorkspaceLayoutMode::Scroll;
    }
    // A script of the user is a tiling mode too, and a press on "Tiling" keeps it.
    const WorkspaceLayoutMode stored = m_compositor->workspaceLayoutMode(m_state.selectedId);
    if (stored == WorkspaceLayoutMode::Luau && next == WorkspaceLayoutMode::Autotile) {
        next = stored;
    }
    m_placement->chooseLayoutModeOn(m_state.selectedId, m_output, m_state.part, next);
    // The control shows its own choice after a press. It returns to the mode that runs when the choice does not.
    if (runningMode(*m_placement, m_state.selectedId, m_output, m_state.part) != mode) {
        Q_EMIT modeChanged();
    }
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
    m_placement->runPlacementAction(action, m_output);
}

void OverviewModel::measureChip(const QString& text, qreal width)
{
    Q_EMIT chipMeasured(text, static_cast<int>(std::ceil(width)));
}

void OverviewModel::measureControls(qreal modesWidth, qreal actionsWidth, qreal height)
{
    const auto whole = [](qreal length) {
        return static_cast<std::int32_t>(std::ceil(length));
    };
    if (modesWidth > 0.0 && height > 0.0) {
        m_compositor->setOverviewMeasures(
            {.modesWidth = whole(modesWidth), .actionsWidth = whole(actionsWidth), .controlsHeight = whole(height)});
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
    prepare();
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
    }
}

void OverviewView::prepare()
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
    for (const char* const file : {"OverviewLabels.qml", "OverviewControls.qml", "OverviewRename.qml"}) {
        const QQmlComponent component(m_engine.get(),
                                      QUrl(QLatin1String("qrc:/phosphor/overview/") + QLatin1String(file)));
        if (component.isError()) {
            qCWarning(lcPhosphorOverview) << "The overview has no" << file << component.errors();
        }
    }
}

void OverviewView::sync()
{
    const bool shown =
        m_compositor->workspaceStream().mode == WorkspaceStreamMode::Overview && !m_compositor->isSessionLocked();
    std::erase_if(m_screens, [this, shown](const std::unique_ptr<Screen>& screen) {
        const OutputHot* const oh = m_compositor->outputs().hot(screen->output);
        if (shown && oh && oh->enabled) {
            return false;
        }
        closeScreen(*screen);
        return true;
    });
    if (!shown) {
        m_compositor->setOverviewStrips({});
        return;
    }
    prepare();
    syncMotion();
    syncStrips();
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
                m_compositor->setOverviewChipWidths(m_chipWidths);
            }
        });
        m_screens.push_back(std::move(screen));
    }
    for (const auto& screen : m_screens) {
        syncScreen(*screen);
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
    return it == m_screens.cend() ? RectI{} : (*it)->controls.geometry;
}

void OverviewView::syncStrips()
{
    std::vector<OverviewStrip> strips;
    for (const OutputId output : m_compositor->outputs().ids()) {
        if (const OutputHot* const oh = m_compositor->outputs().hot(output); oh && oh->enabled) {
            m_placement->collectOverviewStrips(output, strips);
        }
    }
    m_compositor->setOverviewStrips(std::move(strips));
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
    if (sections.selected < sections.workspaces.size()) {
        state.selected = static_cast<int>(sections.selected);
        state.selectedId = sections.workspaces[sections.selected];
    }
    state.hovered = indexOf(stream.overviewHoveredWorkspace);
    const OverviewDragState& drag = m_compositor->overviewDrag();
    if (drag.dragging && drag.hoverWorkspace != state.selectedId) {
        state.target = indexOf(drag.hoverWorkspace);
    }
    if (stream.overviewRenamedOutput == output) {
        state.renamed = indexOf(stream.overviewRenamedWorkspace);
    }
    state.hasControlsFocus = stream.overviewControlsOutput == output;
    state.isControlsFromEnd = state.hasControlsFocus && stream.overviewControlsFromEnd;
    // Not while the overview closes, so that a screen reader hears nothing about it then.
    state.isKeyOutput = stream.overviewActive && m_compositor->overviewCursorOutput() == output;
    state.hasCursor = state.isKeyOutput && stream.overviewShowsCursor && !stream.overviewControlsOutput.isValid()
        && state.renamed < 0;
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
        describeBars(state, bounds, sections);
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
    state.mode = runningMode(*m_placement, state.selectedId, output, state.part);
    state.modes = m_placement->availableLayoutModes();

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
        entry.insert(QStringLiteral("urgent"), isUrgent(*m_compositor, window.view));
        entry.insert(QStringLiteral("onStrip"), window.onStrip);
        entry.insert(QStringLiteral("header"), parts);
        entry.insert(QStringLiteral("tabs"), tabList);
        state.windows.append(entry);
        state.windowIds.push_back(window.view);
    }
    for (const EmptyZone& zone : m_placement->emptyZones(state.selectedId, output)) {
        const RectI place = pictured(zone.frame);
        QVariantMap entry = entryOf(place);
        entry.insert(QStringLiteral("number"), zone.number);
        entry.insert(QStringLiteral("parts"), uncovered(place, place, false, 0));
        state.zones.append(entry);
    }

    std::vector<OverviewWindow> windows;
    for (std::size_t i = 0; i < sections.workspaces.size(); ++i) {
        const WorkspaceId workspace = sections.workspaces[i];
        const bool isLarge = i == sections.selected;
        if (isLarge) {
            windows = sections.windows;
        } else {
            m_compositor->overviewWindows(output, workspace, windows);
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
        const bool asks = std::ranges::any_of(m_compositor->views().ids(), [&](ViewId view) {
            return isUrgent(*m_compositor, view) && m_compositor->isViewOnWorkspace(view, workspace);
        });
        const WorkspaceCold* const cold = m_compositor->workspaces().cold(workspace);
        state.workspaces.append(QVariantMap{
            {QStringLiteral("name"), cold ? QString::fromStdString(cold->name) : QString()},
            {QStringLiteral("urgent"), asks},
            {QStringLiteral("windows"), pictures},
        });
    }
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
    // The controls tell their size when they come, and the layout needs it.
    openPart(screen, screen.controls, QStringLiteral("OverviewControls.qml"), true, false);
    const OverviewSections sections = m_compositor->overviewSections(screen.output);
    const OverviewModel::State state = stateFor(screen.output, sections);
    screen.model->setState(state);

    openPart(screen, screen.labels, QStringLiteral("OverviewLabels.qml"), false, false);
    screen.labels.place(*m_compositor, screen.output, bounds);

    if (screen.controls.item) {
        // The window has the size of the controls, so a press beside them closes the overview.
        const int width = std::max(1, static_cast<int>(std::ceil(screen.controls.item->implicitWidth())));
        const int height = std::max(1, static_cast<int>(std::ceil(screen.controls.item->implicitHeight())));
        const int ringRoom = screen.controls.item->property("ringRoom").toInt();
        const RectI& controls = sections.layout.controls;
        screen.controls.place(*m_compositor, screen.output,
                              RectI{controls.x - ringRoom, controls.y - ringRoom, width, height});
        screen.controls.setKeyboard(state.hasControlsFocus && state.renamed < 0);
    }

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
    // The items read the model until their windows go.
    screen.model.release()->deleteLater();
}

} // namespace Phosphor
