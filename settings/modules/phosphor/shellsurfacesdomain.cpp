// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "shellsurfacesdomain.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>
#include <QJsonObject>
#include <QVariantMap>

#include <algorithm>
#include <iterator>
#include <utility>

namespace Phosphor::ControlModule {

namespace {

constexpr QLatin1StringView ListKey("layerRules");
constexpr QLatin1StringView NameKey("namespace");
constexpr QLatin1StringView BackdropKey("overviewBackdrop");
constexpr QLatin1StringView HideKey("hideInOverview");

/// Whether the page shows @p entry. The compositor leaves out one with a flag that is not a boolean.
bool isRule(const QJsonValue& entry)
{
    const QString name = entry.toObject().value(NameKey).toString().trimmed();
    return !name.isEmpty() && name.size() <= 128;
}

QString nameOf(const QJsonValue& entry)
{
    return listEntryIdentity(ListKey, entry);
}

QVariantMap ruleOf(const QJsonValue& entry)
{
    const QJsonObject rule = entry.toObject();
    return {{QStringLiteral("name"), rule.value(NameKey).toString().trimmed()},
            {QStringLiteral("overviewBackdrop"), rule.value(BackdropKey).toBool()},
            {QStringLiteral("hideInOverview"), rule.value(HideKey).toBool()}};
}

QVariantList rulesOf(const QJsonArray& entries)
{
    QVariantList rules;
    rules.reserve(entries.size());
    for (const QJsonValue& entry : entries) {
        rules.append(ruleOf(entry));
    }
    return rules;
}

} // namespace

ShellSurfacesDomain::ShellSurfacesDomain(PhosphorConfigStore* store, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
{
    QString error;
    if (loadFromStore(m_saved, error)) {
        m_staged = m_saved;
    }
}

QStringList ShellSurfacesDomain::names() const
{
    QStringList names;
    for (const QJsonValue& entry : m_staged) {
        names.append(entry.toObject().value(NameKey).toString().trimmed());
    }
    return names;
}

QVariantList ShellSurfacesDomain::rules() const
{
    return rulesOf(m_staged);
}

bool ShellSurfacesDomain::setOverviewBackdrop(int index, bool isBehind)
{
    return setFlag(index, BackdropKey, isBehind);
}

bool ShellSurfacesDomain::setHideInOverview(int index, bool isHidden)
{
    return setFlag(index, HideKey, isHidden);
}

bool ShellSurfacesDomain::removeAt(int index)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    QJsonArray next = m_staged;
    next.removeAt(index);
    setState(m_saved, next);
    return true;
}

bool ShellSurfacesDomain::isDirty() const
{
    // A flag that is off is equal to one that the file does not have.
    return rulesOf(m_staged) != rulesOf(m_saved);
}

void ShellSurfacesDomain::apply()
{
    if (!isDirty()) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }
    const auto writer = [this](const QJsonArray& rules) {
        return [this, &rules](QJsonObject& root) {
            const QJsonArray list =
                withEntries(root.value(ListKey).toArray(), m_saved, rules, &isRule, &nameOf, &withUserChanges);
            if (list.isEmpty()) {
                root.remove(ListKey);
            } else {
                root.insert(ListKey, list);
            }
        };
    };
    QString error;
    if (!m_store->saveChanges(writer(m_saved), writer(m_staged), ListKey, error)) {
        Q_EMIT applyResult(false, error);
        return;
    }
    // The file can have rules that came after the page read it.
    QJsonArray reloaded;
    if (!loadFromStore(reloaded, error)) {
        reloaded = m_staged;
    }
    setState(reloaded, reloaded);
    Q_EMIT applyResult(true, QString());
}

void ShellSurfacesDomain::discard()
{
    QJsonArray reloaded;
    QString error;
    if (!loadFromStore(reloaded, error)) {
        Q_EMIT discardResult(false, error);
        return;
    }
    setState(reloaded, reloaded);
    Q_EMIT discardResult(true, QString());
}

void ShellSurfacesDomain::resetToDefaults()
{
    setState(m_saved, {});
}

bool ShellSurfacesDomain::loadFromStore(QJsonArray& outRules, QString& errorOut) const
{
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    outRules = {};
    const QJsonArray entries = root.value(ListKey).toArray();
    std::ranges::copy_if(entries, std::back_inserter(outRules), &isRule);
    return true;
}

bool ShellSurfacesDomain::setFlag(int index, QLatin1StringView key, bool isOn)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    QJsonObject rule = m_staged.at(index).toObject();
    if (rule.value(key).toBool() == isOn) {
        return true;
    }
    rule.insert(key, isOn);
    // With a wrong flag, the compositor does not use the rule, and the change does nothing.
    for (const QLatin1StringView other : {BackdropKey, HideKey}) {
        if (!rule.value(other).isBool()) {
            rule.remove(other);
        }
    }
    // A flag that is on and off again leaves the rule as it is in the file.
    const auto saved = std::ranges::find_if(m_saved, [&rule](const QJsonValue& entry) {
        return ruleOf(entry) == ruleOf(rule);
    });
    QJsonArray next = m_staged;
    next.replace(index, saved != m_saved.end() ? QJsonValue(*saved) : QJsonValue(rule));
    setState(m_saved, next);
    return true;
}

void ShellSurfacesDomain::setState(QJsonArray saved, QJsonArray staged)
{
    const bool wasDirty = isDirty();
    const bool isChanged = rulesOf(m_staged) != rulesOf(staged);
    m_saved = std::move(saved);
    m_staged = std::move(staged);
    if (isDirty() != wasDirty) {
        Q_EMIT dirtyChanged();
    }
    if (isChanged) {
        Q_EMIT rulesChanged();
    }
}

} // namespace Phosphor::ControlModule
