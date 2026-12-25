// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcAccess.h>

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

/// The access check of each socket: while the session of @p compositor is locked, the class of the function decides.
/// The targets of the placement engine have a check of their own. @p compositor and @p placement must live longer than
/// the router that gets the check.
[[nodiscard]] PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor,
                                                             const PlacementController& placement);

} // namespace Phosphor
