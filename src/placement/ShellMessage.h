// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QString>

namespace PhosphorIpc {
class IpcClient;
} // namespace PhosphorIpc

namespace Phosphor {

/// Shows a line of text for a short time in the display of the shell, over its IPC socket. When no shell runs or when
/// it refuses, the text goes to the log.
class ShellMessage final : public QObject
{
public:
    explicit ShellMessage(QString socketPath, QObject* parent = nullptr);
    ~ShellMessage() override;

    /// @p icon is the name of an icon of the shell. A message that still waits for the shell gives way to this one.
    void show(const QString& icon, const QString& text, const QString& screenName);

private:
    void drop();

    QString m_socketPath;
    /// The connection of the message that waits.
    PhosphorIpc::IpcClient* m_client = nullptr;
};

} // namespace Phosphor
