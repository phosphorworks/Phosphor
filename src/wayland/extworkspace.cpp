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
    for (auto& [res, grp] : m_groups) {
        if (grp) {
            grp->enteredOutputs.erase(std::remove(grp->enteredOutputs.begin(), grp->enteredOutputs.end(), outputRes),
                                      grp->enteredOutputs.end());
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
    const bool perOutput = (m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput);

    // 1. Determine desired workspace groups (one per enabled output in PerOutput mode,
    //    or one shared OutputId{} group in GlobalSync mode).
    std::vector<OutputId> desiredGroups;
    if (perOutput) {
        for (const OutputId oid : m_compositor->outputs().ids()) {
            if (const OutputHot* const oh = m_compositor->outputs().hot(oid); oh && oh->enabled) {
                desiredGroups.push_back(oid);
            }
        }
    }
    if (desiredGroups.empty()) {
        desiredGroups.push_back(OutputId{});
    }

    // Prune announced groups that are no longer desired so later re-enable or mode switches recreate them.
    for (auto it = mgr.announcedGroups.begin(); it != mgr.announcedGroups.end();) {
        if (std::find(desiredGroups.begin(), desiredGroups.end(), *it) == desiredGroups.end()) {
            it = mgr.announcedGroups.erase(it);
        } else {
            ++it;
        }
    }

    // Retire groups that are no longer desired (mode switch or removed output).
    std::vector<OutputId> staleGroupKeys;
    for (const auto& [outKey, gres] : mgr.groupsByOutput) {
        if (std::find(desiredGroups.begin(), desiredGroups.end(), outKey) == desiredGroups.end()) {
            staleGroupKeys.push_back(outKey);
        }
    }
    for (const OutputId outKey : staleGroupKeys) {
        wl_resource* const gres = mgr.groupsByOutput[outKey];
        mgr.groupsByOutput.erase(outKey);
        mgr.announcedGroups.erase(outKey);
        const auto git = m_groups.find(gres);
        if (git == m_groups.end() || !git->second || git->second->removed) {
            continue;
        }
        GroupBinding& gb = *git->second;
        for (const WorkspaceId wsId : gb.enteredWorkspaces) {
            if (const auto wit = mgr.workspacesById.find(wsId); wit != mgr.workspacesById.end()) {
                ext_workspace_group_handle_v1_send_workspace_leave(gres, wit->second);
                if (const auto wbit = m_workspaces.find(wit->second); wbit != m_workspaces.end() && wbit->second) {
                    wbit->second->inGroup = false;
                }
            }
        }
        gb.enteredWorkspaces.clear();
        for (wl_resource* ores : gb.enteredOutputs) {
            ext_workspace_group_handle_v1_send_output_leave(gres, ores);
        }
        gb.enteredOutputs.clear();
        gb.removed = true;
        ext_workspace_group_handle_v1_send_removed(gres);
    }

    // Create handles for newly desired groups.
    for (const OutputId outKey : desiredGroups) {
        if (mgr.groupsByOutput.find(outKey) != mgr.groupsByOutput.end()
            || mgr.announcedGroups.find(outKey) != mgr.announcedGroups.end()) {
            continue;
        }
        wl_resource* const gres = wl_resource_create(client, &ext_workspace_group_handle_v1_interface, ver, 0);
        if (!gres) {
            continue;
        }
        auto gb = std::make_unique<GroupBinding>();
        gb->owner = this;
        gb->resource = gres;
        gb->managerResource = mgr.resource;
        gb->output = outKey;
        GroupBinding* const rawG = gb.get();
        m_groups.emplace(gres, std::move(gb));
        mgr.groupsByOutput.emplace(outKey, gres);
        mgr.announcedGroups.insert(outKey);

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
                mit != g->owner->m_managers.end() && mit->second) {
                const auto git = mit->second->groupsByOutput.find(g->output);
                if (git != mit->second->groupsByOutput.end() && git->second == r) {
                    for (const WorkspaceId wsId : g->enteredWorkspaces) {
                        if (const auto wit = mit->second->workspacesById.find(wsId);
                            wit != mit->second->workspacesById.end()) {
                            if (const auto wbit = g->owner->m_workspaces.find(wit->second);
                                wbit != g->owner->m_workspaces.end() && wbit->second
                                && wbit->second->currentGroupOutput == g->output) {
                                wbit->second->inGroup = false;
                            }
                        }
                    }
                    mit->second->groupsByOutput.erase(git);
                }
            }
            g->owner->m_groups.erase(r);
        });

        ext_workspace_manager_v1_send_workspace_group(mgr.resource, gres);
        ext_workspace_group_handle_v1_send_capabilities(
            gres, EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE);
    }

    // 2. Sync output membership for every active group.
    for (const auto& [outKey, gres] : mgr.groupsByOutput) {
        const auto git = m_groups.find(gres);
        if (git == m_groups.end() || !git->second || git->second->removed) {
            continue;
        }
        GroupBinding& gb = *git->second;
        std::vector<wl_resource*> currentOutputs;
        if (outKey.isValid()) {
            if (const OutputHot* const oh = m_compositor->outputs().hot(outKey); oh && oh->enabled) {
                currentOutputs = m_compositor->outputManager().outputResourcesForClient(outKey, client);
            }
        } else {
            for (const OutputId oid : m_compositor->outputs().ids()) {
                if (const OutputHot* const oh = m_compositor->outputs().hot(oid); oh && oh->enabled) {
                    for (wl_resource* ores : m_compositor->outputManager().outputResourcesForClient(oid, client)) {
                        currentOutputs.push_back(ores);
                    }
                }
            }
        }
        for (wl_resource* prev : gb.enteredOutputs) {
            if (std::find(currentOutputs.begin(), currentOutputs.end(), prev) == currentOutputs.end()) {
                ext_workspace_group_handle_v1_send_output_leave(gres, prev);
            }
        }
        for (wl_resource* cur : currentOutputs) {
            if (std::find(gb.enteredOutputs.begin(), gb.enteredOutputs.end(), cur) == gb.enteredOutputs.end()) {
                ext_workspace_group_handle_v1_send_output_enter(gres, cur);
            }
        }
        gb.enteredOutputs = std::move(currentOutputs);
    }

    // 3. Retire removed workspaces.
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
            WorkspaceBinding& wb = *wit->second;
            wb.removed = true;
            if (wb.inGroup) {
                if (const auto git = mgr.groupsByOutput.find(wb.currentGroupOutput); git != mgr.groupsByOutput.end()) {
                    ext_workspace_group_handle_v1_send_workspace_leave(git->second, wres);
                    if (const auto gbit = m_groups.find(git->second); gbit != m_groups.end() && gbit->second) {
                        auto& ew = gbit->second->enteredWorkspaces;
                        ew.erase(std::remove(ew.begin(), ew.end(), wsId), ew.end());
                    }
                }
                wb.inGroup = false;
            }
            ext_workspace_handle_v1_send_removed(wres);
        }
    }

    // 4. Create/update handles for all live workspaces in display order.
    const auto& ordered = m_compositor->orderedWorkspaces();
    bool is2D = (m_compositor->workspaceGridRows() > 1);
    const bool canAssign = (perOutput && desiredGroups.size() > 1);
    std::unordered_map<OutputId, std::size_t> countByOutput;
    for (const WorkspaceId wsId : ordered) {
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(wsId)) {
            if (wh->row > 0) {
                is2D = true;
            }
            ++countByOutput[perOutput ? wh->output : OutputId{}];
        }
    }

    for (std::size_t idx = 0; idx < ordered.size(); ++idx) {
        const WorkspaceId wsId = ordered[idx];
        const WorkspaceHot* const wh = m_compositor->workspaces().hot(wsId);
        const WorkspaceCold* const wc = m_compositor->workspaces().cold(wsId);
        if (!wh || !wc) {
            continue;
        }

        const OutputId targetGroupKey = perOutput ? wh->output : OutputId{};

        wl_resource* wres = nullptr;
        WorkspaceBinding* wbPtr = nullptr;
        bool isNew = false;
        if (const auto it = mgr.workspacesById.find(wsId); it != mgr.workspacesById.end()) {
            wres = it->second;
            if (const auto wit = m_workspaces.find(wres); wit != m_workspaces.end()) {
                wbPtr = wit->second.get();
            }
        } else if (mgr.announcedWorkspaces.find(wsId) != mgr.announcedWorkspaces.end()) {
            // Client explicitly destroyed its handle for this live workspace. Do not respawn it.
            continue;
        } else {
            wres = wl_resource_create(client, &ext_workspace_handle_v1_interface, ver, 0);
            if (!wres) {
                continue;
            }
            auto wb = std::make_unique<WorkspaceBinding>();
            wb->owner = this;
            wb->resource = wres;
            wb->managerResource = mgr.resource;
            wb->workspace = wsId;
            wbPtr = wb.get();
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
            wl_resource_set_implementation(wres, &kWsIface, wbPtr, [](wl_resource* r) {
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
                    if (w->inGroup) {
                        if (const auto git = mit->second->groupsByOutput.find(w->currentGroupOutput);
                            git != mit->second->groupsByOutput.end()) {
                            if (const auto gbit = w->owner->m_groups.find(git->second);
                                gbit != w->owner->m_groups.end() && gbit->second) {
                                auto& ew = gbit->second->enteredWorkspaces;
                                ew.erase(std::remove(ew.begin(), ew.end(), w->workspace), ew.end());
                            }
                        }
                    }
                }
                w->owner->m_workspaces.erase(r);
            });

            ext_workspace_manager_v1_send_workspace(mgr.resource, wres);
            isNew = true;
        }

        // Sync group enter/leave membership when new or moved between output groups.
        if (wbPtr && (!wbPtr->inGroup || wbPtr->currentGroupOutput != targetGroupKey)) {
            if (wbPtr->inGroup) {
                if (const auto oldGit = mgr.groupsByOutput.find(wbPtr->currentGroupOutput);
                    oldGit != mgr.groupsByOutput.end()) {
                    ext_workspace_group_handle_v1_send_workspace_leave(oldGit->second, wres);
                    if (const auto gbit = m_groups.find(oldGit->second); gbit != m_groups.end() && gbit->second) {
                        auto& ew = gbit->second->enteredWorkspaces;
                        ew.erase(std::remove(ew.begin(), ew.end(), wsId), ew.end());
                    }
                }
                wbPtr->inGroup = false;
            }
            if (const auto newGit = mgr.groupsByOutput.find(targetGroupKey); newGit != mgr.groupsByOutput.end()) {
                ext_workspace_group_handle_v1_send_workspace_enter(newGit->second, wres);
                if (const auto gbit = m_groups.find(newGit->second); gbit != m_groups.end() && gbit->second) {
                    gbit->second->enteredWorkspaces.push_back(wsId);
                }
                wbPtr->currentGroupOutput = targetGroupKey;
                wbPtr->inGroup = true;
            }
        }

        if (isNew) {
            const std::string stableId = !wc->uuid.empty() ? wc->uuid : ("ws-" + std::to_string(wh->number));
            ext_workspace_handle_v1_send_id(wres, stableId.c_str());
        }
        ext_workspace_handle_v1_send_name(wres, wc->name.c_str());

        wl_array coords;
        wl_array_init(&coords);
        if (is2D) {
            if (auto* xElem = static_cast<std::uint32_t*>(wl_array_add(&coords, sizeof(std::uint32_t)))) {
                *xElem = wh->column;
            }
            if (auto* yElem = static_cast<std::uint32_t*>(wl_array_add(&coords, sizeof(std::uint32_t)))) {
                *yElem = wh->row;
            }
        } else {
            if (auto* elem = static_cast<std::uint32_t*>(wl_array_add(&coords, sizeof(std::uint32_t)))) {
                *elem = wh->column;
            }
        }
        ext_workspace_handle_v1_send_coordinates(wres, &coords);
        wl_array_release(&coords);

        std::uint32_t state = 0;
        if (wh->active) {
            state |= EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE;
        }
        ext_workspace_handle_v1_send_state(wres, state);

        const std::size_t groupSize = countByOutput[perOutput ? wh->output : OutputId{}];
        std::uint32_t caps = EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE;
        if (groupSize > 1) {
            caps |= EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE;
        }
        if (canAssign) {
            caps |= EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ASSIGN;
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
            if (op.output.isValid() && self->m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput) {
                const OutputHot* const oh = self->m_compositor->outputs().hot(op.output);
                if (!oh || !oh->enabled) {
                    break;
                }
            }
            (void)self->m_compositor->createWorkspace(op.name, op.output);
            break;
        case PendingOp::Kind::RemoveWorkspace:
            if (self->m_compositor->workspaces().alive(op.workspace)) {
                (void)self->m_compositor->removeWorkspace(op.workspace);
            }
            break;
        case PendingOp::Kind::AssignWorkspace:
            if (self->m_compositor->workspaces().alive(op.workspace) && op.output.isValid()) {
                if (const OutputHot* const oh = self->m_compositor->outputs().hot(op.output); oh && oh->enabled) {
                    (void)self->m_compositor->assignWorkspaceToOutput(op.workspace, op.output);
                }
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
    if (!grp || !grp->owner || grp->removed) {
        return;
    }
    const auto mit = grp->owner->m_managers.find(grp->managerResource);
    if (mit == grp->owner->m_managers.end() || !mit->second || mit->second->stopped) {
        return;
    }
    PendingOp op;
    op.kind = PendingOp::Kind::CreateWorkspace;
    op.output = grp->output;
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
    mit->second->pendingOps.push_back(PendingOp{PendingOp::Kind::Activate, ws->workspace, {}, {}});
}

void ExtWorkspaceGlobal::wsDeactivate(wl_client*, wl_resource*)
{
    // Each workspace group keeps one active workspace, so activating another workspace deactivates the current one.
}

void ExtWorkspaceGlobal::wsAssign(wl_client*, wl_resource* resource, wl_resource* groupRes)
{
    auto* ws = static_cast<WorkspaceBinding*>(wl_resource_get_user_data(resource));
    if (!ws || !ws->owner || ws->removed || !groupRes) {
        return;
    }
    const auto git = ws->owner->m_groups.find(groupRes);
    if (git == ws->owner->m_groups.end() || !git->second || git->second->removed
        || git->second->managerResource != ws->managerResource || !git->second->output.isValid()) {
        return;
    }
    const auto mit = ws->owner->m_managers.find(ws->managerResource);
    if (mit == ws->owner->m_managers.end() || !mit->second || mit->second->stopped) {
        return;
    }
    mit->second->pendingOps.push_back(
        PendingOp{PendingOp::Kind::AssignWorkspace, ws->workspace, git->second->output, {}});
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
    mit->second->pendingOps.push_back(PendingOp{PendingOp::Kind::RemoveWorkspace, ws->workspace, {}, {}});
}

#endif

} // namespace Phosphor
