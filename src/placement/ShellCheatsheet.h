// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorEngineRuntime/IShellCheatsheet.h>

#include <QObject>
#include <QString>

namespace PhosphorIpc {
class IpcClient;
struct IpcReply;
} // namespace PhosphorIpc

namespace Phosphor {

/// Asks the shell to show the shortcuts, over its IPC socket. The engine shows its own sheet only when no shell runs or
/// when the shell refuses. When the answer is lost after the shell got the request, no second sheet opens.
class ShellCheatsheet final : public QObject, public PhosphorEngineRuntime::IShellCheatsheet
{
public:
    explicit ShellCheatsheet(QString socketPath, QObject* parent = nullptr);
    ~ShellCheatsheet() override;

    void setHandlers(Handlers handlers) override;
    void toggle(const QString& screenId, const QString& screenName) override;
    void cancel() override;

private:
    void answer(const QString& screenId, const PhosphorIpc::IpcReply& reply);
    void drop();

    QString m_socketPath;
    Handlers m_handlers;
    /// The connection of the request that waits.
    PhosphorIpc::IpcClient* m_client = nullptr;
};

} // namespace Phosphor
