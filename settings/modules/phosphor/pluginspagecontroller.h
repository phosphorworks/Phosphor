// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Plugins page (`phosphor:plugins`), editing the `plugins`
 * section of config.json (`enabled`, `paths`, `disabled`, `timeoutMs`,
 * `memoryCapMiB`) and inspecting live Luau plugins via `PluginsIpcTarget`.
 */
class PluginsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool ipcConnected READ isIpcConnected NOTIFY ipcConnectedChanged)
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY valuesChanged)
    Q_PROPERTY(QStringList paths READ paths NOTIFY valuesChanged)
    Q_PROPERTY(QStringList disabled READ disabled NOTIFY valuesChanged)
    Q_PROPERTY(int timeoutMs READ timeoutMs WRITE setTimeoutMs NOTIFY valuesChanged)
    Q_PROPERTY(int memoryCapMiB READ memoryCapMiB WRITE setMemoryCapMiB NOTIFY valuesChanged)
    Q_PROPERTY(int minTimeoutMs READ minTimeoutMs CONSTANT)
    Q_PROPERTY(int maxTimeoutMs READ maxTimeoutMs CONSTANT)
    Q_PROPERTY(int minMemoryCapMiB READ minMemoryCapMiB CONSTANT)
    Q_PROPERTY(int maxMemoryCapMiB READ maxMemoryCapMiB CONSTANT)
    Q_PROPERTY(QVariantList livePlugins READ livePlugins NOTIFY liveStatusChanged)
    Q_PROPERTY(QVariantMap liveStatus READ liveStatus NOTIFY liveStatusChanged)

public:
    PluginsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                          QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;

    [[nodiscard]] bool enabled() const noexcept;
    void setEnabled(bool enabled);

    [[nodiscard]] QStringList paths() const;
    Q_INVOKABLE bool addSearchPath(const QString& path);
    Q_INVOKABLE bool removeSearchPath(int index);

    [[nodiscard]] QStringList disabled() const;
    Q_INVOKABLE bool addDisabledPlugin(const QString& pluginId);
    Q_INVOKABLE bool removeDisabledPlugin(const QString& pluginId);
    Q_INVOKABLE bool isPluginDisabled(const QString& pluginId) const;
    Q_INVOKABLE void setPluginDisabled(const QString& pluginId, bool disabled);

    [[nodiscard]] int timeoutMs() const noexcept;
    void setTimeoutMs(int ms);

    [[nodiscard]] int memoryCapMiB() const noexcept;
    void setMemoryCapMiB(int mib);

    [[nodiscard]] int minTimeoutMs() const noexcept;
    [[nodiscard]] int maxTimeoutMs() const noexcept;
    [[nodiscard]] int minMemoryCapMiB() const noexcept;
    [[nodiscard]] int maxMemoryCapMiB() const noexcept;

    [[nodiscard]] QVariantList livePlugins() const;
    [[nodiscard]] QVariantMap liveStatus() const;

    Q_INVOKABLE void refreshStatus();
    Q_INVOKABLE void reloadPlugins();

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
    struct PluginsState
    {
        bool enabled = true;
        QStringList paths;
        QStringList disabled;
        int timeoutMs = 100;
        int memoryCapMiB = 16;

        bool operator==(const PluginsState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(PluginsState& outState, QString& errorOut) const;
    void setStaged(const PluginsState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    PluginsState m_saved;
    PluginsState m_staged;
    QVariantMap m_liveStatus;
    QVariantList m_livePlugins;
    quint64 m_statusGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
