// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

struct udev;
struct udev_monitor;

namespace Phosphor {

/// One DRM uevent received from udev (connector hotplug or link-status change).
struct DrmUdevEvent
{
    std::string devNode;
    std::string action;
    dev_t devnum = 0;
    bool hotplug = false;
    std::uint32_t connectorId = 0;
};

/**
 * @brief Non-blocking libudev monitor for the `drm` subsystem.
 *
 * Also enumerates candidate KMS primary GPU nodes (`/dev/dri/card*`) on the
 * current seat, preferring the boot VGA device when available.
 */
class UdevMonitor
{
public:
    UdevMonitor() = default;
    ~UdevMonitor();

    UdevMonitor(const UdevMonitor&) = delete;
    UdevMonitor& operator=(const UdevMonitor&) = delete;

    [[nodiscard]] bool start();
    void stop();

    [[nodiscard]] int fd() const noexcept;
    [[nodiscard]] struct udev* udevHandle() const noexcept
    {
        return m_udev;
    }

    /// Drain all pending DRM uevents without blocking.
    void drainEvents(std::vector<DrmUdevEvent>& outEvents);

    /// Enumerate candidate DRM primary card paths (`/dev/dri/card*`) for @p seatName,
    /// placing the boot VGA card first.
    [[nodiscard]] std::vector<std::string> findDrmCardPaths(const std::string& seatName) const;

private:
    struct udev* m_udev = nullptr;
    struct udev_monitor* m_monitor = nullptr;
};

} // namespace Phosphor
