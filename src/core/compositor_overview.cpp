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
/// The red dot of a card of a window: its size, and the space from it to the edge of the card.
constexpr std::int32_t kDotSize = 8;
constexpr std::int32_t kCardDotMargin = 10;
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

void Compositor::setOverviewZones(std::vector<OverviewZones> zones)
{
    if (m_overviewZones == zones) {
        return;
    }
    const std::vector<OverviewZones> old = std::exchange(m_overviewZones, std::move(zones));
    damageAllOutputs();
    if (!m_workspaceStream.overviewActive) {
        return;
    }
    refreshOverviewHover();
    // The first zones of a workspace come after the overview opened on it, and only then there are cards.
    for (const OutputId output : m_outputs.ids()) {
        const auto scroll = std::ranges::find(m_overviewScrolls, output, &OverviewScroll::output);
        if (scroll == m_overviewScrolls.end()) {
            continue;
        }
        const auto isShown = [&](const OverviewZones& entry) {
            return entry.output == output && entry.workspace == scroll->workspace;
        };
        if (std::ranges::any_of(m_overviewZones, isShown) && std::ranges::none_of(old, isShown)) {
            resetOverviewCards(overviewSections(output), *scroll);
            refreshOverviewHover();
        }
    }
}

void Compositor::updateOverviewDragHover()
{
    OverviewHit hit = overviewHitAt(m_overviewDrag.currentX, m_overviewDrag.currentY, m_overviewDrag.draggedView);
    m_overviewDrag.hoverOutput = hit.output;
    m_overviewDrag.hoverWorkspace = hit.workspace;
    m_overviewDrag.hoverIsCard = hit.isCard;
    m_overviewDrag.hoverView = hit.view;
    m_overviewDrag.hoverTag = std::move(hit.tag);
    // At a different workspace, the window goes to that workspace and not to a zone of it.
    m_overviewDrag.hoverZone = hit.workspace == m_overviewDrag.sourceWorkspace ? hit.zone : -1;
    if (m_overviewDrag.hoverZone >= 0 && isOverviewDialog(m_overviewDrag.draggedView)) {
        m_overviewDrag.hoverZone = -1;
        m_overviewDrag.hoverView = {};
    }
    damageAllOutputs();
}

bool Compositor::isOverviewDialog(ViewId view) const noexcept
{
    const ViewHot* const vh = m_views.hot(view);
    return vh && isEffectiveDialog(vh->toplevel);
}

bool Compositor::overviewDragMakesTab() const noexcept
{
    const OverviewDragState& drag = m_overviewDrag;
    return drag.dragging && drag.hoverTag.empty() && drag.hoverZone >= 0
        && canMergeViews(drag.draggedView, drag.hoverView) && (m_input.keymap().activeModifiers() & ModShift) != 0;
}

void Compositor::setOverviewTabs(OutputId outputId, std::vector<OverviewTab> tabs)
{
    std::erase_if(m_overviewTabs, [outputId](const OverviewTab& tab) {
        return tab.output == outputId;
    });
    std::ranges::move(tabs, std::back_inserter(m_overviewTabs));
}

void Compositor::overviewWindows(OutputId outputId, WorkspaceId workspace, std::vector<OverviewWindow>& out,
                                 std::vector<OverviewWindow>* outCards) const
{
    out.clear();
    if (outCards) {
        outCards->clear();
    }
    const auto snapping = std::ranges::find_if(m_overviewZones, [&](const OverviewZones& entry) {
        return entry.output == outputId && entry.workspace == workspace;
    });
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
        // A window on several workspaces can float on one of them and have a column here.
        if (strip != m_overviewStrips.end()) {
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
        if (!window.onStrip && (!window.frame.intersects(oh->logicalGeometry) || !isViewShownOn(vid, *oh))) {
            continue;
        }
        if (snapping != m_overviewZones.end() && std::ranges::contains(snapping->loose, vid)) {
            if (outCards) {
                outCards->push_back(window);
            }
            continue;
        }
        out.push_back(window);
    }
    // The cards keep their order when a window comes to the front.
    if (outCards) {
        std::ranges::sort(*outCards, {}, [](const OverviewWindow& window) {
            return window.view.raw;
        });
    }
}

ViewId Compositor::overviewSelectedView(OutputId outputId, WorkspaceId workspace,
                                        std::span<const OverviewWindow> windows,
                                        std::span<const OverviewWindow> cards) const
{
    const auto isShown = [&](ViewId view) {
        return std::ranges::contains(windows, view, &OverviewWindow::view)
            || std::ranges::contains(cards, view, &OverviewWindow::view);
    };
    if (isShown(m_workspaceStream.overviewSelectedView)) {
        return m_workspaceStream.overviewSelectedView;
    }
    ViewId last = lastFocusedView(workspace, outputId);
    if (const ViewHot* const vh = m_views.hot(last); vh && vh->tabGroup.isValid()) {
        if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup)) {
            last = tgh->activeView;
        }
    }
    if (isShown(last)) {
        return last;
    }
    return !windows.empty() ? windows.back().view : !cards.empty() ? cards.front().view : ViewId{};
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
        // A chip tells its width only while it shows, so one with no width yet counts as the smallest chip.
        const std::int32_t width = it != m_overviewChipWidths.end() ? it->second : kChipHeight;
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
        const WorkspaceId workspace = out.workspaces[out.selected];
        overviewWindows(outputId, workspace, out.windows, &out.cards);
        out.selectedView = overviewSelectedView(outputId, workspace, out.windows, out.cards);
        const auto snapping = std::ranges::find_if(m_overviewZones, [&](const OverviewZones& entry) {
            return entry.output == outputId && entry.workspace == workspace;
        });
        if (snapping != m_overviewZones.end()) {
            out.zones = snapping->zones;
        }
        out.cardRow = computeOverviewCardRow(out.layout.slot, out.cards.size());
        if (out.selectedView.isValid()
            && (out.selectedView == m_workspaceStream.overviewSelectedView || m_workspaceStream.overviewShowsCursor)) {
            // The window that the user selects with a key comes to the front.
            const auto it = std::ranges::find(out.windows, out.selectedView, &OverviewWindow::view);
            if (it != out.windows.end()) {
                std::rotate(it, it + 1, out.windows.end());
            }
        }
        out.content = overviewContent(out.layout.area, out.windows);
        if (hasScroll && scroll->workspace == workspace) {
            out.cardOffset =
                std::clamp(static_cast<std::int32_t>(std::lround(scroll->cards.at)), 0, out.cardRow.maxOffset());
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
        const OverviewCardRow& row = sections.cardRow;
        for (const int by : {-1, 1}) {
            if ((by < 0 ? row.before : row.after).contains(px, py)
                && (by < 0 ? sections.cardOffset > 0 : sections.cardOffset < row.maxOffset())) {
                hit.arrow = by;
            }
        }
        // The place of the cards belongs to the large workspace, also beside the cards and at an arrow that does not
        // show.
        if (!sections.cards.empty() && sections.layout.slot.contains(px, py)) {
            hit.workspace = sections.workspaces[sections.selected];
            if (!row.view.contains(px, py)) {
                return hit;
            }
            for (std::size_t i = 0; i < sections.cards.size(); ++i) {
                if (sections.cards[i].view != excludeView && row.cardRect(i, sections.cardOffset).contains(px, py)) {
                    hit.view = sections.cards[i].view;
                    hit.isWindowCard = true;
                }
            }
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
                const RectI frame = sections.shownFrame(*it);
                if (it->view != excludeView && frame.contains(wx, wy)) {
                    hit.view = it->view;
                    // A press on a tab is for its window.
                    const auto left = static_cast<std::int32_t>((wx - frame.x) * zoom);
                    const auto top = static_cast<std::int32_t>((wy - frame.y) * zoom);
                    const auto tab = std::ranges::find_if(m_overviewTabs, [&](const OverviewTab& entry) {
                        return entry.output == oid && entry.window == it->view && entry.place.contains(left, top);
                    });
                    if (tab != m_overviewTabs.end() && m_views.alive(tab->view)) {
                        hit.tab = tab->view;
                    }
                    break;
                }
            }
            // Zones can overlap, and the smallest one is then the one that the user means.
            std::int64_t least = std::numeric_limits<std::int64_t>::max();
            for (std::size_t i = 0; i < sections.zones.size(); ++i) {
                const RectI& frame = sections.zones[i].frame;
                const std::int64_t size = static_cast<std::int64_t>(frame.width) * frame.height;
                if (frame.contains(wx, wy) && size < least) {
                    least = size;
                    hit.zone = static_cast<int>(i);
                    hit.isZoneOccupied = sections.zones[i].occupied;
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
    if (m_overviewDrag.dragging && m_workspaceStream.overviewActive) {
        // Another part is below the window that the user holds.
        updateOverviewDragHover();
    }
    if (!m_overviewDrag.active && !m_pointerOverOverlay && !m_input.pointerFocus().isValid()) {
        double layerX = 0.0;
        double layerY = 0.0;
        // A layer surface can open below a pointer that does not move. It covers the windows.
        if (!m_sessionLocked
            && topOrOverlayLayerSurfaceAt(m_input.pointerX(), m_input.pointerY(), layerX, layerY).isValid()) {
            clearOverviewHover();
            return;
        }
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
        resetOverviewCards(sections, scroll);
    }
    refreshOverviewHover();
    damageAllOutputs();
}

void Compositor::resetOverviewCards(const OverviewSections& sections, OverviewScroll& scroll)
{
    scroll.cards = {};
    const auto card = std::ranges::find(sections.cards, sections.selectedView, &OverviewWindow::view);
    if (card != sections.cards.end()) {
        scroll.cards.target = sections.cardRow.offsetFor(static_cast<std::size_t>(card - sections.cards.begin()), 0);
        scroll.cards.at = scroll.cards.target;
    }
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
    m_workspaceStream.overviewKeyIsLast = false;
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
    if (const ViewHot* const vh = m_views.hot(view); vh && vh->tabGroup.isValid()) {
        (void)activateTabInGroup(vh->tabGroup, view);
    }
    if (m_views.alive(view) && isViewVisibleOnActiveWorkspace(view)) {
        raiseView(view);
        focusView(view);
    }
    setWorkspaceOverview(false);
}

void Compositor::openOverviewMenu(OutputId outputId, ViewId view, std::int32_t globalX, std::int32_t globalY)
{
    const OverviewSections sections = overviewSections(outputId);
    if (!m_workspaceStream.overviewActive || m_sessionLocked || m_overviewDrag.active
        || sections.selected >= sections.workspaces.size()
        || !(std::ranges::contains(sections.windows, view, &OverviewWindow::view)
             || std::ranges::contains(sections.cards, view, &OverviewWindow::view))) {
        return;
    }
    selectOverviewWorkspace(sections.workspaces[sections.selected]);
    setOverviewRenamedWorkspace({});
    setOverviewControlsFocus({});
    m_workspaceStream.overviewSelectedView = view;
    m_workspaceStream.overviewMenuView = view;
    m_workspaceStream.overviewMenuOutput = outputId;
    m_workspaceStream.overviewMenuX = globalX;
    m_workspaceStream.overviewMenuY = globalY;
    clearOverviewHover();
    damageAllOutputs();
}

void Compositor::closeOverviewMenu()
{
    if (std::exchange(m_workspaceStream.overviewMenuView, {}).isValid()) {
        m_workspaceStream.overviewMenuOutput = {};
        // The menu can close before its window exists, and then no window gives the pointer back.
        refreshOverviewHover();
        damageAllOutputs();
    }
}

void Compositor::placeInOverviewZone(OutputId outputId, ViewId view, int zone)
{
    const OverviewSections sections = overviewSections(outputId);
    if (!m_views.alive(view) || zone < 0 || std::cmp_greater_equal(zone, sections.zones.size())
        || !m_placementObserver.onOverviewZone) {
        return;
    }
    m_placementObserver.onOverviewZone(m_placementObserver.userData, view, outputId,
                                       sections.workspaces[sections.selected],
                                       sections.zones[static_cast<std::size_t>(zone)]);
    if (m_views.alive(view)) {
        m_workspaceStream.overviewSelectedView = view;
    }
    damageAllOutputs();
}

void Compositor::keepOverviewOriginals()
{
    m_overviewOriginals.clear();
    for (const OutputId output : m_outputs.ids()) {
        m_overviewOriginals.emplace_back(output, activeWorkspaceForOutput(output));
    }
}

bool Compositor::canFillOverviewZone(const OverviewSections& sections) const noexcept
{
    return m_views.alive(sections.selectedView) && !isOverviewDialog(sections.selectedView);
}

void Compositor::dismissOverview()
{
    if (!m_workspaceStream.overviewActive) {
        // It closes already, and the user can be on another workspace now.
        return;
    }
    const WorkspaceId original = m_workspaceStream.overviewOriginalWorkspace;
    if (const WorkspaceHot* const hot = original.isValid() ? m_workspaces.hot(original) : nullptr) {
        const OutputId output = hot->output.isValid() ? hot->output : overviewFocusOutput();
        if (activeWorkspaceForOutput(output) != original) {
            (void)activateWorkspace(original);
        }
    }
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        // An action or a drop can have changed the workspace of another output.
        for (const auto& [output, workspace] : std::vector(m_overviewOriginals)) {
            const WorkspaceHot* const hot = m_workspaces.hot(workspace);
            if (hot && hot->output == output && activeWorkspaceForOutput(output) != workspace) {
                (void)activateWorkspace(workspace, output);
            }
        }
    }
    setWorkspaceOverview(false);
}

ViewId Compositor::overviewNeighbor(const OverviewSections& sections, std::int32_t dx, std::int32_t dy)
{
    const RectI& area = sections.layout.area;
    if (area.isEmpty()) {
        return {};
    }
    // The cards are one row below the windows, and they share its width. The row is so far below them that Left and
    // Right do not go from a window to a card. The scroll position of the row does not count.
    std::vector<OverviewWindow> windows = sections.windows;
    const auto count = static_cast<double>(sections.cards.size());
    for (std::size_t i = 0; i < sections.cards.size(); ++i) {
        const double x = (static_cast<double>(i) + 0.5) / count;
        windows.push_back({.view = sections.cards[i].view,
                           .frame = RectI{area.x + static_cast<std::int32_t>(std::lround(x * area.width)),
                                          area.y + static_cast<std::int32_t>(std::lround(2.0 * area.height)), 0, 0}});
    }
    const auto from = std::ranges::find(windows, sections.selectedView, &OverviewWindow::view);
    if (from == windows.end()) {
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
    for (const OverviewWindow& window : windows) {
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
    if (const auto card = std::ranges::find(sections.cards, sections.selectedView, &OverviewWindow::view);
        card != sections.cards.end()) {
        OverviewScrollAxis& cards = overviewScrollOf(output).cards;
        moveOverviewCards(cards,
                          sections.cardRow.offsetFor(static_cast<std::size_t>(card - sections.cards.begin()),
                                                     static_cast<std::int32_t>(std::lround(cards.target))));
        return;
    }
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

void Compositor::moveOverviewCards(OverviewScrollAxis& cards, std::int32_t target)
{
    cards.target = target;
    if (!m_effectsConfig.animationsEnabled || m_accessibility.reducedMotion) {
        cards.at = cards.target;
    }
    refreshOverviewHover();
    damageAllOutputs();
}

std::vector<std::size_t> Compositor::askingOverviewCards(const OverviewSections& sections, int by) const
{
    std::vector<std::size_t> found;
    const OverviewCardRow& row = sections.cardRow;
    for (std::size_t i = 0; i < sections.cards.size(); ++i) {
        const ViewHot* const vh = m_views.hot(sections.cards[i].view);
        if (!vh || !(vh->urgent || overviewTabAsks(*vh))) {
            continue;
        }
        const RectI card = row.cardRect(i, sections.cardOffset);
        const std::int32_t dotEnd = card.right() - kCardDotMargin;
        if (by < 0 ? dotEnd - kDotSize < row.view.x : dotEnd > row.view.right()) {
            found.push_back(i);
        }
    }
    return found;
}

bool Compositor::overviewTabAsks(const ViewHot& view) const
{
    const TabGroupCold* const group = view.tabGroup.isValid() ? m_tabGroups.cold(view.tabGroup) : nullptr;
    return group && std::ranges::any_of(group->views, [this](ViewId tab) {
               const ViewHot* const vh = m_views.hot(tab);
               return vh && vh->urgent;
           });
}

void Compositor::stepOverviewCards(OutputId outputId, int by)
{
    OverviewSections sections = overviewSections(outputId);
    if (!m_workspaceStream.overviewActive || sections.cardRow.maxOffset() == 0) {
        return;
    }
    // The row can still move after the last press, and the next step starts where it stops.
    OverviewScrollAxis& cards = overviewScrollOf(outputId).cards;
    sections.cardOffset =
        std::clamp(static_cast<std::int32_t>(std::lround(cards.target)), 0, sections.cardRow.maxOffset());
    const std::vector<std::size_t> asking = askingOverviewCards(sections, by);
    moveOverviewCards(cards,
                      asking.empty()
                          ? sections.cardRow.pageFrom(sections.cardOffset, by)
                          : sections.cardRow.offsetFor(by < 0 ? asking.back() : asking.front(), sections.cardOffset));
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
    m_workspaceStream.overviewKeyIsLast = false;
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
        if (layout.slot.contains(px, py) && !sections.cards.empty()) {
            axis = &scroll.cards;
            high = sections.cardRow.maxOffset();
        } else if (layout.large.contains(px, py) || layout.slot.contains(px, py)) {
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
               return scroll.column.isMoving() || scroll.strip.isMoving() || scroll.cards.isMoving();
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
        for (OverviewScrollAxis* const axis : {&scroll.column, &scroll.strip, &scroll.cards}) {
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
