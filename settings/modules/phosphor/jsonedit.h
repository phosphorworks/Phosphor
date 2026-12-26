// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace Phosphor::ControlModule {

/// @p before with the changes that lead from @p shown to @p edited. A setting that is the same in both stays as it
/// is in @p before, also when it is wrong or came after the page read the file.
[[nodiscard]] QJsonObject withChanges(QJsonObject before, const QJsonObject& shown, const QJsonObject& edited);

/// One entry of a list on a page
struct ListEntry
{
    /// The key of the entry in the file that the page read. It is empty for an entry that the user added.
    QString key;
    /// The new form of an entry that the user added or changed. It is undefined for the others.
    QJsonValue changed{QJsonValue::Undefined};
};

/// The list @p before with the changes of a page that showed the entries @p shownKeys and now has @p entries.
///
/// The page speaks only for the entries that it showed. Each other one stays at its place: a wrong one, and one
/// that came after the page read the file. An entry that the page showed and the user did not change follows the
/// file. @p keyOf gives the key of an entry, which is empty for one that the page does not show. @p nameOf gives
/// what tells an entry from the others. An entry of the user replaces the one with the same name that came after
/// the page read the file.
[[nodiscard]] QJsonArray withListChanges(const QJsonArray& before, const QStringList& shownKeys,
                                         const QList<ListEntry>& entries,
                                         const std::function<QString(const QJsonValue&)>& keyOf,
                                         const std::function<QString(const QJsonValue&)>& nameOf);

/// withListChanges() for a page that keeps the entries as they are in the file. It showed the entries @p shown and
/// now has @p edited. @p isShown tells whether the page shows an entry of the file.
[[nodiscard]] QJsonArray withEntries(const QJsonArray& before, const QJsonArray& shown, const QJsonArray& edited,
                                     const std::function<bool(const QJsonValue&)>& isShown,
                                     const std::function<QString(const QJsonValue&)>& nameOf);

} // namespace Phosphor::ControlModule
