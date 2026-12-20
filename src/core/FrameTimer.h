// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#include <ctime>
#include <sys/timerfd.h>
#include <unistd.h>

namespace Phosphor {

/**
 * @brief One-shot timer with absolute CLOCK_MONOTONIC deadlines in nanoseconds (a timerfd).
 *
 * The frame clock arms it at each vblank of the output grid. An absolute
 * deadline does not drift, and it has no millisecond rounding. An interval
 * timer of 16 ms runs a 60 Hz output at 62.5 Hz.
 *
 * Watch fd() for readability, and call drain() when it fires.
 */
class FrameTimer
{
public:
    FrameTimer() noexcept
        : m_fd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC))
    {
    }

    ~FrameTimer()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }

    FrameTimer(const FrameTimer&) = delete;
    FrameTimer& operator=(const FrameTimer&) = delete;

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_fd >= 0;
    }

    [[nodiscard]] int fd() const noexcept
    {
        return m_fd;
    }

    /// The deadline that the timer is armed at (0 when it is not armed).
    [[nodiscard]] std::uint64_t deadlineNs() const noexcept
    {
        return m_deadlineNs;
    }

    /// Arm the timer to fire once at @p deadlineNs. A deadline in the past fires at once.
    bool armAt(std::uint64_t deadlineNs) noexcept
    {
        if (m_fd < 0 || deadlineNs == 0) {
            return false;
        }
        itimerspec spec{};
        spec.it_value.tv_sec = static_cast<time_t>(deadlineNs / 1'000'000'000ULL);
        spec.it_value.tv_nsec = static_cast<long>(deadlineNs % 1'000'000'000ULL);
        if (::timerfd_settime(m_fd, TFD_TIMER_ABSTIME, &spec, nullptr) != 0) {
            return false;
        }
        m_deadlineNs = deadlineNs;
        return true;
    }

    void disarm() noexcept
    {
        if (m_fd >= 0) {
            const itimerspec spec{};
            (void)::timerfd_settime(m_fd, 0, &spec, nullptr);
        }
        m_deadlineNs = 0;
    }

    /// Read the expiry count after the fd became readable. Returns 0 when the timer did not fire.
    std::uint64_t drain() noexcept
    {
        std::uint64_t expirations = 0;
        if (m_fd < 0 || ::read(m_fd, &expirations, sizeof(expirations)) != static_cast<ssize_t>(sizeof(expirations))) {
            return 0;
        }
        m_deadlineNs = 0;
        return expirations;
    }

private:
    int m_fd = -1;
    std::uint64_t m_deadlineNs = 0;
};

} // namespace Phosphor
