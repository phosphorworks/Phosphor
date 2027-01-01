// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QPointer>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * The section `plugins` of config.json, for the tab Plugins of the page Compatibility, and the plugins of a running
 * Phosphor.
 */
class PluginsDomain final : public PhosphorControl::StagingDomain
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
    /// The plugins that Phosphor found, and after them the ones that are off and that it did not find. Each has `id`,
    /// `name` and `error`, which is empty for a plugin without one.
    Q_PROPERTY(QVariantList plugins READ plugins NOTIFY pluginsChanged)
    /// The defaults of the settings, by the names of the properties
    Q_PROPERTY(QVariantMap defaults READ defaults CONSTANT)

public:
    explicit PluginsDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc = nullptr, QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;

    [[nodiscard]] bool enabled() const noexcept;
    void setEnabled(bool enabled);

    [[nodiscard]] QStringList paths() const;
    /// False for an empty path and for one that the list has
    Q_INVOKABLE bool addSearchPath(const QString& path);
    Q_INVOKABLE bool addFolder(const QUrl& folder);
    Q_INVOKABLE bool removeSearchPath(int index);

    [[nodiscard]] QStringList disabled() const;
    Q_INVOKABLE void setPluginDisabled(const QString& pluginId, bool disabled);

    [[nodiscard]] int timeoutMs() const noexcept;
    void setTimeoutMs(int ms);

    [[nodiscard]] int memoryCapMiB() const noexcept;
    void setMemoryCapMiB(int mib);

    [[nodiscard]] int minTimeoutMs() const noexcept;
    [[nodiscard]] int maxTimeoutMs() const noexcept;
    [[nodiscard]] int minMemoryCapMiB() const noexcept;
    [[nodiscard]] int maxMemoryCapMiB() const noexcept;

    [[nodiscard]] QVariantList plugins() const;
    [[nodiscard]] QVariantMap defaults() const;

    void refreshStatus();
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
    void pluginsChanged();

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
    QVariantMap m_defaults;
    /// As the compositor gives them
    QVariantList m_livePlugins;
    quint64 m_statusGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
