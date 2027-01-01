// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QVariantMap>

namespace Phosphor::ControlModule {

/// What tells a screen, or an entry of `outputs` in config.json, from the others
struct ScreenIdentity
{
    QString name;
    QString make;
    QString model;
    QString serial;

    bool operator==(const ScreenIdentity&) const = default;
};

[[nodiscard]] ScreenIdentity screenIdentityOf(const QVariantMap& values);
[[nodiscard]] QList<ScreenIdentity> screenIdentitiesOf(const QJsonArray& entries);

/// The entry that Phosphor takes for @p screen, or -1. PhosphorConfigManager has the same order: the serial number,
/// then make, model and connector, then make and model, then the connector alone.
[[nodiscard]] qsizetype matchingScreenEntry(const QList<ScreenIdentity>& entries, const ScreenIdentity& screen);

/// Where a change of one screen goes
struct ScreenEntryPlace
{
    /// The entry of the screen, or -1 when it needs a new one
    qsizetype index = -1;
    /// The entry of an equal screen that also counts for this one until it has its own, or -1
    qsizetype sharedIndex = -1;
    /// What identifies a new entry, so that it counts for no other one of the connected screens
    ScreenIdentity identity;
};
[[nodiscard]] ScreenEntryPlace screenEntryPlace(const QList<ScreenIdentity>& entries, const ScreenIdentity& screen,
                                                const QList<ScreenIdentity>& connected);

/// The place of the display profile in use in `displayProfiles`, or -1 while `outputs` of the file counts
[[nodiscard]] qsizetype activeProfileIndex(const QJsonObject& root);

} // namespace Phosphor::ControlModule
