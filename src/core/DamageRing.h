// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/RectRegion.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace Phosphor {

/// Policy when a FixedRectList exceeds its fixed inline capacity:
///   - CollapseToBounds: over-approximate by collapsing to one bounding rect
///     (sound for damage regions, never loses damaged pixels).
///   - DropExcess: under-approximate by keeping the largest rects that fit and
///     dropping excess pieces (sound for occlusion and opaque regions, never
///     fabricates opacity over transparent pixels or gaps).
enum class RectListOverflow : std::uint8_t {
    CollapseToBounds = 0,
    DropExcess = 1,
};

/**
 * @brief Fixed-capacity inline pairwise-disjoint rectangle set with zero heap
 *        allocations (workspace#32 rule 6).
 *
 * Maintains pairwise-disjoint rectangles across add(), unite(), intersectWith(),
 * and subtract() so iterating the rects for scissor-clipped alpha blending never
 * double-blends overlapping regions.
 */
template<std::size_t MaxRects = 20, RectListOverflow Overflow = RectListOverflow::CollapseToBounds>
class FixedRectList
{
public:
    static constexpr std::size_t Capacity = MaxRects;

    [[nodiscard]] bool isEmpty() const noexcept
    {
        return m_count == 0;
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_count;
    }

    [[nodiscard]] const RectI* data() const noexcept
    {
        return m_rects.data();
    }

    [[nodiscard]] const RectI* begin() const noexcept
    {
        return m_rects.data();
    }

    [[nodiscard]] const RectI* end() const noexcept
    {
        return m_rects.data() + m_count;
    }

    [[nodiscard]] const RectI& operator[](std::size_t index) const noexcept
    {
        return m_rects[index];
    }

    void clear() noexcept
    {
        m_count = 0;
        m_minX = 0;
        m_minY = 0;
        m_maxX = 0;
        m_maxY = 0;
    }

    [[nodiscard]] RectI extents() const noexcept
    {
        return m_count == 0 ? RectI{} : RectI::fromEdges(m_minX, m_minY, m_maxX, m_maxY);
    }

    /// Return true if @p rect is non-empty and wholly covered by one stored rect.
    [[nodiscard]] bool containsRect(const RectI& rect) const noexcept
    {
        if (rect.isEmpty() || m_count == 0 || !boundsContains(rect)) {
            return false;
        }
        for (std::size_t i = 0; i < m_count; ++i) {
            const RectI& existing = m_rects[i];
            if (existing.x <= rect.x && existing.y <= rect.y && existing.right64() >= rect.right64()
                && existing.bottom64() >= rect.bottom64()) {
                return true;
            }
        }
        return false;
    }

    /// Add @p rect while keeping all stored rectangles pairwise disjoint.
    void add(const RectI& rect) noexcept
    {
        if (rect.isEmpty()) {
            return;
        }
        // DropExcess cannot append any piece once already at capacity.
        if constexpr (Overflow == RectListOverflow::DropExcess) {
            if (m_count >= Capacity) {
                return;
            }
        }
        if (m_count == 0) {
            m_rects[0] = rect;
            m_count = 1;
            setBoundsFromRect(rect);
            return;
        }
        // Fast path: disjoint from every stored rectangle.
        if (!boundsIntersects(rect)) {
            if (m_count < Capacity) {
                m_rects[m_count++] = rect;
                extendBounds(rect);
                sortAndCoalesce();
            } else {
                // Overflow == CollapseToBounds (DropExcess returned above).
                extendBounds(rect);
                const RectI collapsed = RectI::fromEdges(m_minX, m_minY, m_maxX, m_maxY);
                m_rects[0] = collapsed;
                m_count = collapsed.isEmpty() ? 0 : 1;
                recomputeBounds();
            }
            return;
        }
        // Fast path: already completely contained by an existing rect.
        if (containsRect(rect)) {
            return;
        }

        // Decompose `rect` by subtracting every existing rect so the new pieces
        // are pairwise disjoint from all stored rects and from each other.
        std::array<RectI, Capacity + 16> pending;
        std::size_t pendingCount = 1;
        pending[0] = rect;
        bool splitOverflow = false;

        for (std::size_t i = 0; i < m_count && pendingCount > 0; ++i) {
            const RectI& cut = m_rects[i];
            bool anyHit = false;
            for (std::size_t p = 0; p < pendingCount; ++p) {
                if (pending[p].intersects(cut)) {
                    anyHit = true;
                    break;
                }
            }
            if (!anyHit) {
                continue;
            }

            std::array<RectI, Capacity + 16> next;
            std::size_t nextCount = 0;
            auto pushPiece = [&](const RectI& piece) {
                if (piece.isEmpty()) {
                    return;
                }
                if (nextCount < next.size()) {
                    next[nextCount++] = piece;
                } else {
                    splitOverflow = true;
                }
            };

            for (std::size_t p = 0; p < pendingCount; ++p) {
                const RectI& r = pending[p];
                if (!r.intersects(cut)) {
                    pushPiece(r);
                    continue;
                }
                const RectI hit = r.intersected(cut);
                if (hit.y > r.y) {
                    pushPiece(RectI::fromEdges(r.x, r.y, r.right64(), hit.y));
                }
                if (hit.bottom64() < r.bottom64()) {
                    pushPiece(RectI::fromEdges(r.x, hit.bottom64(), r.right64(), r.bottom64()));
                }
                if (hit.x > r.x) {
                    pushPiece(RectI::fromEdges(r.x, hit.y, hit.x, hit.bottom64()));
                }
                if (hit.right64() < r.right64()) {
                    pushPiece(RectI::fromEdges(hit.right64(), hit.y, r.right64(), hit.bottom64()));
                }
            }

            for (std::size_t k = 0; k < nextCount; ++k) {
                pending[k] = next[k];
            }
            pendingCount = nextCount;
        }

        if (pendingCount == 0 && !splitOverflow) {
            return;
        }

        if (!splitOverflow && m_count + pendingCount <= Capacity) {
            for (std::size_t p = 0; p < pendingCount; ++p) {
                m_rects[m_count++] = pending[p];
                extendBounds(pending[p]);
            }
            sortAndCoalesce();
            return;
        }

        if constexpr (Overflow == RectListOverflow::CollapseToBounds) {
            extendBounds(rect);
            const RectI collapsed = RectI::fromEdges(m_minX, m_minY, m_maxX, m_maxY);
            m_rects[0] = collapsed;
            m_count = collapsed.isEmpty() ? 0 : 1;
            recomputeBounds();
        } else {
            // Under-approximate: keep the largest disjoint pieces that fit in Capacity.
            std::sort(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(pendingCount),
                      [](const RectI& a, const RectI& b) {
                          const std::int64_t areaA =
                              static_cast<std::int64_t>(a.width) * static_cast<std::int64_t>(a.height);
                          const std::int64_t areaB =
                              static_cast<std::int64_t>(b.width) * static_cast<std::int64_t>(b.height);
                          return areaA > areaB;
                      });
            for (std::size_t p = 0; p < pendingCount && m_count < Capacity; ++p) {
                m_rects[m_count++] = pending[p];
                extendBounds(pending[p]);
            }
            sortAndCoalesce();
        }
    }

    template<std::size_t OtherMax, RectListOverflow OtherOverflow>
    void unite(const FixedRectList<OtherMax, OtherOverflow>& other) noexcept
    {
        if (reinterpret_cast<const void*>(this) == reinterpret_cast<const void*>(&other)) {
            return;
        }
        for (std::size_t i = 0; i < other.size(); ++i) {
            add(other[i]);
        }
    }

    void uniteRegion(const RectRegion& region) noexcept
    {
        for (const RectI& r : region.rects()) {
            add(r);
        }
    }

    void intersectWith(const RectI& clip) noexcept
    {
        if (clip.isEmpty() || m_count == 0 || !boundsIntersects(clip)) {
            clear();
            return;
        }
        if (static_cast<std::int64_t>(clip.x) <= m_minX && static_cast<std::int64_t>(clip.y) <= m_minY
            && clip.right64() >= m_maxX && clip.bottom64() >= m_maxY) {
            return;
        }
        std::size_t write = 0;
        for (std::size_t i = 0; i < m_count; ++i) {
            const RectI hit = m_rects[i].intersected(clip);
            if (!hit.isEmpty()) {
                m_rects[write++] = hit;
            }
        }
        m_count = write;
        sortAndCoalesce();
        recomputeBounds();
    }

    /// Subtract @p cut from every rect in the list. Returns true if the split
    /// exceeded Capacity and had to apply the Overflow policy.
    bool subtract(const RectI& cut) noexcept
    {
        if (cut.isEmpty() || m_count == 0 || !boundsIntersects(cut)) {
            return false;
        }
        bool anyHit = false;
        for (std::size_t i = 0; i < m_count; ++i) {
            if (m_rects[i].intersects(cut)) {
                anyHit = true;
                break;
            }
        }
        if (!anyHit) {
            return false;
        }

        std::array<RectI, Capacity + 16> next;
        std::size_t nextCount = 0;
        bool overflowed = false;
        RectI overflowBounds;

        auto push = [&](const RectI& r) {
            if (r.isEmpty()) {
                return;
            }
            if (nextCount < next.size()) {
                next[nextCount++] = r;
            } else {
                overflowed = true;
                overflowBounds = overflowBounds.united(r);
            }
        };

        for (std::size_t i = 0; i < m_count; ++i) {
            const RectI& r = m_rects[i];
            if (!r.intersects(cut)) {
                push(r);
                continue;
            }
            const RectI hit = r.intersected(cut);
            if (hit.y > r.y) {
                push(RectI::fromEdges(r.x, r.y, r.right64(), hit.y));
            }
            if (hit.bottom64() < r.bottom64()) {
                push(RectI::fromEdges(r.x, hit.bottom64(), r.right64(), r.bottom64()));
            }
            if (hit.x > r.x) {
                push(RectI::fromEdges(r.x, hit.y, hit.x, hit.bottom64()));
            }
            if (hit.right64() < r.right64()) {
                push(RectI::fromEdges(hit.right64(), hit.y, r.right64(), hit.bottom64()));
            }
        }

        if (overflowed || nextCount > Capacity) {
            if constexpr (Overflow == RectListOverflow::CollapseToBounds) {
                RectI bounds = overflowBounds;
                for (std::size_t i = 0; i < nextCount; ++i) {
                    bounds = bounds.united(next[i]);
                }
                m_count = 0;
                if (!bounds.isEmpty()) {
                    m_rects[0] = bounds;
                    m_count = 1;
                }
                recomputeBounds();
            } else {
                // Under-approximate: keep the largest remaining disjoint pieces that fit.
                std::sort(next.begin(), next.begin() + static_cast<std::ptrdiff_t>(nextCount),
                          [](const RectI& a, const RectI& b) {
                              const std::int64_t areaA =
                                  static_cast<std::int64_t>(a.width) * static_cast<std::int64_t>(a.height);
                              const std::int64_t areaB =
                                  static_cast<std::int64_t>(b.width) * static_cast<std::int64_t>(b.height);
                              return areaA > areaB;
                          });
                const std::size_t keep = std::min(nextCount, Capacity);
                for (std::size_t i = 0; i < keep; ++i) {
                    m_rects[i] = next[i];
                }
                m_count = keep;
                sortAndCoalesce();
                recomputeBounds();
            }
            return true;
        }

        for (std::size_t i = 0; i < nextCount; ++i) {
            m_rects[i] = next[i];
        }
        m_count = nextCount;
        sortAndCoalesce();
        recomputeBounds();
        return false;
    }

    [[nodiscard]] bool intersects(const RectI& rect) const noexcept
    {
        if (rect.isEmpty() || m_count == 0 || !boundsIntersects(rect)) {
            return false;
        }
        for (std::size_t i = 0; i < m_count; ++i) {
            if (m_rects[i].intersects(rect)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::int64_t totalArea() const noexcept
    {
        std::int64_t area = 0;
        for (std::size_t i = 0; i < m_count; ++i) {
            area += static_cast<std::int64_t>(m_rects[i].width) * static_cast<std::int64_t>(m_rects[i].height);
        }
        return area;
    }

    /// Return true if @p rect is non-empty and the union of the stored rects covers it.
    /// The stored rects are pairwise disjoint, so their areas inside @p rect add up to its area
    /// only when they cover all of it.
    [[nodiscard]] bool coversRect(const RectI& rect) const noexcept
    {
        if (rect.isEmpty() || m_count == 0 || !boundsContains(rect)) {
            return false;
        }
        std::int64_t covered = 0;
        for (std::size_t i = 0; i < m_count; ++i) {
            const RectI hit = m_rects[i].intersected(rect);
            covered += static_cast<std::int64_t>(hit.width) * static_cast<std::int64_t>(hit.height);
        }
        return covered == static_cast<std::int64_t>(rect.width) * static_cast<std::int64_t>(rect.height);
    }

private:
    [[nodiscard]] bool boundsIntersects(const RectI& rect) const noexcept
    {
        return m_count > 0 && !rect.isEmpty() && static_cast<std::int64_t>(rect.x) < m_maxX && rect.right64() > m_minX
            && static_cast<std::int64_t>(rect.y) < m_maxY && rect.bottom64() > m_minY;
    }

    [[nodiscard]] bool boundsContains(const RectI& rect) const noexcept
    {
        return m_count > 0 && !rect.isEmpty() && m_minX <= static_cast<std::int64_t>(rect.x)
            && m_minY <= static_cast<std::int64_t>(rect.y) && m_maxX >= rect.right64() && m_maxY >= rect.bottom64();
    }

    void setBoundsFromRect(const RectI& rect) noexcept
    {
        m_minX = rect.x;
        m_minY = rect.y;
        m_maxX = rect.right64();
        m_maxY = rect.bottom64();
    }

    void extendBounds(const RectI& rect) noexcept
    {
        if (rect.isEmpty()) {
            return;
        }
        m_minX = std::min<std::int64_t>(m_minX, rect.x);
        m_minY = std::min<std::int64_t>(m_minY, rect.y);
        m_maxX = std::max<std::int64_t>(m_maxX, rect.right64());
        m_maxY = std::max<std::int64_t>(m_maxY, rect.bottom64());
    }

    void recomputeBounds() noexcept
    {
        if (m_count == 0) {
            m_minX = 0;
            m_minY = 0;
            m_maxX = 0;
            m_maxY = 0;
            return;
        }
        setBoundsFromRect(m_rects[0]);
        for (std::size_t i = 1; i < m_count; ++i) {
            extendBounds(m_rects[i]);
        }
    }

    void sortAndCoalesce() noexcept
    {
        if (m_count <= 1) {
            return;
        }
        std::sort(m_rects.begin(), m_rects.begin() + static_cast<std::ptrdiff_t>(m_count),
                  [](const RectI& a, const RectI& b) {
                      if (a.y != b.y) {
                          return a.y < b.y;
                      }
                      return a.x < b.x;
                  });
        std::size_t write = 0;
        for (std::size_t i = 0; i < m_count; ++i) {
            if (m_rects[i].isEmpty()) {
                continue;
            }
            if (write > 0) {
                RectI& prev = m_rects[write - 1];
                const RectI& cur = m_rects[i];
                if (prev.y == cur.y && prev.height == cur.height && prev.right64() >= cur.x) {
                    prev = RectI::fromEdges(prev.x, prev.y, std::max(prev.right64(), cur.right64()), prev.bottom64());
                    continue;
                }
            }
            m_rects[write++] = m_rects[i];
        }
        m_count = write;
    }

    std::array<RectI, Capacity> m_rects{};
    std::size_t m_count = 0;
    std::int64_t m_minX = 0;
    std::int64_t m_minY = 0;
    std::int64_t m_maxX = 0;
    std::int64_t m_maxY = 0;
};

/// Under-approximating inline rect set for occlusion and opaque regions.
using UnderApproxRectList = FixedRectList<32, RectListOverflow::DropExcess>;

/**
 * @brief Buffer-keyed output damage ring modeled on wlroots wlr_damage_ring
 *        (workspace#32 section 2).
 */
class OutputDamageRing
{
public:
    static constexpr std::size_t MaxDamageRects = 20;
    static constexpr std::size_t MaxTrackedBuffers = 8;

    using DamageList = FixedRectList<MaxDamageRects, RectListOverflow::CollapseToBounds>;

    void setBounds(const RectI& bounds) noexcept
    {
        if (m_bounds == bounds) {
            return;
        }
        m_bounds = bounds;
        invalidateAll();
    }

    [[nodiscard]] const RectI& bounds() const noexcept
    {
        return m_bounds;
    }

    void addDamage(const RectI& rect) noexcept
    {
        const RectI clipped = rect.intersected(m_bounds);
        if (!clipped.isEmpty()) {
            m_current.add(clipped);
        }
    }

    void addDamageList(const DamageList& rects) noexcept
    {
        for (std::size_t i = 0; i < rects.size(); ++i) {
            addDamage(rects[i]);
        }
    }

    void addWhole() noexcept
    {
        m_current.clear();
        if (!m_bounds.isEmpty()) {
            m_current.add(m_bounds);
        }
    }

    [[nodiscard]] bool hasCurrentDamage() const noexcept
    {
        return !m_current.isEmpty();
    }

    [[nodiscard]] const DamageList& currentDamage() const noexcept
    {
        return m_current;
    }

    void invalidateAll() noexcept
    {
        m_bufferCount = 0;
        addWhole();
    }

    /// Drop tracked per-buffer damage history without marking new current damage.
    /// Used after direct scanout so composed swapchain buffers redraw fully when
    /// composition resumes, without triggering an idle redraw loop.
    void invalidateTrackedBuffers() noexcept
    {
        m_bufferCount = 0;
    }

    void invalidateBuffer(std::uint64_t bufferKey) noexcept
    {
        for (std::size_t i = 0; i < m_bufferCount; ++i) {
            if (m_buffers[i].bufferKey == bufferKey) {
                m_buffers[i].fullDamage = true;
                m_buffers[i].damage.clear();
                return;
            }
        }
    }

    void acquireBufferDamage(std::uint64_t bufferKey, DamageList& outDamage,
                             bool forceFullDamage = false) const noexcept
    {
        outDamage.clear();
        if (m_bounds.isEmpty()) {
            return;
        }
        if (forceFullDamage) {
            outDamage.add(m_bounds);
            return;
        }
        const Entry* found = nullptr;
        for (std::size_t i = 0; i < m_bufferCount; ++i) {
            if (m_buffers[i].bufferKey == bufferKey) {
                found = &m_buffers[i];
                break;
            }
        }
        if (!found || found->fullDamage) {
            outDamage.add(m_bounds);
            return;
        }
        outDamage = found->damage;
        outDamage.unite(m_current);
    }

    void commitFrame(std::uint64_t bufferKey) noexcept
    {
        std::size_t slot = m_bufferCount;
        for (std::size_t i = 0; i < m_bufferCount; ++i) {
            if (m_buffers[i].bufferKey == bufferKey) {
                slot = i;
            } else if (!m_buffers[i].fullDamage) {
                m_buffers[i].damage.unite(m_current);
            }
        }
        if (slot == m_bufferCount) {
            if (m_bufferCount < MaxTrackedBuffers) {
                slot = m_bufferCount++;
            } else {
                slot = 0;
                for (std::size_t i = 1; i < m_bufferCount; ++i) {
                    if (m_buffers[i].lastCommitSeq < m_buffers[slot].lastCommitSeq) {
                        slot = i;
                    }
                }
            }
        }
        m_buffers[slot].bufferKey = bufferKey;
        m_buffers[slot].damage.clear();
        m_buffers[slot].fullDamage = false;
        m_buffers[slot].lastCommitSeq = ++m_commitSeq;
        m_current.clear();
    }

private:
    struct Entry
    {
        std::uint64_t bufferKey = 0;
        std::uint64_t lastCommitSeq = 0;
        DamageList damage;
        bool fullDamage = true;
    };

    RectI m_bounds;
    DamageList m_current;
    std::array<Entry, MaxTrackedBuffers> m_buffers{};
    std::size_t m_bufferCount = 0;
    std::uint64_t m_commitSeq = 0;
};

} // namespace Phosphor
