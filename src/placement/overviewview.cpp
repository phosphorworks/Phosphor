// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <placement/ThemeDecorations.h>

#include <QLoggingCategory>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QUrl>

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

QVariantMap rectMap(const RectI& rect, const RectI& output)
{
    return {{QStringLiteral("x"), rect.x - output.x},
            {QStringLiteral("y"), rect.y - output.y},
            {QStringLiteral("width"), rect.width},
            {QStringLiteral("height"), rect.height}};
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

void OverviewModel::setState(const State& state)
{
    const State old = std::exchange(m_state, state);
    if (old.progress != m_state.progress) {
        Q_EMIT progressChanged();
    }
    if (old.chips != m_state.chips) {
        Q_EMIT chipsChanged();
    }
    if (old.names != m_state.names) {
        Q_EMIT namesChanged();
    }
    if (old.track != m_state.track || old.trackStart != m_state.trackStart || old.trackEnd != m_state.trackEnd) {
        Q_EMIT trackChanged();
    }
    if (old.mode != m_state.mode) {
        Q_EMIT modeChanged();
    }
    if (old.modes != m_state.modes) {
        Q_EMIT modesChanged();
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
    const WorkspaceLayoutMode stored = m_compositor->workspaceLayoutMode(m_state.selected);
    if (stored == WorkspaceLayoutMode::Luau && next == WorkspaceLayoutMode::Autotile) {
        next = stored;
    }
    m_placement->chooseLayoutModeOn(m_state.selected, m_output, m_state.part, next);
    // The control shows its own choice after a press. It returns to the mode that runs when the choice does not.
    if (runningMode(*m_placement, m_state.selected, m_output, m_state.part) != mode) {
        Q_EMIT modeChanged();
    }
}

void OverviewModel::runAction(const QString& action)
{
    // The engine works on the workspace that the output shows.
    if (m_compositor->activeWorkspaceForOutput(m_output) != m_state.selected
        && !m_compositor->activateWorkspace(m_state.selected, m_output)) {
        return;
    }
    m_placement->runPlacementAction(action, m_output);
}

void OverviewModel::measureChip(const QString& text, qreal width)
{
    Q_EMIT chipMeasured(text, static_cast<int>(std::ceil(width)));
}

bool OverviewModel::finishRename(const QString& name)
{
    if (m_compositor->workspaces().alive(m_state.renamed)
        && !m_compositor->setWorkspaceName(m_state.renamed, name.trimmed().toStdString())) {
        return false;
    }
    m_compositor->setOverviewRenamedWorkspace({});
    return true;
}

void OverviewModel::cancelRename()
{
    m_compositor->setOverviewRenamedWorkspace({});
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
        return;
    }
    prepare();
    syncMotion();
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

OverviewModel::State OverviewView::stateFor(OutputId output, const OverviewSections& sections) const
{
    const RectI bounds = m_compositor->outputs().hot(output)->logicalGeometry;
    const WorkspaceStreamState& stream = m_compositor->workspaceStream();
    const std::vector<WorkspaceId> workspaces = m_compositor->workspacesForOutput(output);

    OverviewModel::State state;
    state.progress = std::clamp<qreal>(stream.overviewProgress, 0.0, 1.0);
    state.selected = m_compositor->activeWorkspaceForOutput(output);
    if (std::find(workspaces.begin(), workspaces.end(), stream.overviewSelectedWorkspace) != workspaces.end()) {
        state.selected = stream.overviewSelectedWorkspace;
    }
    // The user presses the controls with the pointer, so its place there does not name a part.
    const OverviewModel* const shown = model(output);
    const QStringList parts = m_placement->partsOf(output);
    const ViewId last = m_compositor->lastFocusedView(state.selected, output);
    if (const QString held = last.isValid() ? m_placement->engineScreenForView(last) : QString();
        parts.contains(held)) {
        state.part = held;
    } else if (shown && parts.contains(shown->part())
               && controlsGeometry(output).contains(
                   static_cast<std::int32_t>(std::floor(m_compositor->input().pointerX())),
                   static_cast<std::int32_t>(std::floor(m_compositor->input().pointerY())))) {
        state.part = shown->part();
    } else {
        state.part = m_placement->partInUse(state.selected, output);
    }
    state.mode = runningMode(*m_placement, state.selected, output, state.part);
    state.modes = m_placement->availableLayoutModes();

    const auto addChip = [&state, &bounds](const RectI& rect, const std::string& text, const char* icon, bool active) {
        QVariantMap chip = rectMap(rect, bounds);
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

    if (stream.overviewRenamedOutput == output
        && std::find(workspaces.begin(), workspaces.end(), stream.overviewRenamedWorkspace) != workspaces.end()) {
        state.renamed = stream.overviewRenamedWorkspace;
        state.renamedText = QString::fromStdString(m_compositor->workspaces().cold(state.renamed)->name);
    }
    std::vector<WorkspaceStreamTile> tiles;
    WorkspaceStreamState::computeOverviewLayout(workspaces, m_compositor->activeWorkspaceForOutput(output), bounds,
                                                sections.row, tiles, stream.overviewSelectedWorkspace);
    for (const WorkspaceStreamTile& tile : tiles) {
        const WorkspaceCold* const cold = m_compositor->workspaces().cold(tile.workspace);
        if (sections.names.isEmpty() || !cold || cold->name.empty() || tile.workspace == state.renamed) {
            continue;
        }
        QVariantMap name =
            rectMap(RectI{tile.dstRect.x, sections.names.y, tile.dstRect.width, sections.names.height}, bounds);
        name.insert(QStringLiteral("text"), QString::fromStdString(cold->name));
        name.insert(QStringLiteral("current"), tile.workspace == state.selected);
        state.names.append(name);
    }

    if (!sections.track.isEmpty()) {
        state.track = QRectF(sections.track.x - bounds.x, sections.track.y - bounds.y, sections.track.width,
                             sections.track.height);
        state.trackStart = sections.trackStart;
        state.trackEnd = sections.trackEnd;
    }
    return state;
}

void OverviewView::syncScreen(Screen& screen)
{
    const RectI bounds = m_compositor->outputs().hot(screen.output)->logicalGeometry;
    const OverviewSections sections = m_compositor->overviewSections(screen.output);
    const OverviewModel::State state = stateFor(screen.output, sections);
    screen.model->setState(state);

    openPart(screen, screen.labels, QStringLiteral("OverviewLabels.qml"), false, false);
    screen.labels.place(*m_compositor, screen.output, bounds);

    openPart(screen, screen.controls, QStringLiteral("OverviewControls.qml"), true, false);
    if (screen.controls.item) {
        // The window has the size of the controls, so a press beside them closes the overview.
        const int width = std::max(1, static_cast<int>(std::ceil(screen.controls.item->implicitWidth())));
        const int height = std::max(1, static_cast<int>(std::ceil(screen.controls.item->implicitHeight())));
        screen.controls.place(*m_compositor, screen.output,
                              RectI{sections.controls.x + (sections.controls.width - width) / 2,
                                    sections.controls.y + (sections.controls.height - height) / 2, width, height});
    }

    if (!state.renamed.isValid()) {
        screen.rename.close();
        return;
    }
    openPart(screen, screen.rename, QStringLiteral("OverviewRename.qml"), true, true,
             {{QStringLiteral("fieldHeight"), sections.names.height}});
    if (!screen.rename.item) {
        return;
    }
    const int renameHeight = static_cast<int>(std::ceil(screen.rename.item->implicitHeight()));
    const int ringRoom = screen.rename.item->property("ringRoom").toInt();
    std::vector<WorkspaceStreamTile> tiles;
    WorkspaceStreamState::computeOverviewLayout(
        m_compositor->workspacesForOutput(screen.output), m_compositor->activeWorkspaceForOutput(screen.output), bounds,
        sections.row, tiles, m_compositor->workspaceStream().overviewSelectedWorkspace);
    for (const WorkspaceStreamTile& tile : tiles) {
        if (tile.workspace == state.renamed) {
            screen.rename.place(*m_compositor, screen.output,
                                RectI{tile.dstRect.x - ringRoom, sections.names.y - ringRoom,
                                      tile.dstRect.width + 2 * ringRoom, renameHeight});
        }
    }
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
