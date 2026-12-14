// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <algorithm>
#include <cstdint>

namespace Phosphor {

/**
 * @brief Per-output frame scheduler tracking refresh interval, damage demand,
 *        and pending frame-callback demand (workspace#32 section 2).
 *
 * Ensures a frame pass (or callback tick) is armed whenever an output has
 * damage OR any visible surface on that output holds a pending
 * wl_surface.frame callback, so commits without damage still receive their
 * frame callback at refresh cadence.
 */
struct OutputFrameScheduler
{
    OutputId output;
    std::uint64_t refreshPeriodNs = 16666667; ///< Default 60 Hz (~16.67 ms)
    std::uint64_t lastFrameTimeNs = 0;
    std::uint64_t nextPredictedPresentNs = 0;
    std::uint64_t frameCount = 0;
    bool damagePending = false;
    bool frameCallbackPending = false;
    bool frameInFlight = false;

    void configure(OutputId id, std::int32_t refreshMilliHz) noexcept
    {
        output = id;
        const std::int32_t clamped = std::max<std::int32_t>(1000, refreshMilliHz);
        refreshPeriodNs = 1000000000000ULL / static_cast<std::uint64_t>(clamped);
    }

    void markDamage() noexcept
    {
        damagePending = true;
    }

    void setFrameCallbackPending(bool pending) noexcept
    {
        frameCallbackPending = pending;
    }

    [[nodiscard]] bool needsTick() const noexcept
    {
        return !frameInFlight && (damagePending || frameCallbackPending);
    }

    [[nodiscard]] bool needsRender() const noexcept
    {
        return !frameInFlight && damagePending;
    }

    [[nodiscard]] bool isDue(std::uint64_t nowNs) const noexcept
    {
        if (!needsTick()) {
            return false;
        }
        return frameCount == 0 || nowNs >= nextPredictedPresentNs;
    }

    void onFramePresented(std::uint64_t presentTimeNs) noexcept
    {
        lastFrameTimeNs = presentTimeNs;
        nextPredictedPresentNs = presentTimeNs + refreshPeriodNs;
        ++frameCount;
        damagePending = false;
        frameCallbackPending = false;
        frameInFlight = false;
    }
};

} // namespace Phosphor
