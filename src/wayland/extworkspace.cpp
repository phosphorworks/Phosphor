// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/ExtWorkspace.h>

#include <core/Compositor.h>

#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
#include "ext-workspace-v1-server-protocol.h"
#endif

#include <algorithm>
#include <cstring>

namespace Phosphor {

ExtWorkspaceGlobal::~ExtWorkspaceGlobal()
{
    destroy();
}

bool ExtWorkspaceGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
    m_global = wl_global_create(display, &ext_workspace_manager_v1_interface, static_cast<int>(Version), this,
                                &ExtWorkspaceGlobal::bind);
    return m_global != nullptr;
#else
    (void)display;
    return true;
#endif
}

void ExtWorkspaceGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void ExtWorkspaceGlobal::clearBindings()
{
#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
    m_workspaces.clear();
    m_groups.clear();
    m_managers.clear();
#endif
}

void ExtWorkspaceGlobal::notifyWorkspacesChanged()
{
#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
    if (!m_compositor || m_inCommit) {
        return;
    }
    std::vector<wl_resource*> mgrs;
    mgrs.reserve(m_managers.size());
    for (const auto& [res, m] : m_managers) {
        if (m && !m->stopped) {
            mgrs.push_back(res);
        }
    }
    for (wl_resource* res : mgrs) {
        if (const auto it = m_managers.find(res); it != m_managers.end() && it->second && !it->second->stopped) {
            syncManager(*it->second);
        }
    }
#endif
}

void ExtWorkspaceGlobal::onWlOutputResourceDestroyed(wl_resource* outputRes)
{
#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
    if (!outputRes) {
        return;
    }
    for (auto& [res, mgr] : m_managers) {
        if (mgr) {
            mgr->enteredOutputs.erase(std::remove(mgr->enteredOutputs.begin(), mgr->enteredOutputs.end(), outputRes),
                                      mgr->enteredOutputs.end());
        }
    }
#else
    (void)outputRes;
#endif
}

#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE

void ExtWorkspaceGlobal::syncManager(ManagerBinding& mgr)
{
    if (!m_compositor || mgr.stopped) {
        return;
    }
    wl_client* const client = wl_resource_get_client(mgr.resource);
    const int ver = wl_resource_get_version(mgr.resource);

    if (!mgr.groupAnnounced && !mgr.groupResource) {
        mgr.groupAnnounced = true;
        wl_resource* const gres = wl_resource_create(client, &ext_workspace_group_handle_v1_interface, ver, 0);
        if (gres) {
            auto gb = std::make_unique<GroupBinding>(GroupBinding{this, gres, mgr.resource});
            GroupBinding* const rawG = gb.get();
            m_groups.emplace(gres, std::move(gb));
            mgr.groupResource = gres;

            static const struct ext_workspace_group_handle_v1_interface kGroupIface = {
                .create_workspace = &ExtWorkspaceGlobal::groupCreateWorkspace,
                .destroy = &ExtWorkspaceGlobal::groupDestroy,
            };
            wl_resource_set_implementation(gres, &kGroupIface, rawG, [](wl_resource* r) {
                auto* g = static_cast<GroupBinding*>(wl_resource_get_user_data(r));
                if (!g || !g->owner) {
                    return;
                }
                if (const auto mit = g->owner->m_managers.find(g->managerResource);
                    mit != g->owner->m_managers.end() && mit->second && mit->second->groupResource == r) {
                    mit->second->groupResource = nullptr;
                    mit->second->enteredOutputs.clear();
                }
                g->owner->m_groups.erase(r);
            });

            ext_workspace_manager_v1_send_workspace_group(mgr.resource, gres);
            ext_workspace_group_handle_v1_send_capabilities(
                gres, EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE);
        }
    }

    // Sync outputs attached to the group.
    if (mgr.groupResource) {
        std::vector<wl_resource*> currentOutputs;
        for (const OutputId oid : m_compositor->outputs().ids()) {
            if (const OutputHot* const oh = m_compositor->outputs().hot(oid); oh && oh->enabled) {
                for (wl_resource* ores : m_compositor->outputManager().outputResourcesForClient(oid, client)) {
                    currentOutputs.push_back(ores);
                }
            }
        }
        for (wl_resource* prev : mgr.enteredOutputs) {
            if (std::find(currentOutputs.begin(), currentOutputs.end(), prev) == currentOutputs.end()) {
                ext_workspace_group_handle_v1_send_output_leave(mgr.groupResource, prev);
            }
        }
        for (wl_resource* cur : currentOutputs) {
            if (std::find(mgr.enteredOutputs.begin(), mgr.enteredOutputs.end(), cur) == mgr.enteredOutputs.end()) {
                ext_workspace_group_handle_v1_send_output_enter(mgr.groupResource, cur);
            }
        }
        mgr.enteredOutputs = std::move(currentOutputs);
    }

    // Retire removed workspaces.
    std::vector<WorkspaceId> removedIds;
    for (const WorkspaceId wsId : mgr.announcedWorkspaces) {
        if (!m_compositor->workspaces().alive(wsId)) {
            removedIds.push_back(wsId);
        }
    }
    for (const WorkspaceId wsId : removedIds) {
        mgr.announcedWorkspaces.erase(wsId);
        const auto mit = mgr.workspacesById.find(wsId);
        if (mit == mgr.workspacesById.end()) {
            continue;
        }
        wl_resource* const wres = mit->second;
        mgr.workspacesById.erase(mit);
        if (const auto wit = m_workspaces.find(wres);
            wit != m_workspaces.end() && wit->second && !wit->second->removed) {
            wit->second->removed = true;
            if (mgr.groupResource) {
                ext_workspace_group_handle_v1_send_workspace_leave(mgr.groupResource, wres);
            }
            ext_workspace_handle_v1_send_removed(wres);
        }
    }

    // Create/update handles for all live workspaces in display order.
    const auto& ordered = m_compositor->orderedWorkspaces();
    const bool canRemove = ordered.size() > 1;
    for (std::size_t idx = 0; idx < ordered.size(); ++idx) {
        const WorkspaceId wsId = ordered[idx];
        const WorkspaceHot* const wh = m_compositor->workspaces().hot(wsId);
        const WorkspaceCold* const wc = m_compositor->workspaces().cold(wsId);
        if (!wh || !wc) {
            continue;
        }

        wl_resource* wres = nullptr;
        bool isNew = false;
        if (const auto it = mgr.workspacesById.find(wsId); it != mgr.workspacesById.end()) {
            wres = it->second;
        } else if (mgr.announcedWorkspaces.find(wsId) != mgr.announcedWorkspaces.end()) {
            // Client explicitly destroyed its handle for this live workspace. Do not respawn it.
            continue;
        } else {
            wres = wl_resource_create(client, &ext_workspace_handle_v1_interface, ver, 0);
            if (!wres) {
                continue;
            }
            auto wb = std::make_unique<WorkspaceBinding>(WorkspaceBinding{this, wres, mgr.resource, wsId, false});
            WorkspaceBinding* const rawW = wb.get();
            m_workspaces.emplace(wres, std::move(wb));
            mgr.workspacesById.emplace(wsId, wres);
            mgr.announcedWorkspaces.insert(wsId);

            static const struct ext_workspace_handle_v1_interface kWsIface = {
                .destroy = &ExtWorkspaceGlobal::wsDestroy,
                .activate = &ExtWorkspaceGlobal::wsActivate,
                .deactivate = &ExtWorkspaceGlobal::wsDeactivate,
                .assign = &ExtWorkspaceGlobal::wsAssign,
                .remove = &ExtWorkspaceGlobal::wsRemove,
            };
            wl_resource_set_implementation(wres, &kWsIface, rawW, [](wl_resource* r) {
                auto* w = static_cast<WorkspaceBinding*>(wl_resource_get_user_data(r));
                if (!w || !w->owner) {
                    return;
                }
                if (const auto mit = w->owner->m_managers.find(w->managerResource);
                    mit != w->owner->m_managers.end() && mit->second) {
                    const auto wit = mit->second->workspacesById.find(w->workspace);
                    if (wit != mit->second->workspacesById.end() && wit->second == r) {
                        mit->second->workspacesById.erase(wit);
                    }
                }
                w->owner->m_workspaces.erase(r);
            });

            ext_workspace_manager_v1_send_workspace(mgr.resource, wres);
            if (mgr.groupResource) {
                ext_workspace_group_handle_v1_send_workspace_enter(mgr.groupResource, wres);
            }
            isNew = true;
        }

        if (isNew) {
            const std::string stableId = !wc->uuid.empty() ? wc->uuid : ("ws-" + std::to_string(wh->number));
            ext_workspace_handle_v1_send_id(wres, stableId.c_str());
        }
        ext_workspace_handle_v1_send_name(wres, wc->name.c_str());

        wl_array coords;
        wl_array_init(&coords);
        if (auto* elem = static_cast<std::uint32_t*>(wl_array_add(&coords, sizeof(std::uint32_t)))) {
            *elem = static_cast<std::uint32_t>(idx);
        }
        ext_workspace_handle_v1_send_coordinates(wres, &coords);
        wl_array_release(&coords);

        std::uint32_t state = 0;
        if (wh->active) {
            state |= EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE;
        }
        ext_workspace_handle_v1_send_state(wres, state);

        std::uint32_t caps = EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE;
        if (canRemove) {
            caps |= EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE;
        }
        ext_workspace_handle_v1_send_capabilities(wres, caps);
    }

    ext_workspace_manager_v1_send_done(mgr.resource);
}

void ExtWorkspaceGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ExtWorkspaceGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    const std::uint32_t clamped = std::min(version, Version);
    wl_resource* const res =
        wl_resource_create(client, &ext_workspace_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto binding = std::make_unique<ManagerBinding>();
    binding->owner = self;
    binding->resource = res;
    ManagerBinding* const raw = binding.get();
    self->m_managers.emplace(res, std::move(binding));

    static const struct ext_workspace_manager_v1_interface kMgrIface = {
        .commit = &ExtWorkspaceGlobal::managerCommit,
        .stop = &ExtWorkspaceGlobal::managerStop,
    };
    wl_resource_set_implementation(res, &kMgrIface, raw, [](wl_resource* r) {
        auto* m = static_cast<ManagerBinding*>(wl_resource_get_user_data(r));
        if (m && m->owner) {
            m->owner->m_managers.erase(r);
        }
    });

    self->syncManager(*raw);
}

void ExtWorkspaceGlobal::managerCommit(wl_client*, wl_resource* resource)
{
    auto* mgr = static_cast<ManagerBinding*>(wl_resource_get_user_data(resource));
    if (!mgr || !mgr->owner || !mgr->owner->m_compositor || mgr->stopped) {
        return;
    }
    ExtWorkspaceGlobal* const self = mgr->owner;
    std::vector<PendingOp> ops = std::move(mgr->pendingOps);
    mgr->pendingOps.clear();
    if (ops.empty()) {
        return;
    }

    self->m_inCommit = true;
    for (const PendingOp& op : ops) {
        switch (op.kind) {
        case PendingOp::Kind::Activate:
            if (self->m_compositor->workspaces().alive(op.workspace)) {
                (void)self->m_compositor->activateWorkspace(op.workspace);
            }
            break;
        case PendingOp::Kind::CreateWorkspace:
            (void)self->m_compositor->createWorkspace(op.name);
            break;
        case PendingOp::Kind::RemoveWorkspace:
            if (self->m_compositor->workspaces().alive(op.workspace)) {
                (void)self->m_compositor->removeWorkspace(op.workspace);
            }
            break;
        }
    }
    self->m_inCommit = false;
    self->notifyWorkspacesChanged();
}

void ExtWorkspaceGlobal::managerStop(wl_client*, wl_resource* resource)
{
    auto* mgr = static_cast<ManagerBinding*>(wl_resource_get_user_data(resource));
    if (!mgr || mgr->stopped) {
        return;
    }
    mgr->stopped = true;
    ext_workspace_manager_v1_send_finished(resource);
    wl_resource_destroy(resource);
}

void ExtWorkspaceGlobal::groupCreateWorkspace(wl_client*, wl_resource* resource, const char* workspace)
{
    auto* grp = static_cast<GroupBinding*>(wl_resource_get_user_data(resource));
    if (!grp || !grp->owner) {
        return;
    }
    const auto mit = grp->owner->m_managers.find(grp->managerResource);
    if (mit == grp->owner->m_managers.end() || !mit->second || mit->second->stopped) {
        return;
    }
    PendingOp op;
    op.kind = PendingOp::Kind::CreateWorkspace;
    op.name = workspace ? std::string(workspace) : std::string{};
    mit->second->pendingOps.push_back(std::move(op));
}

void ExtWorkspaceGlobal::groupDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtWorkspaceGlobal::wsDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtWorkspaceGlobal::wsActivate(wl_client*, wl_resource* resource)
{
    auto* ws = static_cast<WorkspaceBinding*>(wl_resource_get_user_data(resource));
    if (!ws || !ws->owner || ws->removed) {
        return;
    }
    const auto mit = ws->owner->m_managers.find(ws->managerResource);
    if (mit == ws->owner->m_managers.end() || !mit->second || mit->second->stopped) {
        return;
    }
    mit->second->pendingOps.push_back(PendingOp{PendingOp::Kind::Activate, ws->workspace, {}});
}

void ExtWorkspaceGlobal::wsDeactivate(wl_client*, wl_resource*)
{
    // Single-active-workspace model: deactivation happens by activating another workspace.
}

void ExtWorkspaceGlobal::wsAssign(wl_client*, wl_resource*, wl_resource*)
{
    // Single shared group across outputs.
}

void ExtWorkspaceGlobal::wsRemove(wl_client*, wl_resource* resource)
{
    auto* ws = static_cast<WorkspaceBinding*>(wl_resource_get_user_data(resource));
    if (!ws || !ws->owner || ws->removed) {
        return;
    }
    const auto mit = ws->owner->m_managers.find(ws->managerResource);
    if (mit == ws->owner->m_managers.end() || !mit->second || mit->second->stopped) {
        return;
    }
    mit->second->pendingOps.push_back(PendingOp{PendingOp::Kind::RemoveWorkspace, ws->workspace, {}});
}

#endif

} // namespace Phosphor
