// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorIpcCli/PhosphorIpcCli.h>

#include <QString>

int main(int argc, char** argv)
{
    PhosphorIpcCli::Program program;
    program.name = QStringLiteral("phosphorctl");
    program.version = QStringLiteral("0.1.0");
    program.description = QStringLiteral("Control a running Phosphor Wayland compositor over its IPC socket.");
    program.defaultSocket = []() -> QString {
        const QString envSocket = qEnvironmentVariable("PHOSPHOR_SOCKET");
        if (!envSocket.isEmpty()) {
            return envSocket;
        }
        return PhosphorIpc::IpcRouter::displaySocketPath(QStringLiteral("phosphor"));
    };
    program.socketHelp =
        QStringLiteral("Default socket: $PHOSPHOR_SOCKET, else $XDG_RUNTIME_DIR/phosphor-$WAYLAND_DISPLAY.sock.");
    return PhosphorIpcCli::run(program, argc, argv);
}
