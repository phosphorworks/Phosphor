// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/IpcFunctionTables.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <ipc/IpcTableRows.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

namespace Phosphor {

void setIpcFunctionTables(PhosphorIpc::IpcRouter& router)
{
    for (const QList<IpcTables::Table>& tables :
         {IpcTables::sessionTables(), IpcTables::displayTables(), IpcTables::windowTables()}) {
        for (const IpcTables::Table& table : tables) {
            router.setFunctionInfo(table.target, table.functions);
            router.setEventInfo(table.target, table.events);
        }
    }
}

PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor, const PlacementController& placement)
{
    return [&compositor, &placement](const PhosphorIpc::IpcCallInfo& call) -> PhosphorIpc::IpcAccess {
        using Kind = PhosphorIpc::IpcAccess::Kind;
        using enum PhosphorIpc::IpcLockClass;
        if (const auto* const host = placement.ipcHost(); host && host->hasTarget(call.target)) {
            return host->checkAccess(call);
        }
        if (!compositor.isSessionLocked()) {
            return {.kind = Kind::Allow};
        }
        switch (call.lockClass.value_or(Refused)) {
        case Allowed:
            return {.kind = Kind::Allow};
        case Reduced:
            return {.kind = Kind::Reduce};
        case Refused:
            break;
        }
        return {.kind = Kind::Deny,
                .code = QString::fromLatin1(PhosphorIpc::ErrorCode::SessionLocked),
                .message = QStringLiteral("The session is locked")};
    };
}

} // namespace Phosphor
