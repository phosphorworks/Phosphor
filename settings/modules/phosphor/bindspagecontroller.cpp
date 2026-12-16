// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bindspagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QVariantMap>

namespace Phosphor::ControlModule {

namespace {

bool isModifierToken(const QString& lower)
{
    return lower == QLatin1String("shift") || lower == QLatin1String("ctrl") || lower == QLatin1String("control")
        || lower == QLatin1String("alt") || lower == QLatin1String("mod1") || lower == QLatin1String("super")
        || lower == QLatin1String("meta") || lower == QLatin1String("logo") || lower == QLatin1String("mod4");
}

QStringList nonEmptyCommandTokens(const QString& command)
{
    QStringList result;
    const QStringList split = QProcess::splitCommand(command);
    for (const QString& tok : split) {
        if (!tok.isEmpty()) {
            result.append(tok);
        }
    }
    return result;
}

} // namespace

BindsPageController::BindsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                         QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    QList<BindEntry> initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            if (!m_ipc.isNull() && m_ipc->isConnected()) {
                refreshLiveBinds();
            } else {
                ++m_liveBindsGen;
                if (!m_liveBinds.isEmpty()) {
                    m_liveBinds.clear();
                    Q_EMIT liveBindsChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("binds") || target == QLatin1String("config")) {
                        refreshLiveBinds();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshLiveBinds();
        }
    }
}

QVariantList BindsPageController::binds() const
{
    return toVariantList(m_staged);
}

QVariantList BindsPageController::liveBinds() const
{
    return m_liveBinds;
}

bool BindsPageController::addBind(const QString& combo, const QString& command)
{
    const QString trimmedCombo = combo.trimmed();
    const QString trimmedCmd = command.trimmed();
    if (!isValidKeyCombo(trimmedCombo) || nonEmptyCommandTokens(trimmedCmd).isEmpty()) {
        return false;
    }
    QList<BindEntry> next = m_staged;
    BindEntry entry;
    entry.id = generateUniqueId(next);
    entry.combo = trimmedCombo;
    entry.command = trimmedCmd;
    next.append(entry);
    setStaged(next);
    return true;
}

bool BindsPageController::updateBind(int index, const QString& combo, const QString& command)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    const QString trimmedCombo = combo.trimmed();
    const QString trimmedCmd = command.trimmed();
    if (!isValidKeyCombo(trimmedCombo) || nonEmptyCommandTokens(trimmedCmd).isEmpty()) {
        return false;
    }
    QList<BindEntry> next = m_staged;
    next[index].combo = trimmedCombo;
    next[index].command = trimmedCmd;
    setStaged(next);
    return true;
}

bool BindsPageController::removeBind(int index)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    QList<BindEntry> next = m_staged;
    next.removeAt(index);
    setStaged(next);
    return true;
}

void BindsPageController::refreshLiveBinds()
{
    if (m_ipc.isNull() || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_liveBindsGen;
    const QPointer<BindsPageController> guard(this);
    m_ipc->call(QStringLiteral("binds"), QStringLiteral("list"), {}, [guard, gen](const PhosphorIpc::IpcReply& reply) {
        if (!guard || guard->m_ipc.isNull() || !guard->m_ipc->isConnected() || gen != guard->m_liveBindsGen
            || reply.isError() || !reply.result.isArray()) {
            return;
        }
        const QVariantList nextList = reply.result.toArray().toVariantList();
        if (guard->m_liveBinds != nextList) {
            guard->m_liveBinds = nextList;
            Q_EMIT guard->liveBindsChanged();
        }
    });
}

bool BindsPageController::isDirty() const
{
    return m_dirty;
}

bool BindsPageController::supportsReset() const
{
    return true;
}

void BindsPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QJsonArray arr;
    for (int i = 0; i < m_staged.size(); ++i) {
        const BindEntry& entry = m_staged.at(i);
        QJsonObject obj = entry.rawObject;
        obj.insert(QLatin1String("id"), entry.id.isEmpty() ? QStringLiteral("config-bind-%1").arg(i) : entry.id);
        obj.insert(QLatin1String("combo"), entry.combo);
        const QStringList argv = nonEmptyCommandTokens(entry.command);
        QJsonArray cmdArr;
        for (const QString& tok : argv) {
            cmdArr.append(tok);
        }
        obj.insert(QLatin1String("command"), cmdArr);
        arr.append(obj);
    }

    QString err;
    if (!m_store->writeSectionArray(QStringLiteral("binds"), arr, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(true);
    Q_EMIT applyResult(true, QString());
}

void BindsPageController::discard()
{
    QList<BindEntry> reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void BindsPageController::resetToDefaults()
{
    setStaged({});
}

bool BindsPageController::loadFromStore(QList<BindEntry>& outEntries, QString& errorOut) const
{
    outEntries.clear();
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonArray arr;
    if (!m_store->readSectionArray(QStringLiteral("binds"), arr, errorOut)) {
        return false;
    }
    for (int i = 0; i < arr.size(); ++i) {
        if (!arr.at(i).isObject()) {
            continue;
        }
        const QJsonObject obj = arr.at(i).toObject();
        const QString combo = obj.value(QLatin1String("combo")).toString().trimmed();
        QString command;
        const QJsonValue cmdVal = obj.value(QLatin1String("command"));
        if (cmdVal.isArray()) {
            QStringList parts;
            for (const QJsonValue& tok : cmdVal.toArray()) {
                const QString s = tok.toString();
                if (!s.isEmpty()) {
                    parts.append(s);
                }
            }
            command = formatCommandTokens(parts);
        } else if (cmdVal.isString()) {
            command = cmdVal.toString().trimmed();
        }
        if (combo.isEmpty() || command.isEmpty()) {
            continue;
        }
        BindEntry entry;
        entry.id = obj.value(QLatin1String("id")).toString();
        if (entry.id.isEmpty()) {
            entry.id = QStringLiteral("config-bind-%1").arg(i);
        }
        entry.combo = combo;
        entry.command = command;
        entry.rawObject = obj;
        outEntries.append(entry);
    }
    return true;
}

QVariantList BindsPageController::toVariantList(const QList<BindEntry>& entries) const
{
    QVariantList out;
    out.reserve(entries.size());
    for (const BindEntry& e : entries) {
        QVariantMap map;
        map.insert(QStringLiteral("id"), e.id);
        map.insert(QStringLiteral("combo"), e.combo);
        map.insert(QStringLiteral("command"), e.command);
        out.append(map);
    }
    return out;
}

QString BindsPageController::generateUniqueId(const QList<BindEntry>& entries)
{
    QSet<QString> used;
    used.reserve(entries.size());
    for (const BindEntry& entry : entries) {
        used.insert(entry.id);
    }
    for (int n = 1;; ++n) {
        const QString candidate = QStringLiteral("bind-%1").arg(n);
        if (!used.contains(candidate)) {
            return candidate;
        }
    }
}

bool BindsPageController::isValidKeyCombo(const QString& combo)
{
    const QString trimmed = combo.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    const QStringList rawParts = trimmed.split(QLatin1Char('+'));
    if (rawParts.isEmpty()) {
        return false;
    }
    for (qsizetype i = 0; i < rawParts.size(); ++i) {
        const QString part = rawParts.at(i).trimmed();
        if (part.isEmpty()) {
            return false;
        }
        if (i + 1 < rawParts.size()) {
            if (!isModifierToken(part.toLower())) {
                return false;
            }
        } else {
            if (part.size() >= 64) {
                return false;
            }
            for (const QChar ch : part) {
                if (ch.isSpace() || !ch.isPrint()) {
                    return false;
                }
            }
        }
    }
    return true;
}

QString BindsPageController::formatCommandTokens(const QStringList& tokens)
{
    QStringList formatted;
    formatted.reserve(tokens.size());
    for (const QString& tok : tokens) {
        // Match QProcess::splitCommand() quoting rules: backslashes are
        // literal characters, literal double-quotes are encoded as `"""`, and
        // tokens containing whitespace are wrapped in double quotes.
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

void BindsPageController::setStaged(const QList<BindEntry>& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT bindsChanged();
}

void BindsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
