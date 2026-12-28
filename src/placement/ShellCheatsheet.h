// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorEngineRuntime/IShellCheatsheet.h>

#include <QObject>
#include <QString>

#include <chrono>
#include <functional>
#include <optional>

namespace PhosphorIpc {
class IpcClient;
struct IpcReply;
} // namespace PhosphorIpc

namespace Phosphor {

/// Asks the shell to show the shortcuts, over its IPC socket. The engine shows its own sheet only when no shell runs or
/// when the shell cannot show one. While the session is locked or a dialog of the shell is open, no sheet opens. When
/// the answer is lost after the shell got the request, no second sheet opens.
class ShellCheatsheet final : public QObject, public PhosphorEngineRuntime::IShellCheatsheet
{
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit ShellCheatsheet(QString socketPath, QObject* parent = nullptr,
                             Clock clock = &std::chrono::steady_clock::now);
    ~ShellCheatsheet() override;

    void setHandlers(Handlers handlers) override;
    void toggle(const QString& screenId, const QString& screenName) override;
    void cancel() override;

private:
    void answer(const QString& screenId, const PhosphorIpc::IpcReply& reply);
    void drop();
    /// A shell that does not answer must not block the key, and an answer that comes too late has no effect.
    [[nodiscard]] bool isTooLate() const;

    QString m_socketPath;
    Clock m_clock;
    Handlers m_handlers;
    /// The connection of the request that waits.
    PhosphorIpc::IpcClient* m_client = nullptr;
    /// When the shell got the request.
    std::optional<std::chrono::steady_clock::time_point> m_sentAt;
};

} // namespace Phosphor
