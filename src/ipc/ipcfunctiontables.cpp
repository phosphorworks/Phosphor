// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/IpcFunctionTables.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <ipc/IpcTableRows.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

namespace Phosphor {

namespace {

[[nodiscard]] PhosphorIpc::IpcAccess checkLockedAccess(const Compositor& compositor,
                                                       const PhosphorIpc::IpcCallInfo& call)
{
    using Kind = PhosphorIpc::IpcAccess::Kind;
    using enum PhosphorIpc::IpcLockClass;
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
}

} // namespace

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

bool isKioskAllowedTarget(QStringView target, bool testMode) noexcept
{
    if (target == u"input" || target == u"accessibility" || target == u"outputs" || target == u"session") {
        return true;
    }
    return testMode && target == u"test";
}

bool isKioskAllowedFunction(QStringView target, QStringView function, bool testMode) noexcept
{
    if (target == u"input") {
        return function == u"devices" || function == u"cursorThemes" || function == u"status"
            || function == u"setLayoutGroup";
    }
    if (target == u"accessibility") {
        return function == u"status" || function == u"setZoom" || function == u"zoomIn" || function == u"zoomOut"
            || function == u"resetZoom" || function == u"setZoomStep" || function == u"setZoomTracking"
            || function == u"setZoomCenter" || function == u"setFollowPointer" || function == u"setInvertColors"
            || function == u"setGrayscale" || function == u"setReducedMotion";
    }
    if (target == u"outputs") {
        return function == u"list";
    }
    if (target == u"session") {
        return function == u"status" || function == u"quit" || function == u"inhibitIdle" || function == u"releaseIdle"
            || function == u"inhibitors" || function == u"captures";
    }
    if (testMode && target == u"test") {
        return function == u"capture" || function == u"dump" || function == u"setDebugMode" || function == u"renderNow"
            || function == u"recordStart" || function == u"recordStop" || function == u"touchDown"
            || function == u"touchMotion" || function == u"touchUp" || function == u"touchFrame"
            || function == u"touchCancel" || function == u"setTouchConnected";
    }
    return false;
}

PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor, const PlacementController& placement)
{
    return lockedSessionCheck(compositor, &placement);
}

PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor, const PlacementController* placement)
{
    return [&compositor, placement](const PhosphorIpc::IpcCallInfo& call) -> PhosphorIpc::IpcAccess {
        if (placement) {
            if (const auto* const host = placement->ipcHost(); host && host->hasTarget(call.target)) {
                return host->checkAccess(call);
            }
        }
        return checkLockedAccess(compositor, call);
    };
}

PhosphorIpc::IpcAccessCheck kioskSessionCheck(const Compositor& compositor, bool testMode)
{
    return [&compositor, testMode](const PhosphorIpc::IpcCallInfo& call) -> PhosphorIpc::IpcAccess {
        using Kind = PhosphorIpc::IpcAccess::Kind;
        if (!isKioskAllowedFunction(call.target, call.function, testMode)) {
            return {.kind = Kind::Deny,
                    .code = QString::fromLatin1(PhosphorIpc::ErrorCode::NotSupported),
                    .message = QStringLiteral("Not available in kiosk mode")};
        }
        return checkLockedAccess(compositor, call);
    };
}

} // namespace Phosphor
