// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/UdevMonitor.h>

#include <libudev.h>

#include <cstdlib>
#include <cstring>

namespace Phosphor {

UdevMonitor::~UdevMonitor()
{
    stop();
}

bool UdevMonitor::start()
{
    stop();
    m_udev = udev_new();
    if (!m_udev) {
        return false;
    }
    m_monitor = udev_monitor_new_from_netlink(m_udev, "udev");
    if (!m_monitor) {
        stop();
        return false;
    }
    if (udev_monitor_filter_add_match_subsystem_devtype(m_monitor, "drm", nullptr) < 0) {
        stop();
        return false;
    }
    if (udev_monitor_enable_receiving(m_monitor) < 0) {
        stop();
        return false;
    }
    return true;
}

void UdevMonitor::stop()
{
    if (m_monitor) {
        udev_monitor_unref(m_monitor);
        m_monitor = nullptr;
    }
    if (m_udev) {
        udev_unref(m_udev);
        m_udev = nullptr;
    }
}

int UdevMonitor::fd() const noexcept
{
    return m_monitor ? udev_monitor_get_fd(m_monitor) : -1;
}

void UdevMonitor::drainEvents(std::vector<DrmUdevEvent>& outEvents)
{
    outEvents.clear();
    if (!m_monitor) {
        return;
    }
    constexpr int kMaxUeventsPerDrain = 256;
    for (int iter = 0; iter < kMaxUeventsPerDrain; ++iter) {
        struct udev_device* const dev = udev_monitor_receive_device(m_monitor);
        if (!dev) {
            break;
        }
        DrmUdevEvent ev;
        if (const char* const node = udev_device_get_devnode(dev)) {
            ev.devNode = node;
        }
        if (const char* const action = udev_device_get_action(dev)) {
            ev.action = action;
        }
        ev.devnum = udev_device_get_devnum(dev);
        if (const char* const hp = udev_device_get_property_value(dev, "HOTPLUG")) {
            ev.hotplug = (std::strcmp(hp, "1") == 0);
        }
        if (const char* const cid = udev_device_get_property_value(dev, "CONNECTOR")) {
            ev.connectorId = static_cast<std::uint32_t>(std::strtoul(cid, nullptr, 10));
        }
        udev_device_unref(dev);
        outEvents.push_back(std::move(ev));
    }
}

std::vector<std::string> UdevMonitor::findDrmCardPaths(const std::string& seatName) const
{
    std::vector<std::string> bootCards;
    std::vector<std::string> otherCards;

    struct udev* const ctx = m_udev ? m_udev : udev_new();
    const bool ownsCtx = (m_udev == nullptr);
    if (!ctx) {
        return {};
    }

    struct udev_enumerate* const en = udev_enumerate_new(ctx);
    if (en) {
        udev_enumerate_add_match_subsystem(en, "drm");
        udev_enumerate_add_match_sysname(en, "card[0-9]*");
        udev_enumerate_scan_devices(en);

        struct udev_list_entry* entry = nullptr;
        udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(en))
        {
            const char* const syspath = udev_list_entry_get_name(entry);
            struct udev_device* const dev = udev_device_new_from_syspath(ctx, syspath);
            if (!dev) {
                continue;
            }
            const char* const devNode = udev_device_get_devnode(dev);
            const char* const devSeat = udev_device_get_property_value(dev, "ID_SEAT");
            const std::string effectiveSeat = devSeat ? std::string(devSeat) : std::string("seat0");

            if (devNode && (seatName.empty() || effectiveSeat == seatName)) {
                bool isBootVga = false;
                if (struct udev_device* const pci =
                        udev_device_get_parent_with_subsystem_devtype(dev, "pci", nullptr)) {
                    const char* const bootVga = udev_device_get_sysattr_value(pci, "boot_vga");
                    isBootVga = (bootVga && std::strcmp(bootVga, "1") == 0);
                }
                if (isBootVga) {
                    bootCards.emplace_back(devNode);
                } else {
                    otherCards.emplace_back(devNode);
                }
            }
            udev_device_unref(dev);
        }
        udev_enumerate_unref(en);
    }

    if (ownsCtx) {
        udev_unref(ctx);
    }

    bootCards.insert(bootCards.end(), otherCards.begin(), otherCards.end());
    return bootCards;
}

} // namespace Phosphor
