// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>

#include <algorithm>
#include <cmath>
#include <limits>

// The workspace overview: the place of its parts, its scroll positions and what the pointer hits.

namespace Phosphor {

namespace {

constexpr std::int32_t kChipHeight = 22;
constexpr std::int32_t kChipGap = 6;
constexpr std::int32_t kChipMaxWidth = 180;
constexpr std::size_t kMaxTags = 12;
constexpr std::int32_t kPageMargin = 24;
/// The space after the last column of a strip, as between a window and the edge of the screen.
constexpr std::int32_t kStripEndGap = 8;
constexpr double kScrollTimeNs = 60'000'000.0; ///< The time constant of a scroll that a wheel or a key starts
constexpr double kWheelFactor = 4.0; ///< One notch of a wheel is 15 units, and it moves the content 60 pixels

double mix(double from, double to, double at) noexcept
{
    return from + (to - from) * at;
}

} // namespace

WorkspaceStreamTile overviewLargeTile(const RectI& screen, const OverviewLayout& layout, float progress) noexcept
{
    // At the start of the zoom, the large workspace is the screen itself.
    const double t = std::clamp(progress, 0.0f, 1.0f);
    const double fullZoom = static_cast<double>(layout.picture.width) / layout.area.width;
    const double originX = mix(screen.x, layout.picture.x - (layout.area.x - screen.x) * fullZoom, t);
    const double originY = mix(screen.y, layout.picture.y - (layout.area.y - screen.y) * fullZoom, t);
    const auto edge = [t](std::int64_t from, std::int64_t to) {
        return static_cast<std::int64_t>(std::llround(mix(static_cast<double>(from), static_cast<double>(to), t)));
    };
    WorkspaceStreamTile large;
    large.dstRect = RectI::fromEdges(edge(screen.x, layout.large.x), edge(screen.y, layout.large.y),
                                     edge(screen.right64(), layout.large.right64()),
                                     edge(screen.bottom64(), layout.large.bottom64()));
    large.insetX = static_cast<float>(originX - large.dstRect.x);
    large.insetY = static_cast<float>(originY - large.dstRect.y);
    large.zoomScale = static_cast<float>(mix(1.0, fullZoom, t));
    return large;
}

void Compositor::setOverviewChipWidths(std::unordered_map<std::string, std::int32_t> widths)
{
    if (m_overviewChipWidths != widths) {
        m_overviewChipWidths = std::move(widths);
        damageAllOutputs();
    }
}

void Compositor::setOverviewMeasures(const OverviewMeasures& measures)
{
    if (m_overviewMeasures != measures) {
        m_overviewMeasures = measures;
        if (m_workspaceStream.overviewActive) {
            revealOverviewSelection(/*animate=*/false);
        }
        damageAllOutputs();
    }
}

void Compositor::setOverviewStrips(std::vector<OverviewStrip> strips)
{
    for (OverviewStrip& strip : strips) {
        const OutputHot* const oh = m_outputs.hot(strip.output);
        const RectI area = oh ? oh->workArea() : RectI{};
        strip.originX = area.x;
        strip.originY = area.y;
    }
    if (m_overviewStrips == strips) {
        return;
    }
    // When the engine shows another part of the strip, all places move along the strip. The user still sees the same
    // windows, so the scroll position takes the difference. A move of the work area is no such move.
    for (const OverviewStrip& strip : strips) {
        const auto old = std::ranges::find_if(m_overviewStrips, [&strip](const OverviewStrip& entry) {
            return entry.output == strip.output && entry.workspace == strip.workspace;
        });
        const auto scroll = std::ranges::find(m_overviewScrolls, strip.output, &OverviewScroll::output);
        if (old == m_overviewStrips.end() || old->places.empty() || old->places.size() != strip.places.size()
            || scroll == m_overviewScrolls.end() || scroll->workspace != strip.workspace) {
            continue;
        }
        const std::int32_t areaX = strip.originX - old->originX;
        const std::int32_t areaY = strip.originY - old->originY;
        const std::int32_t dx = strip.places.front().x - old->places.front().x;
        const std::int32_t dy = strip.places.front().y - old->places.front().y;
        const bool isShift =
            std::ranges::equal(strip.places, old->places, [dx, dy](const auto& now, const auto& before) {
                return now.view == before.view && now.x - before.x == dx && now.y - before.y == dy;
            });
        if (isShift) {
            const double by = strip.vertical ? dy - areaY : dx - areaX;
            scroll->strip.at += by;
            scroll->strip.target += by;
        }
    }
    m_overviewStrips = std::move(strips);
    damageAllOutputs();
}

void Compositor::overviewWindows(OutputId outputId, WorkspaceId workspace, std::vector<OverviewWindow>& out) const
{
    out.clear();
    const auto strip = std::ranges::find_if(m_overviewStrips, [&](const OverviewStrip& entry) {
        return entry.output == outputId && entry.workspace == workspace;
    });
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh) {
        return;
    }
    for (const ViewId vid : m_stackingOrder) {
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->mapped || vh->minimized || !vh->viewRootNode.isValid() || !isViewOnWorkspace(vid, workspace)) {
            continue;
        }
        if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && vh->output.isValid()
            && vh->output != outputId) {
            continue;
        }
        if (vh->tabGroup.isValid()) {
            if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != vid) {
                continue;
            }
        }
        OverviewWindow window{.view = vid, .frame = viewFrameGeometry(vid)};
        if (window.frame.isEmpty()) {
            continue;
        }
        if (strip != m_overviewStrips.end() && !vh->floating) {
            const auto place = std::ranges::find(strip->places, vid, &OverviewStripPlace::view);
            if (place != strip->places.end()) {
                window.shiftX = place->x - window.frame.x;
                window.shiftY = place->y - window.frame.y;
                window.frame.x = place->x;
                window.frame.y = place->y;
                window.onStrip = true;
            }
        }
        // The outputs can share a workspace, and each one shows its own windows.
        if (!window.onStrip && !window.frame.intersects(oh->logicalGeometry)) {
            continue;
        }
        out.push_back(window);
    }
}

ViewId Compositor::overviewSelectedView(OutputId outputId, WorkspaceId workspace,
                                        std::span<const OverviewWindow> windows) const
{
    if (windows.empty()) {
        return {};
    }
    if (std::ranges::contains(windows, m_workspaceStream.overviewSelectedView, &OverviewWindow::view)) {
        return m_workspaceStream.overviewSelectedView;
    }
    ViewId last = lastFocusedView(workspace, outputId);
    if (const ViewHot* const vh = m_views.hot(last); vh && vh->tabGroup.isValid()) {
        if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup)) {
            last = tgh->activeView;
        }
    }
    return std::ranges::contains(windows, last, &OverviewWindow::view) ? last : windows.back().view;
}

RectI Compositor::overviewContent(const RectI& area, std::span<const OverviewWindow> windows) noexcept
{
    RectI content = area;
    for (const OverviewWindow& window : windows) {
        if (!window.onStrip) {
            continue;
        }
        // A strip is as wide as its columns along one axis only. A window that is too high does not make it higher.
        const RectI& frame = window.frame;
        if (frame.x < area.x || frame.right64() > area.right64()) {
            content =
                content.united(RectI{frame.x - kStripEndGap, area.y, frame.width + 2 * kStripEndGap, area.height});
        } else if (frame.y < area.y || frame.bottom64() > area.bottom64()) {
            content =
                content.united(RectI{area.x, frame.y - kStripEndGap, area.width, frame.height + 2 * kStripEndGap});
        }
    }
    return content;
}

OverviewSections Compositor::overviewSections(OutputId outputId) const
{
    OverviewSections out;
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
        return out;
    }
    // Everything stays inside the work area, clear of each panel that reserves space.
    const RectI work = oh->workArea();
    out.workspaces = workspacesForOutput(outputId);
    const auto at = [&](WorkspaceId workspace) {
        return static_cast<std::size_t>(std::ranges::find(out.workspaces, workspace) - out.workspaces.begin());
    };
    out.selected = at(m_workspaceStream.overviewSelectedWorkspace);
    if (out.selected == out.workspaces.size()) {
        out.selected = at(activeWorkspaceForOutput(outputId));
    }

    // The chips: the project, then the tags. A chip that does not fit goes, so each one can be read.
    const auto chipWidth = [this](const std::string& text) {
        const auto it = m_overviewChipWidths.find(text);
        const std::int32_t width =
            it != m_overviewChipWidths.end() ? it->second : static_cast<std::int32_t>(text.size()) * 7 + 32;
        return std::clamp<std::int32_t>(width, kChipHeight, kChipMaxWidth);
    };
    std::int32_t chipsWidth = 0;
    if (!m_activeProjectName.empty()) {
        out.projectChip = RectI{0, 0, chipWidth(m_activeProjectName), kChipHeight};
        chipsWidth = out.projectChip.width;
    }
    for (const std::string& tag : allKnownTags()) {
        const std::int32_t width = chipWidth(tag);
        const std::int32_t next = chipsWidth + (chipsWidth > 0 ? kChipGap : 0) + width;
        if (out.pills.size() == kMaxTags || next > work.width - 2 * kPageMargin) {
            break;
        }
        out.pills.push_back(OverviewTagPill{tag, RectI{0, 0, width, kChipHeight}});
        chipsWidth = next;
    }

    out.layout = computeOverviewLayout(oh->logicalGeometry, work, out.workspaces.size(),
                                       chipsWidth > 0 ? kChipHeight : 0, m_overviewMeasures);
    std::int32_t x = out.layout.chips.x + (out.layout.chips.width - chipsWidth) / 2;
    const auto place = [&](RectI& chip) {
        chip.x = x;
        chip.y = out.layout.chips.y;
        x += chip.width + kChipGap;
    };
    if (!out.projectChip.isEmpty()) {
        place(out.projectChip);
    }
    for (OverviewTagPill& pill : out.pills) {
        place(pill.rect);
    }

    const auto scroll = std::ranges::find(m_overviewScrolls, outputId, &OverviewScroll::output);
    const bool hasScroll = scroll != m_overviewScrolls.end();
    out.columnOffset = std::clamp(hasScroll ? static_cast<std::int32_t>(std::lround(scroll->column.at)) : 0, 0,
                                  out.layout.maxOffset());

    out.content = out.layout.area;
    if (out.selected < out.workspaces.size()) {
        overviewWindows(outputId, out.workspaces[out.selected], out.windows);
        out.selectedView = overviewSelectedView(outputId, out.workspaces[out.selected], out.windows);
        if (out.selectedView.isValid()
            && (out.selectedView == m_workspaceStream.overviewSelectedView || m_workspaceStream.overviewShowsCursor)) {
            // The window that the user selects with a key comes to the front.
            const auto it = std::ranges::find(out.windows, out.selectedView, &OverviewWindow::view);
            std::rotate(it, it + 1, out.windows.end());
        }
        out.content = overviewContent(out.layout.area, out.windows);
        if (hasScroll && scroll->workspace == out.workspaces[out.selected]) {
            // The strip goes back to its place on the screen while the overview closes.
            const double offset =
                scroll->strip.at * static_cast<double>(std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f));
            const RectI& area = out.layout.area;
            if (out.stripIsVertical()) {
                out.stripY = static_cast<std::int32_t>(std::lround(
                    std::clamp<double>(offset, out.content.y - area.y, out.content.bottom() - area.bottom())));
            } else {
                out.stripX = static_cast<std::int32_t>(std::lround(
                    std::clamp<double>(offset, out.content.x - area.x, out.content.right() - area.right())));
            }
        }
    }
    return out;
}

void Compositor::computeOverviewTiles(OutputId outputId, const OverviewSections& sections,
                                      std::vector<WorkspaceStreamTile>& outTiles) const
{
    outTiles.clear();
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || sections.selected >= sections.workspaces.size() || sections.layout.picture.isEmpty()) {
        return;
    }
    const WorkspaceId active = activeWorkspaceForOutput(outputId);
    outTiles.reserve(sections.workspaces.size() + 1);

    WorkspaceStreamTile large =
        overviewLargeTile(oh->logicalGeometry, sections.layout, m_workspaceStream.overviewProgress);
    large.workspace = sections.workspaces[sections.selected];
    large.active = large.workspace == active;
    outTiles.push_back(large);

    for (std::size_t i = 0; i < sections.workspaces.size(); ++i) {
        WorkspaceStreamTile card;
        card.workspace = sections.workspaces[i];
        card.dstRect = sections.card(i);
        card.zoomScale = 0.0f;
        card.active = card.workspace == active;
        outTiles.push_back(card);
    }
}

void Compositor::computeOverviewTiles(OutputId outputId, std::vector<WorkspaceStreamTile>& outTiles) const
{
    computeOverviewTiles(outputId, overviewSections(outputId), outTiles);
}

bool Compositor::computeOverviewTagPills(OutputId outputId, std::vector<OverviewTagPill>& outPills) const
{
    outPills = overviewSections(outputId).pills;
    return !outPills.empty();
}

OverviewHit Compositor::overviewHitAt(double globalX, double globalY, ViewId excludeView) const
{
    OverviewHit hit;
    if (!m_workspaceStream.overviewActive || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return hit;
    }
    const auto px = static_cast<std::int32_t>(std::floor(globalX));
    const auto py = static_cast<std::int32_t>(std::floor(globalY));
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || !oh->logicalGeometry.contains(px, py)) {
            continue;
        }
        hit.output = oid;
        const OverviewSections sections = overviewSections(oid);
        for (const OverviewTagPill& pill : sections.pills) {
            if (pill.rect.contains(px, py)) {
                hit.tag = pill.tag;
                return hit;
            }
        }
        std::vector<WorkspaceStreamTile> tiles;
        computeOverviewTiles(oid, sections, tiles);
        if (tiles.empty()) {
            return hit;
        }
        const WorkspaceStreamTile& large = tiles.front();
        if (large.dstRect.contains(px, py)) {
            hit.workspace = large.workspace;
            const double zoom = large.zoomScale;
            const auto wx = static_cast<std::int32_t>(std::floor(
                oh->logicalGeometry.x + (globalX - large.dstRect.x - static_cast<double>(large.insetX)) / zoom));
            const auto wy = static_cast<std::int32_t>(std::floor(
                oh->logicalGeometry.y + (globalY - large.dstRect.y - static_cast<double>(large.insetY)) / zoom));
            // The margin of the card is outside the output, where a neighbor output can have its windows.
            if (!oh->logicalGeometry.contains(wx, wy)) {
                return hit;
            }
            for (auto it = sections.windows.rbegin(); it != sections.windows.rend(); ++it) {
                if (it->view != excludeView && sections.shownFrame(*it).contains(wx, wy)) {
                    hit.view = it->view;
                    break;
                }
            }
            return hit;
        }
        if (sections.layout.column.contains(px, py)) {
            const auto card =
                std::ranges::find_if(tiles.begin() + 1, tiles.end(), [&](const WorkspaceStreamTile& tile) {
                    return tile.dstRect.contains(px, py);
                });
            if (card != tiles.end()) {
                hit.workspace = card->workspace;
                hit.isCard = true;
            }
        }
        return hit;
    }
    return hit;
}

// ── The selection and the scroll positions ───────────────────────────────────

WorkspaceId Compositor::overviewShownWorkspace(OutputId outputId) const
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
        return {};
    }
    const std::vector<WorkspaceId> workspaces = workspacesForOutput(outputId);
    const WorkspaceId selected = m_workspaceStream.overviewSelectedWorkspace;
    if (std::ranges::contains(workspaces, selected)) {
        return selected;
    }
    const WorkspaceId active = activeWorkspaceForOutput(outputId);
    return std::ranges::contains(workspaces, active) ? active : WorkspaceId{};
}

void Compositor::refreshOverviewHover()
{
    if (!m_overviewDrag.active && !m_pointerOverOverlay && !m_input.pointerFocus().isValid()) {
        updateOverviewHoverAt(m_input.pointerX(), m_input.pointerY());
    }
}

OverviewScroll& Compositor::overviewScrollOf(OutputId output)
{
    const auto it = std::ranges::find(m_overviewScrolls, output, &OverviewScroll::output);
    return it != m_overviewScrolls.end() ? *it : m_overviewScrolls.emplace_back(OverviewScroll{.output = output});
}

void Compositor::revealOverviewSelection(bool animate)
{
    for (const OutputId output : m_outputs.ids()) {
        revealOverviewSelection(output, animate);
    }
}

void Compositor::revealOverviewSelection(OutputId output, bool animate)
{
    const OverviewSections sections = overviewSections(output);
    if (sections.selected >= sections.workspaces.size()) {
        return;
    }
    OverviewScroll& scroll = overviewScrollOf(output);
    // The name field stays where it is.
    if (!m_workspaceStream.overviewRenamedWorkspace.isValid() || m_workspaceStream.overviewRenamedOutput != output) {
        scroll.column.target =
            sections.layout.offsetFor(sections.selected, static_cast<std::int32_t>(std::lround(scroll.column.target)));
        if (!animate || !m_effectsConfig.animationsEnabled || m_accessibility.reducedMotion) {
            scroll.column.at = scroll.column.target;
        }
    }
    // Each workspace shows the part of its strip that its screen shows.
    if (scroll.workspace != sections.workspaces[sections.selected]) {
        scroll.workspace = sections.workspaces[sections.selected];
        scroll.strip = {};
    }
    refreshOverviewHover();
    damageAllOutputs();
}

void Compositor::selectOverviewWorkspace(WorkspaceId workspace)
{
    if (!m_workspaceStream.overviewActive || !m_workspaces.alive(workspace)
        || m_workspaceStream.overviewSelectedWorkspace == workspace) {
        return;
    }
    m_workspaceStream.overviewSelectedWorkspace = workspace;
    m_workspaceStream.overviewSelectedView = {};
    revealOverviewSelection(/*animate=*/true);
}

void Compositor::clearOverviewCursor() noexcept
{
    m_workspaceStream.overviewSelectedView = {};
    m_workspaceStream.overviewShowsCursor = false;
    m_workspaceStream.overviewControlsOutput = {};
    m_workspaceStream.overviewControlsFromEnd = false;
}

void Compositor::setOverviewControlsFocus(OutputId outputId, bool fromEnd)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    const OutputId next =
        m_workspaceStream.overviewActive && !m_sessionLocked && oh && oh->enabled ? outputId : OutputId{};
    if (m_workspaceStream.overviewControlsOutput != next) {
        m_workspaceStream.overviewControlsOutput = next;
        m_workspaceStream.overviewControlsFromEnd = fromEnd;
        damageAllOutputs();
    }
}

void Compositor::openFromOverview(WorkspaceId workspace, OutputId outputId, ViewId view)
{
    // The workspace changes before the overview closes, so the zoom ends at it and no slide starts.
    if (m_workspaces.alive(workspace)) {
        (void)activateWorkspace(workspace, outputId);
    }
    if (m_views.alive(view) && isViewVisibleOnActiveWorkspace(view)) {
        raiseView(view);
        focusView(view);
    }
    setWorkspaceOverview(false);
}

void Compositor::dismissOverview()
{
    const WorkspaceId original = m_workspaceStream.overviewOriginalWorkspace;
    if (const WorkspaceHot* const hot = original.isValid() ? m_workspaces.hot(original) : nullptr) {
        const OutputId output = hot->output.isValid() ? hot->output : overviewFocusOutput();
        if (activeWorkspaceForOutput(output) != original) {
            (void)activateWorkspace(original);
        }
    }
    setWorkspaceOverview(false);
}

ViewId Compositor::overviewNeighbor(const OverviewSections& sections, std::int32_t dx, std::int32_t dy)
{
    const RectI& area = sections.layout.area;
    const auto from = std::ranges::find(sections.windows, sections.selectedView, &OverviewWindow::view);
    if (from == sections.windows.end() || area.isEmpty()) {
        return {};
    }
    // The middle of a window, in parts of the work area. Thus the distance has the same weight on both axes.
    const auto middle = [&area](const OverviewWindow& window) {
        return std::pair{(window.frame.x - area.x + window.frame.width / 2.0) / area.width,
                         (window.frame.y - area.y + window.frame.height / 2.0) / area.height};
    };
    const auto [fromX, fromY] = middle(*from);
    // Windows can be exactly above each other, such as two that are maximized. The order of their ids is then the order
    // of the keys, and the keys go through all of them before they go to the next place.
    const bool isForward = dx > 0 || dy > 0;
    const auto isBefore = [isForward](ViewId left, ViewId right) {
        return isForward ? left.raw < right.raw : left.raw > right.raw;
    };
    constexpr double kSamePlace = 0.01;
    ViewId same;
    ViewId best;
    double least = std::numeric_limits<double>::infinity();
    for (const OverviewWindow& window : sections.windows) {
        const auto [x, y] = middle(window);
        const double along = dx * (x - fromX) + dy * (y - fromY);
        const double across = std::abs(dx != 0 ? y - fromY : x - fromX);
        const double distance = along + 2.0 * across;
        if (window.view == from->view) {
            continue;
        }
        if (std::abs(along) <= kSamePlace && across <= kSamePlace) {
            if (isBefore(from->view, window.view) && (!same.isValid() || isBefore(window.view, same))) {
                same = window.view;
            }
            continue;
        }
        if (along <= kSamePlace || (dx != 0 && across >= 0.9)) {
            continue;
        }
        const bool isTie = best.isValid() && std::abs(distance - least) <= kSamePlace;
        if (isTie ? isBefore(window.view, best) : distance < least) {
            best = window.view;
            least = distance;
        }
    }
    return same.isValid() ? same : best;
}

void Compositor::moveOverviewSelection(WorkspaceDirection dir)
{
    const std::int32_t dx = dir == WorkspaceDirection::Right ? 1 : dir == WorkspaceDirection::Left ? -1 : 0;
    const std::int32_t dy = dir == WorkspaceDirection::Down ? 1 : dir == WorkspaceDirection::Up ? -1 : 0;
    const OutputId output = overviewFocusOutput();
    OverviewSections sections = overviewSections(output);
    // While a new layout waits for a window, the key goes by the places that the windows get.
    for (OverviewWindow& window : sections.windows) {
        const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(window.view);
        if (entry && !window.onStrip) {
            window.frame = contentToFrameGeometry(window.view, entry->targetGeometry);
        }
    }
    const ViewId next = overviewNeighbor(sections, dx, dy);
    if (!next.isValid()) {
        navigateOverviewSelection(dir);
        return;
    }
    // The selection comes to this output.
    selectOverviewWorkspace(sections.workspaces[sections.selected]);
    m_workspaceStream.overviewSelectedView = next;
    setOverviewControlsFocus({});
    revealOverviewWindow(output);
    damageAllOutputs();
}

void Compositor::revealOverviewWindow(OutputId output)
{
    const OverviewSections sections = overviewSections(output);
    const auto it = std::ranges::find(sections.windows, sections.selectedView, &OverviewWindow::view);
    if (it == sections.windows.end() || !it->onStrip || !sections.stripScrolls()) {
        return;
    }
    const RectI& area = sections.layout.area;
    const RectI& content = sections.content;
    const bool vertical = sections.stripIsVertical();
    const auto start = [vertical](const RectI& rect) {
        return static_cast<double>(vertical ? rect.y : rect.x);
    };
    const auto end = [vertical](const RectI& rect) {
        return static_cast<double>(vertical ? rect.bottom() : rect.right());
    };
    const double margin = static_cast<double>(kStripEndGap) * area.width / std::max(1, sections.layout.picture.width);
    OverviewScrollAxis& strip = overviewScrollOf(output).strip;
    const double last = end(it->frame) + margin - end(area);
    const double first = start(it->frame) - margin - start(area);
    strip.target = std::clamp(std::min(std::max(strip.target, last), first), start(content) - start(area),
                              end(content) - end(area));
    if (!m_effectsConfig.animationsEnabled || m_accessibility.reducedMotion) {
        strip.at = strip.target;
    }
}

void Compositor::navigateOverviewSelection(WorkspaceDirection dir)
{
    if (!m_workspaceStream.overviewActive || m_sessionLocked) {
        return;
    }
    const OverviewSections sections = overviewSections(overviewFocusOutput());
    const std::size_t count = sections.workspaces.size();
    if (sections.selected >= count) {
        return;
    }
    // The workspaces have one order, so Up and Down keep the workspace. Each key brings the selection to this output,
    // also when there is no next workspace.
    std::size_t next = sections.selected;
    if (dir == WorkspaceDirection::Right && next + 1 < count) {
        ++next;
    } else if (dir == WorkspaceDirection::Left && next > 0) {
        --next;
    }
    selectOverviewWorkspace(sections.workspaces[next]);
}

bool Compositor::scrollOverviewAt(double globalX, double globalY, double dx, double dy, bool isSmooth)
{
    if (!m_workspaceStream.overviewActive || m_sessionLocked || !std::isfinite(dx) || !std::isfinite(dy)) {
        return false;
    }
    const auto px = static_cast<std::int32_t>(std::floor(globalX));
    const auto py = static_cast<std::int32_t>(std::floor(globalY));
    // A mirror has the place of its source, and both show the same part.
    bool scrolls = false;
    for (const OutputId output : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(output);
        if (!oh || !oh->enabled || !oh->logicalGeometry.contains(px, py)) {
            continue;
        }
        const OverviewSections sections = overviewSections(output);
        if (sections.selected >= sections.workspaces.size()) {
            continue;
        }
        const OverviewLayout& layout = sections.layout;
        // A wheel has one axis, so each axis moves the part. A touchpad moves along the part with its larger motion.
        const double by = (std::abs(dx) > std::abs(dy) ? dx : dy) * (isSmooth ? 1.0 : kWheelFactor);
        OverviewScroll& scroll = overviewScrollOf(output);
        OverviewScrollAxis* axis = nullptr;
        double low = 0.0;
        double high = 0.0;
        double step = by;
        if (layout.large.contains(px, py) || layout.slot.contains(px, py)) {
            axis = &scroll.strip;
            const RectI& area = layout.area;
            const RectI& content = sections.content;
            low = sections.stripIsVertical() ? content.y - area.y : content.x - area.x;
            high = sections.stripIsVertical() ? content.bottom() - area.bottom() : content.right() - area.right();
            step = by * area.width / std::max(1, layout.picture.width);
        } else if (layout.column.contains(px, py) && m_workspaceStream.overviewRenamedOutput != output) {
            axis = &scroll.column;
            high = layout.maxOffset();
        }
        if (!axis || low == high) {
            continue;
        }
        // A window that closed can make the strip shorter than the position.
        axis->at = std::clamp(axis->at, low, high);
        axis->target = std::clamp(std::clamp(axis->target, low, high) + step, low, high);
        if (isSmooth || !m_effectsConfig.animationsEnabled || m_accessibility.reducedMotion) {
            axis->at = axis->target;
            refreshOverviewHover();
        }
        damageAllOutputs();
        scrolls = true;
    }
    return scrolls;
}

bool Compositor::isOverviewScrolling() const noexcept
{
    return m_workspaceStream.mode == WorkspaceStreamMode::Overview
        && std::ranges::any_of(m_overviewScrolls, [](const OverviewScroll& scroll) {
               return scroll.column.isMoving() || scroll.strip.isMoving();
           });
}

void Compositor::stepOverviewScrolls(std::uint64_t nowNs)
{
    if (m_workspaceStream.overviewActive) {
        // An output can come, and a program can activate another workspace on an output that does not have the selected
        // one.
        for (const OutputId output : m_outputs.ids()) {
            const WorkspaceId shown = overviewShownWorkspace(output);
            const auto it = std::ranges::find(m_overviewScrolls, output, &OverviewScroll::output);
            if (shown.isValid() && (it == m_overviewScrolls.end() || it->workspace != shown)) {
                revealOverviewSelection(output, /*animate=*/true);
            }
        }
    }
    const std::uint64_t last = std::exchange(m_overviewScrollStepNs, nowNs);
    if (!isOverviewScrolling()) {
        m_overviewScrollStepNs = 0;
        return;
    }
    // The first step has no time before it. One frame of 60 Hz is near enough.
    const double elapsed = last == 0 || nowNs <= last ? 16'666'667.0 : static_cast<double>(nowNs - last);
    const double part = 1.0 - std::exp(-elapsed / kScrollTimeNs);
    for (OverviewScroll& scroll : m_overviewScrolls) {
        for (OverviewScrollAxis* const axis : {&scroll.column, &scroll.strip}) {
            axis->at = mix(axis->at, axis->target, part);
            if (!axis->isMoving()) {
                axis->at = axis->target;
            }
        }
    }
    refreshOverviewHover();
    damageAllOutputs();
}

} // namespace Phosphor
