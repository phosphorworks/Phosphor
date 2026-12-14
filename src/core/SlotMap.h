// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace Phosphor {

/**
 * @brief Generational slot map storing Hot and Cold component arrays in
 *        separate contiguous tables (Structure of Arrays).
 *
 * Lookups validate the handle's generation before returning a dense index.
 * Destroying an entity increments the slot generation (wrapping past 0 to 1)
 * and swap-removes the dense Hot/Cold entries so iteration over live entities
 * stays contiguous and cache-friendly.
 */
template<typename IdType, typename HotT, typename ColdT>
class SlotMap
{
public:
    static constexpr std::uint32_t InvalidDense = std::numeric_limits<std::uint32_t>::max();

    struct Slot
    {
        std::uint32_t denseIndex = InvalidDense;
        std::uint32_t generation = 1;
    };

    SlotMap() = default;

    void reserve(std::size_t count)
    {
        m_slots.reserve(count);
        m_denseToSlot.reserve(count);
        m_ids.reserve(count);
        m_hot.reserve(count);
        m_cold.reserve(count);
    }

    [[nodiscard]] IdType emplace(HotT hot = {}, ColdT cold = {})
    {
        std::uint32_t slotIdx = 0;
        if (!m_freeSlots.empty()) {
            slotIdx = m_freeSlots.back();
            m_freeSlots.pop_back();
        } else {
            slotIdx = static_cast<std::uint32_t>(m_slots.size());
            m_slots.push_back(Slot{});
        }

        const auto denseIdx = static_cast<std::uint32_t>(m_hot.size());
        Slot& slot = m_slots[slotIdx];
        if (slot.generation == 0) {
            slot.generation = 1;
        }
        slot.denseIndex = denseIdx;

        const IdType id = IdType::pack(slotIdx, slot.generation);
        m_denseToSlot.push_back(slotIdx);
        m_ids.push_back(id);
        m_hot.push_back(std::move(hot));
        m_cold.push_back(std::move(cold));
        return id;
    }

    bool erase(IdType id)
    {
        const std::uint32_t denseIdx = denseIndexOf(id);
        if (denseIdx == InvalidDense) {
            return false;
        }

        const std::uint32_t slotIdx = id.index();
        const std::uint32_t lastDense = static_cast<std::uint32_t>(m_hot.size() - 1);

        if (denseIdx != lastDense) {
            const std::uint32_t movedSlot = m_denseToSlot[lastDense];
            m_hot[denseIdx] = std::move(m_hot[lastDense]);
            m_cold[denseIdx] = std::move(m_cold[lastDense]);
            m_ids[denseIdx] = m_ids[lastDense];
            m_denseToSlot[denseIdx] = movedSlot;
            m_slots[movedSlot].denseIndex = denseIdx;
        }

        m_hot.pop_back();
        m_cold.pop_back();
        m_ids.pop_back();
        m_denseToSlot.pop_back();

        Slot& freed = m_slots[slotIdx];
        freed.denseIndex = InvalidDense;
        ++freed.generation;
        if (freed.generation == 0) {
            freed.generation = 1;
        }
        m_freeSlots.push_back(slotIdx);
        return true;
    }

    [[nodiscard]] bool alive(IdType id) const noexcept
    {
        return denseIndexOf(id) != InvalidDense;
    }

    [[nodiscard]] std::uint32_t denseIndexOf(IdType id) const noexcept
    {
        if (!id.isValid()) {
            return InvalidDense;
        }
        const std::uint32_t slotIdx = id.index();
        if (slotIdx >= m_slots.size()) {
            return InvalidDense;
        }
        const Slot& slot = m_slots[slotIdx];
        if (slot.denseIndex == InvalidDense || slot.generation != id.generation()) {
            return InvalidDense;
        }
        return slot.denseIndex;
    }

    [[nodiscard]] HotT* hot(IdType id) noexcept
    {
        const std::uint32_t d = denseIndexOf(id);
        return d == InvalidDense ? nullptr : &m_hot[d];
    }

    [[nodiscard]] const HotT* hot(IdType id) const noexcept
    {
        const std::uint32_t d = denseIndexOf(id);
        return d == InvalidDense ? nullptr : &m_hot[d];
    }

    [[nodiscard]] ColdT* cold(IdType id) noexcept
    {
        const std::uint32_t d = denseIndexOf(id);
        return d == InvalidDense ? nullptr : &m_cold[d];
    }

    [[nodiscard]] const ColdT* cold(IdType id) const noexcept
    {
        const std::uint32_t d = denseIndexOf(id);
        return d == InvalidDense ? nullptr : &m_cold[d];
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_hot.size();
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_hot.empty();
    }

    [[nodiscard]] const std::vector<IdType>& ids() const noexcept
    {
        return m_ids;
    }

    [[nodiscard]] std::vector<HotT>& hotTable() noexcept
    {
        return m_hot;
    }

    [[nodiscard]] const std::vector<HotT>& hotTable() const noexcept
    {
        return m_hot;
    }

    [[nodiscard]] std::vector<ColdT>& coldTable() noexcept
    {
        return m_cold;
    }

    [[nodiscard]] const std::vector<ColdT>& coldTable() const noexcept
    {
        return m_cold;
    }

    template<typename Fn>
    void forEach(Fn&& fn)
    {
        const std::size_t count = m_ids.size();
        for (std::size_t i = 0; i < count; ++i) {
            fn(m_ids[i], m_hot[i], m_cold[i]);
        }
    }

    template<typename Fn>
    void forEach(Fn&& fn) const
    {
        const std::size_t count = m_ids.size();
        for (std::size_t i = 0; i < count; ++i) {
            fn(m_ids[i], m_hot[i], m_cold[i]);
        }
    }

    void clear()
    {
        for (const std::uint32_t slotIdx : m_denseToSlot) {
            Slot& slot = m_slots[slotIdx];
            slot.denseIndex = InvalidDense;
            ++slot.generation;
            if (slot.generation == 0) {
                slot.generation = 1;
            }
            m_freeSlots.push_back(slotIdx);
        }
        m_hot.clear();
        m_cold.clear();
        m_ids.clear();
        m_denseToSlot.clear();
    }

private:
    std::vector<Slot> m_slots;
    std::vector<std::uint32_t> m_freeSlots;
    std::vector<std::uint32_t> m_denseToSlot;
    std::vector<IdType> m_ids;
    std::vector<HotT> m_hot;
    std::vector<ColdT> m_cold;
};

} // namespace Phosphor
