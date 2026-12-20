// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>

namespace Phosphor {

/// What `--test-mode --session-bus` finds in DBUS_SESSION_BUS_ADDRESS.
enum class TestSessionBusVerdict {
    Private, ///< A bus of its own, such as the bus of a nested test harness.
    Unset, ///< No address: the D-Bus library falls back to the user's own bus.
    UserBus, ///< The user's own bus, where the desktop's placement daemon owns the name.
    Unconfirmed, ///< An address that a user's own bus can also have (abstract, tcp, /tmp/dbus-*), not confirmed.
};

/// The environment variable that confirms a bus as private. Its value must be the bus address itself.
inline constexpr char kPrivateSessionBusEnv[] = "PHOSPHOR_PRIVATE_SESSION_BUS";

/// The sockets of the user's own session bus: `$XDG_RUNTIME_DIR/bus` and `/run/user/<uid>/bus`.
[[nodiscard]] QStringList userSessionBusPaths();

/// Classify a D-Bus server address list (`transport:key=value,...;...`) for `--test-mode --session-bus`.
/// - An entry whose `path=` is one of @p userBusPaths (the same text after cleanup, the same canonical file, or the
///   same device and inode) makes it the user's bus. Nothing overrides that.
/// - Else @p privateBusMarker equal to @p address confirms it as private.
/// - Else every entry must be `unix:path=` outside `/tmp/dbus-*`. Other forms are Unconfirmed, because a user bus
///   started by dbus-launch uses them.
[[nodiscard]] TestSessionBusVerdict classifyTestSessionBus(const QString& address, const QStringList& userBusPaths,
                                                           const QString& privateBusMarker);

/// Whether a command line holds both `--test-mode` and `--session-bus`. It reads argv before QGuiApplication exists,
/// so that Phosphor refuses a bus before any Qt plugin can connect to it.
[[nodiscard]] bool argumentsRequestTestSessionBus(int argc, const char* const* argv);

} // namespace Phosphor
