// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "workspacespagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

WorkspacesPageController::WorkspacesPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    State initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

bool WorkspacesPageController::dynamic() const noexcept
{
    return m_staged.dynamic;
}

void WorkspacesPageController::setDynamic(bool value)
{
    State next = m_staged;
    next.dynamic = value;
    stage(next);
}

int WorkspacesPageController::count() const noexcept
{
    return m_staged.count;
}

void WorkspacesPageController::setCount(int value)
{
    State next = m_staged;
    next.count = std::clamp(value, 1, kMaxCount);
    stage(next);
}

bool WorkspacesPageController::perOutput() const noexcept
{
    return m_staged.perOutput;
}

void WorkspacesPageController::setPerOutput(bool value)
{
    State next = m_staged;
    next.perOutput = value;
    stage(next);
}

bool WorkspacesPageController::wrap() const noexcept
{
    return m_staged.wrap;
}

void WorkspacesPageController::setWrap(bool value)
{
    State next = m_staged;
    next.wrap = value;
    stage(next);
}

QStringList WorkspacesPageController::names() const
{
    return m_staged.names;
}

bool WorkspacesPageController::isUsableName(const QString& name, const QStringList& others)
{
    return !name.isEmpty() && name.toUtf8().size() <= kMaxNameBytes && !others.contains(name);
}

QString WorkspacesPageController::refusal(const QString& name, int index) const
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        return QCoreApplication::translate("phosphor", "Enter a name");
    }
    if (trimmed.toUtf8().size() > kMaxNameBytes) {
        return QCoreApplication::translate("phosphor", "This name is too long");
    }
    const qsizetype taken = m_staged.names.indexOf(trimmed);
    if (taken >= 0 && taken != index) {
        return QCoreApplication::translate("phosphor", "A different workspace has this name");
    }
    if (index < 0 && m_staged.names.size() >= kMaxCount) {
        return QCoreApplication::translate("phosphor", "Phosphor has at most %n named workspaces", nullptr, kMaxCount);
    }
    return {};
}

bool WorkspacesPageController::addName(const QString& name)
{
    if (!refusal(name, -1).isEmpty()) {
        return false;
    }
    State next = m_staged;
    next.names.append(name.trimmed());
    stage(next);
    return true;
}

bool WorkspacesPageController::renameAt(int index, const QString& name)
{
    if (index < 0 || index >= m_staged.names.size() || !refusal(name, index).isEmpty()) {
        return false;
    }
    State next = m_staged;
    next.names[index] = name.trimmed();
    stage(next);
    return true;
}

bool WorkspacesPageController::removeAt(int index)
{
    if (index < 0 || index >= m_staged.names.size()) {
        return false;
    }
    State next = m_staged;
    next.names.removeAt(index);
    stage(next);
    return true;
}

bool WorkspacesPageController::move(int from, int to)
{
    const auto size = static_cast<int>(m_staged.names.size());
    if (from < 0 || from >= size || to < 0 || to >= size || from == to) {
        return false;
    }
    State next = m_staged;
    next.names.move(from, to);
    stage(next);
    return true;
}

bool WorkspacesPageController::isDirty() const
{
    return m_dirty;
}

bool WorkspacesPageController::supportsReset() const
{
    return true;
}

void WorkspacesPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }
    QString err;
    const auto write = [this](const State& state, QJsonObject& obj) {
        const State defaults{};
        const auto setOrRemove = [&obj](QLatin1String key, const QJsonValue& value, const QJsonValue& standard) {
            if (value == standard) {
                obj.remove(key);
            } else {
                obj.insert(key, value);
            }
        };
        setOrRemove(QLatin1String("dynamic"), state.dynamic, defaults.dynamic);
        setOrRemove(QLatin1String("count"), state.count, defaults.count);
        setOrRemove(QLatin1String("mode"), state.perOutput ? QStringLiteral("per-output") : QStringLiteral("global"),
                    QStringLiteral("global"));
        setOrRemove(QLatin1String("wrap"), state.wrap, defaults.wrap);
        writeTexts(
            obj, QLatin1StringView("names"), m_saved.names, state.names,
            [](const QJsonValue& entry) {
                const QString name = entry.toString().trimmed();
                return isUsableName(name, {}) ? name : QString();
            },
            [](const QString& name) {
                return QJsonValue(name);
            },
            true);
    };
    const bool ok = m_store->saveSection(QStringLiteral("workspaces"), m_saved, m_staged, write, err);
    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }
    // The file can have names that came after the page read it.
    State reloaded;
    m_saved = loadFromStore(reloaded, err) ? reloaded : m_staged;
    stage(m_saved);
    updateDirty();
    Q_EMIT applyResult(true, QString());
}

void WorkspacesPageController::discard()
{
    State reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    stage(reloaded);
    updateDirty();
    Q_EMIT discardResult(true, QString());
}

void WorkspacesPageController::resetToDefaults()
{
    stage(State{});
}

bool WorkspacesPageController::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("workspaces"), obj, errorOut)) {
        return false;
    }
    outState.dynamic = obj.value(QLatin1String("dynamic")).toBool(outState.dynamic);
    outState.wrap = obj.value(QLatin1String("wrap")).toBool(outState.wrap);
    const QString mode = obj.value(QLatin1String("mode")).toString().trimmed().toLower();
    outState.perOutput = mode == QLatin1String("per-output") || mode == QLatin1String("per_output");
    if (const double count = obj.value(QLatin1String("count")).toDouble(outState.count); std::isfinite(count)) {
        outState.count = static_cast<int>(std::lround(std::clamp(count, 1.0, static_cast<double>(kMaxCount))));
    }
    for (const QJsonValue& entry : obj.value(QLatin1String("names")).toArray()) {
        const QString name = entry.toString().trimmed();
        if (outState.names.size() < kMaxCount && isUsableName(name, outState.names)) {
            outState.names.append(name);
        }
    }
    return true;
}

void WorkspacesPageController::stage(const State& next)
{
    if (m_staged == next) {
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT stateChanged();
}

void WorkspacesPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
