// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <vector>

namespace Phosphor {

/**
 * @brief Per-frame monotonic bump allocator (workspace#32 rule 6).
 *
 * Backed by a pre-allocated slab so steady-state frame passes (draw lists,
 * visibility slices, frame plans, temporary arrays) perform zero heap
 * allocations. Tracks exact per-frame slab usage, high-water peak bytes,
 * and upstream spill count. Call reset() once at the end of every frame.
 */
class FrameArena
{
public:
    /// Default 2 MiB per-frame slab (handles >1000 nested windows across 3 outputs without spilling).
    static constexpr std::size_t DefaultSlabBytes = 2 * 1024 * 1024;

    explicit FrameArena(std::size_t slabBytes = DefaultSlabBytes,
                        std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
        : m_slab(slabBytes)
        , m_resource(m_slab.data(), m_slab.size(), upstream ? upstream : std::pmr::new_delete_resource())
    {
    }

    FrameArena(const FrameArena&) = delete;
    FrameArena& operator=(const FrameArena&) = delete;

    [[nodiscard]] std::pmr::memory_resource* resource() noexcept
    {
        return &m_resource;
    }

    template<typename T>
    [[nodiscard]] std::pmr::vector<T> makeVector(std::size_t reserveCount = 0)
    {
        std::pmr::vector<T> vec(&m_resource);
        if (reserveCount > 0) {
            vec.reserve(reserveCount);
        }
        return vec;
    }

    /// Release all allocations made in the current frame without freeing the slab.
    void reset() noexcept
    {
        m_resource.release();
    }

    [[nodiscard]] std::size_t slabBytes() const noexcept
    {
        return m_slab.size();
    }

    [[nodiscard]] std::size_t usedBytes() const noexcept
    {
        return m_resource.usedBytes();
    }

    [[nodiscard]] std::size_t peakBytes() const noexcept
    {
        return m_resource.peakBytes();
    }

    [[nodiscard]] std::size_t spillCount() const noexcept
    {
        return m_resource.spillCount();
    }

    void resetPeakStats() noexcept
    {
        m_resource.resetPeakStats();
    }

private:
    class BumpMemoryResource final : public std::pmr::memory_resource
    {
    public:
        BumpMemoryResource(std::byte* slab, std::size_t slabBytes, std::pmr::memory_resource* upstream)
            : m_slab(slab)
            , m_slabBytes(slabBytes)
            , m_upstreamFallback(upstream)
        {
        }

        void release() noexcept
        {
            m_offset = 0;
            m_spilledBytes = 0;
            m_usedBytes = 0;
            if (m_spilledThisFrame) {
                m_upstreamFallback.release();
                m_spilledThisFrame = false;
            }
        }

        [[nodiscard]] std::size_t usedBytes() const noexcept
        {
            return m_usedBytes;
        }

        [[nodiscard]] std::size_t peakBytes() const noexcept
        {
            return m_peakBytes;
        }

        [[nodiscard]] std::size_t spillCount() const noexcept
        {
            return m_spillCount;
        }

        void resetPeakStats() noexcept
        {
            m_peakBytes = m_usedBytes;
            m_spillCount = 0;
        }

    private:
        void* do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            const std::size_t align = alignment > 0 ? alignment : alignof(std::max_align_t);
            if (m_slab != nullptr && m_offset <= m_slabBytes) {
                const std::uintptr_t curAddr = reinterpret_cast<std::uintptr_t>(m_slab) + m_offset;
                const std::size_t misalignment = static_cast<std::size_t>(curAddr & (align - 1));
                const std::size_t padding = misalignment == 0 ? 0 : (align - misalignment);
                const std::size_t remaining = m_slabBytes - m_offset;
                if (padding <= remaining && bytes <= remaining - padding) {
                    void* const ptr = m_slab + m_offset + padding;
                    m_offset += padding + bytes;
                    m_usedBytes = m_offset + m_spilledBytes;
                    if (m_usedBytes > m_peakBytes) {
                        m_peakBytes = m_usedBytes;
                    }
                    return ptr;
                }
            }
            void* const ptr = m_upstreamFallback.allocate(bytes, align);
            ++m_spillCount;
            m_spilledThisFrame = true;
            m_spilledBytes += bytes;
            m_usedBytes = m_offset + m_spilledBytes;
            if (m_usedBytes > m_peakBytes) {
                m_peakBytes = m_usedBytes;
            }
            return ptr;
        }

        void do_deallocate(void* /*p*/, std::size_t /*bytes*/, std::size_t /*alignment*/) override
        {
        }

        bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
        {
            return this == &other;
        }

        std::byte* m_slab = nullptr;
        std::size_t m_slabBytes = 0;
        std::size_t m_offset = 0;
        std::size_t m_spilledBytes = 0;
        std::size_t m_usedBytes = 0;
        std::size_t m_peakBytes = 0;
        std::size_t m_spillCount = 0;
        bool m_spilledThisFrame = false;
        std::pmr::monotonic_buffer_resource m_upstreamFallback;
    };

    std::vector<std::byte> m_slab;
    BumpMemoryResource m_resource;
};

} // namespace Phosphor
