// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "nightlightscreensdomain.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QScopeGuard>
#include <QVariantMap>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {

struct OutputEntryIdentity
{
    QString name;
    QString make;
    QString model;
    QString serial;
};

[[nodiscard]] OutputEntryIdentity identityOf(const QJsonObject& obj)
{
    return OutputEntryIdentity{
        .name = obj.value(QLatin1String("name")).toString().trimmed(),
        .make = obj.value(QLatin1String("make")).toString().trimmed(),
        .model = obj.value(QLatin1String("model")).toString().trimmed(),
        .serial = obj.value(QLatin1String("serial")).toString().trimmed(),
    };
}

/// Match an output entry in @p entries using the same precedence as
/// PhosphorConfigManager's findMatchingOutputEntry():
/// 1. EDID match with serial number.
/// 2. EDID make/model match + connector name (no serial).
/// 3. EDID make/model match (no serial).
/// 4. Connector name match (no EDID constraints).
[[nodiscard]] qsizetype findMatchingOutputIndex(const QJsonArray& entries, const QString& name, const QString& make,
                                                const QString& model, const QString& serial)
{
    const auto edidMatches = [&](const OutputEntryIdentity& id) {
        const bool hasEdid = !id.make.isEmpty() || !id.model.isEmpty() || !id.serial.isEmpty();
        if (!hasEdid) {
            return false;
        }
        if (!id.make.isEmpty() && id.make != make) {
            return false;
        }
        if (!id.model.isEmpty() && id.model != model) {
            return false;
        }
        if (!id.serial.isEmpty() && id.serial != serial) {
            return false;
        }
        return true;
    };

    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (!entries.at(i).isObject()) {
            continue;
        }
        const OutputEntryIdentity id = identityOf(entries.at(i).toObject());
        if (!id.serial.isEmpty() && edidMatches(id)) {
            return i;
        }
    }
    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (!entries.at(i).isObject()) {
            continue;
        }
        const OutputEntryIdentity id = identityOf(entries.at(i).toObject());
        if (id.serial.isEmpty() && !id.name.isEmpty() && id.name == name && edidMatches(id)) {
            return i;
        }
    }
    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (!entries.at(i).isObject()) {
            continue;
        }
        const OutputEntryIdentity id = identityOf(entries.at(i).toObject());
        if (id.serial.isEmpty() && edidMatches(id)) {
            return i;
        }
    }
    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (!entries.at(i).isObject()) {
            continue;
        }
        const OutputEntryIdentity id = identityOf(entries.at(i).toObject());
        if (id.make.isEmpty() && id.model.isEmpty() && id.serial.isEmpty() && !id.name.isEmpty() && id.name == name) {
            return i;
        }
    }
    return -1;
}

/// Find the index of the active display profile in @p profiles, or -1 when top-level `outputs` is active.
[[nodiscard]] qsizetype activeProfileIndex(const QJsonObject& root, QJsonArray& outProfiles)
{
    const QString activeName = root.value(QLatin1String("activeDisplayProfile")).toString().trimmed();
    if (activeName.isEmpty() || activeName.size() > 64) {
        return -1;
    }
    outProfiles = root.value(QLatin1String("displayProfiles")).toArray();
    for (qsizetype i = 0; i < outProfiles.size(); ++i) {
        if (!outProfiles.at(i).isObject()) {
            continue;
        }
        const QString name = outProfiles.at(i).toObject().value(QLatin1String("name")).toString().trimmed();
        if (name == activeName) {
            return i;
        }
    }
    return -1;
}

[[nodiscard]] QJsonArray activeOutputsArray(const QJsonObject& root)
{
    QJsonArray profiles;
    const qsizetype profIdx = activeProfileIndex(root, profiles);
    if (profIdx >= 0) {
        return profiles.at(profIdx).toObject().value(QLatin1String("outputs")).toArray();
    }
    return root.value(QLatin1String("outputs")).toArray();
}

} // namespace

NightLightScreensDomain::NightLightScreensDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
    , m_ipc(ipc)
{
    if (m_store) {
        connect(m_store, &PhosphorConfigStore::fileWritten, this, [this](const QString& section) {
            if (m_applying || section == QLatin1String("import") || m_connected.isEmpty()) {
                return;
            }
            QHash<QString, bool> reloaded;
            QString err;
            if (!loadSavedValues(reloaded, err)) {
                return;
            }
            const QVariantList beforeScreens = screens();
            const QVariantMap beforeNightLight = nightLightByScreen();
            m_savedValues = std::move(reloaded);
            pruneStagedOverrides();
            updateDirty();
            if (nightLightByScreen() != beforeNightLight) {
                Q_EMIT nightLightChanged();
            }
            if (screens() != beforeScreens) {
                Q_EMIT screensChanged();
            }
        });
    }

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            if (m_ipc && m_ipc->isConnected()) {
                refreshOutputs();
            } else {
                ++m_outputsRefreshGen;
                if (!m_connected.isEmpty() || !m_stagedOverrides.isEmpty()) {
                    const bool hadScreens = !m_connected.isEmpty();
                    m_connected.clear();
                    m_savedValues.clear();
                    m_stagedOverrides.clear();
                    updateDirty();
                    if (hadScreens) {
                        Q_EMIT screenNamesChanged();
                    }
                    Q_EMIT nightLightChanged();
                    Q_EMIT screensChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("outputs") || target == QLatin1String("config")) {
                        refreshOutputs();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshOutputs();
        }
    }
}

QVariantList NightLightScreensDomain::screens() const
{
    QVariantList result;
    result.reserve(m_connected.size());
    for (const ConnectedScreen& screen : m_connected) {
        QVariantMap map;
        map.insert(QStringLiteral("name"), screen.name);
        map.insert(QStringLiteral("nightLight"), effectiveNightLight(screen.name));
        if (!screen.make.isEmpty()) {
            map.insert(QStringLiteral("make"), screen.make);
        }
        if (!screen.model.isEmpty()) {
            map.insert(QStringLiteral("model"), screen.model);
        }
        if (!screen.serial.isEmpty()) {
            map.insert(QStringLiteral("serial"), screen.serial);
        }
        result.append(map);
    }
    return result;
}

QStringList NightLightScreensDomain::screenNames() const
{
    QStringList names;
    names.reserve(m_connected.size());
    for (const ConnectedScreen& screen : m_connected) {
        names.append(screen.name);
    }
    return names;
}

QVariantMap NightLightScreensDomain::nightLightByScreen() const
{
    QVariantMap map;
    for (const ConnectedScreen& screen : m_connected) {
        map.insert(screen.name, effectiveNightLight(screen.name));
    }
    return map;
}

bool NightLightScreensDomain::hasScreens() const noexcept
{
    return !m_connected.isEmpty();
}

void NightLightScreensDomain::setScreenNightLight(const QString& name, bool enabled)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }
    const bool known = std::ranges::any_of(m_connected, [&](const ConnectedScreen& s) {
        return s.name == trimmed;
    });
    if (!known) {
        return;
    }

    const bool current = effectiveNightLight(trimmed);
    const bool saved = m_savedValues.value(trimmed, true);
    if (enabled == saved) {
        m_stagedOverrides.remove(trimmed);
    } else {
        m_stagedOverrides.insert(trimmed, enabled);
    }
    updateDirty();
    if (current != enabled) {
        Q_EMIT nightLightChanged();
        Q_EMIT screensChanged();
    }
}

void NightLightScreensDomain::refreshOutputs()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_outputsRefreshGen;
    const QPointer<NightLightScreensDomain> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("list"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->m_ipc || !guard->m_ipc->isConnected() || gen != guard->m_outputsRefreshGen
                        || reply.isError() || !reply.result.isArray()) {
                        return;
                    }
                    guard->setConnectedOutputs(reply.result.toArray().toVariantList());
                });
}

void NightLightScreensDomain::setConnectedOutputs(const QVariantList& outputs)
{
    QList<ConnectedScreen> parsed;
    parsed.reserve(outputs.size());
    for (const QVariant& item : outputs) {
        const QVariantMap map = item.toMap();
        const QString name = map.value(QLatin1String("name")).toString().trimmed();
        if (name.isEmpty()) {
            continue;
        }
        const bool duplicate = std::ranges::any_of(parsed, [&](const ConnectedScreen& existing) {
            return existing.name == name;
        });
        if (duplicate) {
            continue;
        }
        parsed.append(ConnectedScreen{
            .name = name,
            .make = map.value(QLatin1String("make")).toString().trimmed(),
            .model = map.value(QLatin1String("model")).toString().trimmed(),
            .serial = map.value(QLatin1String("serial")).toString().trimmed(),
            .liveNightLight = map.value(QLatin1String("nightLight"), true).toBool(),
        });
    }

    const QVariantList before = screens();
    const QStringList beforeNames = screenNames();
    const QVariantMap beforeNightLight = nightLightByScreen();
    m_connected = std::move(parsed);

    QHash<QString, bool> reloaded;
    QString err;
    if (loadSavedValues(reloaded, err)) {
        m_savedValues = std::move(reloaded);
    } else {
        m_savedValues.clear();
        for (const ConnectedScreen& screen : std::as_const(m_connected)) {
            m_savedValues.insert(screen.name, screen.liveNightLight);
        }
    }

    pruneStagedOverrides();
    updateDirty();

    if (screenNames() != beforeNames) {
        Q_EMIT screenNamesChanged();
    }
    if (nightLightByScreen() != beforeNightLight) {
        Q_EMIT nightLightChanged();
    }
    if (screens() != before) {
        Q_EMIT screensChanged();
    }
}

bool NightLightScreensDomain::isDirty() const
{
    return m_dirty;
}

bool NightLightScreensDomain::supportsReset() const
{
    return true;
}

void NightLightScreensDomain::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    m_applying = true;
    const auto resetApplying = qScopeGuard([this] {
        m_applying = false;
    });

    QString err;
    const bool ok = m_store->mutateRoot(
        [this](QJsonObject& root) {
            QJsonArray profiles;
            const qsizetype profIdx = activeProfileIndex(root, profiles);
            QJsonArray outputsArr = profIdx >= 0
                ? profiles.at(profIdx).toObject().value(QLatin1String("outputs")).toArray()
                : root.value(QLatin1String("outputs")).toArray();

            for (const ConnectedScreen& screen : std::as_const(m_connected)) {
                const auto overrideIt = m_stagedOverrides.constFind(screen.name);
                if (overrideIt == m_stagedOverrides.cend()) {
                    continue;
                }
                const bool targetNightLight = overrideIt.value();
                qsizetype matchIdx =
                    findMatchingOutputIndex(outputsArr, screen.name, screen.make, screen.model, screen.serial);
                bool matchedSiblingEdid = false;
                if (matchIdx >= 0) {
                    const OutputEntryIdentity matchedId = identityOf(outputsArr.at(matchIdx).toObject());
                    if (matchedId.serial.isEmpty() && !matchedId.name.isEmpty() && matchedId.name != screen.name) {
                        const bool belongsToConnectedSibling =
                            std::ranges::any_of(m_connected, [&](const ConnectedScreen& other) {
                                return other.name == matchedId.name;
                            });
                        if (belongsToConnectedSibling) {
                            matchedSiblingEdid = true;
                            matchIdx = -1;
                        }
                    }
                }
                if (matchIdx >= 0) {
                    QJsonObject existing = outputsArr.at(matchIdx).toObject();
                    existing.insert(QStringLiteral("nightLight"), targetNightLight);
                    outputsArr.replace(matchIdx, existing);
                } else {
                    QJsonObject shortEntry;
                    shortEntry.insert(QStringLiteral("name"), screen.name);
                    const bool hasUniqueSerial = !screen.serial.isEmpty() && !isSerialShared(screen);
                    const bool writeConnectorOnly =
                        !hasUniqueSerial && !matchedSiblingEdid && isMakeModelShared(screen);
                    if (!writeConnectorOnly) {
                        if (!screen.make.isEmpty()) {
                            shortEntry.insert(QStringLiteral("make"), screen.make);
                        }
                        if (!screen.model.isEmpty()) {
                            shortEntry.insert(QStringLiteral("model"), screen.model);
                        }
                        if (hasUniqueSerial) {
                            shortEntry.insert(QStringLiteral("serial"), screen.serial);
                        }
                    }
                    shortEntry.insert(QStringLiteral("nightLight"), targetNightLight);
                    outputsArr.append(shortEntry);
                }
            }

            if (profIdx >= 0) {
                QJsonObject profObj = profiles.at(profIdx).toObject();
                profObj.insert(QStringLiteral("outputs"), outputsArr);
                profiles.replace(profIdx, profObj);
                root.insert(QStringLiteral("displayProfiles"), profiles);
            } else {
                root.insert(QStringLiteral("outputs"), outputsArr);
            }
        },
        QStringLiteral("outputs"), err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    const QVariantList beforeScreens = screens();
    const QVariantMap beforeNightLight = nightLightByScreen();
    for (auto it = m_stagedOverrides.cbegin(); it != m_stagedOverrides.cend(); ++it) {
        m_savedValues.insert(it.key(), it.value());
    }
    m_stagedOverrides.clear();

    QHash<QString, bool> reloaded;
    QString reloadErr;
    if (loadSavedValues(reloaded, reloadErr)) {
        m_savedValues = std::move(reloaded);
    }
    updateDirty();
    if (nightLightByScreen() != beforeNightLight) {
        Q_EMIT nightLightChanged();
    }
    if (screens() != beforeScreens) {
        Q_EMIT screensChanged();
    }
    Q_EMIT applyResult(true, QString());
}

void NightLightScreensDomain::discard()
{
    QHash<QString, bool> reloaded;
    QString err;
    if (!loadSavedValues(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const QVariantList before = screens();
    const QVariantMap beforeNightLight = nightLightByScreen();
    m_savedValues = std::move(reloaded);
    m_stagedOverrides.clear();
    updateDirty();
    if (nightLightByScreen() != beforeNightLight) {
        Q_EMIT nightLightChanged();
    }
    if (screens() != before) {
        Q_EMIT screensChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void NightLightScreensDomain::resetToDefaults()
{
    const QVariantList before = screens();
    const QVariantMap beforeNightLight = nightLightByScreen();
    m_stagedOverrides.clear();
    for (const ConnectedScreen& screen : std::as_const(m_connected)) {
        if (m_savedValues.value(screen.name, true) != true) {
            m_stagedOverrides.insert(screen.name, true);
        }
    }
    updateDirty();
    if (nightLightByScreen() != beforeNightLight) {
        Q_EMIT nightLightChanged();
    }
    if (screens() != before) {
        Q_EMIT screensChanged();
    }
}

bool NightLightScreensDomain::loadSavedValues(QHash<QString, bool>& outSaved, QString& errorOut) const
{
    outSaved.clear();
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonArray outputsArr = activeOutputsArray(root);
    for (const ConnectedScreen& screen : m_connected) {
        const qsizetype matchIdx =
            findMatchingOutputIndex(outputsArr, screen.name, screen.make, screen.model, screen.serial);
        if (matchIdx >= 0) {
            const QJsonObject obj = outputsArr.at(matchIdx).toObject();
            const QJsonValue nlVal = obj.value(QLatin1String("nightLight"));
            outSaved.insert(screen.name, nlVal.isBool() ? nlVal.toBool() : true);
        } else {
            outSaved.insert(screen.name, screen.liveNightLight);
        }
    }
    return true;
}

bool NightLightScreensDomain::effectiveNightLight(const QString& name) const
{
    if (const auto it = m_stagedOverrides.constFind(name); it != m_stagedOverrides.cend()) {
        return it.value();
    }
    return m_savedValues.value(name, true);
}

bool NightLightScreensDomain::isSerialShared(const ConnectedScreen& screen) const
{
    if (screen.serial.isEmpty()) {
        return false;
    }
    return std::ranges::any_of(m_connected, [&](const ConnectedScreen& other) {
        return other.name != screen.name && other.make == screen.make && other.model == screen.model
            && other.serial == screen.serial;
    });
}

bool NightLightScreensDomain::isMakeModelShared(const ConnectedScreen& screen) const
{
    if (screen.make.isEmpty() && screen.model.isEmpty()) {
        return false;
    }
    return std::ranges::any_of(m_connected, [&](const ConnectedScreen& other) {
        return other.name != screen.name && other.make == screen.make && other.model == screen.model;
    });
}

void NightLightScreensDomain::pruneStagedOverrides()
{
    for (auto it = m_stagedOverrides.begin(); it != m_stagedOverrides.end();) {
        const bool connected = std::ranges::any_of(m_connected, [&](const ConnectedScreen& s) {
            return s.name == it.key();
        });
        if (!connected || m_savedValues.value(it.key(), true) == it.value()) {
            it = m_stagedOverrides.erase(it);
        } else {
            ++it;
        }
    }
}

void NightLightScreensDomain::updateDirty()
{
    const bool nextDirty = !m_stagedOverrides.isEmpty();
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
