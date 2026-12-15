// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <memory_resource>
#include <vector>

namespace Phosphor {

/**
 * @brief Per-frame monotonic bump allocator (workspace#32 rule 6).
 *
 * Backed by a pre-allocated slab so steady-state frame passes (draw lists,
 * visibility slices, frame plans, temporary arrays) perform zero heap
 * allocations. Call reset() once at the end of every frame.
 */
class FrameArena
{
public:
    /// Default 2 MiB per-frame slab (handles >1000 nodes and custom shader payloads across outputs without spilling).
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

private:
    std::vector<std::byte> m_slab;
    std::pmr::monotonic_buffer_resource m_resource;
};

} // namespace Phosphor
