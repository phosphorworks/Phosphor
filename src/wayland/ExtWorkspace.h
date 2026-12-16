// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements ext_workspace_manager_v1 (v1).
 *
 * Exposes compositor workspaces and per-output or shared workspace groups to
 * bars and shell clients. Applies activate, create_workspace, assign, and
 * remove batches on ext_workspace_manager_v1.commit.
 */
class ExtWorkspaceGlobal
{
public:
    ExtWorkspaceGlobal() = default;
    ~ExtWorkspaceGlobal();

    ExtWorkspaceGlobal(const ExtWorkspaceGlobal&) = delete;
    ExtWorkspaceGlobal& operator=(const ExtWorkspaceGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Broadcast updated workspace list, active state, and output membership.
    void notifyWorkspacesChanged();
    void onWlOutputResourceDestroyed(wl_resource* outputRes);

    static constexpr std::uint32_t Version = 1;

private:
#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
    struct PendingOp
    {
        enum class Kind : std::uint8_t {
            Activate = 0,
            CreateWorkspace = 1,
            RemoveWorkspace = 2,
            AssignWorkspace = 3,
        };

        Kind kind = Kind::Activate;
        WorkspaceId workspace;
        OutputId output;
        std::string name;
    };

    struct ManagerBinding
    {
        ExtWorkspaceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        bool stopped = false;
        std::unordered_map<OutputId, wl_resource*> groupsByOutput;
        std::unordered_set<OutputId> announcedGroups;
        std::unordered_map<WorkspaceId, wl_resource*> workspacesById;
        std::unordered_set<WorkspaceId> announcedWorkspaces;
        std::vector<PendingOp> pendingOps;
    };

    struct GroupBinding
    {
        ExtWorkspaceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* managerResource = nullptr;
        OutputId output; ///< Invalid for the shared GlobalSync group
        std::vector<wl_resource*> enteredOutputs;
        std::vector<WorkspaceId> enteredWorkspaces;
        bool removed = false;
    };

    struct WorkspaceBinding
    {
        ExtWorkspaceGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* managerResource = nullptr;
        WorkspaceId workspace;
        OutputId currentGroupOutput;
        bool inGroup = false;
        bool removed = false;
    };

    void syncManager(ManagerBinding& mgr);

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void managerCommit(wl_client* client, wl_resource* resource);
    static void managerStop(wl_client* client, wl_resource* resource);
    static void groupCreateWorkspace(wl_client* client, wl_resource* resource, const char* workspace);
    static void groupDestroy(wl_client* client, wl_resource* resource);
    static void wsDestroy(wl_client* client, wl_resource* resource);
    static void wsActivate(wl_client* client, wl_resource* resource);
    static void wsDeactivate(wl_client* client, wl_resource* resource);
    static void wsAssign(wl_client* client, wl_resource* resource, wl_resource* groupRes);
    static void wsRemove(wl_client* client, wl_resource* resource);

    std::unordered_map<wl_resource*, std::unique_ptr<ManagerBinding>> m_managers;
    std::unordered_map<wl_resource*, std::unique_ptr<GroupBinding>> m_groups;
    std::unordered_map<wl_resource*, std::unique_ptr<WorkspaceBinding>> m_workspaces;
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    bool m_inCommit = false;
};

} // namespace Phosphor
