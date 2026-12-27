// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcAccess.h>

#include <QStringView>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class PlacementController;

/// Give the router the function table of each target of the compositor. The targets of the placement engine bring
/// theirs (PlacementController::ipcHost). The table says what a function does while the session is locked. It has a row
/// for each function, because a function without a class is refused then.
void setIpcFunctionTables(PhosphorIpc::IpcRouter& router);

/// Whether @p target may be registered on the IPC router in --kiosk mode.
[[nodiscard]] bool isKioskAllowedTarget(QStringView target, bool testMode) noexcept;

/// Whether @p target.@p function may run in --kiosk mode.
[[nodiscard]] bool isKioskAllowedFunction(QStringView target, QStringView function, bool testMode) noexcept;

/// The access check of each socket: while the session of @p compositor is locked, the class of the function decides.
/// The targets of the placement engine have a check of their own. @p compositor and @p placement must live longer than
/// the router that gets the check.
[[nodiscard]] PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor,
                                                             const PlacementController& placement);
[[nodiscard]] PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor,
                                                             const PlacementController* placement = nullptr);

/// The access check of the IPC socket in --kiosk mode. Allows only the safe kiosk targets and verbs, plus the test
/// target when @p testMode is true.
[[nodiscard]] PhosphorIpc::IpcAccessCheck kioskSessionCheck(const Compositor& compositor, bool testMode);

} // namespace Phosphor
