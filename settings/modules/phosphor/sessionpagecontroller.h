// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;
class StartupDomain;

/**
 * Controller for the Session and power page (`phosphor:session`), editing the
 * `session` section of config.json (`lockCommand`, `lockBeforeSleep`,
 * `idleLockTimeoutSec`, `idleDpmsTimeoutSec`) and exposing live `session.status`.
 * The tabs Startup and Environment edit startup(), which the module registers as a domain of this page.
 */
class SessionPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool ipcConnected READ isIpcConnected NOTIFY ipcConnectedChanged)
    Q_PROPERTY(QString lockCommand READ lockCommand WRITE setLockCommand NOTIFY valuesChanged)
    Q_PROPERTY(bool lockBeforeSleep READ lockBeforeSleep WRITE setLockBeforeSleep NOTIFY valuesChanged)
    Q_PROPERTY(int idleLockTimeoutSec READ idleLockTimeoutSec WRITE setIdleLockTimeoutSec NOTIFY valuesChanged)
    Q_PROPERTY(int idleDpmsTimeoutSec READ idleDpmsTimeoutSec WRITE setIdleDpmsTimeoutSec NOTIFY valuesChanged)
    Q_PROPERTY(bool idleTimesInShell READ idleTimesInShell NOTIFY liveStatusChanged)
    Q_PROPERTY(QVariantMap liveStatus READ liveStatus NOTIFY liveStatusChanged)
    /// The defaults of the settings of this page, by the names of the properties
    Q_PROPERTY(QVariantMap defaults READ defaults CONSTANT)
    Q_PROPERTY(QObject* startup READ startupObject CONSTANT)

public:
    SessionPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                          QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;

    [[nodiscard]] QString lockCommand() const;
    void setLockCommand(const QString& command);

    [[nodiscard]] bool lockBeforeSleep() const noexcept;
    void setLockBeforeSleep(bool enabled);

    [[nodiscard]] int idleLockTimeoutSec() const noexcept;
    void setIdleLockTimeoutSec(int seconds);

    [[nodiscard]] int idleDpmsTimeoutSec() const noexcept;
    void setIdleDpmsTimeoutSec(int seconds);

    /// True when another program claims the idle timers in this session (`session.claimIdle`). This page then hides its
    /// own idle timeout rows and shows the shell extension slot, and a reset keeps the stored values. When no program
    /// claims the idle timers, Phosphor runs them and this page shows its own rows.
    [[nodiscard]] bool idleTimesInShell() const;

    [[nodiscard]] QVariantMap liveStatus() const;

    [[nodiscard]] QVariantMap defaults() const;
    [[nodiscard]] StartupDomain* startup() const noexcept;
    [[nodiscard]] QObject* startupObject() const;

    /// Whether @p text has a program to run
    Q_INVOKABLE bool isCommand(const QString& text) const;
    Q_INVOKABLE void refreshStatus();
    Q_INVOKABLE void lockNow();

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void ipcConnectedChanged();
    void valuesChanged();
    void liveStatusChanged();

private:
    struct SessionState
    {
        QStringList lockCommand{QStringLiteral("lambentctl"), QStringLiteral("call"), QStringLiteral("lock.lock")};
        bool lockBeforeSleep = true;
        int idleLockTimeoutSec = 300;
        int idleDpmsTimeoutSec = 600;

        bool operator==(const SessionState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(SessionState& outState, QString& errorOut) const;
    void setStaged(const SessionState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    SessionState m_saved;
    SessionState m_staged;
    StartupDomain* m_startup = nullptr;
    QVariantMap m_liveStatus;
    quint64 m_statusGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
