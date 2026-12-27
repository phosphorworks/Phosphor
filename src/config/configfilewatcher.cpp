// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ConfigFileWatcher.h>

#include <QByteArray>
#include <QFile>
#include <QStringList>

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
    , m_hooks(std::move(hooks))
{
    m_watcher.setDebounceInterval(static_cast<int>(ReloadDelay.count()));
    m_delay.setSingleShot(true);
    m_delay.setInterval(ReloadDelay);
    connect(&m_delay, &QTimer::timeout, this, &ConfigFileWatcher::onReloadDelayElapsed);
    connect(&m_watcher, &PhosphorFsLoader::WatchedFileSet::filesChanged, this,
            &ConfigFileWatcher::onReloadDelayElapsed);
    if (!m_path.isEmpty()) {
        m_watcher.setPaths(QStringList{m_path});
    }
    // The first load is over. The file can have changed since then.
    onLoaded();
}

void ConfigFileWatcher::onLoaded()
{
    scheduleReloadIfChanged();
}

void ConfigFileWatcher::onSessionLockedChanged(bool locked)
{
    if (locked) {
        m_delay.stop();
        return;
    }
    scheduleReloadIfChanged();
}

void ConfigFileWatcher::stop()
{
    m_stopped = true;
    m_delay.stop();
    m_watcher.setPaths(QStringList{});
}

void ConfigFileWatcher::onReloadDelayElapsed()
{
    if (!isReloadNeeded()) {
        return;
    }
    switch (m_hooks.lock()) {
    case ConfigWatchLock::Unlocked:
        m_delay.stop();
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
    } else {
        m_delay.stop();
    }
}

bool ConfigFileWatcher::isReloadNeeded() const
{
    return !m_stopped && ConfigFileFingerprint::read(m_path) != m_hooks.loaded()
        && (m_hooks.enabled() || m_hooks.turnsOn());
}

} // namespace Phosphor
