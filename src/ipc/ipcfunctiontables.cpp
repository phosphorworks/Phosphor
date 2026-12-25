// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/IpcFunctionTables.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <initializer_list>

namespace Phosphor {

namespace {

using PhosphorIpc::IpcFunctionInfo;
using enum PhosphorIpc::IpcLockClass;

struct Row
{
    const char* function;
    PhosphorIpc::IpcLockClass lockClass;
};

void setTable(PhosphorIpc::IpcRouter& router, const QString& target, std::initializer_list<Row> rows)
{
    QList<IpcFunctionInfo> functions;
    functions.reserve(static_cast<qsizetype>(rows.size()));
    for (const Row& row : rows) {
        functions.append(IpcFunctionInfo{.name = QString::fromLatin1(row.function), .lockClass = row.lockClass});
    }
    router.setFunctionInfo(target, functions);
}

} // namespace

void setIpcFunctionTables(PhosphorIpc::IpcRouter& router)
{
    setTable(router, QStringLiteral("accessibility"),
             {
                 {"status", Allowed},
                 {"setZoom", Allowed},
                 {"zoomIn", Allowed},
                 {"zoomOut", Allowed},
                 {"resetZoom", Allowed},
                 {"setZoomStep", Allowed},
                 {"setZoomTracking", Allowed},
                 {"setZoomCenter", Allowed},
                 {"setFollowPointer", Allowed},
                 {"setInvertColors", Allowed},
                 {"setGrayscale", Allowed},
                 {"setReducedMotion", Allowed},
             });
    setTable(router, QStringLiteral("binds"),
             {
                 {"list", Refused},
                 {"reload", Refused},
                 {"submap", Allowed},
                 // Only back to no submap.
                 {"setSubmap", Reduced},
             });
    setTable(router, QStringLiteral("config"),
             {
                 {"list", Refused},
                 {"reload", Refused},
                 {"reloadEngine", Refused},
                 {"validate", Refused},
                 {"schema", Refused},
                 {"diagnostics", Refused},
             });
    setTable(router, QStringLiteral("effects"),
             {
                 {"status", Allowed},
                 {"packs", Allowed},
                 {"windowEffects", Refused},
                 {"reloadRules", Refused},
                 // Only to close it.
                 {"setOverview", Reduced},
                 {"toggleOverview", Refused},
                 {"overviewState", Allowed},
                 {"setWobbly", Refused},
                 {"setAnimations", Refused},
                 {"setBlur", Refused},
                 {"shadeWindow", Refused},
                 {"groupWindows", Refused},
                 {"ungroupWindow", Refused},
                 {"activateTab", Refused},
                 {"listTabGroups", Refused},
             });
    setTable(router, QStringLiteral("input"),
             {
                 {"devices", Allowed},
                 {"cursorThemes", Allowed},
                 {"status", Allowed},
                 {"setLayoutGroup", Allowed},
             });
    setTable(router, QStringLiteral("outputs"),
             {
                 {"list", Allowed},
                 {"setMode", Refused},
                 {"setScale", Refused},
                 {"setTransform", Refused},
                 {"setPosition", Refused},
                 {"setEnabled", Refused},
                 {"setVrrMode", Refused},
                 {"setAllowTearing", Refused},
                 {"setHdr", Refused},
                 {"setSdrBrightness", Refused},
                 {"setPrimary", Refused},
                 {"setMirror", Refused},
                 {"setOutputVrr", Refused},
                 {"setOutputDirectScanout", Refused},
                 {"setOutputVfr", Refused},
                 {"setColorManagement", Refused},
                 {"addCustomMode", Refused},
             });
    setTable(router, QStringLiteral("plugins"),
             {
                 {"status", Allowed},
                 {"list", Allowed},
                 {"reload", Refused},
                 {"enable", Refused},
                 {"disable", Refused},
                 {"invoke", Refused},
             });
    setTable(router, QStringLiteral("session"),
             {
                 {"quit", Refused},
                 {"lock", Allowed},
                 {"status", Allowed},
                 {"saveProjectSession", Refused},
                 {"restoreProjectSession", Refused},
                 {"listProjectSessions", Refused},
                 {"deleteProjectSession", Refused},
             });
    // The shortcuts portal of the shell keeps its sessions over a lock.
    setTable(router, QStringLiteral("shortcuts"),
             {
                 {"createSession", Allowed},
                 {"closeSession", Allowed},
                 {"bind", Allowed},
                 {"list", Allowed},
                 {"sessions", Allowed},
             });
    // Only with --test-mode. A test also takes pictures of the lock screen.
    setTable(router, QStringLiteral("test"),
             {
                 {"capture", Allowed},
                 {"dump", Reduced},
                 {"setDebugMode", Allowed},
                 {"renderNow", Allowed},
                 {"recordStart", Allowed},
                 {"recordStop", Allowed},
             });
    setTable(router, QStringLiteral("windows"),
             {
                 {"list", Reduced},
                 {"get", Reduced},
                 {"focus", Refused},
                 {"focusDirection", Refused},
                 {"close", Refused},
                 {"moveToWorkspace", Refused},
                 {"moveToOutput", Refused},
                 {"setFloating", Refused},
                 {"setFullscreen", Refused},
                 {"setMaximized", Refused},
                 {"listGroups", Reduced},
                 {"createGroup", Refused},
                 {"addToGroup", Refused},
                 {"removeFromGroup", Refused},
                 {"activateTab", Refused},
                 {"cycleTab", Refused},
                 {"addTag", Refused},
                 {"removeTag", Refused},
                 {"setTags", Refused},
                 {"setPrivate", Refused},
                 {"createPortal", Refused},
                 {"removePortal", Refused},
                 {"togglePortal", Refused},
                 {"listPortals", Reduced},
                 {"setPortalGeometry", Refused},
                 {"bindScratchpad", Refused},
                 {"unbindScratchpad", Refused},
                 {"toggleScratchpad", Refused},
                 {"showScratchpad", Refused},
                 {"hideScratchpad", Refused},
                 {"listScratchpads", Reduced},
             });
    setTable(router, QStringLiteral("workspaces"),
             {
                 {"list", Reduced},
                 {"settings", Reduced},
                 {"setMode", Refused},
                 {"rename", Refused},
                 {"setPinned", Refused},
                 {"activate", Refused},
                 {"activateOnOutput", Refused},
                 {"activateDirection", Refused},
                 {"create", Refused},
                 {"createOnOutput", Refused},
                 {"remove", Refused},
                 {"moveWindow", Refused},
                 {"pinWindow", Refused},
                 {"unpinWindow", Refused},
                 {"setWindowWorkspaces", Refused},
                 {"setWindowSticky", Refused},
                 {"setLayoutMode", Refused},
                 {"layoutMode", Refused},
                 {"cycleLayoutMode", Refused},
                 {"listTags", Reduced},
                 {"setActiveTags", Refused},
                 {"toggleActiveTag", Refused},
                 {"clearActiveTags", Refused},
                 {"setTagPrivate", Refused},
                 {"privateTags", Refused},
                 {"setPrivacyRedactionMode", Refused},
                 {"privacyRedactionMode", Refused},
                 // A shell that starts again behind the lock needs its workspaces.
                 {"liveSnapshot", Reduced},
             });
}

PhosphorIpc::IpcAccessCheck lockedSessionCheck(const Compositor& compositor, const PlacementController& placement)
{
    return [&compositor, &placement](const PhosphorIpc::IpcCallInfo& call) -> PhosphorIpc::IpcAccess {
        using Kind = PhosphorIpc::IpcAccess::Kind;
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
