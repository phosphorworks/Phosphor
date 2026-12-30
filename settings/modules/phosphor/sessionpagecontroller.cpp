// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sessionpagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinIdleTimeoutSec = 0;
constexpr int kMaxIdleTimeoutSec = 86400;
} // namespace

SessionPageController::SessionPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                             QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    SessionState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            Q_EMIT ipcConnectedChanged();
            if (isIpcConnected()) {
                refreshStatus();
            } else {
                ++m_statusGen;
                if (!m_liveStatus.isEmpty()) {
                    m_liveStatus.clear();
                    Q_EMIT liveStatusChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("session") || target == QLatin1String("config")) {
                        refreshStatus();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshStatus();
        }
    }
}

bool SessionPageController::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

QString SessionPageController::lockCommand() const
{
    return formatCommand(m_staged.lockCommand);
}

void SessionPageController::setLockCommand(const QString& command)
{
    const QStringList rawParts = QProcess::splitCommand(command);
    QStringList parts;
    parts.reserve(rawParts.size());
    for (const QString& p : rawParts) {
        if (!p.isEmpty()) {
            parts.append(p);
        }
    }
    if (parts.isEmpty()) {
        return;
    }
    SessionState next = m_staged;
    next.lockCommand = parts;
    setStaged(next);
}

bool SessionPageController::lockBeforeSleep() const noexcept
{
    return m_staged.lockBeforeSleep;
}

void SessionPageController::setLockBeforeSleep(bool enabled)
{
    SessionState next = m_staged;
    next.lockBeforeSleep = enabled;
    setStaged(next);
}

int SessionPageController::idleLockTimeoutSec() const noexcept
{
    return m_staged.idleLockTimeoutSec;
}

void SessionPageController::setIdleLockTimeoutSec(int seconds)
{
    SessionState next = m_staged;
    next.idleLockTimeoutSec = std::clamp(seconds, kMinIdleTimeoutSec, kMaxIdleTimeoutSec);
    setStaged(next);
}

int SessionPageController::idleDpmsTimeoutSec() const noexcept
{
    return m_staged.idleDpmsTimeoutSec;
}

void SessionPageController::setIdleDpmsTimeoutSec(int seconds)
{
    SessionState next = m_staged;
    next.idleDpmsTimeoutSec = std::clamp(seconds, kMinIdleTimeoutSec, kMaxIdleTimeoutSec);
    setStaged(next);
}

int SessionPageController::minIdleTimeoutSec() const noexcept
{
    return kMinIdleTimeoutSec;
}

int SessionPageController::maxIdleTimeoutSec() const noexcept
{
    return kMaxIdleTimeoutSec;
}

QVariantMap SessionPageController::liveStatus() const
{
    return m_liveStatus;
}

void SessionPageController::refreshStatus()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_statusGen;
    const QPointer<SessionPageController> guard(this);
    m_ipc->call(QStringLiteral("session"), QStringLiteral("status"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->isIpcConnected() || gen != guard->m_statusGen || reply.isError()
                        || !reply.result.isObject()) {
                        return;
                    }
                    const QVariantMap nextMap = reply.result.toObject().toVariantMap();
                    if (guard->m_liveStatus != nextMap) {
                        guard->m_liveStatus = nextMap;
                        Q_EMIT guard->liveStatusChanged();
                    }
                });
}

void SessionPageController::lockNow()
{
    if (!isIpcConnected()) {
        return;
    }
    m_ipc->call(QStringLiteral("session"), QStringLiteral("lock"), {}, {});
}

bool SessionPageController::isDirty() const
{
    return m_dirty;
}

bool SessionPageController::supportsReset() const
{
    return true;
}

void SessionPageController::apply()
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
    const auto write = [](const SessionState& state, QJsonObject& obj) {
        QJsonArray cmdArr;
        for (const QString& arg : state.lockCommand) {
            cmdArr.append(arg);
        }
        obj.insert(QLatin1String("lockCommand"), cmdArr);
        obj.insert(QLatin1String("lockBeforeSleep"), state.lockBeforeSleep);
        obj.insert(QLatin1String("idleLockTimeoutSec"), state.idleLockTimeoutSec);
        obj.insert(QLatin1String("idleDpmsTimeoutSec"), state.idleDpmsTimeoutSec);
    };
    if (!m_store->saveSection(QStringLiteral("session"), m_saved, m_staged, write, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    Q_EMIT applyResult(true, QString());
}

void SessionPageController::discard()
{
    SessionState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void SessionPageController::resetToDefaults()
{
    SessionState defaults;
    if (idleTimesInShell()) {
        defaults.idleLockTimeoutSec = m_staged.idleLockTimeoutSec;
        defaults.idleDpmsTimeoutSec = m_staged.idleDpmsTimeoutSec;
    }
    setStaged(defaults);
}

bool SessionPageController::idleTimesInShell() const
{
    return m_shellHasIdleTimes && m_liveStatus.value(QLatin1String("idleClaimed")).toBool();
}

void SessionPageController::setShellHasIdleTimes(bool hasIdleTimes) noexcept
{
    m_shellHasIdleTimes = hasIdleTimes;
}

bool SessionPageController::loadFromStore(SessionState& outState, QString& errorOut) const
{
    outState = SessionState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("session"), obj, errorOut)) {
        return false;
    }
    const QJsonValue cmdVal = obj.value(QLatin1String("lockCommand"));
    if (cmdVal.isArray()) {
        QStringList args;
        for (const QJsonValue& item : cmdVal.toArray()) {
            const QString s = item.toString();
            if (!s.isEmpty()) {
                args.append(s);
            }
        }
        if (!args.isEmpty()) {
            outState.lockCommand = args;
        }
    } else if (cmdVal.isString()) {
        const QStringList parts = QProcess::splitCommand(cmdVal.toString());
        if (!parts.isEmpty() && !parts.first().isEmpty()) {
            outState.lockCommand = parts;
        }
    }
    if (obj.contains(QLatin1String("lockBeforeSleep"))) {
        outState.lockBeforeSleep = obj.value(QLatin1String("lockBeforeSleep")).toBool(true);
    }
    if (obj.contains(QLatin1String("idleLockTimeoutSec"))) {
        outState.idleLockTimeoutSec = std::clamp(obj.value(QLatin1String("idleLockTimeoutSec")).toInt(300),
                                                 kMinIdleTimeoutSec, kMaxIdleTimeoutSec);
    }
    if (obj.contains(QLatin1String("idleDpmsTimeoutSec"))) {
        outState.idleDpmsTimeoutSec = std::clamp(obj.value(QLatin1String("idleDpmsTimeoutSec")).toInt(600),
                                                 kMinIdleTimeoutSec, kMaxIdleTimeoutSec);
    }
    return true;
}

QString SessionPageController::formatCommand(const QStringList& argv)
{
    QStringList formatted;
    formatted.reserve(argv.size());
    for (const QString& tok : argv) {
        // Match QProcess::splitCommand() quoting rules: backslashes are literal
        // characters, literal double-quotes are encoded as `"""`, and tokens
        // containing whitespace are wrapped in double quotes.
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
            QString quoted;
            quoted.reserve(escaped.size() + 2);
            quoted.append(QLatin1Char('"'));
            quoted.append(escaped);
            quoted.append(QLatin1Char('"'));
            formatted.append(quoted);
        } else {
            formatted.append(escaped);
        }
    }
    return formatted.join(QLatin1Char(' '));
}

void SessionPageController::setStaged(const SessionState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void SessionPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
