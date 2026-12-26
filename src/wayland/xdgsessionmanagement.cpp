// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgSessionManagement.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
#include "xdg-session-management-v1-server-protocol.h"
#endif

#include <algorithm>
#include <utility>

namespace Phosphor {

XdgSessionManagementGlobal::~XdgSessionManagementGlobal()
{
    destroy();
    clearBindings();
}

bool XdgSessionManagementGlobal::init(Compositor& compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!display) {
        return false;
    }
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    m_shuttingDown = false;
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xdg_session_manager_v1_interface, static_cast<int>(Version), this,
                                &XdgSessionManagementGlobal::bind);
    if (!m_global) {
        m_compositor = nullptr;
        return false;
    }
    if (wl_event_loop* const loop = wl_display_get_event_loop(display)) {
        m_flushTimer = wl_event_loop_add_timer(loop, &XdgSessionManagementGlobal::onFlushTimer, this);
    }
    return true;
#else
    (void)compositor;
    return true;
#endif
}

void XdgSessionManagementGlobal::destroy()
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    m_shuttingDown = true;
    if (m_flushTimer) {
        wl_event_source_remove(m_flushTimer);
        m_flushTimer = nullptr;
    }
#endif
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void XdgSessionManagementGlobal::clearBindings()
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (m_flushTimer) {
        wl_event_source_remove(m_flushTimer);
        m_flushTimer = nullptr;
    }
    for (wl_resource* res : m_managerResources) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_managerResources.clear();

    for (auto& [res, binding] : m_toplevelHandleBindings) {
        wl_resource_set_user_data(res, nullptr);
        if (binding && binding->membership) {
            binding->membership->handleResource = nullptr;
            binding->membership->inert = true;
            binding->membership->session = nullptr;
        }
    }
    m_toplevelHandleBindings.clear();

    for (auto& [res, binding] : m_sessionBindings) {
        wl_resource_set_user_data(res, nullptr);
        if (binding) {
            for (auto& [_, membership] : binding->activeByName) {
                if (membership) {
                    membership->inert = true;
                    membership->session = nullptr;
                }
            }
            binding->activeByName.clear();
        }
    }
    m_sessionBindings.clear();
    m_activeSessionsById.clear();
    m_activeMembershipsByToplevel.clear();
    m_restoredWorkspaces.clear();
#endif
    m_compositor = nullptr;
}

bool XdgSessionManagementGlobal::setStorePath(std::filesystem::path path)
{
    m_store.setPath(std::move(path));
    m_dirty = false;
    return m_store.load();
}

bool XdgSessionManagementGlobal::flushStore()
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (m_flushTimer) {
        wl_event_source_timer_update(m_flushTimer, 0);
    }
#endif
    if (!m_dirty || m_store.path().empty()) {
        return true;
    }
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (!m_store.save(activeSessionPredicate())) {
        return false;
    }
#else
    if (!m_store.save()) {
        return false;
    }
#endif
    m_dirty = false;
    return true;
}

bool XdgSessionManagementGlobal::flushPending()
{
    return flushStore();
}

void XdgSessionManagementGlobal::snapshotAllAndFlush()
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    m_shuttingDown = true;
    if (m_compositor) {
        for (auto& [_, binding] : m_sessionBindings) {
            if (binding && !binding->inert && !binding->removed) {
                snapshotSessionToplevels(*binding);
            }
        }
    }
#endif
    (void)flushStore();
}

#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
WorkspaceId XdgSessionManagementGlobal::resolveSavedWorkspace(const ToplevelSessionRecord& rec, OutputId output)
{
    const WorkspaceConfig& config = m_compositor->workspaceConfig();
    const auto& workspaces = m_compositor->workspaces();
    const auto fits = [&](WorkspaceId wid) {
        const WorkspaceHot* const wh = workspaces.hot(wid);
        return wh && (config.mode != WorkspaceSwitchMode::PerOutput || !output.isValid() || wh->output == output);
    };
    const WorkspaceId active =
        output.isValid() ? m_compositor->activeWorkspaceForOutput(output) : m_compositor->activeWorkspace();
    if (rec.workspaceUuid.empty() && rec.workspaceNumber == 0) {
        return active;
    }
    // The UUIDs of one compositor run differ in their last group only.
    const auto runOf = [](std::string_view uuid) {
        return uuid.substr(0, uuid.rfind('-'));
    };
    bool fromThisRun = false;
    if (!rec.workspaceUuid.empty()) {
        for (const WorkspaceId wid : workspaces.ids()) {
            const WorkspaceCold* const wc = workspaces.cold(wid);
            if (wc && wc->uuid == rec.workspaceUuid && fits(wid)) {
                return wid;
            }
            fromThisRun = fromThisRun || (wc && runOf(wc->uuid) == runOf(rec.workspaceUuid));
        }
    }
    std::erase_if(m_restoredWorkspaces, [&](const auto& entry) {
        return !workspaces.alive(entry.second.id);
    });
    const std::string key = rec.workspaceUuid.empty() ? std::to_string(rec.workspaceNumber) : rec.workspaceUuid;
    if (const auto it = m_restoredWorkspaces.find(key); it != m_restoredWorkspaces.end() && fits(it->second.id)) {
        return it->second.id;
    }
    WorkspaceId place;
    for (const auto& [otherKey, other] : m_restoredWorkspaces) {
        // The same number in the records of two earlier runs is the same workspace for the user. In one run, two UUIDs
        // are two workspaces that had the number one after the other.
        if (other.number == rec.workspaceNumber && !fromThisRun && runOf(otherKey) != runOf(key) && fits(other.id)) {
            place = other.id;
            break;
        }
    }
    // Another saved workspace can have the number now, because the row closes its gaps.
    const auto isTaken = [&](WorkspaceId wid) {
        return config.dynamic
            && std::any_of(m_restoredWorkspaces.begin(), m_restoredWorkspaces.end(), [wid](const auto& entry) {
                   return entry.second.id == wid;
               });
    };
    for (const WorkspaceId wid : workspaces.ids()) {
        const WorkspaceHot* const wh = workspaces.hot(wid);
        if (!place.isValid() && !(fromThisRun && config.dynamic) && rec.workspaceNumber > 0 && wh
            && wh->number == rec.workspaceNumber && fits(wid) && !isTaken(wid)) {
            place = wid;
        }
    }
    if (!place.isValid()) {
        if (!config.dynamic) {
            return active; // The user chose the number of workspaces.
        }
        // The dynamic row has no gaps, so the windows of the saved workspace get one of their own at its end. An
        // empty workspace is free again, also when windows of another saved one were there.
        place = m_compositor->spareWorkspace(output, /*besideActive=*/true);
        std::erase_if(m_restoredWorkspaces, [place](const auto& entry) {
            return entry.second.id == place;
        });
    }
    m_restoredWorkspaces.insert_or_assign(key, RestoredWorkspace{.id = place, .number = rec.workspaceNumber});
    return place;
}
#endif

RectI XdgSessionManagementGlobal::applyPendingRestore(XdgToplevelId toplevelId, bool& outRestored)
{
    outRestored = false;
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (!m_compositor || !toplevelId.isValid() || m_activeMembershipsByToplevel.empty()) {
        return {};
    }
    const auto it = m_activeMembershipsByToplevel.find(toplevelId);
    if (it == m_activeMembershipsByToplevel.end() || !it->second) {
        return {};
    }
    ToplevelMembership& membership = *it->second;
    if (membership.inert || !membership.pendingRestore) {
        return {};
    }
    membership.pendingRestore = false;
    membership.pendingEmitRestored = true;
    outRestored = true;

    XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(toplevelId);
    ViewHot* const vh = tl ? m_compositor->views().hot(tl->view) : nullptr;
    if (!tl || !vh) {
        return {};
    }
    const ToplevelSessionRecord& rec = membership.restoreRecord;

    // Resolve saved output by name. Fall back to the primary or first enabled output if unplugged.
    OutputId targetOutput;
    if (!rec.outputName.empty()) {
        const OutputId candidate = m_compositor->outputByName(rec.outputName);
        if (const OutputHot* const oh = m_compositor->outputs().hot(candidate); oh && oh->enabled) {
            targetOutput = candidate;
        }
    }
    if (!targetOutput.isValid()) {
        const OutputId primary = m_compositor->primaryOutput();
        if (const OutputHot* const oh = m_compositor->outputs().hot(primary); oh && oh->enabled) {
            targetOutput = primary;
        } else if (const OutputHot* const curOh = m_compositor->outputs().hot(vh->output); curOh && curOh->enabled) {
            targetOutput = vh->output;
        } else {
            for (const OutputId oid : m_compositor->outputs().ids()) {
                if (const OutputHot* const oh = m_compositor->outputs().hot(oid); oh && oh->enabled) {
                    targetOutput = oid;
                    break;
                }
            }
        }
    }
    if (targetOutput.isValid()) {
        vh->output = targetOutput;
    }

    const WorkspaceId targetWorkspace = resolveSavedWorkspace(rec, targetOutput);
    if (targetWorkspace.isValid()) {
        vh->workspace = targetWorkspace;
        vh->hasPinnedWorkspaces = false;
        if (ViewCold* const vc = m_compositor->views().cold(tl->view)) {
            vc->pinnedWorkspaces.clear();
        }
    }

    if (rec.hasFloating) {
        vh->floating = rec.floating;
    }
    if (rec.minimized) {
        vh->minimized = true;
    }
    if (rec.maximized) {
        tl->maximized = true;
    }
    if (rec.fullscreen) {
        tl->fullscreen = true;
    }

    if (rec.hasGeometry && rec.geometry.width > 0 && rec.geometry.height > 0) {
        RectI clamped = rec.geometry;
        if (tl->minWidth > 0) {
            clamped.width = std::max(clamped.width, tl->minWidth);
        }
        if (tl->minHeight > 0) {
            clamped.height = std::max(clamped.height, tl->minHeight);
        }
        if (tl->maxWidth > 0) {
            clamped.width = std::min(clamped.width, tl->maxWidth);
        }
        if (tl->maxHeight > 0) {
            clamped.height = std::min(clamped.height, tl->maxHeight);
        }
        if (const OutputHot* const oh = m_compositor->outputs().hot(vh->output)) {
            const RectI area = oh->workArea();
            if (!area.isEmpty()) {
                clamped = m_compositor->clampContentGeometryToUsableArea(tl->view, clamped, area);
            }
        }
        if (!clamped.isEmpty()) {
            vh->geometry = clamped;
            vh->pendingGeometry = clamped;
            vh->geometryIsState = false;
            vh->hasExplicitGeometry = true;
            vh->hasTileGeometry = rec.tiled;
            vh->hasRestoredFreePlace = !rec.tiled;
            m_compositor->scene().setGeometry(vh->viewRootNode, clamped);
            if (!tl->maximized && !tl->fullscreen) {
                return clamped;
            }
        }
    }
    return {};
#else
    (void)toplevelId;
    return {};
#endif
}

void XdgSessionManagementGlobal::emitPendingToplevelRestored(XdgToplevelId toplevelId)
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (!toplevelId.isValid() || m_activeMembershipsByToplevel.empty()) {
        return;
    }
    const auto it = m_activeMembershipsByToplevel.find(toplevelId);
    if (it == m_activeMembershipsByToplevel.end() || !it->second) {
        return;
    }
    ToplevelMembership& membership = *it->second;
    if (!membership.pendingEmitRestored) {
        return;
    }
    membership.pendingEmitRestored = false;
    if (!membership.inert && membership.handleResource) {
        xdg_toplevel_session_v1_send_restored(membership.handleResource);
    }
#else
    (void)toplevelId;
#endif
}

void XdgSessionManagementGlobal::onToplevelStateChanged(XdgToplevelId toplevelId, bool persistNow)
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (m_shuttingDown || !m_compositor || !toplevelId.isValid() || m_activeMembershipsByToplevel.empty()) {
        return;
    }
    const auto it = m_activeMembershipsByToplevel.find(toplevelId);
    if (it == m_activeMembershipsByToplevel.end() || !it->second) {
        return;
    }
    updateMembershipRecord(*it->second, /*requireMapped=*/true, persistNow);
#else
    (void)toplevelId;
    (void)persistNow;
#endif
}

void XdgSessionManagementGlobal::onToplevelUnmapped(XdgToplevelId toplevelId)
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (m_shuttingDown || !m_compositor || !toplevelId.isValid() || m_activeMembershipsByToplevel.empty()) {
        return;
    }
    const auto it = m_activeMembershipsByToplevel.find(toplevelId);
    if (it == m_activeMembershipsByToplevel.end() || !it->second) {
        return;
    }
    // The view is not mapped now, and it still has its last place.
    updateMembershipRecord(*it->second, /*requireMapped=*/false, /*persistNow=*/true);
#else
    (void)toplevelId;
#endif
}

void XdgSessionManagementGlobal::onToplevelDestroyed(XdgToplevelId toplevelId)
{
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    if (!toplevelId.isValid() || m_activeMembershipsByToplevel.empty()) {
        return;
    }
    const auto it = m_activeMembershipsByToplevel.find(toplevelId);
    if (it == m_activeMembershipsByToplevel.end()) {
        return;
    }
    std::shared_ptr<ToplevelMembership> membership = std::move(it->second);
    m_activeMembershipsByToplevel.erase(it);
    if (!membership) {
        return;
    }
    if (!m_shuttingDown && !membership->inert && membership->session && !membership->session->inert) {
        updateMembershipRecord(*membership, /*requireMapped=*/true, /*persistNow=*/true);
    }
    if (membership->session) {
        membership->session->activeByName.erase(membership->name);
        membership->session = nullptr;
    }
    membership->pendingRestore = false;
    membership->pendingEmitRestored = false;
    membership->inert = true;
#else
    (void)toplevelId;
#endif
}

#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT

SessionStore::ActivePredicate XdgSessionManagementGlobal::activeSessionPredicate() const
{
    return [this](std::string_view sid) -> bool {
        return m_activeSessionsById.contains(sid);
    };
}

SessionStore::ActivePredicate XdgSessionManagementGlobal::activeToplevelPredicate(const SessionBinding& sb) const
{
    return [&sb](std::string_view name) -> bool {
        return sb.activeByName.contains(name);
    };
}

bool XdgSessionManagementGlobal::captureToplevelState(XdgToplevelId toplevelId, ToplevelSessionRecord& outRecord) const
{
    if (!m_compositor) {
        return false;
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(toplevelId);
    const ViewHot* const vh = tl ? m_compositor->views().hot(tl->view) : nullptr;
    if (!tl || !vh) {
        return false;
    }
    ToplevelSessionRecord rec{};
    if (const OutputCold* const oc = m_compositor->outputs().cold(vh->output)) {
        if (oc->name.size() <= SessionStore::kMaxOutputNameBytes) {
            rec.outputName = oc->name;
        }
    }
    if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(vh->workspace)) {
        rec.workspaceNumber = wh->number;
    }
    if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(vh->workspace)) {
        if (wc->uuid.size() <= SessionStore::kMaxWorkspaceUuidBytes) {
            rec.workspaceUuid = wc->uuid;
        }
    }

    rec.maximized = tl->maximized;
    rec.fullscreen = tl->fullscreen;
    rec.minimized = vh->minimized;
    // The next session has no engine that remembers why the window floats.
    rec.floating = vh->floating && !vh->floatsWithoutChoice;
    rec.hasFloating = true;
    // The saved geometry is that of a tile also while a maximized or fullscreen window covers it.
    rec.tiled = vh->hasZoneFrame || vh->hasTileGeometry || m_compositor->isViewTiled(tl->view);

    RectI savedGeom;
    if (tl->fullscreen && !vh->preFullscreenGeometry.isEmpty()) {
        savedGeom = vh->preFullscreenGeometry;
    } else if (tl->maximized && !vh->preMaximizedGeometry.isEmpty()) {
        savedGeom = vh->preMaximizedGeometry;
    } else if (!vh->geometry.isEmpty()) {
        savedGeom = vh->geometry;
    }
    if (!savedGeom.isEmpty()) {
        // The window opens again without its tab group.
        rec.geometry = m_compositor->placeWithoutTabs(tl->view, savedGeom);
        rec.hasGeometry = true;
    }
    rec.lastUsedEpochSec = SessionStore::currentEpochSeconds();
    outRecord = std::move(rec);
    return true;
}

void XdgSessionManagementGlobal::updateMembershipRecord(ToplevelMembership& membership, bool requireMapped,
                                                        bool persistNow)
{
    if (membership.inert || !membership.session || membership.session->inert || membership.session->removed
        || !m_compositor) {
        return;
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(membership.toplevelId);
    const ViewHot* const vh = tl ? m_compositor->views().hot(tl->view) : nullptr;
    if (!tl || !vh) {
        return;
    }
    if (requireMapped && !vh->mapped) {
        return;
    }
    ToplevelSessionRecord rec{};
    if (!captureToplevelState(membership.toplevelId, rec)) {
        return;
    }
    const ToplevelSessionRecord* const existing = m_store.findToplevel(membership.session->sessionId, membership.name);
    if (existing && existing->sameStateAs(rec)) {
        if (persistNow && m_dirty) {
            scheduleFlush();
        }
        return;
    }
    if (m_store.upsertToplevel(membership.session->sessionId, membership.name, rec,
                               activeToplevelPredicate(*membership.session))) {
        m_dirty = true;
        if (persistNow) {
            scheduleFlush();
        }
    }
}

int XdgSessionManagementGlobal::onFlushTimer(void* data)
{
    auto* self = static_cast<XdgSessionManagementGlobal*>(data);
    if (self && !self->m_shuttingDown) {
        (void)self->flushStore();
    }
    return 0;
}

void XdgSessionManagementGlobal::scheduleFlush() noexcept
{
    if (m_shuttingDown || !m_dirty || m_store.path().empty()) {
        return;
    }
    if (m_flushTimer) {
        wl_event_source_timer_update(m_flushTimer, static_cast<int>(kFlushDebounceMs));
    }
}

void XdgSessionManagementGlobal::snapshotSessionToplevels(SessionBinding& sb)
{
    if (sb.inert || sb.removed || !m_compositor) {
        return;
    }
    for (auto& [_, membership] : sb.activeByName) {
        if (membership && !membership->inert) {
            updateMembershipRecord(*membership, /*requireMapped=*/true, /*persistNow=*/false);
        }
    }
}

void XdgSessionManagementGlobal::detachSessionMemberships(SessionBinding& sb)
{
    for (auto& [_, membership] : sb.activeByName) {
        if (!membership) {
            continue;
        }
        m_activeMembershipsByToplevel.erase(membership->toplevelId);
        membership->session = nullptr;
        membership->pendingRestore = false;
        membership->pendingEmitRestored = false;
        membership->inert = true;
    }
    sb.activeByName.clear();
}

void XdgSessionManagementGlobal::createInertToplevelHandle(wl_client* client, std::uint32_t version, std::uint32_t id)
{
    (void)createToplevelHandle(client, version, id, nullptr);
}

bool XdgSessionManagementGlobal::createToplevelHandle(wl_client* client, std::uint32_t version, std::uint32_t id,
                                                      std::shared_ptr<ToplevelMembership> membership)
{
    wl_resource* const res = wl_resource_create(client, &xdg_toplevel_session_v1_interface,
                                                static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return false;
    }
    static constexpr struct xdg_toplevel_session_v1_interface kToplevelSessionImpl = {
        .destroy = &XdgSessionManagementGlobal::toplevelSessionDestroy,
        .rename = &XdgSessionManagementGlobal::toplevelSessionRename,
    };

    if (membership) {
        membership->handleResource = res;
    }
    auto binding = std::make_unique<ToplevelHandleBinding>(ToplevelHandleBinding{this, std::move(membership)});
    ToplevelHandleBinding* const raw = binding.get();
    m_toplevelHandleBindings.emplace(res, std::move(binding));

    wl_resource_set_implementation(res, &kToplevelSessionImpl, raw, [](wl_resource* r) {
        auto* hb = static_cast<ToplevelHandleBinding*>(wl_resource_get_user_data(r));
        if (!hb) {
            return;
        }
        XdgSessionManagementGlobal* const owner = hb->owner;
        if (hb->membership && hb->membership->handleResource == r) {
            hb->membership->handleResource = nullptr;
        }
        if (owner) {
            owner->m_toplevelHandleBindings.erase(r);
        }
    });
    return true;
}

void XdgSessionManagementGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgSessionManagementGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* const res =
        wl_resource_create(client, &xdg_session_manager_v1_interface, static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct xdg_session_manager_v1_interface kMgrImpl = {
        .destroy = &XdgSessionManagementGlobal::mgrDestroy,
        .get_session = &XdgSessionManagementGlobal::mgrGetSession,
    };
    self->m_managerResources.push_back(res);
    wl_resource_set_implementation(res, &kMgrImpl, self, [](wl_resource* r) {
        auto* owner = static_cast<XdgSessionManagementGlobal*>(wl_resource_get_user_data(r));
        if (!owner) {
            return;
        }
        owner->m_managerResources.erase(
            std::remove(owner->m_managerResources.begin(), owner->m_managerResources.end(), r),
            owner->m_managerResources.end());
    });
}

void XdgSessionManagementGlobal::mgrDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgSessionManagementGlobal::mgrGetSession(wl_client* client, wl_resource* resource, std::uint32_t id,
                                               std::uint32_t reason, const char* sessionId)
{
    auto* self = static_cast<XdgSessionManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    const std::uint32_t ver = static_cast<std::uint32_t>(wl_resource_get_version(resource));
    if (!xdg_session_manager_v1_reason_is_valid(reason, ver)) {
        wl_resource_post_error(resource, XDG_SESSION_MANAGER_V1_ERROR_INVALID_REASON, "invalid session reason");
        return;
    }
    if (sessionId != nullptr) {
        if (!SessionStore::isValidIdentifier(sessionId, SessionStore::kMaxSessionIdBytes)) {
            wl_resource_post_error(resource, XDG_SESSION_MANAGER_V1_ERROR_INVALID_SESSION_ID,
                                   "invalid session identifier");
            return;
        }
    }

    SessionBinding* replacedSession = nullptr;
    bool restoringExisting = false;
    std::string resolvedSessionId;

    if (sessionId != nullptr) {
        const auto activeIt = self->m_activeSessionsById.find(sessionId);
        if (activeIt != self->m_activeSessionsById.end() && activeIt->second) {
            if (activeIt->second->client == client) {
                wl_resource_post_error(resource, XDG_SESSION_MANAGER_V1_ERROR_IN_USE,
                                       "session is already in use by this client");
                return;
            }
            replacedSession = activeIt->second;
            restoringExisting = true;
            resolvedSessionId = sessionId;
        } else if (self->m_store.hasSession(sessionId)) {
            restoringExisting = true;
            resolvedSessionId = sessionId;
        }
    }

    if (!replacedSession && self->m_activeSessionsById.size() >= SessionStore::kMaxSessions) {
        wl_client_post_no_memory(client);
        return;
    }

    const std::int64_t nowEpoch = SessionStore::currentEpochSeconds();
    if (!restoringExisting) {
        resolvedSessionId = self->m_store.generateUniqueSessionId(self->activeSessionPredicate());
        if (!self->m_store.createSession(resolvedSessionId, nowEpoch, self->activeSessionPredicate())) {
            wl_client_post_no_memory(client);
            return;
        }
    }

    wl_resource* const sessionRes =
        wl_resource_create(client, &xdg_session_v1_interface, static_cast<int>(std::min(ver, Version)), id);
    if (!sessionRes) {
        if (!restoringExisting) {
            (void)self->m_store.removeSession(resolvedSessionId);
        }
        wl_client_post_no_memory(client);
        return;
    }

    if (replacedSession) {
        self->snapshotSessionToplevels(*replacedSession);
        self->detachSessionMemberships(*replacedSession);
        replacedSession->inert = true;
        self->m_activeSessionsById.erase(resolvedSessionId);
        if (replacedSession->resource) {
            xdg_session_v1_send_replaced(replacedSession->resource);
        }
    }

    if (restoringExisting) {
        (void)self->m_store.touchSession(resolvedSessionId, nowEpoch);
    }

    static constexpr struct xdg_session_v1_interface kSessionImpl = {
        .destroy = &XdgSessionManagementGlobal::sessionDestroy,
        .remove = &XdgSessionManagementGlobal::sessionRemove,
        .add_toplevel = &XdgSessionManagementGlobal::sessionAddToplevel,
        .restore_toplevel = &XdgSessionManagementGlobal::sessionRestoreToplevel,
        .remove_toplevel = &XdgSessionManagementGlobal::sessionRemoveToplevel,
    };

    auto binding = std::make_unique<SessionBinding>();
    binding->owner = self;
    binding->client = client;
    binding->resource = sessionRes;
    binding->sessionId = resolvedSessionId;
    binding->reason = reason;
    SessionBinding* const raw = binding.get();
    self->m_sessionBindings.emplace(sessionRes, std::move(binding));
    self->m_activeSessionsById.insert_or_assign(resolvedSessionId, raw);

    wl_resource_set_implementation(sessionRes, &kSessionImpl, raw, [](wl_resource* r) {
        auto* sb = static_cast<SessionBinding*>(wl_resource_get_user_data(r));
        if (!sb) {
            return;
        }
        XdgSessionManagementGlobal* const owner = sb->owner;
        if (owner) {
            if (!owner->m_shuttingDown && !sb->inert && !sb->removed) {
                owner->snapshotSessionToplevels(*sb);
                if (owner->m_dirty) {
                    (void)owner->flushStore();
                }
            }
            owner->detachSessionMemberships(*sb);
            if (const auto ait = owner->m_activeSessionsById.find(sb->sessionId);
                ait != owner->m_activeSessionsById.end() && ait->second == sb) {
                owner->m_activeSessionsById.erase(ait);
            }
            owner->m_sessionBindings.erase(r);
        }
    });

    self->m_dirty = true;
    self->scheduleFlush();

    if (restoringExisting) {
        xdg_session_v1_send_restored(sessionRes);
    } else {
        xdg_session_v1_send_created(sessionRes, resolvedSessionId.c_str());
    }
}

void XdgSessionManagementGlobal::sessionDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgSessionManagementGlobal::sessionRemove(wl_client* /*client*/, wl_resource* resource)
{
    auto* sb = static_cast<SessionBinding*>(wl_resource_get_user_data(resource));
    if (sb && sb->owner && !sb->inert) {
        XdgSessionManagementGlobal* const owner = sb->owner;
        sb->removed = true;
        sb->inert = true;
        owner->detachSessionMemberships(*sb);
        if (const auto ait = owner->m_activeSessionsById.find(sb->sessionId);
            ait != owner->m_activeSessionsById.end() && ait->second == sb) {
            owner->m_activeSessionsById.erase(ait);
        }
        if (owner->m_store.removeSession(sb->sessionId)) {
            owner->m_dirty = true;
            (void)owner->flushStore();
        }
    }
    wl_resource_destroy(resource);
}

void XdgSessionManagementGlobal::sessionAddToplevel(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                    wl_resource* toplevelResource, const char* name)
{
    auto* sb = static_cast<SessionBinding*>(wl_resource_get_user_data(resource));
    if (!sb || !sb->owner || !sb->owner->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    XdgSessionManagementGlobal* const owner = sb->owner;
    const std::uint32_t ver = static_cast<std::uint32_t>(wl_resource_get_version(resource));
    if (sb->inert) {
        owner->createInertToplevelHandle(client, ver, id);
        return;
    }
    if (!name || !SessionStore::isValidIdentifier(name, SessionStore::kMaxToplevelNameBytes)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_INVALID_NAME, "invalid toplevel session name");
        return;
    }
    const XdgToplevelId toplevelId = owner->m_compositor->xdgShell().toplevelIdFromResource(toplevelResource);
    if (!toplevelId.isValid()) {
        owner->createInertToplevelHandle(client, ver, id);
        return;
    }
    if (owner->m_activeMembershipsByToplevel.contains(toplevelId)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_ALREADY_ADDED, "toplevel is already added to a session");
        return;
    }
    if (sb->activeByName.contains(name) || owner->m_store.hasToplevel(sb->sessionId, name)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_NAME_IN_USE,
                               "toplevel name is already in use in this session");
        return;
    }
    if (sb->activeByName.size() >= SessionStore::kMaxToplevelsPerSession) {
        wl_client_post_no_memory(client);
        return;
    }

    // Reserve the name in the session store before registering the handle, capturing live state if mapped.
    ToplevelSessionRecord rec{};
    const XdgToplevelHot* const tl = owner->m_compositor->xdgToplevels().hot(toplevelId);
    const ViewHot* const vh = tl ? owner->m_compositor->views().hot(tl->view) : nullptr;
    if (vh && vh->mapped) {
        (void)owner->captureToplevelState(toplevelId, rec);
    } else {
        rec.lastUsedEpochSec = SessionStore::currentEpochSeconds();
    }
    if (!owner->m_store.upsertToplevel(sb->sessionId, name, rec, owner->activeToplevelPredicate(*sb))) {
        wl_client_post_no_memory(client);
        return;
    }

    auto membership = std::make_shared<ToplevelMembership>();
    membership->session = sb;
    membership->toplevelId = toplevelId;
    membership->name = name;
    membership->pendingRestore = false;
    membership->pendingEmitRestored = false;
    membership->inert = false;

    if (!owner->createToplevelHandle(client, ver, id, membership)) {
        (void)owner->m_store.removeToplevel(sb->sessionId, name);
        return;
    }
    sb->activeByName.emplace(membership->name, membership);
    owner->m_activeMembershipsByToplevel.emplace(toplevelId, membership);

    owner->m_dirty = true;
    owner->scheduleFlush();
}

void XdgSessionManagementGlobal::sessionRestoreToplevel(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                        wl_resource* toplevelResource, const char* name)
{
    auto* sb = static_cast<SessionBinding*>(wl_resource_get_user_data(resource));
    if (!sb || !sb->owner || !sb->owner->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    XdgSessionManagementGlobal* const owner = sb->owner;
    const std::uint32_t ver = static_cast<std::uint32_t>(wl_resource_get_version(resource));
    if (sb->inert) {
        owner->createInertToplevelHandle(client, ver, id);
        return;
    }
    if (!name || !SessionStore::isValidIdentifier(name, SessionStore::kMaxToplevelNameBytes)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_INVALID_NAME, "invalid toplevel session name");
        return;
    }
    const XdgToplevelId toplevelId = owner->m_compositor->xdgShell().toplevelIdFromResource(toplevelResource);
    if (!toplevelId.isValid()) {
        owner->createInertToplevelHandle(client, ver, id);
        return;
    }
    if (owner->m_activeMembershipsByToplevel.contains(toplevelId)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_ALREADY_ADDED, "toplevel is already added to a session");
        return;
    }
    if (sb->activeByName.contains(name)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_NAME_IN_USE,
                               "toplevel name was already granted to another toplevel");
        return;
    }

    const XdgToplevelHot* const tl = owner->m_compositor->xdgToplevels().hot(toplevelId);
    const XdgSurfaceHot* const xdg = tl ? owner->m_compositor->xdgSurfaces().hot(tl->xdgSurface) : nullptr;
    const SurfaceHot* const sh = tl ? owner->m_compositor->surfaces().hot(tl->surface) : nullptr;
    if (!tl || !xdg || !sh || tl->committedAfterCreate || xdg->initialConfigureSent || sh->committed.mapped) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_ALREADY_MAPPED,
                               "restore_toplevel must be called before the first surface commit");
        return;
    }
    if (sb->activeByName.size() >= SessionStore::kMaxToplevelsPerSession) {
        wl_client_post_no_memory(client);
        return;
    }

    auto membership = std::make_shared<ToplevelMembership>();
    membership->session = sb;
    membership->toplevelId = toplevelId;
    membership->name = name;
    membership->inert = false;

    const ToplevelSessionRecord* const saved = owner->m_store.findToplevel(sb->sessionId, name);
    if (saved) {
        membership->pendingRestore = true;
        membership->restoreRecord = *saved;
    } else {
        // Unknown toplevel name is equivalent to add_toplevel and emits no restored event.
        ToplevelSessionRecord rec{};
        rec.lastUsedEpochSec = SessionStore::currentEpochSeconds();
        if (!owner->m_store.upsertToplevel(sb->sessionId, name, rec, owner->activeToplevelPredicate(*sb))) {
            wl_client_post_no_memory(client);
            return;
        }
    }

    if (!owner->createToplevelHandle(client, ver, id, membership)) {
        if (!saved) {
            (void)owner->m_store.removeToplevel(sb->sessionId, name);
        }
        return;
    }
    sb->activeByName.emplace(membership->name, membership);
    owner->m_activeMembershipsByToplevel.emplace(toplevelId, membership);

    if (!saved) {
        owner->m_dirty = true;
        owner->scheduleFlush();
    }
}

void XdgSessionManagementGlobal::sessionRemoveToplevel(wl_client* /*client*/, wl_resource* resource, const char* name)
{
    auto* sb = static_cast<SessionBinding*>(wl_resource_get_user_data(resource));
    if (!sb || !sb->owner || sb->inert) {
        return;
    }
    if (!name || !SessionStore::isValidIdentifier(name, SessionStore::kMaxToplevelNameBytes)) {
        wl_resource_post_error(resource, XDG_SESSION_V1_ERROR_INVALID_NAME, "invalid toplevel session name");
        return;
    }
    XdgSessionManagementGlobal* const owner = sb->owner;
    if (const auto it = sb->activeByName.find(name); it != sb->activeByName.end()) {
        if (it->second) {
            owner->m_activeMembershipsByToplevel.erase(it->second->toplevelId);
            it->second->session = nullptr;
            it->second->pendingRestore = false;
            it->second->pendingEmitRestored = false;
            it->second->inert = true;
        }
        sb->activeByName.erase(it);
    }
    if (owner->m_store.removeToplevel(sb->sessionId, name)) {
        owner->m_dirty = true;
        (void)owner->flushStore();
    }
}

void XdgSessionManagementGlobal::toplevelSessionDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgSessionManagementGlobal::toplevelSessionRename(wl_client* /*client*/, wl_resource* resource, const char* name)
{
    auto* hb = static_cast<ToplevelHandleBinding*>(wl_resource_get_user_data(resource));
    if (!hb || !hb->owner || !hb->membership) {
        return;
    }
    ToplevelMembership& membership = *hb->membership;
    if (membership.inert || !membership.session || membership.session->inert || membership.session->removed) {
        return;
    }
    SessionBinding& sb = *membership.session;
    XdgSessionManagementGlobal* const owner = hb->owner;
    wl_resource* const errorTarget = sb.resource ? sb.resource : resource;

    if (!name || !SessionStore::isValidIdentifier(name, SessionStore::kMaxToplevelNameBytes)) {
        wl_resource_post_error(errorTarget, XDG_SESSION_V1_ERROR_INVALID_NAME, "invalid toplevel session name");
        return;
    }
    if (membership.name == name) {
        return;
    }
    if (sb.activeByName.contains(name) || owner->m_store.hasToplevel(sb.sessionId, name)) {
        wl_resource_post_error(errorTarget, XDG_SESSION_V1_ERROR_NAME_IN_USE,
                               "toplevel name is already in use in this session");
        return;
    }

    const std::string oldName = membership.name;
    auto node = sb.activeByName.extract(oldName);
    if (!node.empty()) {
        node.key() = name;
        sb.activeByName.insert(std::move(node));
    }
    membership.name = name;

    const std::int64_t nowEpoch = SessionStore::currentEpochSeconds();
    if (owner->m_store.renameToplevel(sb.sessionId, oldName, name, nowEpoch)) {
        owner->m_dirty = true;
        owner->scheduleFlush();
    }
}

#endif // PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT

} // namespace Phosphor
