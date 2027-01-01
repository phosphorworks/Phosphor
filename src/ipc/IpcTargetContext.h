// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <PhosphorIpc/IpcCallContext.h>

#include <QJsonObject>
#include <QLatin1StringView>
#include <QPointer>
#include <QString>

#include <cstdint>
#include <optional>

namespace Phosphor {

class Compositor;
class PlacementController;
enum class WorkspaceDirection : std::uint8_t;

/// Error codes of Phosphor, for the cases that PhosphorIpc::ErrorCode does not have.
namespace IpcErrorCode {
inline constexpr auto NoTabGroup = "NO_TAB_GROUP";
inline constexpr auto NoPortal = "NO_PORTAL";
inline constexpr auto NoScratchpad = "NO_SCRATCHPAD";
inline constexpr auto NoSubmap = "NO_SUBMAP";
inline constexpr auto NoRecording = "NO_RECORDING";
/// No touch screen is connected, so a virtual touch cannot reach a client.
inline constexpr auto NoTouchScreen = "NO_TOUCH_SCREEN";
inline constexpr auto NoShortcutSession = "NO_SHORTCUT_SESSION";
inline constexpr auto NoIdleHold = "NO_IDLE_HOLD";
/// No change of the outputs waits for a confirmation.
inline constexpr auto NothingToConfirm = "NOTHING_TO_CONFIRM";
/// There is no display profile with this name.
inline constexpr auto NoProfile = "NO_PROFILE";
/// The configuration file has an error. The detail has the diagnostics.
inline constexpr auto InvalidConfig = "INVALID_CONFIG";
inline constexpr auto NoPlugin = "NO_PLUGIN";
inline constexpr auto NoProjectSession = "NO_PROJECT_SESSION";
/// The file of the project session has an error, or Phosphor cannot read it.
inline constexpr auto InvalidProjectSession = "INVALID_PROJECT_SESSION";
} // namespace IpcErrorCode

/**
 * @brief What the IPC targets of the compositor share: how an ID becomes an object, and how a call fails.
 *
 * Each require function sends the error of the call when it finds nothing, so the caller only returns.
 */
class IpcTargetContext : protected PhosphorIpc::IpcCallContext
{
protected:
    explicit IpcTargetContext(Compositor* compositor, PlacementController* placement = nullptr);
    ~IpcTargetContext() override;

    /// Fail the call. Always false, the value that a setter returns then.
    bool fail(const char* code, const QString& message, const QJsonObject& detail = {});
    /// Fail the call with INVALID_ARG. @p argument is the name of the parameter in the declaration.
    bool failArgument(QLatin1StringView argument, const QString& message);

    [[nodiscard]] bool requireCompositor();

    /// A window by its stable ID, foreign toplevel ID, "appId|ID" or raw ID. "active" is the active window.
    [[nodiscard]] ViewId resolveView(const QString& windowId) const;
    [[nodiscard]] ViewId requireView(const QString& windowId);
    /// An output by its name or raw ID.
    [[nodiscard]] OutputId resolveOutput(const QString& output) const;
    [[nodiscard]] OutputId requireOutput(const QString& output);
    /// Like requireOutput(). An empty @p output gives an invalid ID, which stands for no output in particular.
    [[nodiscard]] std::optional<OutputId> requireOutputOrNone(const QString& output);
    /// A workspace by its number, UUID or name.
    [[nodiscard]] WorkspaceId resolveWorkspace(const QString& workspace) const;
    [[nodiscard]] WorkspaceId requireWorkspace(const QString& workspace);
    /// Like requireWorkspace(). An empty @p workspace is the active one.
    [[nodiscard]] WorkspaceId requireWorkspaceOrActive(const QString& workspace);
    [[nodiscard]] std::optional<WorkspaceDirection> requireDirection(const QString& direction);

    Compositor* m_compositor = nullptr;
    QPointer<PlacementController> m_placement;
};

} // namespace Phosphor
