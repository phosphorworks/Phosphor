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

void bernstein3Deriv(float t, std::array<float, 4>& out) noexcept
{
    const float u = 1.0f - t;
    out[0] = -3.0f * u * u;
    out[1] = 3.0f * u * (1.0f - 3.0f * t);
    out[2] = 3.0f * t * (2.0f - 3.0f * t);
    out[3] = 3.0f * t * t;
}

struct Rotation3x3
{
    // Columns of orthonormal rotation matrix R = Rz * Ry * Rx.
    std::array<double, 3> c0{1.0, 0.0, 0.0};
    std::array<double, 3> c1{0.0, 1.0, 0.0};
    std::array<double, 3> c2{0.0, 0.0, 1.0};
};

[[nodiscard]] Rotation3x3 buildEulerRotation(float rxDeg, float ryDeg, float rzDeg) noexcept
{
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
    const double rx = static_cast<double>(rxDeg) * kDegToRad;
    const double ry = static_cast<double>(ryDeg) * kDegToRad;
    const double rz = static_cast<double>(rzDeg) * kDegToRad;

    const double cx = std::cos(rx);
    const double sx = std::sin(rx);
    const double cy = std::cos(ry);
    const double sy = std::sin(ry);
    const double cz = std::cos(rz);
    const double sz = std::sin(rz);

    // R = Rz * Ry * Rx
    Rotation3x3 r;
    r.c0 = {
        cz * cy,
        sz * cy,
        -sy,
    };
    r.c1 = {
        cz * sy * sx - sz * cx,
        sz * sy * sx + cz * cx,
        cy * sx,
    };
    r.c2 = {
        cz * sy * cx + sz * sx,
        sz * sy * cx - cz * sx,
        cy * cx,
    };
    return r;
}

[[nodiscard]] constexpr double dot3(const std::array<double, 3>& a, const std::array<double, 3>& b) noexcept
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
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
    ++frameCounter;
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
    ++frameCounter;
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
    ++frameCounter;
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

bool WobblyMesh::inverseEvaluate(double globalX, double globalY, double& outLocalGlobalX,
                                 double& outLocalGlobalY) const noexcept
{
    if (!active || targetGeometry.isEmpty() || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return false;
    }
    for (std::size_t i = 0; i < VertexCount; ++i) {
        if (!std::isfinite(posX[i]) || !std::isfinite(posY[i])) {
            return false;
        }
    }
    const RectI bbox = boundingBox();
    if (bbox.isEmpty() || globalX < static_cast<double>(bbox.x) || globalY < static_cast<double>(bbox.y)
        || globalX > static_cast<double>(bbox.right64()) || globalY > static_cast<double>(bbox.bottom64())) {
        return false;
    }

    double u = std::clamp(
        (globalX - static_cast<double>(bbox.x)) / static_cast<double>(std::max<std::int32_t>(1, bbox.width)), 0.0, 1.0);
    double v = std::clamp((globalY - static_cast<double>(bbox.y))
                              / static_cast<double>(std::max<std::int32_t>(1, bbox.height)),
                          0.0, 1.0);

    for (int iter = 0; iter < 12; ++iter) {
        const float uf = static_cast<float>(u);
        const float vf = static_cast<float>(v);
        std::array<float, 4> bu{};
        std::array<float, 4> bv{};
        std::array<float, 4> dbu{};
        std::array<float, 4> dbv{};
        bernstein3(uf, bu);
        bernstein3(vf, bv);
        bernstein3Deriv(uf, dbu);
        bernstein3Deriv(vf, dbv);

        double x = 0.0;
        double y = 0.0;
        double dxdu = 0.0;
        double dydu = 0.0;
        double dxdv = 0.0;
        double dydv = 0.0;
        for (std::size_t row = 0; row < GridH; ++row) {
            for (std::size_t col = 0; col < GridW; ++col) {
                const std::size_t idx = row * GridW + col;
                const double px = static_cast<double>(posX[idx]);
                const double py = static_cast<double>(posY[idx]);
                const double w = static_cast<double>(bv[row]) * static_cast<double>(bu[col]);
                const double wu = static_cast<double>(bv[row]) * static_cast<double>(dbu[col]);
                const double wv = static_cast<double>(dbv[row]) * static_cast<double>(bu[col]);
                x += w * px;
                y += w * py;
                dxdu += wu * px;
                dydu += wu * py;
                dxdv += wv * px;
                dydv += wv * py;
            }
        }

        const double ex = x - globalX;
        const double ey = y - globalY;
        const double errSq = ex * ex + ey * ey;
        if (!std::isfinite(errSq)) {
            return false;
        }
        if (errSq < 1e-4) {
            break;
        }
        const double det = dxdu * dydv - dxdv * dydu;
        if (!std::isfinite(det) || std::abs(det) < 1e-8) {
            break;
        }
        const double du = (dydv * ex - dxdv * ey) / det;
        const double dv = (-dydu * ex + dxdu * ey) / det;
        if (!std::isfinite(du) || !std::isfinite(dv)) {
            return false;
        }
        u = std::clamp(u - du, -0.05, 1.05);
        v = std::clamp(v - dv, -0.05, 1.05);
    }

    if (!std::isfinite(u) || !std::isfinite(v) || u < -1e-3 || u > 1.0 + 1e-3 || v < -1e-3 || v > 1.0 + 1e-3) {
        return false;
    }

    const double uc = std::clamp(u, 0.0, 1.0);
    const double vc = std::clamp(v, 0.0, 1.0);
    float finalX = 0.0f;
    float finalY = 0.0f;
    evaluateBicubic(static_cast<float>(uc), static_cast<float>(vc), finalX, finalY);
    const double finalEx = static_cast<double>(finalX) - globalX;
    const double finalEy = static_cast<double>(finalY) - globalY;
    const double finalErrSq = finalEx * finalEx + finalEy * finalEy;
    if (!std::isfinite(finalErrSq) || !(finalErrSq <= 0.25)) {
        return false;
    }

    outLocalGlobalX = static_cast<double>(targetGeometry.x) + uc * static_cast<double>(targetGeometry.width);
    outLocalGlobalY = static_cast<double>(targetGeometry.y) + vc * static_cast<double>(targetGeometry.height);
    return true;
}

bool Transform3DState::isIdentity() const noexcept
{
    return std::abs(translateX) <= 1e-4f && std::abs(translateY) <= 1e-4f && std::abs(translateZ) <= 1e-4f
        && std::abs(scaleX - 1.0f) <= 1e-4f && std::abs(scaleY - 1.0f) <= 1e-4f && std::abs(rotateXDeg) <= 1e-4f
        && std::abs(rotateYDeg) <= 1e-4f && std::abs(rotateZDeg) <= 1e-4f && opacity >= 0.999f;
}

std::array<float, 16> Transform3DState::computeModelMatrix(const RectI& viewRect) const noexcept
{
    const Rotation3x3 rot = buildEulerRotation(rotateXDeg, rotateYDeg, rotateZDeg);
    const double cx = static_cast<double>(viewRect.x) + static_cast<double>(viewRect.width) * 0.5;
    const double cy = static_cast<double>(viewRect.y) + static_cast<double>(viewRect.height) * 0.5;
    const double sx = static_cast<double>(scaleX);
    const double sy = static_cast<double>(scaleY);

    // M = T(cx + tx, cy + ty, tz) * R * S(sx, sy, 1) * T(-cx, -cy, 0)
    const std::array<double, 3> col0{rot.c0[0] * sx, rot.c0[1] * sx, rot.c0[2] * sx};
    const std::array<double, 3> col1{rot.c1[0] * sy, rot.c1[1] * sy, rot.c1[2] * sy};
    const std::array<double, 3> col2{rot.c2[0], rot.c2[1], rot.c2[2]};
    const std::array<double, 3> col3{
        cx + static_cast<double>(translateX) - col0[0] * cx - col1[0] * cy,
        cy + static_cast<double>(translateY) - col0[1] * cx - col1[1] * cy,
        static_cast<double>(translateZ) - col0[2] * cx - col1[2] * cy,
    };

    return {
        static_cast<float>(col0[0]), static_cast<float>(col0[1]), static_cast<float>(col0[2]), 0.0f,
        static_cast<float>(col1[0]), static_cast<float>(col1[1]), static_cast<float>(col1[2]), 0.0f,
        static_cast<float>(col2[0]), static_cast<float>(col2[1]), static_cast<float>(col2[2]), 0.0f,
        static_cast<float>(col3[0]), static_cast<float>(col3[1]), static_cast<float>(col3[2]), 1.0f,
    };
}

bool Transform3DState::projectPoint(const RectI& viewRect, double localGlobalX, double localGlobalY, double& outGlobalX,
                                    double& outGlobalY) const noexcept
{
    if (viewRect.isEmpty() || !std::isfinite(localGlobalX) || !std::isfinite(localGlobalY)) {
        return false;
    }
    const double cx = static_cast<double>(viewRect.x) + static_cast<double>(viewRect.width) * 0.5;
    const double cy = static_cast<double>(viewRect.y) + static_cast<double>(viewRect.height) * 0.5;
    const double lx = (localGlobalX - cx) * static_cast<double>(scaleX);
    const double ly = (localGlobalY - cy) * static_cast<double>(scaleY);
    const Rotation3x3 rot = buildEulerRotation(rotateXDeg, rotateYDeg, rotateZDeg);

    const double wx = cx + static_cast<double>(translateX) + rot.c0[0] * lx + rot.c1[0] * ly;
    const double wy = cy + static_cast<double>(translateY) + rot.c0[1] * lx + rot.c1[1] * ly;
    const double wz = static_cast<double>(translateZ) + rot.c0[2] * lx + rot.c1[2] * ly;

    const double d = static_cast<double>(cameraDistancePx);
    if (std::isfinite(d) && d > 1e-3) {
        const double denom = d - wz;
        if (denom <= 1e-3) {
            return false;
        }
        const double persp = d / denom;
        outGlobalX = cx + (wx - cx) * persp;
        outGlobalY = cy + (wy - cy) * persp;
        return std::isfinite(outGlobalX) && std::isfinite(outGlobalY);
    }
    outGlobalX = wx;
    outGlobalY = wy;
    return std::isfinite(outGlobalX) && std::isfinite(outGlobalY);
}

bool Transform3DState::unprojectPoint(const RectI& viewRect, double globalX, double globalY, double& outLocalGlobalX,
                                      double& outLocalGlobalY) const noexcept
{
    if (viewRect.isEmpty() || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return false;
    }
    if (std::abs(scaleX) <= 1e-5f || std::abs(scaleY) <= 1e-5f) {
        return false;
    }

    const double cx = static_cast<double>(viewRect.x) + static_cast<double>(viewRect.width) * 0.5;
    const double cy = static_cast<double>(viewRect.y) + static_cast<double>(viewRect.height) * 0.5;
    const Rotation3x3 rot = buildEulerRotation(rotateXDeg, rotateYDeg, rotateZDeg);
    const std::array<double, 3> p0{cx + static_cast<double>(translateX), cy + static_cast<double>(translateY),
                                   static_cast<double>(translateZ)};
    const std::array<double, 3>& normal = rot.c2;

    std::array<double, 3> rayOrigin{};
    std::array<double, 3> rayDir{};
    const double d = static_cast<double>(cameraDistancePx);
    const bool perspective = std::isfinite(d) && d > 1e-3;
    if (perspective) {
        rayOrigin = {cx, cy, d};
        rayDir = {globalX - cx, globalY - cy, -d};
    } else {
        rayOrigin = {globalX, globalY, 1.0};
        rayDir = {0.0, 0.0, -1.0};
    }

    const double denom = dot3(rayDir, normal);
    if (backfaceCull) {
        // Front-facing plane normal points toward +Z (against the -Z viewing ray).
        if (denom >= -1e-6) {
            return false;
        }
    } else if (std::abs(denom) < 1e-6) {
        return false;
    }

    const std::array<double, 3> diff{p0[0] - rayOrigin[0], p0[1] - rayOrigin[1], p0[2] - rayOrigin[2]};
    const double t = dot3(diff, normal) / denom;
    if (perspective && t <= 1e-4) {
        return false;
    }

    const std::array<double, 3> hit{
        rayOrigin[0] + t * rayDir[0] - p0[0],
        rayOrigin[1] + t * rayDir[1] - p0[1],
        rayOrigin[2] + t * rayDir[2] - p0[2],
    };

    const double ux = dot3(hit, rot.c0) / static_cast<double>(scaleX);
    const double uy = dot3(hit, rot.c1) / static_cast<double>(scaleY);
    if (!std::isfinite(ux) || !std::isfinite(uy)) {
        return false;
    }
    outLocalGlobalX = cx + ux;
    outLocalGlobalY = cy + uy;
    return true;
}

RectI Transform3DState::projectedBounds(const RectI& pivotRect, const RectI& targetRect) const noexcept
{
    if (pivotRect.isEmpty() || targetRect.isEmpty()) {
        return {};
    }
    const std::array<std::array<double, 2>, 4> corners{{
        {static_cast<double>(targetRect.x), static_cast<double>(targetRect.y)},
        {static_cast<double>(targetRect.right64()), static_cast<double>(targetRect.y)},
        {static_cast<double>(targetRect.right64()), static_cast<double>(targetRect.bottom64())},
        {static_cast<double>(targetRect.x), static_cast<double>(targetRect.bottom64())},
    }};
    double minX = 0.0;
    double maxX = 0.0;
    double minY = 0.0;
    double maxY = 0.0;
    bool any = false;
    for (const auto& c : corners) {
        double px = 0.0;
        double py = 0.0;
        if (!projectPoint(pivotRect, c[0], c[1], px, py)) {
            return targetRect;
        }
        if (!any) {
            minX = maxX = px;
            minY = maxY = py;
            any = true;
        } else {
            minX = std::min(minX, px);
            maxX = std::max(maxX, px);
            minY = std::min(minY, py);
            maxY = std::max(maxY, py);
        }
    }
    if (!any) {
        return targetRect;
    }
    constexpr double kMaxSafeCoord = 1.0e9;
    minX = std::clamp(minX, -kMaxSafeCoord, kMaxSafeCoord);
    maxX = std::clamp(maxX, -kMaxSafeCoord, kMaxSafeCoord);
    minY = std::clamp(minY, -kMaxSafeCoord, kMaxSafeCoord);
    maxY = std::clamp(maxY, -kMaxSafeCoord, kMaxSafeCoord);
    return RectI::fromEdges(
        static_cast<std::int64_t>(std::floor(minX)) - 1, static_cast<std::int64_t>(std::floor(minY)) - 1,
        static_cast<std::int64_t>(std::ceil(maxX)) + 1, static_cast<std::int64_t>(std::ceil(maxY)) + 1);
}

RectI Transform3DState::projectedBounds(const RectI& viewRect) const noexcept
{
    return projectedBounds(viewRect, viewRect);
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
    ++frameCounter;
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

void HeldMoveState::beginGrab(ViewId viewId, const RectI& geom, double pointerX, double pointerY, std::uint64_t nowNs,
                              float seed) noexcept
{
    const bool regrab = active && view == viewId;
    view = viewId;
    if (!regrab) {
        originGeometry = geom;
        moveVelocityX = 0.0f;
        moveVelocityY = 0.0f;
        moveVelocity2X = 0.0f;
        moveVelocity2Y = 0.0f;
        moveOffsetX = 0.0f;
        moveOffsetY = 0.0f;
        moveTrail.fill({0.0f, 0.0f});
        moveMesh.fill({0.0f, 0.0f});
        progress = 0.0f;
        frameCounter = 0;
        legSeed = seed;
    }
    currentGeometry = geom;
    const float w = static_cast<float>(std::max<std::int32_t>(1, geom.width));
    const float h = static_cast<float>(std::max<std::int32_t>(1, geom.height));
    pointerLocalX = static_cast<float>(pointerX - static_cast<double>(geom.x));
    pointerLocalY = static_cast<float>(pointerY - static_cast<double>(geom.y));
    pointerNormX = std::clamp(pointerLocalX / w, 0.0f, 1.0f);
    pointerNormY = std::clamp(pointerLocalY / h, 0.0f, 1.0f);
    lastStepNs = nowNs;
    lastMoveNs = nowNs;
    lastTrailSampleNs = nowNs;
    held = true;
    active = true;
}

void HeldMoveState::updateMove(const RectI& newGeom, double pointerX, double pointerY, std::uint64_t nowNs) noexcept
{
    const float dx = static_cast<float>(newGeom.x - currentGeometry.x);
    const float dy = static_cast<float>(newGeom.y - currentGeometry.y);
    currentGeometry = newGeom;
    moveOffsetX = static_cast<float>(newGeom.x - originGeometry.x);
    moveOffsetY = static_cast<float>(newGeom.y - originGeometry.y);

    const float w = static_cast<float>(std::max<std::int32_t>(1, newGeom.width));
    const float h = static_cast<float>(std::max<std::int32_t>(1, newGeom.height));
    pointerLocalX = static_cast<float>(pointerX - static_cast<double>(newGeom.x));
    pointerLocalY = static_cast<float>(pointerY - static_cast<double>(newGeom.y));
    pointerNormX = std::clamp(pointerLocalX / w, 0.0f, 1.0f);
    pointerNormY = std::clamp(pointerLocalY / h, 0.0f, 1.0f);

    // Shift existing relative trail samples by the inverse displacement so slot k remains relative to now.
    if (std::abs(dx) > 1e-4f || std::abs(dy) > 1e-4f) {
        for (auto& pt : moveTrail) {
            pt[0] -= dx;
            pt[1] -= dy;
        }
        moveTrail[0] = {0.0f, 0.0f};
    }

    if (lastMoveNs > 0 && nowNs > lastMoveNs) {
        const double dtSec = std::clamp(static_cast<double>(nowNs - lastMoveNs) / 1'000'000'000.0, 1e-4, 0.1);
        const float instVx = static_cast<float>(static_cast<double>(dx) / dtSec);
        const float instVy = static_cast<float>(static_cast<double>(dy) / dtSec);
        const float alpha1 = static_cast<float>(1.0 - std::exp(-dtSec / 0.045));
        const float alpha2 = static_cast<float>(1.0 - std::exp(-dtSec / 0.110));
        moveVelocityX += alpha1 * (instVx - moveVelocityX);
        moveVelocityY += alpha1 * (instVy - moveVelocityY);
        moveVelocity2X += alpha2 * (instVx - moveVelocity2X);
        moveVelocity2Y += alpha2 * (instVy - moveVelocity2Y);
    }
    if (nowNs >= lastMoveNs) {
        lastMoveNs = nowNs;
    }
    active = true;
}

void HeldMoveState::endGrab(std::uint64_t nowNs) noexcept
{
    held = false;
    lastStepNs = nowNs;
}

void HeldMoveState::syncMeshDeflections(const WobblyMesh& mesh) noexcept
{
    for (std::size_t i = 0; i < WobblyMesh::VertexCount; ++i) {
        moveMesh[i] = {mesh.posX[i] - mesh.restX[i], mesh.posY[i] - mesh.restY[i]};
    }
}

bool HeldMoveState::step(std::uint64_t nowNs, bool meshStillActive) noexcept
{
    if (!active) {
        return false;
    }
    ++frameCounter;
    if (lastStepNs == 0 || nowNs <= lastStepNs) {
        lastStepNs = nowNs;
        return active;
    }
    const std::uint64_t dtNs = std::min<std::uint64_t>(nowNs - lastStepNs, 100'000'000ULL);
    const double dtSec = static_cast<double>(dtNs) / 1'000'000'000.0;
    lastStepNs = nowNs;

    // Sample trail ring every 15 ms (slot 0 = current origin 0,0).
    if (lastTrailSampleNs == 0) {
        lastTrailSampleNs = nowNs;
    } else if (nowNs >= lastTrailSampleNs + kTrailSampleIntervalNs) {
        const std::uint64_t rawSteps = (nowNs - lastTrailSampleNs) / kTrailSampleIntervalNs;
        if (rawSteps >= 16) {
            moveTrail.fill({0.0f, 0.0f});
            lastTrailSampleNs = nowNs;
        } else {
            for (std::uint64_t s = 0; s < rawSteps; ++s) {
                for (std::size_t i = 15; i > 0; --i) {
                    moveTrail[i] = moveTrail[i - 1];
                }
                moveTrail[0] = {0.0f, 0.0f};
            }
            lastTrailSampleNs += rawSteps * kTrailSampleIntervalNs;
        }
    }

    // Exponentially decay velocities toward zero when stationary or released.
    const float decay1 = static_cast<float>(std::exp(-dtSec / 0.060));
    const float decay2 = static_cast<float>(std::exp(-dtSec / 0.140));
    moveVelocityX *= decay1;
    moveVelocityY *= decay1;
    moveVelocity2X *= decay2;
    moveVelocity2Y *= decay2;
    if (std::abs(moveVelocityX) < 0.5f) {
        moveVelocityX = 0.0f;
    }
    if (std::abs(moveVelocityY) < 0.5f) {
        moveVelocityY = 0.0f;
    }
    if (std::abs(moveVelocity2X) < 0.5f) {
        moveVelocity2X = 0.0f;
    }
    if (std::abs(moveVelocity2Y) < 0.5f) {
        moveVelocity2Y = 0.0f;
    }

    const double rampDurSec = std::max(0.01, static_cast<double>(rampDurationNs) / 1'000'000'000.0);
    const float deltaP = static_cast<float>(dtSec / rampDurSec);
    if (held) {
        progress = std::min(1.0f, progress + deltaP);
        return true;
    }
    progress = std::max(0.0f, progress - deltaP);
    if (progress <= 0.001f && !meshStillActive && moveVelocityX == 0.0f && moveVelocityY == 0.0f
        && moveVelocity2X == 0.0f && moveVelocity2Y == 0.0f) {
        progress = 0.0f;
        active = false;
        return false;
    }
    return true;
}

bool DesktopPeekState::applyProgress(float evaluatedProgress, bool stillActive) noexcept
{
    if (!active) {
        return false;
    }
    if (!stillActive) {
        progress = hiding ? 1.0f : 0.0f;
        showingBareDesktop = hiding;
        active = false;
        return false;
    }
    const float t = std::isfinite(evaluatedProgress) ? evaluatedProgress : 0.0f;
    // Hiding sweeps toward 1. Showing sweeps toward 0 over the same unswapped endpoints.
    const float target = hiding ? 1.0f : 0.0f;
    progress = startProgress + (target - startProgress) * t;
    ++frameCounter;
    return true;
}

bool DesktopPeekState::step(std::uint64_t nowNs) noexcept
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

bool TabSwitchState::applyProgress(float evaluatedProgress, bool stillActive) noexcept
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
    ++frameCounter;
    return true;
}

bool TabSwitchState::step(std::uint64_t nowNs) noexcept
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

double StripMotionSampler::sampleLive(double offsetPx, std::int64_t nowMs) noexcept
{
    if (lastPaintTimeMs >= 0) {
        const std::int64_t rawDt = nowMs - lastPaintTimeMs;
        if (rawDt > 0 && rawDt <= kMaxVelocityDtMs) {
            const double dtMs = static_cast<double>(rawDt);
            const double rawVelocity = (offsetPx - lastOffsetPx) / (dtMs / 1000.0);
            const double alpha = 1.0 - std::exp(-dtMs / kVelocitySmoothingTauMs);
            smoothedVelocity += alpha * (rawVelocity - smoothedVelocity);
            timeAccumMs += rawDt;
        }
    }
    lastOffsetPx = offsetPx;
    lastPaintTimeMs = nowMs;
    settleFadeStartMs = -1;
    return smoothedVelocity;
}

bool StripMotionSampler::holdsAfterSettle(std::int64_t nowMs) const noexcept
{
    if (settleFadeStartMs >= 0) {
        return (nowMs - settleFadeStartMs) < kSettleFadeMaxMs;
    }
    return lastPaintTimeMs >= 0 && (nowMs - lastPaintTimeMs) < kSettleStartWindowMs
        && std::abs(smoothedVelocity) > kSettleVelocityEps;
}

double StripMotionSampler::sampleSettleFade(std::int64_t nowMs) noexcept
{
    if (settleFadeStartMs < 0) {
        settleFadeStartMs = nowMs;
        settleVelocity = smoothedVelocity;
    }
    const std::int64_t elapsed = nowMs - settleFadeStartMs;
    if (elapsed >= kSettleFadeMaxMs) {
        smoothedVelocity = 0.0;
        return 0.0;
    }
    if (lastPaintTimeMs >= 0) {
        timeAccumMs += std::clamp<std::int64_t>(nowMs - lastPaintTimeMs, 0, kMaxVelocityDtMs);
    }
    lastPaintTimeMs = nowMs;
    const double faded = settleVelocity * std::exp(-static_cast<double>(elapsed) / kSettleFadeTauMs);
    smoothedVelocity = faded;
    return faded;
}

} // namespace Phosphor
