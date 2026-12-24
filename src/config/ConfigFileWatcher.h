// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <ctime>
#include <functional>
#include <sys/types.h>

namespace Phosphor {

/// The stat data that tells one version of the config file from another.
struct ConfigFileFingerprint
{
    bool exists = false;
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    time_t mtimeSec = 0;
    long mtimeNsec = 0;

    bool operator==(const ConfigFileFingerprint&) const noexcept = default;

    /// The fingerprint of the file at @p path now. A missing file and an empty path give the default value.
    [[nodiscard]] static ConfigFileFingerprint read(const QString& path);
};

/// The state of the session lock, as the config watcher needs it.
enum class ConfigWatchLock : unsigned char {
    Unlocked,
    /// The session is locked, but the lock client has no confirmation yet. This state can end without a call of
    /// ConfigFileWatcher::onSessionLockedChanged().
    Locking,
    Locked,
};

/// What the watcher asks and calls. All three functions are necessary.
struct ConfigFileWatcherHooks
{
    /// The value of configWatchReload.
    std::function<bool()> enabled;
    std::function<ConfigWatchLock()> lock;
    /// Reload the config. The reload calls ConfigFileWatcher::markLoaded().
    std::function<void()> reload;
};

/**
 * @brief Reloads the config file after it changes.
 *
 * It watches the file and its directory, or the nearest existing ancestor while the directory is missing. It reloads
 * ReloadDelay after the last change, and only when the fingerprint of the file differs from the loaded one. It never
 * reloads while the session is locked. After the unlock, it compares the fingerprints again.
 */
class ConfigFileWatcher final : public QObject
{
    Q_OBJECT

public:
    static constexpr std::chrono::milliseconds ReloadDelay{150};

    ConfigFileWatcher(const QString& path, ConfigFileWatcherHooks hooks, QObject* parent = nullptr);
    ~ConfigFileWatcher() override = default;

    /// Record the file as it is now as the loaded version. Call it after each load.
    void markLoaded();
    /// Call it when the session locks or unlocks.
    void onSessionLockedChanged(bool locked);
    /// Never reload again. Call it before the objects that the hooks use go away.
    void stop();

private:
    void ensureWatchPaths();
    void onPathChanged();
    void onReloadDelayElapsed();
    void scheduleReloadIfChanged();
    [[nodiscard]] bool isReloadNeeded() const;

    QString m_path;
    QString m_dir;
    QString m_ancestorDir;
    ConfigFileWatcherHooks m_hooks;
    ConfigFileFingerprint m_loaded;
    QFileSystemWatcher m_watcher;
    QTimer m_delay;
    bool m_stopped = false;
};

} // namespace Phosphor
