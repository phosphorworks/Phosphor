// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "jsonedit.h"

#include <QJsonDocument>

#include <algorithm>
#include <utility>

namespace Phosphor::ControlModule {

QJsonObject withChanges(QJsonObject before, const QJsonObject& shown, const QJsonObject& edited)
{
    const auto isSection = [](const QJsonValue& value) {
        return value.isObject() || value.isUndefined();
    };
    QStringList names = shown.keys() + edited.keys();
    names.removeDuplicates();
    for (const QString& name : names) {
        const QJsonValue from = shown.value(name);
        const QJsonValue to = edited.value(name);
        const QJsonValue inFile = before.value(name);
        if (from == to) {
            continue;
        }
        QJsonValue next = to;
        if (isSection(from) && isSection(to)) {
            const QJsonObject inner = withChanges(inFile.toObject(), from.toObject(), to.toObject());
            next = inner.isEmpty() && to.isUndefined() ? QJsonValue(QJsonValue::Undefined) : QJsonValue(inner);
        }
        if (next.isUndefined()) {
            before.remove(name);
        } else {
            before.insert(name, next);
        }
    }
    return before;
}

QJsonArray withListChanges(const QJsonArray& before, const QStringList& shownKeys, const QList<ListEntry>& entries,
                           const std::function<QString(const QJsonValue&)>& keyOf,
                           const std::function<QString(const QJsonValue&)>& nameOf)
{
    // The place in the file of each entry of the page. Two equal entries have two places.
    QList<bool> isTaken(before.size(), false);
    const auto placeOf = [&](const QString& key) -> qsizetype {
        for (qsizetype i = 0; i < before.size(); ++i) {
            if (!key.isEmpty() && !isTaken.at(i) && keyOf(before.at(i)) == key) {
                isTaken[i] = true;
                return i;
            }
        }
        return -1;
    };
    struct Item
    {
        qsizetype place;
        QJsonValue value;
    };
    QList<Item> items;
    QStringList changedNames;
    QStringList keptKeys;
    QList<qsizetype> places;
    for (const ListEntry& entry : entries) {
        const qsizetype place = placeOf(entry.key);
        const bool isChanged = !entry.changed.isUndefined();
        if (isChanged) {
            changedNames.append(nameOf(entry.changed));
        } else if (place < 0) {
            continue;
        }
        if (place >= 0) {
            keptKeys.append(entry.key);
            places.append(place);
        }
        items.append({place, isChanged ? entry.changed : before.at(place)});
    }

    // The user did not move an entry on the page, so the order of the file counts.
    QStringList shown;
    QStringList rest = keptKeys;
    for (const QString& key : shownKeys) {
        if (rest.removeOne(key)) {
            shown.append(key);
        }
    }
    if (shown == keptKeys && !std::ranges::is_sorted(places)) {
        QList<Item> kept;
        for (const Item& item : std::as_const(items)) {
            if (item.place >= 0) {
                kept.append(item);
            }
        }
        std::ranges::sort(kept, {}, &Item::place);
        for (Item& item : items) {
            if (item.place >= 0) {
                item = kept.takeFirst();
            }
        }
    }

    QStringList removed = shownKeys;
    for (const QString& key : std::as_const(keptKeys)) {
        removed.removeOne(key);
    }
    // Each entry that the page does not speak for goes after the one that it follows in the file.
    qsizetype after = -1;
    for (qsizetype place = 0; place < before.size(); ++place) {
        const QJsonValue entry = before.at(place);
        const auto item = std::ranges::find(items, place, &Item::place);
        if (item != items.end()) {
            after = item - items.begin();
            continue;
        }
        const QString key = keyOf(entry);
        if (!key.isEmpty() && (removed.removeOne(key) || changedNames.contains(nameOf(entry)))) {
            continue;
        }
        items.insert(++after, {place, entry});
    }

    QJsonArray result;
    for (const Item& item : std::as_const(items)) {
        result.append(item.value);
    }
    return result;
}

QJsonArray withEntries(const QJsonArray& before, const QJsonArray& shown, const QJsonArray& edited,
                       const std::function<bool(const QJsonValue&)>& isShown,
                       const std::function<QString(const QJsonValue&)>& nameOf)
{
    const auto keyOf = [](const QJsonValue& entry) {
        return QString::fromUtf8(QJsonDocument(QJsonArray{entry}).toJson(QJsonDocument::Compact));
    };
    QStringList shownKeys;
    for (const QJsonValue& entry : shown) {
        shownKeys.append(keyOf(entry));
    }
    QStringList known = shownKeys;
    QList<ListEntry> entries;
    for (qsizetype i = 0; i < edited.size(); ++i) {
        const QJsonValue entry = edited.at(i);
        const QString key = keyOf(entry);
        if (known.removeOne(key)) {
            entries.append({.key = key, .changed = QJsonValue(QJsonValue::Undefined)});
            continue;
        }
        // A changed entry keeps its place. It has the name or the position of an entry that is no longer on the page.
        const auto old = std::ranges::find_if(shown, [&](const QJsonValue& candidate) {
            return nameOf(candidate) == nameOf(entry) && !edited.contains(candidate);
        });
        QString oldKey;
        if (old != shown.end()) {
            oldKey = keyOf(*old);
        } else if (shown.size() == edited.size() && !edited.contains(shown.at(i))) {
            oldKey = keyOf(shown.at(i));
        }
        entries.append({.key = oldKey, .changed = entry});
    }
    return withListChanges(
        before, shownKeys, entries,
        [&](const QJsonValue& entry) {
            return isShown(entry) ? keyOf(entry) : QString();
        },
        nameOf);
}

} // namespace Phosphor::ControlModule
