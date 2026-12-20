// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <algorithm>
#include <cstdint>

namespace Phosphor {

/// What paces the frames of an output.
enum class FramePacing : std::uint8_t {
    VirtualVblank, ///< No display hardware (headless): the compositor owns the refresh clock.
    HostCallback, ///< Nested: the host compositor paces frames with frame callbacks.
    PageFlip, ///< KMS: the kernel reports each vblank with a page-flip event.
};

/**
 * @brief Per-output frame scheduler tracking refresh interval, damage demand,
 *        and pending frame-callback demand (workspace#32 section 2).
 *
 * Ensures a frame pass (or callback tick) is armed whenever an output has
 * damage OR any visible surface on that output holds a pending
 * wl_surface.frame callback, so commits without damage still receive their
 * frame callback at refresh cadence.
 *
 * The scheduler also owns the refresh clock of the output. Vblanks lie on a
 * grid of absolute times, `vblankAnchorNs + k * refreshPeriodNs`, so the
 * frame clock has no drift. A 60 Hz output gets 60 ticks per second, not
 * the 62.5 of a 16 ms interval timer.
 */
struct OutputFrameScheduler
{
    /// How long after a page flip the vblank grid predicts the next vblank.
    static constexpr std::uint64_t kVblankAnchorFreshNs = 1'000'000'000ULL;

    OutputId output;
    std::uint64_t refreshPeriodNs = 16666667; ///< Default 60 Hz (~16.67 ms)
    std::uint64_t lastFrameTimeNs = 0;
    std::uint64_t nextPredictedPresentNs = 0;
    std::uint64_t frameCount = 0;
    std::uint64_t vblankAnchorNs = 0; ///< One point of the vblank grid (the last page flip on KMS)
    std::uint64_t tickPresentNs = 0; ///< Vblank that the running frame tick presents at (0: no tick runs)
    std::uint64_t servedTickNs = 0; ///< The last tick point of this output that a frame tick served
    std::uint64_t msc = 0; ///< Refresh counter of the last presented frame (wp_presentation seq)
    FramePacing pacing = FramePacing::VirtualVblank;
    bool damagePending = false;
    bool frameCallbackPending = false;
    bool frameInFlight = false;
    bool tickActive = false; ///< A frame tick runs (between beginTick() and endTick())
    bool tickDue = false; ///< The running tick is a tick of this output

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

    /// The last vblank of the grid at or before @p timeNs.
    [[nodiscard]] std::uint64_t vblankAtOrBefore(std::uint64_t timeNs) const noexcept
    {
        const std::uint64_t period = std::max<std::uint64_t>(1, refreshPeriodNs);
        const std::uint64_t phase = vblankAnchorNs % period;
        if (timeNs < phase) {
            return phase;
        }
        return timeNs - ((timeNs - phase) % period);
    }

    /// The first vblank of the grid after @p timeNs.
    [[nodiscard]] std::uint64_t vblankAfter(std::uint64_t timeNs) const noexcept
    {
        const std::uint64_t period = std::max<std::uint64_t>(1, refreshPeriodNs);
        const std::uint64_t phase = vblankAnchorNs % period;
        if (timeNs < phase) {
            return phase;
        }
        return vblankAtOrBefore(timeNs) + period;
    }

    /**
     * @brief The absolute time of the next frame tick after @p nowNs.
     *
     * A virtual or host-paced output ticks at each vblank. A KMS output ticks
     * half a period before each vblank. A frame that starts there still makes
     * that vblank, and it holds the commits that came after the last flip.
     */
    [[nodiscard]] std::uint64_t nextTickNs(std::uint64_t nowNs) const noexcept
    {
        if (pacing != FramePacing::PageFlip) {
            return vblankAfter(nowNs);
        }
        const std::uint64_t half = std::max<std::uint64_t>(1, refreshPeriodNs) / 2;
        const std::uint64_t tick = vblankAtOrBefore(nowNs) + half;
        return tick > nowNs ? tick : tick + std::max<std::uint64_t>(1, refreshPeriodNs);
    }

    /// The last tick time of this output at or before @p nowNs (see nextTickNs()).
    [[nodiscard]] std::uint64_t tickAtOrBefore(std::uint64_t nowNs) const noexcept
    {
        if (pacing != FramePacing::PageFlip) {
            return vblankAtOrBefore(nowNs);
        }
        const std::uint64_t period = std::max<std::uint64_t>(1, refreshPeriodNs);
        const std::uint64_t tick = vblankAtOrBefore(nowNs) + period / 2;
        if (tick <= nowNs) {
            return tick;
        }
        return tick >= period ? tick - period : 0;
    }

    /**
     * @brief Start a frame tick of the frame clock at @p nowNs.
     *
     * The clock ticks at the tick times of every output. The tick is due for this output when
     * one of its own tick times passed since the last tick that served it. So an output renders at
     * its own rate and phase, and a late wake-up still serves it. A virtual-vblank output presents
     * the frame of a due tick at the vblank at or before @p nowNs.
     */
    void beginTick(std::uint64_t nowNs) noexcept
    {
        const std::uint64_t tick = tickAtOrBefore(nowNs);
        tickActive = true;
        tickDue = servedTickNs == 0 || tick > servedTickNs;
        if (tickDue) {
            servedTickNs = tick;
        }
        tickPresentNs = (tickDue && pacing == FramePacing::VirtualVblank) ? vblankAtOrBefore(nowNs) : 0;
    }

    void endTick() noexcept
    {
        tickActive = false;
        tickDue = false;
        tickPresentNs = 0;
    }

    /// True inside a frame tick that is a tick of another output only.
    [[nodiscard]] bool isSkippedThisTick() const noexcept
    {
        return tickActive && !tickDue;
    }

    /// False inside a frame tick that is not a tick of this output, or that already presented a
    /// frame for its vblank. True outside a tick (a page flip wake-up, a forced render, a test).
    [[nodiscard]] bool isDueThisTick() const noexcept
    {
        if (!tickActive) {
            return true;
        }
        if (!tickDue) {
            return false;
        }
        return tickPresentNs == 0 || frameCount == 0 || tickPresentNs > lastFrameTimeNs;
    }

    /// The present time of a frame that renders at @p nowNs.
    [[nodiscard]] std::uint64_t framePresentTimeNs(std::uint64_t nowNs) const noexcept
    {
        return tickPresentNs != 0 ? tickPresentNs : nowNs;
    }

    /**
     * @brief The earliest time at which content that is applied at @p nowNs can reach the screen.
     *
     * wp_commit_timing_v1 holds a commit back while this time is before its target.
     */
    [[nodiscard]] std::uint64_t predictedPresentNs(std::uint64_t nowNs, bool adaptiveSync = false) const noexcept
    {
        if (tickPresentNs != 0) {
            return tickPresentNs;
        }
        // A virtual vblank passed and its tick did not run yet (a late wake-up). That tick presents at
        // the vblank, so content for a later target must not be ready before the tick.
        if (pacing == FramePacing::VirtualVblank && servedTickNs != 0) {
            if (const std::uint64_t vblank = vblankAtOrBefore(nowNs); vblank > servedTickNs) {
                return vblank;
            }
        }
        // The grid of a KMS output is exact for a short time after a page flip only. The period comes
        // from the mode, so the phase drifts while the output is idle. With an old anchor the next
        // vblank is unknown, and the current time is the answer that never presents before a target.
        if (pacing == FramePacing::PageFlip && !adaptiveSync && vblankAnchorNs != 0 && nowNs >= vblankAnchorNs
            && nowNs - vblankAnchorNs <= kVblankAnchorFreshNs) {
            return vblankAfter(nowNs);
        }
        return nowNs;
    }

    /// Record a hardware vblank time (KMS page flip) as the anchor of the vblank grid.
    void onVblank(std::uint64_t vblankTimeNs) noexcept
    {
        if (vblankTimeNs != 0) {
            vblankAnchorNs = vblankTimeNs;
        }
    }

    void onFramePresented(std::uint64_t presentTimeNs) noexcept
    {
        // The refresh counter counts refreshes, not rendered frames: it advances by the number of
        // periods between two present times, and by one at least so that it never repeats.
        if (frameCount == 0) {
            msc = 1;
        } else {
            const std::uint64_t period = std::max<std::uint64_t>(1, refreshPeriodNs);
            const std::uint64_t elapsed = presentTimeNs > lastFrameTimeNs ? presentTimeNs - lastFrameTimeNs : 0;
            msc += std::max<std::uint64_t>(1, (elapsed + period / 2) / period);
        }
        lastFrameTimeNs = presentTimeNs;
        nextPredictedPresentNs = presentTimeNs + refreshPeriodNs;
        ++frameCount;
        damagePending = false;
        frameCallbackPending = false;
        frameInFlight = false;
    }
};

} // namespace Phosphor
