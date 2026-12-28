// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <config/PhosphorConfig.h>
#include <core/Handle.h>

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace PhosphorScripting {
class LuauEngine;
class LuauWatchdog;
} // namespace PhosphorScripting

namespace Phosphor {

class Compositor;

struct PluginInfo
{
    QString id;
    QString name;
    QString version;
    QString description;
    QString author;
    QString path;
    QStringList hooks;
    bool enabled = false;
    bool autoDisabled = false;
    std::uint64_t callCount = 0;
    std::uint64_t errorCount = 0;
    std::uint64_t timeoutCount = 0;
    std::uint32_t consecutiveTimeouts = 0;
    std::uint64_t rejectedActionCount = 0;
    QString lastError;
    std::size_t memoryUsedBytes = 0;
    std::size_t peakMemoryBytes = 0;

    [[nodiscard]] QVariantMap toVariantMap() const;
};

/// Why an action of a plugin did not run.
enum class PluginInvokeFailure : std::uint8_t {
    Call, ///< The script had an error, or it took too long.
    PluginsOff, ///< The configuration turns all plugins off.
    UnknownPlugin,
    PluginOff,
    BadActionName,
    NoActions, ///< The plugin has no onAction.
};

struct PluginInvokeResult
{
    bool ok = false;
    PluginInvokeFailure failure = PluginInvokeFailure::Call; ///< Only when ok is false
    int appliedActions = 0;
    int rejectedActions = 0;
    QString error;
    QVariant result;

    [[nodiscard]] QVariantMap toVariantMap() const;
};

/**
 * @brief Qt-boundary host for sandboxed Luau compositor plugins (Phase 13d).
 *
 * Each loaded plugin runs in its own isolated PhosphorScripting::LuauEngine
 * with a shared LuauWatchdog (ThreadCpu clock) and per-plugin memory ceiling.
 * Scripts never receive direct compositor pointers. They return declarative
 * action tables that PluginHost validates before applying to Compositor.
 */
class PluginHost final : public QObject
{
    Q_OBJECT

public:
    static constexpr std::size_t kMaxScriptSizeBytes = 512u * 1024u;
    static constexpr int kMaxActionsPerCall = 64;
    static constexpr int kMaxMetaStringLen = 256;
    static constexpr int kMaxPluginIdLen = 64;
    static constexpr int kMaxLogMessageLen = 512;
    static constexpr std::uint32_t kMaxConsecutiveTimeouts = 3;

    explicit PluginHost(Compositor* compositor, QObject* parent = nullptr);
    ~PluginHost() override;

    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    /// Sets what describes the parts of the split outputs of a workspace for the plugins.
    void setPartsProvider(std::function<QVariantList(WorkspaceId)> provider);

    [[nodiscard]] static QString defaultPluginDirectory();

    /// Apply configuration and reload plugins from configured directories.
    void applyConfig(const PluginsConfig& config);
    [[nodiscard]] Compositor* compositor() const noexcept
    {
        return m_compositor;
    }

    [[nodiscard]] const PluginsConfig& config() const noexcept
    {
        return m_config;
    }

    /// Clear all loaded plugins and scan default + configured plugin directories.
    void reloadAll();

    /// Unload all currently loaded plugins cleanly (invoking onUnload for enabled ones).
    void unloadAll();

    /// Load one plugin from a file on disk. Returns false and sets @p error on failure.
    bool loadPluginFile(const QString& filePath, QString* error = nullptr);

    /// Load one plugin from UTF-8 Luau source (primarily for tests and embedded fixtures).
    bool loadPluginSource(const QString& fallbackId, const QByteArray& source, const QString& originPath = {},
                          QString* error = nullptr);

    bool unloadPlugin(const QString& pluginId);
    bool enablePlugin(const QString& pluginId, QString* error = nullptr);
    bool disablePlugin(const QString& pluginId, QString* error = nullptr);

    /// Invoke a plugin's onAction(actionName, args, context) hook directly (e.g. via IPC).
    [[nodiscard]] PluginInvokeResult invokeAction(const QString& pluginId, const QString& actionName,
                                                  const QVariantMap& args = {});

    [[nodiscard]] QList<PluginInfo> plugins() const;
    [[nodiscard]] bool hasPlugin(const QString& pluginId) const;
    [[nodiscard]] QVariantMap statusVariantMap() const;
    [[nodiscard]] QVariantList listVariantList() const;

    /// Effective list of directories scanned by reloadAll().
    [[nodiscard]] QStringList searchPaths() const;

Q_SIGNALS:
    void changed();
    void logMessage(const QString& pluginId, const QString& message);

private:
    struct LoadedPlugin
    {
        PluginInfo info;
        std::unique_ptr<PhosphorScripting::LuauEngine> engine;
        int moduleHandle = -1;
    };

    static void handleOutputAdded(void* userData, OutputId id);
    static void handleOutputRemoved(void* userData, OutputId id, std::string_view name);
    static void handleViewMapped(void* userData, ViewId id);
    static void handleViewUnmapped(void* userData, ViewId id);
    static void handleViewDestroyed(void* userData, ViewId id, bool wasMapped);
    static void handleViewFocusChanged(void* userData, ViewId id);
    static void handleViewMetadataChanged(void* userData, ViewId id);
    static void handleWorkspaceChanged(void* userData, WorkspaceId activeWorkspace);
    static void handleOutputProfileChanged(void* userData, OutputId id);
    static void handleTagChanged(void* userData, OutputId output);
    static void handleTabGroupChanged(void* userData);
    static void handleScratchpadChanged(void* userData, std::string_view name, bool visible);

    [[nodiscard]] bool reloadAllInternal();
    bool loadPluginFileInternal(const QString& filePath, const QString& explicitFallbackId, QString* error);
    [[nodiscard]] bool hasEnabledHook(const QString& hookName) const noexcept;
    void dispatchHook(const QString& hookName, const QVariantList& args);
    PluginInvokeResult callPluginHook(const std::shared_ptr<LoadedPlugin>& plugin, const QString& hookName,
                                      const QVariantList& args);
    void applyReturnedActions(const std::shared_ptr<LoadedPlugin>& plugin, const QVariant& returnedValue,
                              int& outApplied, int& outRejected);
    bool executeSingleAction(const std::shared_ptr<LoadedPlugin>& plugin, const QVariantMap& action,
                             QString* rejectReason);

    [[nodiscard]] QVariantMap buildContextMap() const;
    [[nodiscard]] QVariantMap buildCompositorSnapshot() const;
    [[nodiscard]] QVariantMap buildViewSnapshot(ViewId id) const;
    [[nodiscard]] QVariantMap buildWorkspaceSnapshot(WorkspaceId id) const;
    [[nodiscard]] QVariantMap buildOutputSnapshot(OutputId id) const;
    [[nodiscard]] QVariantList buildTabGroupsSnapshot() const;
    [[nodiscard]] QVariantList buildPortalsSnapshot() const;
    [[nodiscard]] QVariantList buildScratchpadsSnapshot() const;

    [[nodiscard]] std::shared_ptr<LoadedPlugin> findPlugin(const QString& pluginId) const;
    void refreshMemoryStats(LoadedPlugin& plugin) const;
    void notifyChanged();

    Compositor* m_compositor = nullptr;
    std::function<QVariantList(WorkspaceId)> m_parts;
    PluginsConfig m_config{};
    std::shared_ptr<PhosphorScripting::LuauWatchdog> m_watchdog;
    QByteArray m_preludeSource;
    std::vector<std::shared_ptr<LoadedPlugin>> m_plugins;
    ViewId m_closingView;
    int m_dispatchDepth = 0;
    bool m_observerAttached = false;
    bool m_suppressChangedSignals = false;
};

} // namespace Phosphor
