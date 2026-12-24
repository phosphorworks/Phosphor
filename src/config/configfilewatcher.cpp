// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ConfigFileWatcher.h>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <sys/stat.h>
#include <utility>

namespace Phosphor {

ConfigFileFingerprint ConfigFileFingerprint::read(const QString& path)
{
    ConfigFileFingerprint fp;
    if (path.isEmpty()) {
        return fp;
    }
    const QByteArray nativePath = QFile::encodeName(path);
    struct stat st{};
    if (::stat(nativePath.constData(), &st) == 0) {
        fp.exists = true;
        fp.dev = st.st_dev;
        fp.ino = st.st_ino;
        fp.size = st.st_size;
        fp.mtimeSec = st.st_mtim.tv_sec;
        fp.mtimeNsec = st.st_mtim.tv_nsec;
    }
    return fp;
}

ConfigFileWatcher::ConfigFileWatcher(const QString& path, ConfigFileWatcherHooks hooks, QObject* parent)
    : QObject(parent)
    , m_path(path)
    , m_dir(path.isEmpty() ? QString() : QFileInfo(path).absolutePath())
    , m_hooks(std::move(hooks))
    , m_loaded(ConfigFileFingerprint::read(path))
{
    m_delay.setSingleShot(true);
    m_delay.setInterval(ReloadDelay);
    connect(&m_delay, &QTimer::timeout, this, &ConfigFileWatcher::onReloadDelayElapsed);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &ConfigFileWatcher::onPathChanged);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &ConfigFileWatcher::onPathChanged);
    ensureWatchPaths();
}

void ConfigFileWatcher::markLoaded()
{
    m_loaded = ConfigFileFingerprint::read(m_path);
    ensureWatchPaths();
}

void ConfigFileWatcher::onSessionLockedChanged(bool locked)
{
    if (!locked) {
        scheduleReloadIfChanged();
    }
}

void ConfigFileWatcher::stop()
{
    m_stopped = true;
    m_delay.stop();
}

void ConfigFileWatcher::ensureWatchPaths()
{
    if (m_dir.isEmpty()) {
        return;
    }
    if (QFileInfo::exists(m_dir)) {
        if (!m_ancestorDir.isEmpty()) {
            (void)m_watcher.removePath(m_ancestorDir);
            m_ancestorDir.clear();
        }
        if (!m_watcher.directories().contains(m_dir)) {
            (void)m_watcher.addPath(m_dir);
        }
        if (QFileInfo::exists(m_path) && !m_watcher.files().contains(m_path)) {
            (void)m_watcher.addPath(m_path);
        }
        return;
    }
    // Walk up to the nearest existing ancestor, so that the creation of the directory starts the watch later.
    QDir probe(m_dir);
    while (!probe.exists() && probe.cdUp()) { }
    const QString ancestor = probe.exists() ? probe.absolutePath() : QString();
    if (!ancestor.isEmpty() && ancestor != m_ancestorDir) {
        if (!m_ancestorDir.isEmpty()) {
            (void)m_watcher.removePath(m_ancestorDir);
        }
        if (m_watcher.addPath(ancestor)) {
            m_ancestorDir = ancestor;
        }
    }
}

void ConfigFileWatcher::onPathChanged()
{
    ensureWatchPaths();
    scheduleReloadIfChanged();
}

void ConfigFileWatcher::onReloadDelayElapsed()
{
    ensureWatchPaths();
    if (!isReloadNeeded()) {
        return;
    }
    switch (m_hooks.lock()) {
    case ConfigWatchLock::Unlocked:
        m_hooks.reload();
        break;
    case ConfigWatchLock::Locking:
        // A lock that fails ends without a call of onSessionLockedChanged(), so look again.
        m_delay.start();
        break;
    case ConfigWatchLock::Locked:
        // onSessionLockedChanged() compares the file again after the unlock.
        break;
    }
}

void ConfigFileWatcher::scheduleReloadIfChanged()
{
    if (isReloadNeeded()) {
        m_delay.start();
    }
}

bool ConfigFileWatcher::isReloadNeeded() const
{
    return !m_stopped && m_hooks.enabled() && ConfigFileFingerprint::read(m_path) != m_loaded;
}

} // namespace Phosphor
