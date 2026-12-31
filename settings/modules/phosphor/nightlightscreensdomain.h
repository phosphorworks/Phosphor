// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QHash>
#include <QList>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Dedicated StagingDomain for the `nightLightScreens` extension
 * (`lambent:night-light`, slot `screens` v1).
 *
 * Lists connected outputs from `outputs.list`, stages per-screen `nightLight`
 * toggles without immediate IPC side effects, and writes only the `nightLight`
 * field of each changed output into Phosphor's configuration on apply().
 */
class NightLightScreensDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(QVariantList screens READ screens NOTIFY screensChanged)
    Q_PROPERTY(QStringList screenNames READ screenNames NOTIFY screenNamesChanged)
    Q_PROPERTY(QVariantMap nightLightByScreen READ nightLightByScreen NOTIFY nightLightChanged)
    Q_PROPERTY(bool hasScreens READ hasScreens NOTIFY screenNamesChanged)

public:
    NightLightScreensDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc, QObject* parent = nullptr);

    [[nodiscard]] QVariantList screens() const;
    [[nodiscard]] QStringList screenNames() const;
    [[nodiscard]] QVariantMap nightLightByScreen() const;
    [[nodiscard]] bool hasScreens() const noexcept;

    Q_INVOKABLE void setScreenNightLight(const QString& name, bool enabled);
    Q_INVOKABLE void refreshOutputs();

    /// Replace the known connected outputs list (used by IPC refresh and tests).
    void setConnectedOutputs(const QVariantList& outputs);

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void screensChanged();
    void screenNamesChanged();
    void nightLightChanged();

private:
    struct ConnectedScreen
    {
        QString name;
        QString make;
        QString model;
        QString serial;
        bool liveNightLight = true;

        bool operator==(const ConnectedScreen& other) const = default;
    };

    [[nodiscard]] bool loadSavedValues(QHash<QString, bool>& outSaved, QString& errorOut) const;
    [[nodiscard]] bool effectiveNightLight(const QString& name) const;
    [[nodiscard]] bool isSerialShared(const ConnectedScreen& screen) const;
    [[nodiscard]] bool isMakeModelShared(const ConnectedScreen& screen) const;
    void pruneStagedOverrides();
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    QList<ConnectedScreen> m_connected;
    QHash<QString, bool> m_savedValues;
    QHash<QString, bool> m_stagedOverrides;
    quint64 m_outputsRefreshGen = 0;
    bool m_dirty = false;
    bool m_applying = false;
};

} // namespace Phosphor::ControlModule
