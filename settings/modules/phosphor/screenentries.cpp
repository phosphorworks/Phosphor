// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screenentries.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace Phosphor::ControlModule {

namespace {

[[nodiscard]] bool hasMonitor(const ScreenIdentity& entry)
{
    return !entry.make.isEmpty() || !entry.model.isEmpty() || !entry.serial.isEmpty();
}

[[nodiscard]] bool isMonitorOf(const ScreenIdentity& entry, const ScreenIdentity& screen)
{
    return hasMonitor(entry) && (entry.make.isEmpty() || entry.make == screen.make)
        && (entry.model.isEmpty() || entry.model == screen.model)
        && (entry.serial.isEmpty() || entry.serial == screen.serial);
}

} // namespace

ScreenIdentity screenIdentityOf(const QVariantMap& values)
{
    const auto text = [&values](QLatin1StringView key) {
        return values.value(key).toString().trimmed();
    };
    return ScreenIdentity{.name = text(QLatin1StringView("name")),
                          .make = text(QLatin1StringView("make")),
                          .model = text(QLatin1StringView("model")),
                          .serial = text(QLatin1StringView("serial"))};
}

QList<ScreenIdentity> screenIdentitiesOf(const QJsonArray& entries)
{
    QList<ScreenIdentity> identities;
    identities.reserve(entries.size());
    for (const QJsonValue& entry : entries) {
        // An entry that is no object has no identity, so it matches no screen and keeps its place.
        identities.append(screenIdentityOf(entry.toObject().toVariantMap()));
    }
    return identities;
}

qsizetype matchingScreenEntry(const QList<ScreenIdentity>& entries, const ScreenIdentity& screen)
{
    const auto find = [&entries](const auto& matches) -> qsizetype {
        const auto it = std::ranges::find_if(entries, matches);
        return it == entries.cend() ? -1 : std::distance(entries.cbegin(), it);
    };
    qsizetype index = find([&](const ScreenIdentity& entry) {
        return !entry.serial.isEmpty() && isMonitorOf(entry, screen);
    });
    if (index < 0) {
        index = find([&](const ScreenIdentity& entry) {
            return entry.serial.isEmpty() && !entry.name.isEmpty() && entry.name == screen.name
                && isMonitorOf(entry, screen);
        });
    }
    if (index < 0) {
        index = find([&](const ScreenIdentity& entry) {
            return entry.serial.isEmpty() && isMonitorOf(entry, screen);
        });
    }
    if (index < 0) {
        index = find([&](const ScreenIdentity& entry) {
            return !hasMonitor(entry) && !entry.name.isEmpty() && entry.name == screen.name;
        });
    }
    return index;
}

ScreenEntryPlace screenEntryPlace(const QList<ScreenIdentity>& entries, const ScreenIdentity& screen,
                                  const QList<ScreenIdentity>& connected)
{
    ScreenEntryPlace place;
    place.index = matchingScreenEntry(entries, screen);
    if (place.index >= 0) {
        const ScreenIdentity& entry = entries.at(place.index);
        const bool isOfOtherScreen = entry.serial.isEmpty() && !entry.name.isEmpty() && entry.name != screen.name
            && std::ranges::contains(connected, entry.name, &ScreenIdentity::name);
        if (!isOfOtherScreen) {
            return place;
        }
        place.sharedIndex = std::exchange(place.index, -1);
    }

    const auto isEqualScreen = [&screen](const ScreenIdentity& other) {
        return other.name != screen.name && other.make == screen.make && other.model == screen.model;
    };
    place.identity = screen;
    const bool isSerialShared = std::ranges::any_of(connected, [&](const ScreenIdentity& other) {
        return isEqualScreen(other) && other.serial == screen.serial;
    });
    if (isSerialShared) {
        place.identity.serial.clear();
    }
    // An entry with the make and the model of two screens counts for both. When the other screen already has such an
    // entry, it would win over one with the connector alone.
    const bool hasMonitorName = !screen.make.isEmpty() || !screen.model.isEmpty();
    if (place.identity.serial.isEmpty() && place.sharedIndex < 0 && hasMonitorName
        && std::ranges::any_of(connected, isEqualScreen)) {
        place.identity.make.clear();
        place.identity.model.clear();
    }
    return place;
}

qsizetype activeProfileIndex(const QJsonObject& root)
{
    const QString active = root.value(QLatin1String("activeDisplayProfile")).toString().trimmed();
    if (active.isEmpty() || active.size() > 64) {
        return -1;
    }
    const QJsonArray profiles = root.value(QLatin1String("displayProfiles")).toArray();
    for (qsizetype i = 0; i < profiles.size(); ++i) {
        if (profiles.at(i).toObject().value(QLatin1String("name")).toString().trimmed() == active) {
            return i;
        }
    }
    return -1;
}

} // namespace Phosphor::ControlModule
