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

/**
 * Controller for the Session and power page (`phosphor:session`), editing the
 * `session` section of config.json (`lockCommand`, `lockBeforeSleep`,
 * `idleLockTimeoutSec`, `idleDpmsTimeoutSec`) and exposing live `session.status`.
 */
class SessionPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool ipcConnected READ isIpcConnected NOTIFY ipcConnectedChanged)
    Q_PROPERTY(QString lockCommand READ lockCommand WRITE setLockCommand NOTIFY valuesChanged)
    Q_PROPERTY(bool lockBeforeSleep READ lockBeforeSleep WRITE setLockBeforeSleep NOTIFY valuesChanged)
    Q_PROPERTY(int idleLockTimeoutSec READ idleLockTimeoutSec WRITE setIdleLockTimeoutSec NOTIFY valuesChanged)
    Q_PROPERTY(int idleDpmsTimeoutSec READ idleDpmsTimeoutSec WRITE setIdleDpmsTimeoutSec NOTIFY valuesChanged)
    Q_PROPERTY(int minIdleTimeoutSec READ minIdleTimeoutSec CONSTANT)
    Q_PROPERTY(int maxIdleTimeoutSec READ maxIdleTimeoutSec CONSTANT)
    Q_PROPERTY(bool idleTimesInShell READ idleTimesInShell NOTIFY liveStatusChanged)
    Q_PROPERTY(QVariantMap liveStatus READ liveStatus NOTIFY liveStatusChanged)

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

    [[nodiscard]] int minIdleTimeoutSec() const noexcept;
    [[nodiscard]] int maxIdleTimeoutSec() const noexcept;

    /// True when the desktop shell has a page for the idle times and a program runs them in this session. This page
    /// then does not show its own two, and a reset keeps them. When nobody claims the idle times, those of Phosphor
    /// run, so the page shows them.
    [[nodiscard]] bool idleTimesInShell() const;
    /// The settings module of the shell is there. Set it before the page loads.
    void setShellHasIdleTimes(bool hasIdleTimes) noexcept;

    [[nodiscard]] QVariantMap liveStatus() const;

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
    [[nodiscard]] static QString formatCommand(const QStringList& argv);
    void setStaged(const SessionState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    SessionState m_saved;
    SessionState m_staged;
    QVariantMap m_liveStatus;
    quint64 m_statusGen = 0;
    bool m_dirty = false;
    bool m_shellHasIdleTimes = false;
};

} // namespace Phosphor::ControlModule
