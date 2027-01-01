// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "startupdomain.h"

#include "commandtext.h"
#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>
#include <QJsonArray>

namespace Phosphor::ControlModule {

namespace {

bool isGoodValue(const QString& value)
{
    return !value.contains(QChar(u'\0'));
}

bool isGoodVariable(const QString& name, const QJsonValue& value)
{
    return isValidEnvironmentName(name) && value.isString() && isGoodValue(value.toString());
}

/// The command as the page shows it. It is empty for a wrong one.
QString shownCommand(const QJsonValue& value)
{
    if (!isCommand(value)) {
        return {};
    }
    if (value.isString()) {
        return commandText(commandTokens(value.toString()));
    }
    QStringList tokens = value.toVariant().toStringList();
    tokens.removeAll(QString());
    return commandText(tokens);
}

QJsonValue commandInFile(const QString& command)
{
    return QJsonArray::fromStringList(commandTokens(command));
}

} // namespace

QStringList StartupDomain::State::texts(bool everyReload) const
{
    QStringList texts;
    for (const Command& command : commands) {
        if (command.everyReload == everyReload) {
            texts.append(command.text);
        }
    }
    return texts;
}

bool StartupDomain::State::operator==(const State& other) const
{
    return texts(false) == other.texts(false) && texts(true) == other.texts(true) && xdgAutostart == other.xdgAutostart
        && environment == other.environment;
}

StartupDomain::StartupDomain(PhosphorConfigStore* store, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
{
    QString err;
    State initial;
    if (loadFromStore(initial, m_hasHidden, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

int StartupDomain::commandCount() const noexcept
{
    return static_cast<int>(m_staged.commands.size());
}

QVariantList StartupDomain::commands() const
{
    QVariantList out;
    out.reserve(m_staged.commands.size());
    for (const Command& command : m_staged.commands) {
        out.append(QVariantMap{{QStringLiteral("command"), command.text},
                               {QStringLiteral("everyReload"), command.everyReload}});
    }
    return out;
}

QStringList StartupDomain::execOnce() const
{
    return m_staged.texts(false);
}

QStringList StartupDomain::execOnReload() const
{
    return m_staged.texts(true);
}

bool StartupDomain::xdgAutostart() const noexcept
{
    return m_staged.xdgAutostart;
}

void StartupDomain::setXdgAutostart(bool enabled)
{
    State next = m_staged;
    next.xdgAutostart = enabled;
    setStaged(next);
}

QVariantMap StartupDomain::environment() const
{
    QVariantMap out;
    for (auto it = m_staged.environment.cbegin(); it != m_staged.environment.cend(); ++it) {
        out.insert(it.key(), it.value());
    }
    return out;
}

bool StartupDomain::addCommand(const QString& command)
{
    const QStringList tokens = commandTokens(command);
    if (tokens.isEmpty()) {
        return false;
    }
    State next = m_staged;
    next.commands.append({.text = commandText(tokens)});
    setStaged(next);
    return true;
}

bool StartupDomain::removeCommand(int index)
{
    if (index < 0 || index >= m_staged.commands.size()) {
        return false;
    }
    State next = m_staged;
    next.commands.removeAt(index);
    setStaged(next);
    return true;
}

bool StartupDomain::setEveryReload(int index, bool everyReload)
{
    if (index < 0 || index >= m_staged.commands.size()) {
        return false;
    }
    State next = m_staged;
    next.commands[index].everyReload = everyReload;
    setStaged(next);
    return true;
}

bool StartupDomain::isVariableName(const QString& name) const
{
    return isValidEnvironmentName(name);
}

bool StartupDomain::setEnvironment(const QVariantMap& variables)
{
    State next = m_staged;
    next.environment.clear();
    for (auto it = variables.cbegin(); it != variables.cend(); ++it) {
        const QString name = it.key().trimmed();
        const QString value = it.value().toString();
        if (!isValidEnvironmentName(name) || !isGoodValue(value)) {
            return false;
        }
        next.environment.insert(name, value);
    }
    setStaged(next);
    return true;
}

bool StartupDomain::isDirty() const
{
    return m_dirty;
}

bool StartupDomain::supportsReset() const
{
    return true;
}

void StartupDomain::apply()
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
    const QString label = QStringLiteral("startup");
    const auto write = [this](const State& state) {
        return [this, &state](QJsonObject& root) {
            writeState(root, m_saved, state);
        };
    };
    const bool ok = m_isReset ? m_store->mutateRoot(
                                    [this](QJsonObject& root) {
                                        root = withOneSpelling(root, [](const QString& path) {
                                            return path.startsWith(QLatin1String("startup."));
                                        });
                                        QJsonObject startup = root.value(QLatin1String("startup")).toObject();
                                        startup.remove(QLatin1String("execOnce"));
                                        startup.remove(QLatin1String("execOnReload"));
                                        startup.remove(QLatin1String("environment"));
                                        root.insert(QLatin1String("startup"), startup);
                                        writeState(root, State{}, m_staged);
                                    },
                                    label, err)
                              : m_store->saveChanges(write(m_saved), write(m_staged), label, err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    // The file can have entries that came after the page read it.
    if (!readAgain(err)) {
        m_saved = m_staged;
        m_isReset = false;
        updateDirty();
    }
    Q_EMIT applyResult(true, QString());
}

void StartupDomain::writeState(QJsonObject& root, const State& shown, const State& state)
{
    QJsonObject startup = root.value(QLatin1String("startup")).toObject();
    writeTexts(startup, QLatin1StringView("execOnce"), shown.texts(false), state.texts(false), &shownCommand,
               &commandInFile);
    writeTexts(startup, QLatin1StringView("execOnReload"), shown.texts(true), state.texts(true), &shownCommand,
               &commandInFile);
    if (state.xdgAutostart) {
        startup.remove(QLatin1String("xdgAutostart"));
    } else {
        startup.insert(QLatin1String("xdgAutostart"), false);
    }

    QJsonObject environment = startup.value(QLatin1String("environment")).toObject();
    QMap<QString, QString> missing = state.environment;
    for (const QString& key : environment.keys()) {
        // The name in the file can have spaces around it, which do not count.
        const QString name = key.trimmed();
        if (state.environment.contains(name)) {
            environment.insert(key, state.environment.value(name));
            missing.remove(name);
        } else if (shown.environment.contains(name) && isGoodVariable(name, environment.value(key))) {
            environment.remove(key);
        }
    }
    for (auto it = missing.cbegin(); it != missing.cend(); ++it) {
        environment.insert(it.key(), it.value());
    }
    setSection(startup, QLatin1StringView("environment"), environment);
    setSection(root, QLatin1StringView("startup"), startup);
}

bool StartupDomain::readAgain(QString& errorOut)
{
    State reloaded;
    bool hasHidden = false;
    if (!loadFromStore(reloaded, hasHidden, errorOut)) {
        return false;
    }
    m_saved = reloaded;
    m_hasHidden = hasHidden;
    m_isReset = false;
    setStaged(reloaded);
    return true;
}

void StartupDomain::discard()
{
    QString err;
    const bool ok = readAgain(err);
    Q_EMIT discardResult(ok, err);
}

void StartupDomain::resetToDefaults()
{
    m_isReset = true;
    setStaged(State{});
}

bool StartupDomain::loadFromStore(State& outState, bool& outHasHidden, QString& errorOut) const
{
    outState = State{};
    outHasHidden = false;
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonValue section = withOneSpelling(root).value(QLatin1String("startup"));
    const QJsonObject startup = section.toObject();
    for (const bool everyReload : {false, true}) {
        const QJsonValue list = startup.value(everyReload ? QLatin1String("execOnReload") : QLatin1String("execOnce"));
        const QStringList texts = shownTexts(list, &shownCommand, outHasHidden);
        for (const QString& text : texts) {
            outState.commands.append({.text = text, .everyReload = everyReload});
        }
    }
    const QJsonValue autostart = startup.value(QLatin1String("xdgAutostart"));
    outState.xdgAutostart = autostart.toBool(true);
    const QJsonValue environment = startup.value(QLatin1String("environment"));
    outHasHidden = outHasHidden || (!section.isUndefined() && !section.isObject())
        || (!autostart.isUndefined() && !autostart.isBool()) || (!environment.isUndefined() && !environment.isObject());
    const QJsonObject variables = environment.toObject();
    for (auto it = variables.constBegin(); it != variables.constEnd(); ++it) {
        const QString name = it.key().trimmed();
        if (isGoodVariable(name, it.value())) {
            outState.environment.insert(name, it.value().toString());
        } else {
            outHasHidden = true;
        }
    }
    return true;
}

void StartupDomain::setStaged(const State& next)
{
    // An equal state keeps the order of the commands on the page.
    const bool changed = !(m_staged == next);
    if (changed) {
        m_staged = next;
    }
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
}

void StartupDomain::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved) || (m_isReset && m_hasHidden);
    // A reset that changes nothing is over.
    m_isReset = m_isReset && nextDirty;
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
