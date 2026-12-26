// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "startuppagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QVariantMap>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {

bool isGoodVariable(const QString& name, const QJsonValue& value)
{
    return isValidEnvironmentName(name) && value.isString() && !value.toString().contains(QChar(u'\0'));
}

QStringList nonEmptyTokens(const QString& cmd)
{
    QStringList out;
    for (const QString& tok : QProcess::splitCommand(cmd)) {
        if (!tok.isEmpty()) {
            out.append(tok);
        }
    }
    return out;
}

QString formatCommandTokens(const QStringList& tokens)
{
    QStringList formatted;
    formatted.reserve(tokens.size());
    for (const QString& tok : tokens) {
        bool hasSpace = false;
        bool hasQuote = false;
        for (const QChar ch : tok) {
            if (ch.isSpace()) {
                hasSpace = true;
            } else if (ch == QLatin1Char('"')) {
                hasQuote = true;
            }
        }
        if (!hasSpace && !hasQuote) {
            formatted.append(tok);
            continue;
        }
        QString escaped = tok;
        if (hasQuote) {
            escaped.replace(QLatin1String("\""), QLatin1String("\"\"\""));
        }
        if (hasSpace) {
            formatted.append(QLatin1Char('"') + escaped + QLatin1Char('"'));
        } else {
            formatted.append(escaped);
        }
    }
    return formatted.join(QLatin1Char(' '));
}

/// The command as the page shows it. It is empty for a wrong one.
QString shownCommand(const QJsonValue& value)
{
    if (!isCommand(value)) {
        return {};
    }
    if (value.isString()) {
        return formatCommandTokens(nonEmptyTokens(value.toString()));
    }
    QStringList tokens = value.toVariant().toStringList();
    tokens.removeAll(QString());
    return formatCommandTokens(tokens);
}

QJsonValue commandInFile(const QString& command)
{
    return QJsonArray::fromStringList(nonEmptyTokens(command));
}

bool isShownAppId(const QString& appId)
{
    return !appId.isEmpty() && appId.size() <= 128;
}

QString shownAppId(const QJsonValue& value)
{
    const QString appId = value.toString().trimmed();
    return isShownAppId(appId) ? appId : QString();
}

/// Writes the list @p key of @p section, of which the page showed @p shown and now has @p texts. The list is one
/// setting: the compositor takes none of it when one entry is wrong. A change by the user thus leaves the wrong entries
/// out.
void writeTexts(QJsonObject& section, QLatin1StringView key, const QStringList& shown, const QStringList& texts,
                QString (*shownText)(const QJsonValue&), QJsonValue (*inFile)(const QString&))
{
    if (texts == shown) {
        return;
    }
    QJsonArray before;
    for (const QJsonValue& entry : section.value(key).toArray()) {
        // The page shows an app one time.
        const bool isRepeated =
            shownText == &shownAppId && std::ranges::any_of(before, [&entry](const QJsonValue& other) {
                return shownAppId(other) == shownAppId(entry);
            });
        if (!shownText(entry).isEmpty() && !isRepeated) {
            before.append(entry);
        }
    }
    QStringList known = shown;
    QList<ListEntry> entries;
    for (const QString& text : texts) {
        entries.append(known.removeOne(text) ? ListEntry{.key = text}
                                             : ListEntry{.key = QString(), .changed = inFile(text)});
    }
    const QJsonArray list = withListChanges(before, shown, entries, shownText, shownText);
    if (list.isEmpty()) {
        section.remove(key);
    } else {
        section.insert(key, list);
    }
}

void setSection(QJsonObject& root, QLatin1StringView name, const QJsonObject& section)
{
    if (section.isEmpty()) {
        root.remove(name);
    } else {
        root.insert(name, section);
    }
}

} // namespace

StartupPageController::StartupPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    State initial;
    if (loadFromStore(initial, m_hasHidden, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QStringList StartupPageController::execOnce() const
{
    return m_staged.execOnce;
}

QStringList StartupPageController::execOnReload() const
{
    return m_staged.execOnReload;
}

bool StartupPageController::xdgAutostart() const noexcept
{
    return m_staged.xdgAutostart;
}

void StartupPageController::setXdgAutostart(bool enabled)
{
    if (m_staged.xdgAutostart == enabled) {
        return;
    }
    m_staged.xdgAutostart = enabled;
    updateDirty();
    Q_EMIT stateChanged();
}

QVariantList StartupPageController::environment() const
{
    QVariantList out;
    out.reserve(m_staged.environment.size());
    for (auto it = m_staged.environment.cbegin(); it != m_staged.environment.cend(); ++it) {
        QVariantMap row;
        row.insert(QStringLiteral("key"), it.key());
        row.insert(QStringLiteral("value"), it.value());
        out.append(row);
    }
    return out;
}

QStringList StartupPageController::screencastBlockAppIds() const
{
    return m_staged.screencastBlockAppIds;
}

bool StartupPageController::addExecOnce(const QString& command)
{
    const QStringList tokens = nonEmptyTokens(command.trimmed());
    if (tokens.isEmpty()) {
        return false;
    }
    m_staged.execOnce.append(formatCommandTokens(tokens));
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::removeExecOnce(int index)
{
    if (index < 0 || index >= m_staged.execOnce.size()) {
        return false;
    }
    m_staged.execOnce.removeAt(index);
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::addExecOnReload(const QString& command)
{
    const QStringList tokens = nonEmptyTokens(command.trimmed());
    if (tokens.isEmpty()) {
        return false;
    }
    m_staged.execOnReload.append(formatCommandTokens(tokens));
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::removeExecOnReload(int index)
{
    if (index < 0 || index >= m_staged.execOnReload.size()) {
        return false;
    }
    m_staged.execOnReload.removeAt(index);
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::setEnvVar(const QString& key, const QString& value)
{
    const QString trimmedKey = key.trimmed();
    if (!isValidEnvironmentName(trimmedKey) || value.contains(QChar(u'\0'))) {
        return false;
    }
    if (m_staged.environment.contains(trimmedKey) && m_staged.environment.value(trimmedKey) == value) {
        return true;
    }
    m_staged.environment.insert(trimmedKey, value);
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::removeEnvVar(const QString& key)
{
    const QString trimmedKey = key.trimmed();
    if (m_staged.environment.remove(trimmedKey) == 0) {
        return false;
    }
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::addBlockedAppId(const QString& appId)
{
    const QString trimmed = appId.trimmed();
    if (!isShownAppId(trimmed) || m_staged.screencastBlockAppIds.contains(trimmed)) {
        return false;
    }
    m_staged.screencastBlockAppIds.append(trimmed);
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::removeBlockedAppId(int index)
{
    if (index < 0 || index >= m_staged.screencastBlockAppIds.size()) {
        return false;
    }
    m_staged.screencastBlockAppIds.removeAt(index);
    updateDirty();
    Q_EMIT stateChanged();
    return true;
}

bool StartupPageController::isDirty() const
{
    return m_dirty;
}

bool StartupPageController::supportsReset() const
{
    return true;
}

void StartupPageController::apply()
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
    const bool ok = m_isReset
        ? m_store->mutateRoot(
              [this](QJsonObject& root) {
                  root = withOneSpelling(root, [](const QString& path) {
                      return path.startsWith(QLatin1String("startup.")) || path.startsWith(QLatin1String("privacy."));
                  });
                  QJsonObject startup = root.value(QLatin1String("startup")).toObject();
                  startup.remove(QLatin1String("execOnce"));
                  startup.remove(QLatin1String("execOnReload"));
                  startup.remove(QLatin1String("environment"));
                  root.insert(QLatin1String("startup"), startup);
                  QJsonObject privacy = root.value(QLatin1String("privacy")).toObject();
                  privacy.remove(QLatin1String("screencastBlockAppIds"));
                  root.insert(QLatin1String("privacy"), privacy);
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
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void StartupPageController::writeState(QJsonObject& root, const State& shown, const State& state)
{
    QJsonObject startup = root.value(QLatin1String("startup")).toObject();
    writeTexts(startup, QLatin1StringView("execOnce"), shown.execOnce, state.execOnce, &shownCommand, &commandInFile);
    writeTexts(startup, QLatin1StringView("execOnReload"), shown.execOnReload, state.execOnReload, &shownCommand,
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
    if (environment.isEmpty()) {
        startup.remove(QLatin1String("environment"));
    } else {
        startup.insert(QLatin1String("environment"), environment);
    }
    setSection(root, QLatin1StringView("startup"), startup);

    QJsonObject privacy = root.value(QLatin1String("privacy")).toObject();
    writeTexts(privacy, QLatin1StringView("screencastBlockAppIds"), shown.screencastBlockAppIds,
               state.screencastBlockAppIds, &shownAppId, [](const QString& appId) {
                   return QJsonValue(appId);
               });
    setSection(root, QLatin1StringView("privacy"), privacy);
}

bool StartupPageController::readAgain(QString& errorOut)
{
    State reloaded;
    bool hasHidden = false;
    if (!loadFromStore(reloaded, hasHidden, errorOut)) {
        return false;
    }
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    m_hasHidden = hasHidden;
    m_isReset = false;
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
    return true;
}

void StartupPageController::discard()
{
    QString err;
    const bool ok = readAgain(err);
    Q_EMIT discardResult(ok, err);
}

void StartupPageController::resetToDefaults()
{
    const bool changed = !(m_staged == State{});
    m_staged = State{};
    m_isReset = true;
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
}

bool StartupPageController::loadFromStore(State& outState, bool& outHasHidden, QString& errorOut) const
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
    root = withOneSpelling(root);
    const auto readTexts = [&outHasHidden](const QJsonValue& list, QString (*shownText)(const QJsonValue&)) {
        QStringList texts;
        for (const QJsonValue& entry : list.toArray()) {
            const QString text = shownText(entry);
            if (!text.isEmpty()) {
                texts.append(text);
            }
        }
        const bool isWhole = list.isUndefined() || (list.isArray() && texts.size() == list.toArray().size());
        outHasHidden = outHasHidden || !isWhole;
        return texts;
    };
    const QJsonObject startup = root.value(QLatin1String("startup")).toObject();
    outState.execOnce = readTexts(startup.value(QLatin1String("execOnce")), &shownCommand);
    outState.execOnReload = readTexts(startup.value(QLatin1String("execOnReload")), &shownCommand);
    const QJsonValue autostart = startup.value(QLatin1String("xdgAutostart"));
    outState.xdgAutostart = autostart.toBool(true);
    const QJsonValue environment = startup.value(QLatin1String("environment"));
    const QJsonObject variables = environment.toObject();
    for (const char* section : {"startup", "privacy"}) {
        const QJsonValue value = root.value(QLatin1String(section));
        outHasHidden = outHasHidden || (!value.isUndefined() && !value.isObject());
    }
    outHasHidden = outHasHidden || (!autostart.isUndefined() && !autostart.isBool())
        || (!environment.isUndefined() && !environment.isObject());
    for (auto it = variables.constBegin(); it != variables.constEnd(); ++it) {
        const QString name = it.key().trimmed();
        if (isGoodVariable(name, it.value())) {
            outState.environment.insert(name, it.value().toString());
        } else {
            outHasHidden = true;
        }
    }

    const QJsonObject privacy = root.value(QLatin1String("privacy")).toObject();
    outState.screencastBlockAppIds = readTexts(privacy.value(QLatin1String("screencastBlockAppIds")), &shownAppId);
    outState.screencastBlockAppIds.removeDuplicates();
    return true;
}

void StartupPageController::updateDirty()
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
