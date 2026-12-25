// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "startuppagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QVariantMap>

namespace Phosphor::ControlModule {

namespace {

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

void parseCommandArray(const QJsonValue& val, QStringList& outList)
{
    if (!val.isArray()) {
        return;
    }
    for (const QJsonValue& item : val.toArray()) {
        QStringList tokens;
        if (item.isArray()) {
            for (const QJsonValue& tok : item.toArray()) {
                const QString s = tok.toString();
                if (!s.isEmpty()) {
                    tokens.append(s);
                }
            }
        } else if (item.isString()) {
            tokens = nonEmptyTokens(item.toString());
        }
        if (!tokens.isEmpty()) {
            outList.append(formatCommandTokens(tokens));
        }
    }
}

QJsonArray serializeCommandList(const QStringList& commands)
{
    QJsonArray out;
    for (const QString& cmd : commands) {
        const QStringList tokens = nonEmptyTokens(cmd);
        if (tokens.isEmpty()) {
            continue;
        }
        QJsonArray argv;
        for (const QString& tok : tokens) {
            argv.append(tok);
        }
        out.append(argv);
    }
    return out;
}

} // namespace

StartupPageController::StartupPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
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
    if (!isValidEnvVarName(trimmedKey) || value.contains(QChar(u'\0'))) {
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
    if (trimmed.isEmpty() || trimmed.size() > 128 || m_staged.screencastBlockAppIds.contains(trimmed)) {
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
    const State target = m_staged;
    const bool ok = m_store->mutateRoot(
        [&target](QJsonObject& root) {
            QJsonObject stObj = root.value(QLatin1String("startup")).toObject();
            stObj.remove(QLatin1String("exec_once"));
            stObj.remove(QLatin1String("exec"));
            stObj.remove(QLatin1String("env"));

            const QJsonArray onceArr = serializeCommandList(target.execOnce);
            if (onceArr.isEmpty()) {
                stObj.remove(QLatin1String("execOnce"));
            } else {
                stObj.insert(QLatin1String("execOnce"), onceArr);
            }

            const QJsonArray reloadArr = serializeCommandList(target.execOnReload);
            if (reloadArr.isEmpty()) {
                stObj.remove(QLatin1String("execOnReload"));
            } else {
                stObj.insert(QLatin1String("execOnReload"), reloadArr);
            }

            if (target.xdgAutostart) {
                stObj.remove(QLatin1String("xdgAutostart"));
            } else {
                stObj.insert(QLatin1String("xdgAutostart"), false);
            }

            if (target.environment.isEmpty()) {
                stObj.remove(QLatin1String("environment"));
            } else {
                QJsonObject envObj;
                for (auto it = target.environment.cbegin(); it != target.environment.cend(); ++it) {
                    envObj.insert(it.key(), it.value());
                }
                stObj.insert(QLatin1String("environment"), envObj);
            }

            if (stObj.isEmpty()) {
                root.remove(QLatin1String("startup"));
            } else {
                root.insert(QLatin1String("startup"), stObj);
            }

            QJsonObject privObj = root.value(QLatin1String("privacy")).toObject();
            privObj.remove(QLatin1String("blockOutFromScreencast"));
            if (target.screencastBlockAppIds.isEmpty()) {
                privObj.remove(QLatin1String("screencastBlockAppIds"));
            } else {
                QJsonArray blkArr;
                for (const QString& app : target.screencastBlockAppIds) {
                    blkArr.append(app);
                }
                privObj.insert(QLatin1String("screencastBlockAppIds"), blkArr);
            }

            if (privObj.isEmpty()) {
                root.remove(QLatin1String("privacy"));
            } else {
                root.insert(QLatin1String("privacy"), privObj);
            }
        },
        QStringLiteral("startup"), err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void StartupPageController::discard()
{
    State reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void StartupPageController::resetToDefaults()
{
    const State defaults{};
    if (m_staged == defaults) {
        return;
    }
    m_staged = defaults;
    updateDirty();
    Q_EMIT stateChanged();
}

bool StartupPageController::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonObject stObj = root.value(QLatin1String("startup")).toObject();
    parseCommandArray(stObj.contains(QLatin1String("execOnce")) ? stObj.value(QLatin1String("execOnce"))
                                                                : stObj.value(QLatin1String("exec_once")),
                      outState.execOnce);
    parseCommandArray(stObj.contains(QLatin1String("execOnReload")) ? stObj.value(QLatin1String("execOnReload"))
                                                                    : stObj.value(QLatin1String("exec")),
                      outState.execOnReload);
    if (stObj.value(QLatin1String("xdgAutostart")).isBool()) {
        outState.xdgAutostart = stObj.value(QLatin1String("xdgAutostart")).toBool();
    }
    const QJsonValue envVal = stObj.contains(QLatin1String("environment")) ? stObj.value(QLatin1String("environment"))
                                                                           : stObj.value(QLatin1String("env"));
    if (envVal.isObject()) {
        const QJsonObject envObj = envVal.toObject();
        for (auto it = envObj.constBegin(); it != envObj.constEnd(); ++it) {
            const QString key = it.key().trimmed();
            if (isValidEnvVarName(key) && it.value().isString() && !it.value().toString().contains(QChar(u'\0'))) {
                outState.environment.insert(key, it.value().toString());
            }
        }
    }

    const QJsonObject privObj = root.value(QLatin1String("privacy")).toObject();
    const QJsonValue blkVal = privObj.contains(QLatin1String("screencastBlockAppIds"))
        ? privObj.value(QLatin1String("screencastBlockAppIds"))
        : privObj.value(QLatin1String("blockOutFromScreencast"));
    if (blkVal.isArray()) {
        for (const QJsonValue& item : blkVal.toArray()) {
            if (item.isString()) {
                const QString s = item.toString().trimmed();
                if (!s.isEmpty() && s.size() <= 128 && !outState.screencastBlockAppIds.contains(s)) {
                    outState.screencastBlockAppIds.append(s);
                }
            }
        }
    }
    return true;
}

bool StartupPageController::isValidEnvVarName(const QString& name) noexcept
{
    if (name.isEmpty() || name.size() > 128) {
        return false;
    }
    for (qsizetype i = 0; i < name.size(); ++i) {
        const ushort uc = name.at(i).unicode();
        const bool isAlpha = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || uc == '_';
        const bool isDigit = (uc >= '0' && uc <= '9');
        if (i == 0 ? !isAlpha : (!isAlpha && !isDigit)) {
            return false;
        }
    }
    if (name.startsWith(QLatin1String("LD_"))) {
        return false;
    }
    static constexpr QLatin1String kReservedKeys[] = {
        QLatin1String("WAYLAND_DISPLAY"),
        QLatin1String("PHOSPHOR_SOCKET"),
        QLatin1String("PHOSPHOR_PLACEMENT_SOCKET"),
        QLatin1String("XDG_SESSION_TYPE"),
        QLatin1String("DISPLAY"),
        QLatin1String("XAUTHORITY"),
        QLatin1String("XDG_CURRENT_DESKTOP"),
        QLatin1String("XDG_RUNTIME_DIR"),
        QLatin1String("XDG_SESSION_ID"),
        QLatin1String("DBUS_SESSION_BUS_ADDRESS"),
        QLatin1String("QT_QPA_PLATFORM"),
        QLatin1String("XCURSOR_THEME"),
        QLatin1String("XCURSOR_SIZE"),
        QLatin1String("GCONV_PATH"),
        QLatin1String("HOSTALIASES"),
        QLatin1String("BASH_ENV"),
        QLatin1String("ENV"),
        QLatin1String("IFS"),
    };
    for (const QLatin1String reserved : kReservedKeys) {
        if (name == reserved) {
            return false;
        }
    }
    return true;
}

void StartupPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
