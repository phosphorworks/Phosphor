// SPDX-FileCopyrightText: 2008 Cédric Borgese <cedric.borgese@gmail.com>
// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Effects.h>

#include <algorithm>
#include <cmath>

namespace Phosphor {

namespace {

[[nodiscard]] constexpr float easeOutCubic(float t) noexcept
{
    const float inv = 1.0f - std::clamp(t, 0.0f, 1.0f);
    return 1.0f - inv * inv * inv;
}

[[nodiscard]] constexpr float lerpF(float a, float b, float t) noexcept
{
    return a + (b - a) * t;
}

void bernstein3(float t, std::array<float, 4>& out) noexcept
{
    const float u = 1.0f - t;
    const float u2 = u * u;
    const float t2 = t * t;
    out[0] = u2 * u;
    out[1] = 3.0f * u2 * t;
    out[2] = 3.0f * u * t2;
    out[3] = t2 * t;
}

void fillRestPositions(const RectI& geom, std::array<float, WobblyMesh::VertexCount>& rx,
                       std::array<float, WobblyMesh::VertexCount>& ry) noexcept
{
    const float x0 = static_cast<float>(geom.x);
    const float y0 = static_cast<float>(geom.y);
    const float w = static_cast<float>(std::max<std::int32_t>(1, geom.width));
    const float h = static_cast<float>(std::max<std::int32_t>(1, geom.height));
    for (std::size_t row = 0; row < WobblyMesh::GridH; ++row) {
        const float fy = static_cast<float>(row) / static_cast<float>(WobblyMesh::GridH - 1);
        for (std::size_t col = 0; col < WobblyMesh::GridW; ++col) {
            const float fx = static_cast<float>(col) / static_cast<float>(WobblyMesh::GridW - 1);
            const std::size_t idx = row * WobblyMesh::GridW + col;
            rx[idx] = x0 + fx * w;
            ry[idx] = y0 + fy * h;
        }
    }
}

} // namespace

bool Transform2DState::applyProgress(float evaluatedProgress, bool stillActive) noexcept
{
    if (!active) {
        return false;
    }
    if (!stillActive) {
        curScaleX = toScaleX;
        curScaleY = toScaleY;
        curOffsetX = toOffsetX;
        curOffsetY = toOffsetY;
        curOpacity = toOpacity;
        progress = 1.0f;
        active = false;
        return false;
    }
    const float t = std::isfinite(evaluatedProgress) ? evaluatedProgress : 0.0f;
    progress = t;
    curScaleX = lerpF(fromScaleX, toScaleX, t);
    curScaleY = lerpF(fromScaleY, toScaleY, t);
    curOffsetX = lerpF(fromOffsetX, toOffsetX, t);
    curOffsetY = lerpF(fromOffsetY, toOffsetY, t);
    curOpacity = std::clamp(lerpF(fromOpacity, toOpacity, t), 0.0f, 1.0f);
    return true;
}

bool Transform2DState::step(std::uint64_t nowNs) noexcept
{
    if (!active) {
        return false;
    }
    if (durationNs == 0 || (nowNs >= startTimeNs && (nowNs - startTimeNs) >= durationNs)) {
        return applyProgress(1.0f, false);
    }
    const float rawT = (nowNs > startTimeNs)
        ? static_cast<float>(static_cast<double>(nowNs - startTimeNs) / static_cast<double>(durationNs))
        : 0.0f;
    return applyProgress(easeOutCubic(rawT), true);
}

bool GhostHot::applyProgress(float evaluatedProgress, bool stillActive) noexcept
{
    if (!active) {
        return false;
    }
    if (!stillActive) {
        curScaleX = toScaleX;
        curScaleY = toScaleY;
        curOffsetX = toOffsetX;
        curOffsetY = toOffsetY;
        curOpacity = toOpacity;
        progress = 1.0f;
        active = false;
        return false;
    }
    const float t = std::isfinite(evaluatedProgress) ? evaluatedProgress : 0.0f;
    progress = t;
    curScaleX = lerpF(fromScaleX, toScaleX, t);
    curScaleY = lerpF(fromScaleY, toScaleY, t);
    curOffsetX = lerpF(fromOffsetX, toOffsetX, t);
    curOffsetY = lerpF(fromOffsetY, toOffsetY, t);
    curOpacity = std::clamp(lerpF(fromOpacity, toOpacity, t), 0.0f, 1.0f);
    return true;
}

bool GhostHot::step(std::uint64_t nowNs) noexcept
{
    if (!active) {
        return false;
    }
    if (durationNs == 0 || (nowNs >= startTimeNs && (nowNs - startTimeNs) >= durationNs)) {
        return applyProgress(1.0f, false);
    }
    const float rawT = (nowNs > startTimeNs)
        ? static_cast<float>(static_cast<double>(nowNs - startTimeNs) / static_cast<double>(durationNs))
        : 0.0f;
    return applyProgress(easeOutCubic(rawT), true);
}

RectI GhostHot::transformedBounds() const noexcept
{
    const RectI base = canvasRect.isEmpty() ? frameRect : canvasRect;
    if (base.isEmpty()) {
        return base;
    }
    const RectI pivot = frameRect.isEmpty() ? base : frameRect;
    const double cx = static_cast<double>(pivot.x) + static_cast<double>(pivot.width) * 0.5;
    const double cy = static_cast<double>(pivot.y) + static_cast<double>(pivot.height) * 0.5;
    const double nx0 = cx + (static_cast<double>(base.x) - cx) * curScaleX + curOffsetX;
    const double ny0 = cy + (static_cast<double>(base.y) - cy) * curScaleY + curOffsetY;
    const double nx1 = cx + (static_cast<double>(base.right64()) - cx) * curScaleX + curOffsetX;
    const double ny1 = cy + (static_cast<double>(base.bottom64()) - cy) * curScaleY + curOffsetY;
    return RectI::fromEdges(static_cast<std::int64_t>(std::lround(nx0)), static_cast<std::int64_t>(std::lround(ny0)),
                            static_cast<std::int64_t>(std::lround(nx1)), static_cast<std::int64_t>(std::lround(ny1)));
}

bool LayoutCrossfadeState::applyProgress(float evaluatedProgress, bool stillActive) noexcept
{
    if (!active) {
        return false;
    }
    if (!stillActive) {
        progress = 1.0f;
        active = false;
        return false;
    }
    progress = std::isfinite(evaluatedProgress) ? evaluatedProgress : 0.0f;
    return true;
}

bool LayoutCrossfadeState::step(std::uint64_t nowNs) noexcept
{
    if (!active) {
        return false;
    }
    if (durationNs == 0 || (nowNs >= startTimeNs && (nowNs - startTimeNs) >= durationNs)) {
        return applyProgress(1.0f, false);
    }
    const float rawT = (nowNs > startTimeNs)
        ? static_cast<float>(static_cast<double>(nowNs - startTimeNs) / static_cast<double>(durationNs))
        : 0.0f;
    return applyProgress(easeOutCubic(rawT), true);
}

RectI LayoutCrossfadeState::interpolatedRect() const noexcept
{
    const float t = std::clamp(progress, 0.0f, 1.0f);
    const auto x =
        static_cast<std::int32_t>(std::lround(lerpF(static_cast<float>(fromRect.x), static_cast<float>(toRect.x), t)));
    const auto y =
        static_cast<std::int32_t>(std::lround(lerpF(static_cast<float>(fromRect.y), static_cast<float>(toRect.y), t)));
    const auto w =
        std::max<std::int32_t>(1,
                               static_cast<std::int32_t>(std::lround(
                                   lerpF(static_cast<float>(fromRect.width), static_cast<float>(toRect.width), t))));
    const auto h =
        std::max<std::int32_t>(1,
                               static_cast<std::int32_t>(std::lround(
                                   lerpF(static_cast<float>(fromRect.height), static_cast<float>(toRect.height), t))));
    return RectI{x, y, w, h};
}

void WobblyMesh::init(ViewId viewId, const RectI& geom, float stiff, float damp) noexcept
{
    view = viewId;
    targetGeometry = geom;
    stiffness = std::clamp(stiff, 0.02f, 0.40f);
    drag = std::clamp(damp, 0.50f, 0.98f);
    fillRestPositions(geom, restX, restY);
    posX = restX;
    posY = restY;
    velX.fill(0.0f);
    velY.fill(0.0f);
    immobile.fill(false);
    grabIndex = 0;
    lastStepNs = 0;
    grabbed = false;
    active = false;
}

void WobblyMesh::beginGrab(const RectI& geom, double pointerX, double pointerY, std::uint64_t nowNs) noexcept
{
    if (!active || targetGeometry.isEmpty()) {
        init(view, geom, stiffness, drag);
    } else {
        targetGeometry = geom;
        fillRestPositions(geom, restX, restY);
    }

    // Anchor the control point closest to the pointer grab location.
    std::size_t bestIdx = 0;
    double bestDistSq = 1e30;
    for (std::size_t i = 0; i < VertexCount; ++i) {
        const double dx = static_cast<double>(posX[i]) - pointerX;
        const double dy = static_cast<double>(posY[i]) - pointerY;
        const double d2 = dx * dx + dy * dy;
        if (d2 < bestDistSq) {
            bestDistSq = d2;
            bestIdx = i;
        }
    }
    immobile.fill(false);
    grabIndex = bestIdx;
    immobile[grabIndex] = true;
    grabbed = true;
    active = true;
    lastStepNs = nowNs;
}

void WobblyMesh::updateTarget(const RectI& newGeom) noexcept
{
    const float dx = static_cast<float>(newGeom.x - targetGeometry.x);
    const float dy = static_cast<float>(newGeom.y - targetGeometry.y);
    targetGeometry = newGeom;
    fillRestPositions(newGeom, restX, restY);
    if (grabbed && grabIndex < VertexCount) {
        posX[grabIndex] += dx;
        posY[grabIndex] += dy;
        velX[grabIndex] = 0.0f;
        velY[grabIndex] = 0.0f;
    }
    active = true;
}

void WobblyMesh::endGrab() noexcept
{
    grabbed = false;
    immobile.fill(false);
}

bool WobblyMesh::step(std::uint64_t nowNs) noexcept
{
    if (!active) {
        return false;
    }
    if (lastStepNs == 0 || nowNs <= lastStepNs) {
        lastStepNs = nowNs;
        return active;
    }

    // Integrate in fixed 8 ms substeps (capped to 4 substeps per frame for stability).
    const double dtMs = std::min(32.0, static_cast<double>(nowNs - lastStepNs) / 1'000'000.0);
    lastStepNs = nowNs;
    const int substeps = std::clamp(static_cast<int>(std::ceil(dtMs / 8.0)), 1, 4);

    const float cellW =
        static_cast<float>(std::max<std::int32_t>(1, targetGeometry.width)) / static_cast<float>(GridW - 1);
    const float cellH =
        static_cast<float>(std::max<std::int32_t>(1, targetGeometry.height)) / static_cast<float>(GridH - 1);
    const float kNeighbor = stiffness;
    const float kRest = grabbed ? (stiffness * 0.25f) : (stiffness * 0.65f);
    const float damping = std::pow(drag, 1.0f / static_cast<float>(substeps));

    for (int s = 0; s < substeps; ++s) {
        std::array<float, VertexCount> forceX{};
        std::array<float, VertexCount> forceY{};

        // Structural springs between 4-connected lattice neighbors.
        for (std::size_t row = 0; row < GridH; ++row) {
            for (std::size_t col = 0; col < GridW; ++col) {
                const std::size_t i = row * GridW + col;
                if (col + 1 < GridW) {
                    const std::size_t j = i + 1;
                    const float ex = (posX[j] - posX[i]) - cellW;
                    const float ey = (posY[j] - posY[i]);
                    forceX[i] += kNeighbor * ex;
                    forceY[i] += kNeighbor * ey;
                    forceX[j] -= kNeighbor * ex;
                    forceY[j] -= kNeighbor * ey;
                }
                if (row + 1 < GridH) {
                    const std::size_t j = i + GridW;
                    const float ex = (posX[j] - posX[i]);
                    const float ey = (posY[j] - posY[i]) - cellH;
                    forceX[i] += kNeighbor * ex;
                    forceY[i] += kNeighbor * ey;
                    forceX[j] -= kNeighbor * ex;
                    forceY[j] -= kNeighbor * ey;
                }
                // Restoring spring toward target geometry.
                forceX[i] += kRest * (restX[i] - posX[i]);
                forceY[i] += kRest * (restY[i] - posY[i]);
            }
        }

        for (std::size_t i = 0; i < VertexCount; ++i) {
            if (immobile[i]) {
                velX[i] = 0.0f;
                velY[i] = 0.0f;
                continue;
            }
            velX[i] = (velX[i] + forceX[i]) * damping;
            velY[i] = (velY[i] + forceY[i]) * damping;
            posX[i] += velX[i];
            posY[i] += velY[i];
            if (!std::isfinite(posX[i]) || !std::isfinite(posY[i]) || !std::isfinite(velX[i])
                || !std::isfinite(velY[i])) {
                posX = restX;
                posY = restY;
                velX.fill(0.0f);
                velY.fill(0.0f);
                active = false;
                return false;
            }
        }
    }

    if (!grabbed && isAtRest()) {
        posX = restX;
        posY = restY;
        velX.fill(0.0f);
        velY.fill(0.0f);
        active = false;
        return false;
    }
    return true;
}

bool WobblyMesh::isAtRest() const noexcept
{
    constexpr float kPosEps = 0.35f;
    constexpr float kVelEps = 0.15f;
    for (std::size_t i = 0; i < VertexCount; ++i) {
        if (std::abs(posX[i] - restX[i]) > kPosEps || std::abs(posY[i] - restY[i]) > kPosEps
            || std::abs(velX[i]) > kVelEps || std::abs(velY[i]) > kVelEps) {
            return false;
        }
    }
    return true;
}

RectI WobblyMesh::boundingBox() const noexcept
{
    for (std::size_t i = 0; i < VertexCount; ++i) {
        if (!std::isfinite(posX[i]) || !std::isfinite(posY[i])) {
            return targetGeometry;
        }
    }
    float minX = posX[0];
    float maxX = posX[0];
    float minY = posY[0];
    float maxY = posY[0];
    for (std::size_t i = 1; i < VertexCount; ++i) {
        minX = std::min(minX, posX[i]);
        maxX = std::max(maxX, posX[i]);
        minY = std::min(minY, posY[i]);
        maxY = std::max(maxY, posY[i]);
    }
    const auto x0 = static_cast<std::int64_t>(std::floor(minX)) - 2;
    const auto y0 = static_cast<std::int64_t>(std::floor(minY)) - 2;
    const auto x1 = static_cast<std::int64_t>(std::ceil(maxX)) + 2;
    const auto y1 = static_cast<std::int64_t>(std::ceil(maxY)) + 2;
    return RectI::fromEdges(x0, y0, x1, y1);
}

void WobblyMesh::evaluateBicubic(float u, float v, float& outX, float& outY) const noexcept
{
    std::array<float, 4> bu{};
    std::array<float, 4> bv{};
    bernstein3(std::clamp(u, 0.0f, 1.0f), bu);
    bernstein3(std::clamp(v, 0.0f, 1.0f), bv);

    float x = 0.0f;
    float y = 0.0f;
    for (std::size_t row = 0; row < GridH; ++row) {
        for (std::size_t col = 0; col < GridW; ++col) {
            const float w = bv[row] * bu[col];
            const std::size_t idx = row * GridW + col;
            x += w * posX[idx];
            y += w * posY[idx];
        }
    }
    outX = x;
    outY = y;
}

bool WorkspaceStreamState::applyProgress(float evaluatedProgress, bool stillActive) noexcept
{
    if (mode != WorkspaceStreamMode::SwitchSlide) {
        return false;
    }
    if (!stillActive) {
        progress = 1.0f;
        mode = overviewActive ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
        return false;
    }
    progress = std::isfinite(evaluatedProgress) ? evaluatedProgress : 0.0f;
    return true;
}

bool WorkspaceStreamState::step(std::uint64_t nowNs) noexcept
{
    if (mode != WorkspaceStreamMode::SwitchSlide) {
        return false;
    }
    if (durationNs == 0 || (nowNs >= startTimeNs && (nowNs - startTimeNs) >= durationNs)) {
        return applyProgress(1.0f, false);
    }
    const float rawT = (nowNs > startTimeNs)
        ? static_cast<float>(static_cast<double>(nowNs - startTimeNs) / static_cast<double>(durationNs))
        : 0.0f;
    return applyProgress(easeOutCubic(rawT), true);
}

void WorkspaceStreamState::computeOverviewLayout(std::span<const WorkspaceId> workspaces, WorkspaceId activeWorkspace,
                                                 const RectI& outputBounds, std::vector<WorkspaceStreamTile>& outTiles)
{
    outTiles.clear();
    if (workspaces.empty() || outputBounds.isEmpty()) {
        return;
    }
    const std::size_t count = workspaces.size();
    const std::size_t cols =
        std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(std::sqrt(static_cast<double>(count)))));
    const std::size_t rows = (count + cols - 1) / cols;

    const std::int32_t pad = std::clamp<std::int32_t>(std::min(outputBounds.width, outputBounds.height) / 30, 12, 48);
    const std::int32_t availW =
        std::max<std::int32_t>(1, outputBounds.width - pad * static_cast<std::int32_t>(cols + 1));
    const std::int32_t availH =
        std::max<std::int32_t>(1, outputBounds.height - pad * static_cast<std::int32_t>(rows + 1));
    const double scaleX =
        static_cast<double>(availW) / (static_cast<double>(cols) * static_cast<double>(outputBounds.width));
    const double scaleY =
        static_cast<double>(availH) / (static_cast<double>(rows) * static_cast<double>(outputBounds.height));
    const float zoom = static_cast<float>(std::clamp(std::min(scaleX, scaleY), 0.10, 0.85));

    const std::int32_t tileW = std::max<std::int32_t>(
        1, static_cast<std::int32_t>(std::lround(static_cast<double>(outputBounds.width) * zoom)));
    const std::int32_t tileH = std::max<std::int32_t>(
        1, static_cast<std::int32_t>(std::lround(static_cast<double>(outputBounds.height) * zoom)));
    const std::int32_t gridW = static_cast<std::int32_t>(cols) * tileW + static_cast<std::int32_t>(cols - 1) * pad;
    const std::int32_t gridH = static_cast<std::int32_t>(rows) * tileH + static_cast<std::int32_t>(rows - 1) * pad;
    const std::int32_t startX = outputBounds.x + (outputBounds.width - gridW) / 2;
    const std::int32_t startY = outputBounds.y + (outputBounds.height - gridH) / 2;

    outTiles.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t r = i / cols;
        const std::size_t c = i % cols;
        WorkspaceStreamTile tile;
        tile.workspace = workspaces[i];
        tile.dstRect = RectI{startX + static_cast<std::int32_t>(c) * (tileW + pad),
                             startY + static_cast<std::int32_t>(r) * (tileH + pad), tileW, tileH};
        tile.zoomScale = zoom;
        tile.offscreenTargetId = static_cast<std::uint32_t>(i + 1);
        tile.active = (workspaces[i] == activeWorkspace);
        outTiles.push_back(tile);
    }
}

void WorkspaceStreamState::computeSwitchSlideLayout(const RectI& outputBounds,
                                                    std::vector<WorkspaceStreamTile>& outTiles) const
{
    outTiles.clear();
    if (mode != WorkspaceStreamMode::SwitchSlide || outputBounds.isEmpty()) {
        return;
    }
    const float t = std::clamp(progress, 0.0f, 1.0f);
    const auto shift = static_cast<std::int32_t>(std::lround(static_cast<double>(outputBounds.width) * t));
    const std::int32_t dir = (slideDirection >= 0) ? 1 : -1;

    if (fromWorkspace.isValid()) {
        WorkspaceStreamTile fromTile;
        fromTile.workspace = fromWorkspace;
        fromTile.dstRect = RectI{outputBounds.x - dir * shift, outputBounds.y, outputBounds.width, outputBounds.height};
        fromTile.zoomScale = 1.0f;
        fromTile.offscreenTargetId = 1;
        fromTile.active = false;
        outTiles.push_back(fromTile);
    }
    if (toWorkspace.isValid()) {
        WorkspaceStreamTile toTile;
        toTile.workspace = toWorkspace;
        toTile.dstRect = RectI{outputBounds.x + dir * (outputBounds.width - shift), outputBounds.y, outputBounds.width,
                               outputBounds.height};
        toTile.zoomScale = 1.0f;
        toTile.offscreenTargetId = 2;
        toTile.active = true;
        outTiles.push_back(toTile);
    }
}

} // namespace Phosphor
