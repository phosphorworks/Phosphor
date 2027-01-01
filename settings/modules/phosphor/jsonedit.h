// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QLatin1StringView>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace Phosphor::ControlModule {

/// @p before with the changes that lead from @p shown to @p edited. A setting that is the same in both stays as it
/// is in @p before, also when it is wrong or came after the page read the file.
[[nodiscard]] QJsonObject withChanges(QJsonObject before, const QJsonObject& shown, const QJsonObject& edited);

/// A number of the file as a whole number from @p from to @p to. A value that is no number gives @p fallback.
[[nodiscard]] int wholeNumber(const QJsonValue& value, int from, int to, int fallback);

/// A number that the compositor takes: a whole one from @p from to @p to. Each other value gives @p fallback.
[[nodiscard]] int usableNumber(const QJsonValue& value, int from, int to, int fallback);

/// Writes a text that the file has only when it is not empty
void writeOptionalText(QJsonObject& section, QLatin1StringView key, const QString& text);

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
///
/// The user and another program can change the same entry. @p merged then gives the new entry from the one in the file,
/// the one that the page showed, which is undefined for a new one, and the one of the user. Without it, the entry of
/// the user counts.
[[nodiscard]] QJsonArray withEntries(
    const QJsonArray& before, const QJsonArray& shown, const QJsonArray& edited,
    const std::function<bool(const QJsonValue&)>& isShown, const std::function<QString(const QJsonValue&)>& nameOf,
    const std::function<QJsonValue(const QJsonValue& inFile, const QJsonValue& shownOne, const QJsonValue& editedOne)>&
        merged = {});

/// A `merged` of withEntries() for entries with more than one setting. The settings that the user did not change follow
/// the file.
[[nodiscard]] QJsonValue withUserChanges(const QJsonValue& inFile, const QJsonValue& shownOne,
                                         const QJsonValue& editedOne);

/// The text that a page shows for an entry of a list. It is empty for a wrong entry, which the page does not show.
using ShownText = QString (*)(const QJsonValue& entry);

/// The texts of @p list on a page. @p hasHidden becomes true when the list has something that the page does not show.
[[nodiscard]] QStringList shownTexts(const QJsonValue& list, ShownText shownText, bool& hasHidden);

/// Writes the list @p key of @p section, of which the page showed @p shown and now has @p texts. @p inFile gives the
/// entry for a new text. With @p isUnique the page shows equal entries one time. The list is one setting: the
/// compositor takes none of it when one entry is wrong. A change by the user thus leaves the wrong entries out.
void writeTexts(QJsonObject& section, QLatin1StringView key, const QStringList& shown, const QStringList& texts,
                ShownText shownText, QJsonValue (*inFile)(const QString& text), bool isUnique = false);

/// Writes @p section as @p name of @p root. An empty section leaves the file.
void setSection(QJsonObject& root, QLatin1StringView name, const QJsonObject& section);

} // namespace Phosphor::ControlModule
