// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorIpc/IpcAccess.h>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;

/// Give the router the function table of each target. The table says what a function does while the session is
/// locked. It has a row for each function, because a function without a class is refused then.
void setIpcFunctionTables(PhosphorIpc::IpcRouter& router);

/// The access check of the socket: while the session of @p compositor is locked, the class of the function decides.
/// @p compositor must live longer than the router that gets the check.
[[nodiscard]] PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor);

} // namespace Phosphor
