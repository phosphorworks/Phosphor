// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ConfigFileNotice.h>

#include <QFileInfo>
#include <QStringList>

#include <utility>

namespace Phosphor {

using PhosphorFsLoader::SettingsFallback;
using PhosphorFsLoader::settingsFileMessage;
using PhosphorFsLoader::SettingsFileWatcher;

ConfigFileNotice::ConfigFileNotice(const QString& path, Check check, QObject* parent)
    : QObject(parent)
    , m_watcher(path)
    , m_check(std::move(check))
{
    connect(&m_watcher, &SettingsFileWatcher::settingsRead, this, &ConfigFileNotice::onSettingsRead);
    connect(&m_watcher, &SettingsFileWatcher::mistakeFound, this,
            [this](const PhosphorFsLoader::SettingsFileMistake& mistake) {
                const QString message = settingsFileMessage(m_watcher.path(), mistake, m_fallback);
                m_followed = {};
                endCheck();
                tell(message);
            });
    // The user removed it, which means the defaults.
    connect(&m_watcher, &SettingsFileWatcher::fileRemoved, this, [this] {
        m_followed = {};
        endCheck();
    });
}

void ConfigFileNotice::start()
{
    if (!QFileInfo::exists(m_watcher.path())) {
        m_fallback = SettingsFallback::Current;
        return;
    }
    // Also when Phosphor does not follow the file, because it read it now.
    m_isChecking = true;
    // In this order, a held watcher reads one time: when the hold ends.
    m_watcher.recheck();
    updateHold();
}

void ConfigFileNotice::setHeld(bool held)
{
    m_isHeld = held;
    updateHold();
}

void ConfigFileNotice::setFollowing(bool follows)
{
    m_isFollowing = follows;
    updateHold();
}

void ConfigFileNotice::checkOnce()
{
    if (m_isFollowing) {
        return;
    }
    m_isChecking = true;
    m_watcher.recheck();
    updateHold();
}

void ConfigFileNotice::onSettingsRead(const QJsonObject& content)
{
    // The save that ends configWatchReload: this read it before the reload did, and told its mistakes already.
    const bool wasTold = !m_isFollowing && !m_followed.isEmpty() && content == m_followed;
    m_followed = m_isFollowing ? content : QJsonObject();
    if (wasTold) {
        endCheck();
        return;
    }
    const CheckedConfig checked = m_check(content);
    QStringList kept;
    QStringList leftOut;
    bool hasValue = false;
    for (const ConfigMistake& mistake : checked.mistakes) {
        hasValue = hasValue || mistake.remedy == ConfigMistake::Remedy::Value;
        (mistake.remedy == ConfigMistake::Remedy::LeavesOut ? leftOut : kept).append(mistake.reason);
    }
    const SettingsFallback fallback = hasValue ? m_fallback : SettingsFallback::Current;
    endCheck();
    tell(settingsFileMessage(m_watcher.path(), kept, fallback));
    tell(settingsFileMessage(m_watcher.path(), leftOut, SettingsFallback::LeftOut));
}

void ConfigFileNotice::tell(const QString& message)
{
    if (!message.isEmpty()) {
        Q_EMIT mistakeFound(message);
    }
}

void ConfigFileNotice::endCheck()
{
    m_fallback = SettingsFallback::Current;
    m_isChecking = false;
    updateHold();
}

void ConfigFileNotice::updateHold()
{
    m_watcher.setHeld(m_isHeld || !(m_isFollowing || m_isChecking));
}

} // namespace Phosphor
