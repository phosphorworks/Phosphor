// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <limits>
#include <vector>

namespace Phosphor {

/// Axis-aligned integer rectangle in logical or buffer coordinates.
/// Edge arithmetic uses 64-bit intermediates and clamps results so untrusted
/// Wayland client values such as INT32_MAX never trigger signed overflow UB.
struct RectI
{
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;

    [[nodiscard]] constexpr bool isEmpty() const noexcept
    {
        return width <= 0 || height <= 0;
    }

    [[nodiscard]] constexpr std::int64_t right64() const noexcept
    {
        return static_cast<std::int64_t>(x) + static_cast<std::int64_t>(width);
    }

    [[nodiscard]] constexpr std::int64_t bottom64() const noexcept
    {
        return static_cast<std::int64_t>(y) + static_cast<std::int64_t>(height);
    }

    [[nodiscard]] constexpr std::int32_t right() const noexcept
    {
        return clampInt32(right64());
    }

    [[nodiscard]] constexpr std::int32_t bottom() const noexcept
    {
        return clampInt32(bottom64());
    }

    [[nodiscard]] constexpr bool contains(std::int32_t px, std::int32_t py) const noexcept
    {
        return !isEmpty() && static_cast<std::int64_t>(px) >= x && static_cast<std::int64_t>(px) < right64()
            && static_cast<std::int64_t>(py) >= y && static_cast<std::int64_t>(py) < bottom64();
    }

    [[nodiscard]] constexpr bool intersects(const RectI& o) const noexcept
    {
        return !isEmpty() && !o.isEmpty() && static_cast<std::int64_t>(x) < o.right64()
            && static_cast<std::int64_t>(o.x) < right64() && static_cast<std::int64_t>(y) < o.bottom64()
            && static_cast<std::int64_t>(o.y) < bottom64();
    }

    [[nodiscard]] constexpr RectI intersected(const RectI& o) const noexcept
    {
        if (!intersects(o)) {
            return {};
        }
        const std::int64_t x1 = std::max<std::int64_t>(x, o.x);
        const std::int64_t y1 = std::max<std::int64_t>(y, o.y);
        const std::int64_t x2 = std::min(right64(), o.right64());
        const std::int64_t y2 = std::min(bottom64(), o.bottom64());
        return fromEdges(x1, y1, x2, y2);
    }

    /// This rect with @p margin more on each side. An empty rect stays empty.
    [[nodiscard]] constexpr RectI outset(std::int32_t margin) const noexcept
    {
        return isEmpty() ? RectI{}
                         : fromEdges(static_cast<std::int64_t>(x) - margin, static_cast<std::int64_t>(y) - margin,
                                     right64() + margin, bottom64() + margin);
    }

    [[nodiscard]] constexpr RectI united(const RectI& o) const noexcept
    {
        if (isEmpty()) {
            return o;
        }
        if (o.isEmpty()) {
            return *this;
        }
        const std::int64_t x1 = std::min<std::int64_t>(x, o.x);
        const std::int64_t y1 = std::min<std::int64_t>(y, o.y);
        const std::int64_t x2 = std::max(right64(), o.right64());
        const std::int64_t y2 = std::max(bottom64(), o.bottom64());
        return fromEdges(x1, y1, x2, y2);
    }

    [[nodiscard]] constexpr RectI translated(std::int32_t dx, std::int32_t dy) const noexcept
    {
        const std::int64_t nx = static_cast<std::int64_t>(x) + static_cast<std::int64_t>(dx);
        const std::int64_t ny = static_cast<std::int64_t>(y) + static_cast<std::int64_t>(dy);
        return RectI{clampInt32(nx), clampInt32(ny), width, height};
    }

    [[nodiscard]] static constexpr std::int32_t clampInt32(std::int64_t v) noexcept
    {
        constexpr std::int64_t lo = std::numeric_limits<std::int32_t>::min();
        constexpr std::int64_t hi = std::numeric_limits<std::int32_t>::max();
        return static_cast<std::int32_t>(std::clamp(v, lo, hi));
    }

    [[nodiscard]] static constexpr RectI fromEdges(std::int64_t x1, std::int64_t y1, std::int64_t x2,
                                                   std::int64_t y2) noexcept
    {
        if (x2 <= x1 || y2 <= y1) {
            return {};
        }
        const std::int32_t cx1 = clampInt32(x1);
        const std::int32_t cy1 = clampInt32(y1);
        const std::int64_t w =
            std::min<std::int64_t>(x2 - static_cast<std::int64_t>(cx1), std::numeric_limits<std::int32_t>::max());
        const std::int64_t h =
            std::min<std::int64_t>(y2 - static_cast<std::int64_t>(cy1), std::numeric_limits<std::int32_t>::max());
        return RectI{cx1, cy1, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
    }

    constexpr auto operator<=>(const RectI&) const noexcept = default;
};

/**
 * @brief Lightweight sorted array of axis-aligned rectangles for damage,
 *        opaque, and input regions (workspace#32 rule 7: no QRegion in core).
 */
class RectRegion
{
public:
    static constexpr std::size_t DefaultMaxRects = 20;
    static constexpr std::size_t HardMaxSubtractRects = 64;

    RectRegion() = default;

    explicit RectRegion(const RectI& rect)
    {
        add(rect);
    }

    [[nodiscard]] bool isEmpty() const noexcept
    {
        return m_rects.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_rects.size();
    }

    [[nodiscard]] const std::vector<RectI>& rects() const noexcept
    {
        return m_rects;
    }

    [[nodiscard]] RectI extents() const noexcept
    {
        RectI bounds;
        for (const RectI& r : m_rects) {
            bounds = bounds.united(r);
        }
        return bounds;
    }

    void clear() noexcept
    {
        m_rects.clear();
    }

    void add(const RectI& rect, std::size_t maxRects = DefaultMaxRects)
    {
        if (rect.isEmpty()) {
            return;
        }
        for (const RectI& existing : m_rects) {
            if (existing.x <= rect.x && existing.y <= rect.y && existing.right64() >= rect.right64()
                && existing.bottom64() >= rect.bottom64()) {
                return;
            }
        }
        m_rects.push_back(rect);
        normalize(maxRects);
    }

    void unite(const RectRegion& other, std::size_t maxRects = DefaultMaxRects)
    {
        if (this == &other) {
            normalize(maxRects);
            return;
        }
        for (const RectI& r : other.m_rects) {
            add(r, maxRects);
        }
    }

    void subtract(const RectI& cut, std::size_t maxRects = HardMaxSubtractRects)
    {
        if (cut.isEmpty() || m_rects.empty()) {
            return;
        }
        std::vector<RectI> next;
        next.reserve(std::min<std::size_t>(m_rects.size() + 4, maxRects + 4));
        for (const RectI& r : m_rects) {
            if (!r.intersects(cut)) {
                next.push_back(r);
                continue;
            }
            const RectI hit = r.intersected(cut);
            // Top strip
            if (hit.y > r.y) {
                next.push_back(RectI::fromEdges(r.x, r.y, r.right64(), hit.y));
            }
            // Bottom strip
            if (hit.bottom64() < r.bottom64()) {
                next.push_back(RectI::fromEdges(r.x, hit.bottom64(), r.right64(), r.bottom64()));
            }
            // Left strip
            if (hit.x > r.x) {
                next.push_back(RectI::fromEdges(r.x, hit.y, hit.x, hit.bottom64()));
            }
            // Right strip
            if (hit.right64() < r.right64()) {
                next.push_back(RectI::fromEdges(hit.right64(), hit.y, r.right64(), hit.bottom64()));
            }
        }
        m_rects = std::move(next);
        coalesceAndCap(maxRects);
    }

    void intersectWith(const RectI& clip)
    {
        if (clip.isEmpty()) {
            m_rects.clear();
            return;
        }
        std::vector<RectI> next;
        next.reserve(m_rects.size());
        for (const RectI& r : m_rects) {
            const RectI hit = r.intersected(clip);
            if (!hit.isEmpty()) {
                next.push_back(hit);
            }
        }
        m_rects = std::move(next);
        sortRects();
    }

    [[nodiscard]] bool contains(std::int32_t px, std::int32_t py) const noexcept
    {
        for (const RectI& r : m_rects) {
            if (r.contains(px, py)) {
                return true;
            }
        }
        return false;
    }

private:
    void sortRects()
    {
        std::sort(m_rects.begin(), m_rects.end(), [](const RectI& a, const RectI& b) {
            if (a.y != b.y) {
                return a.y < b.y;
            }
            return a.x < b.x;
        });
    }

    void coalesceAndCap(std::size_t maxRects)
    {
        sortRects();
        // Coalesce horizontally adjacent strips with matching y/height.
        std::size_t writeIdx = 0;
        for (std::size_t i = 0; i < m_rects.size(); ++i) {
            if (m_rects[i].isEmpty()) {
                continue;
            }
            if (writeIdx > 0) {
                RectI& prev = m_rects[writeIdx - 1];
                const RectI& cur = m_rects[i];
                if (prev.y == cur.y && prev.height == cur.height && prev.right64() >= cur.x) {
                    prev = RectI::fromEdges(prev.x, prev.y, std::max(prev.right64(), cur.right64()), prev.bottom64());
                    continue;
                }
            }
            m_rects[writeIdx++] = m_rects[i];
        }
        m_rects.resize(writeIdx);

        if (maxRects > 0 && m_rects.size() > maxRects) {
            const RectI bounds = extents();
            m_rects.clear();
            if (!bounds.isEmpty()) {
                m_rects.push_back(bounds);
            }
        }
    }

    void normalize(std::size_t maxRects)
    {
        sortRects();
        if (maxRects > 0 && m_rects.size() > maxRects) {
            const RectI bounds = extents();
            m_rects.clear();
            if (!bounds.isEmpty()) {
                m_rects.push_back(bounds);
            }
        }
    }

    std::vector<RectI> m_rects;
};

} // namespace Phosphor
