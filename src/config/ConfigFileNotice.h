// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <config/ConfigKeys.h>

#include <PhosphorFsLoader/SettingsFile.h>
#include <PhosphorFsLoader/SettingsFileWatcher.h>

#include <QJsonObject>
#include <QObject>
#include <QString>

#include <functional>

namespace Phosphor {

/// Tells the user about each faulty save of config.json. It only reads the file. ConfigFileWatcher reloads it.
class ConfigFileNotice final : public QObject
{
    Q_OBJECT

public:
    using Check = std::function<CheckedConfig(const QJsonObject& content)>;

    /// @p check gives the mistakes of a content, as PhosphorConfigManager::check().
    ConfigFileNotice(const QString& path, Check check, QObject* parent = nullptr);

    /// Looks at the file for the first time. Its message says that Phosphor uses the defaults.
    void start();
    /// While it is held, for example because the session is locked, it gives no message. After that it tells a mistake
    /// that is still there.
    void setHeld(bool held);
    /// Off while Phosphor does not follow the file. It then gives no message for a change.
    void setFollowing(bool follows);
    /// Looks at the file one time, also while Phosphor does not follow it. Call it after a reload.
    void checkOnce();

Q_SIGNALS:
    /// @p message is ready to show, below PhosphorFsLoader::settingsFileMessageTitle(). A save can give two: one for
    /// what stays as it was, and one for the list entries that Phosphor leaves out.
    void mistakeFound(const QString& message);

private:
    void onSettingsRead(const QJsonObject& content);
    void tell(const QString& message);
    void endCheck();
    void updateHold();

    PhosphorFsLoader::SettingsFileWatcher m_watcher;
    Check m_check;
    PhosphorFsLoader::SettingsFallback m_fallback = PhosphorFsLoader::SettingsFallback::Defaults;
    bool m_isHeld = false;
    bool m_isFollowing = true;
    bool m_isChecking = false;
    /// The last file that it read because Phosphor followed it
    QJsonObject m_followed;
};

} // namespace Phosphor
