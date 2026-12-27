// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <config/ConfigFileFingerprint.h>

#include <PhosphorFsLoader/WatchedFileSet.h>

#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <functional>

namespace Phosphor {

/// The state of the session lock, as the config watcher needs it.
enum class ConfigWatchLock : unsigned char {
    Unlocked,
    /// The session is locked, but the lock client has no confirmation yet. This state can end without a call of
    /// ConfigFileWatcher::onSessionLockedChanged().
    Locking,
    Locked,
};

/// What the watcher asks and calls. All five functions are necessary.
struct ConfigFileWatcherHooks
{
    /// The value of configWatchReload.
    std::function<bool()> enabled;
    /// While configWatchReload is off: the changed file turns it on again (PhosphorConfigManager::fileTurnsWatchOn()).
    std::function<bool()> turnsOn;
    std::function<ConfigWatchLock()> lock;
    /// The fingerprint that the last load took before it read the file (PhosphorConfigManager::loadedFingerprint()).
    std::function<ConfigFileFingerprint()> loaded;
    /// Reload the config. The reload calls ConfigFileWatcher::onLoaded().
    std::function<void()> reload;
};

/**
 * @brief Reloads the config file after it changes.
 *
 * It watches the file, its symlink chain, and its ancestor directories through `WatchedFileSet`. It reloads
 * ReloadDelay after the last change, and only when the fingerprint of the file differs from the loaded one. It never
 * reloads while the session is locked. After the unlock, it compares the fingerprints again. While configWatchReload is
 * off, it reloads only a file that turns it on again.
 *
 * It keeps no fingerprint of its own. A write during a load, or between the first load and the constructor, gives a
 * file that differs from the loaded fingerprint, and so one more reload.
 */
class ConfigFileWatcher final : public QObject
{
    Q_OBJECT

public:
    static constexpr std::chrono::milliseconds ReloadDelay{150};

    ConfigFileWatcher(const QString& path, ConfigFileWatcherHooks hooks, QObject* parent = nullptr);
    ~ConfigFileWatcher() override = default;

    /// Call it after each load.
    void onLoaded();
    /// Call it when the session locks or unlocks.
    void onSessionLockedChanged(bool locked);
    /// Never reload again. Call it before the objects that the hooks use go away.
    void stop();

private:
    void onReloadDelayElapsed();
    void scheduleReloadIfChanged();
    [[nodiscard]] bool isReloadNeeded() const;

    QString m_path;
    ConfigFileWatcherHooks m_hooks;
    PhosphorFsLoader::WatchedFileSet m_watcher;
    QTimer m_delay;
    bool m_stopped = false;
};

} // namespace Phosphor
