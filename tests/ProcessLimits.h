// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>

/// The limits of the tests that start phosphor or phosphorctl. Phosphor waits on its main thread when the driver of the
/// GPU is busy with another program, and this can take many seconds. Only a hang ends such a wait. A check of how fast
/// something is has a limit of its own.
namespace Phosphor::ProcessLimits {

/// The longest wait for a start, an answer, a frame or an end of phosphor.
inline constexpr int kAnswerMs = 60000;
/// The longest wait for phosphorctl. It is longer than the limit of the call, so that phosphorctl tells what went
/// wrong.
inline constexpr int kCtlMs = kAnswerMs + 10000;
/// The longest wait for a script that makes some calls.
inline constexpr int kScriptMs = 3 * kAnswerMs;

/// @p args of phosphorctl, with kAnswerMs as the limit of a call. Without it, phosphorctl waits 2 seconds. Its other
/// subcommands have no option for the limit, so a test repeats them.
[[nodiscard]] inline QStringList withCallLimit(QStringList args)
{
    if (args.contains(QLatin1String("call"))) {
        args << QStringLiteral("--timeout") << QString::number(kAnswerMs / 1000);
    }
    return args;
}

} // namespace Phosphor::ProcessLimits
