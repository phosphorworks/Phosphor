// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/ForeignToplevel.h>

#include <core/Compositor.h>

#include "ext-foreign-toplevel-list-v1-server-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-server-protocol.h"

#include <algorithm>
#include <string>

namespace Phosphor {

ForeignToplevelGlobal::~ForeignToplevelGlobal()
{
    destroy();
}

bool ForeignToplevelGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_extGlobal = wl_global_create(display, &ext_foreign_toplevel_list_v1_interface, static_cast<int>(ExtVersion), this,
                                   &ForeignToplevelGlobal::bindExt);
    m_wlrGlobal = wl_global_create(display, &zwlr_foreign_toplevel_manager_v1_interface, static_cast<int>(WlrVersion),
                                   this, &ForeignToplevelGlobal::bindWlr);
    if (!m_extGlobal || !m_wlrGlobal) {
        destroy();
        return false;
    }
    return true;
}

void ForeignToplevelGlobal::destroy()
{
    if (m_wlrGlobal) {
        wl_global_destroy(m_wlrGlobal);
        m_wlrGlobal = nullptr;
    }
    if (m_extGlobal) {
        wl_global_destroy(m_extGlobal);
        m_extGlobal = nullptr;
    }
    m_compositor = nullptr;
}

void ForeignToplevelGlobal::clearBindings()
{
    m_activeIdentifiers.clear();
    m_retiredStableIds.clear();
    m_wlrHandles.clear();
    m_wlrManagers.clear();
    m_extHandles.clear();
    m_extLists.clear();
}

bool ForeignToplevelGlobal::isValidProtocolIdentifier(std::string_view candidate) noexcept
{
    if (candidate.empty() || candidate.size() > kMaxProtocolIdentifierBytes) {
        return false;
    }
    for (const char ch : candidate) {
        const auto uc = static_cast<unsigned char>(ch);
        if (uc < 0x20u || uc > 0x7Eu) {
            return false;
        }
    }
    return true;
}

bool ForeignToplevelGlobal::isIdentifierInUse(std::string_view candidate) const noexcept
{
    for (const auto& [vid, id] : m_activeIdentifiers) {
        if (id == candidate) {
            return true;
        }
    }
    return false;
}

const std::string& ForeignToplevelGlobal::ensureIdentifierForView(ViewId viewId)
{
    if (const auto it = m_activeIdentifiers.find(viewId); it != m_activeIdentifiers.end()) {
        return it->second;
    }

    const auto retiredIt = m_retiredStableIds.find(viewId);
    const auto isRetiredForView = [&retiredIt, this](std::string_view candidate) noexcept -> bool {
        if (retiredIt == m_retiredStableIds.end()) {
            return false;
        }
        const auto& retired = retiredIt->second;
        return std::find(retired.begin(), retired.end(), candidate) != retired.end();
    };

    std::string chosen;
    bool usedStableId = false;
    if (m_compositor) {
        if (const ViewCold* const vc = m_compositor->views().cold(viewId)) {
            const std::string_view candidate(vc->stableId);
            if (isValidProtocolIdentifier(candidate) && !isRetiredForView(candidate) && !isIdentifierInUse(candidate)) {
                chosen.assign(candidate);
                usedStableId = true;
            }
        }
    }
    while (chosen.empty() || isRetiredForView(chosen) || isIdentifierInUse(chosen)) {
        chosen = "phosphor-" + std::to_string(++m_nextIdentifier);
        usedStableId = false;
    }
    if (usedStableId) {
        m_retiredStableIds[viewId].push_back(chosen);
    }
    return m_activeIdentifiers.emplace(viewId, std::move(chosen)).first->second;
}

std::string_view ForeignToplevelGlobal::identifierForView(ViewId viewId) const noexcept
{
    const auto it = m_activeIdentifiers.find(viewId);
    return it != m_activeIdentifiers.end() ? std::string_view(it->second) : std::string_view{};
}

ViewId ForeignToplevelGlobal::viewIdFromIdentifier(std::string_view identifier) const noexcept
{
    if (identifier.empty()) {
        return {};
    }
    for (const auto& [vid, id] : m_activeIdentifiers) {
        if (id == identifier) {
            return vid;
        }
    }
    return {};
}

ViewId ForeignToplevelGlobal::viewIdFromExtHandle(wl_resource* handleRes) const noexcept
{
    if (!handleRes) {
        return {};
    }
    const auto it = m_extHandles.find(handleRes);
    if (it == m_extHandles.end() || !it->second || it->second->closed) {
        return {};
    }
    return it->second->view;
}

void ForeignToplevelGlobal::onViewMapped(ViewId viewId)
{
    if (!m_compositor) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(viewId);
    if (!vh || !vh->mapped || (!vh->toplevel.isValid() && !vh->isXwayland)) {
        return;
    }
    // Per ext-foreign-toplevel-list-v1, use the view's unique stableId when valid and unused,
    // and never reuse a previous identifier across unmap/remap.
    (void)ensureIdentifierForView(viewId);
    for (auto& [res, list] : m_extLists) {
        if (list && !list->stopped && list->handlesByView.find(viewId) == list->handlesByView.end()) {
            sendExtHandleCreateAndUpdate(*list, viewId);
        }
    }
    for (auto& [res, mgr] : m_wlrManagers) {
        if (mgr && !mgr->stopped && mgr->handlesByView.find(viewId) == mgr->handlesByView.end()) {
            sendWlrHandleCreateAndUpdate(*mgr, viewId);
        }
    }
}

void ForeignToplevelGlobal::onViewUpdated(ViewId viewId)
{
    if (!m_compositor) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(viewId);
    if (!vh || !vh->mapped || (!vh->toplevel.isValid() && !vh->isXwayland)) {
        return;
    }
    for (auto& [res, list] : m_extLists) {
        if (!list || list->stopped) {
            continue;
        }
        const auto it = list->handlesByView.find(viewId);
        if (it != list->handlesByView.end()) {
            sendExtHandleUpdate(it->second, viewId, /*isInitial=*/false);
        }
    }
    for (auto& [res, mgr] : m_wlrManagers) {
        if (!mgr || mgr->stopped) {
            continue;
        }
        const auto it = mgr->handlesByView.find(viewId);
        if (it != mgr->handlesByView.end()) {
            if (const auto hit = m_wlrHandles.find(it->second); hit != m_wlrHandles.end() && hit->second) {
                sendWlrHandleUpdate(*mgr, *hit->second, /*isInitial=*/false);
            }
        }
    }
}

void ForeignToplevelGlobal::onViewClosed(ViewId viewId)
{
    m_activeIdentifiers.erase(viewId);
    for (auto& [hres, hb] : m_extHandles) {
        if (!hb || hb->closed || hb->view != viewId) {
            continue;
        }
        if (const auto lit = m_extLists.find(hb->listResource); lit != m_extLists.end() && lit->second) {
            const auto vit = lit->second->handlesByView.find(viewId);
            if (vit != lit->second->handlesByView.end() && vit->second == hres) {
                lit->second->handlesByView.erase(vit);
            }
        }
        hb->closed = true;
        hb->view = ViewId{};
        ext_foreign_toplevel_handle_v1_send_closed(hres);
    }
    for (auto& [hres, hb] : m_wlrHandles) {
        if (!hb || hb->closed || hb->view != viewId) {
            continue;
        }
        if (const auto mit = m_wlrManagers.find(hb->managerResource); mit != m_wlrManagers.end() && mit->second) {
            const auto vit = mit->second->handlesByView.find(viewId);
            if (vit != mit->second->handlesByView.end() && vit->second == hres) {
                mit->second->handlesByView.erase(vit);
            }
        }
        hb->closed = true;
        hb->view = ViewId{};
        zwlr_foreign_toplevel_handle_v1_send_closed(hres);
    }
}

void ForeignToplevelGlobal::onViewDestroyed(ViewId viewId)
{
    onViewClosed(viewId);
    m_retiredStableIds.erase(viewId);
}

void ForeignToplevelGlobal::onOutputsChanged()
{
    if (!m_compositor) {
        return;
    }
    for (auto& [res, mgr] : m_wlrManagers) {
        if (!mgr || mgr->stopped) {
            continue;
        }
        for (const auto& [vid, hres] : mgr->handlesByView) {
            if (const auto hit = m_wlrHandles.find(hres); hit != m_wlrHandles.end() && hit->second) {
                sendWlrHandleUpdate(*mgr, *hit->second, /*isInitial=*/false);
            }
        }
    }
}

void ForeignToplevelGlobal::onWlOutputResourceDestroyed(wl_resource* outputRes)
{
    if (!outputRes) {
        return;
    }
    for (auto& [res, hb] : m_wlrHandles) {
        if (hb) {
            hb->enteredOutputs.erase(std::remove(hb->enteredOutputs.begin(), hb->enteredOutputs.end(), outputRes),
                                     hb->enteredOutputs.end());
        }
    }
}

void ForeignToplevelGlobal::sendExtHandleCreateAndUpdate(ExtListBinding& list, ViewId viewId)
{
    wl_client* const client = wl_resource_get_client(list.resource);
    const int ver = wl_resource_get_version(list.resource);
    wl_resource* const hres = wl_resource_create(client, &ext_foreign_toplevel_handle_v1_interface, ver, 0);
    if (!hres) {
        return;
    }
    auto hb = std::make_unique<ExtHandleBinding>(ExtHandleBinding{this, hres, list.resource, viewId, false});
    ExtHandleBinding* const raw = hb.get();
    m_extHandles.emplace(hres, std::move(hb));
    list.handlesByView.emplace(viewId, hres);

    static const struct ext_foreign_toplevel_handle_v1_interface kHandleIface = {
        .destroy = &ForeignToplevelGlobal::extHandleDestroy,
    };
    wl_resource_set_implementation(hres, &kHandleIface, raw, [](wl_resource* r) {
        auto* h = static_cast<ExtHandleBinding*>(wl_resource_get_user_data(r));
        if (!h || !h->owner) {
            return;
        }
        if (const auto lit = h->owner->m_extLists.find(h->listResource);
            lit != h->owner->m_extLists.end() && lit->second) {
            const auto vit = lit->second->handlesByView.find(h->view);
            if (vit != lit->second->handlesByView.end() && vit->second == r) {
                lit->second->handlesByView.erase(vit);
            }
        }
        h->owner->m_extHandles.erase(r);
    });

    ext_foreign_toplevel_list_v1_send_toplevel(list.resource, hres);
    sendExtHandleUpdate(hres, viewId, /*isInitial=*/true);
}

void ForeignToplevelGlobal::sendExtHandleUpdate(wl_resource* handleRes, ViewId viewId, bool isInitial)
{
    const ViewCold* const vc = m_compositor->views().cold(viewId);
    if (!vc) {
        return;
    }
    if (isInitial) {
        const std::string& identifier = ensureIdentifierForView(viewId);
        ext_foreign_toplevel_handle_v1_send_identifier(handleRes, identifier.c_str());
    }
    ext_foreign_toplevel_handle_v1_send_title(handleRes, vc->title.c_str());
    ext_foreign_toplevel_handle_v1_send_app_id(handleRes, vc->appId.c_str());
    ext_foreign_toplevel_handle_v1_send_done(handleRes);
}

void ForeignToplevelGlobal::sendWlrHandleCreateAndUpdate(WlrManagerBinding& mgr, ViewId viewId)
{
    wl_client* const client = wl_resource_get_client(mgr.resource);
    const int ver = wl_resource_get_version(mgr.resource);
    wl_resource* const hres = wl_resource_create(client, &zwlr_foreign_toplevel_handle_v1_interface, ver, 0);
    if (!hres) {
        return;
    }
    auto hb = std::make_unique<WlrHandleBinding>();
    hb->owner = this;
    hb->resource = hres;
    hb->managerResource = mgr.resource;
    hb->view = viewId;
    WlrHandleBinding* const raw = hb.get();
    m_wlrHandles.emplace(hres, std::move(hb));
    mgr.handlesByView.emplace(viewId, hres);

    static const struct zwlr_foreign_toplevel_handle_v1_interface kHandleIface = {
        .set_maximized = &ForeignToplevelGlobal::wlrHandleSetMaximized,
        .unset_maximized = &ForeignToplevelGlobal::wlrHandleUnsetMaximized,
        .set_minimized = &ForeignToplevelGlobal::wlrHandleSetMinimized,
        .unset_minimized = &ForeignToplevelGlobal::wlrHandleUnsetMinimized,
        .activate = &ForeignToplevelGlobal::wlrHandleActivate,
        .close = &ForeignToplevelGlobal::wlrHandleClose,
        .set_rectangle = &ForeignToplevelGlobal::wlrHandleSetRectangle,
        .destroy = &ForeignToplevelGlobal::wlrHandleDestroy,
        .set_fullscreen = &ForeignToplevelGlobal::wlrHandleSetFullscreen,
        .unset_fullscreen = &ForeignToplevelGlobal::wlrHandleUnsetFullscreen,
    };
    wl_resource_set_implementation(hres, &kHandleIface, raw, [](wl_resource* r) {
        auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(r));
        if (!h || !h->owner) {
            return;
        }
        if (const auto mit = h->owner->m_wlrManagers.find(h->managerResource);
            mit != h->owner->m_wlrManagers.end() && mit->second) {
            const auto vit = mit->second->handlesByView.find(h->view);
            if (vit != mit->second->handlesByView.end() && vit->second == r) {
                mit->second->handlesByView.erase(vit);
            }
        }
        h->owner->m_wlrHandles.erase(r);
    });

    zwlr_foreign_toplevel_manager_v1_send_toplevel(mgr.resource, hres);
    sendWlrHandleUpdate(mgr, *raw, /*isInitial=*/true);
}

void ForeignToplevelGlobal::sendWlrHandleUpdate(WlrManagerBinding& mgr, WlrHandleBinding& hb, bool /*isInitial*/)
{
    const ViewHot* const vh = m_compositor->views().hot(hb.view);
    const ViewCold* const vc = m_compositor->views().cold(hb.view);
    if (!vh || !vc) {
        return;
    }
    const XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_compositor->xdgToplevels().hot(vh->toplevel) : nullptr;
    wl_client* const client = wl_resource_get_client(hb.resource);
    const int ver = wl_resource_get_version(hb.resource);

    zwlr_foreign_toplevel_handle_v1_send_title(hb.resource, vc->title.c_str());
    zwlr_foreign_toplevel_handle_v1_send_app_id(hb.resource, vc->appId.c_str());

    // Output enter / leave synchronization for this client's wl_output resources.
    std::vector<wl_resource*> curOutputs;
    if (vh->output.isValid() && m_compositor->outputs().alive(vh->output)) {
        curOutputs = m_compositor->outputManager().outputResourcesForClient(vh->output, client);
    }
    for (wl_resource* prev : hb.enteredOutputs) {
        if (std::find(curOutputs.begin(), curOutputs.end(), prev) == curOutputs.end()) {
            zwlr_foreign_toplevel_handle_v1_send_output_leave(hb.resource, prev);
        }
    }
    for (wl_resource* cur : curOutputs) {
        if (std::find(hb.enteredOutputs.begin(), hb.enteredOutputs.end(), cur) == hb.enteredOutputs.end()) {
            zwlr_foreign_toplevel_handle_v1_send_output_enter(hb.resource, cur);
        }
    }
    hb.enteredOutputs = std::move(curOutputs);

    wl_array states;
    wl_array_init(&states);
    auto pushState = [&](std::uint32_t st) {
        if (auto* p = static_cast<std::uint32_t*>(wl_array_add(&states, sizeof(std::uint32_t)))) {
            *p = st;
        }
    };
    if (m_compositor->isViewMaximized(hb.view)) {
        pushState(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED);
    }
    if (vh->minimized) {
        pushState(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED);
    }
    if ((tl && tl->activated) || (!tl && m_compositor->activeView() == hb.view)) {
        pushState(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED);
    }
    if (m_compositor->isViewFullscreen(hb.view)
        && ver >= ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN_SINCE_VERSION) {
        pushState(ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN);
    }
    zwlr_foreign_toplevel_handle_v1_send_state(hb.resource, &states);
    wl_array_release(&states);

    if (ver >= ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_PARENT_SINCE_VERSION) {
        wl_resource* parentRes = nullptr;
        if (tl) {
            const XdgToplevelId parentTl = tl->parent.isValid() ? tl->parent : tl->foreignParent;
            if (const XdgToplevelHot* const ptl =
                    parentTl.isValid() ? m_compositor->xdgToplevels().hot(parentTl) : nullptr) {
                if (const auto pit = mgr.handlesByView.find(ptl->view); pit != mgr.handlesByView.end()) {
                    parentRes = pit->second;
                }
            }
        }
        zwlr_foreign_toplevel_handle_v1_send_parent(hb.resource, parentRes);
    }

    zwlr_foreign_toplevel_handle_v1_send_done(hb.resource);
}

void ForeignToplevelGlobal::bindExt(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ForeignToplevelGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    const std::uint32_t clamped = std::min(version, ExtVersion);
    wl_resource* const res =
        wl_resource_create(client, &ext_foreign_toplevel_list_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto binding = std::make_unique<ExtListBinding>();
    binding->owner = self;
    binding->resource = res;
    ExtListBinding* const raw = binding.get();
    self->m_extLists.emplace(res, std::move(binding));

    static const struct ext_foreign_toplevel_list_v1_interface kListIface = {
        .stop = &ForeignToplevelGlobal::extListStop,
        .destroy = &ForeignToplevelGlobal::extListDestroy,
    };
    wl_resource_set_implementation(res, &kListIface, raw, [](wl_resource* r) {
        auto* l = static_cast<ExtListBinding*>(wl_resource_get_user_data(r));
        if (l && l->owner) {
            l->owner->m_extLists.erase(r);
        }
    });

    for (const ViewId vid : self->m_compositor->views().ids()) {
        if (const ViewHot* const vh = self->m_compositor->views().hot(vid);
            vh && vh->mapped && (vh->toplevel.isValid() || vh->isXwayland)) {
            self->sendExtHandleCreateAndUpdate(*raw, vid);
        }
    }
}

void ForeignToplevelGlobal::extListStop(wl_client*, wl_resource* resource)
{
    auto* l = static_cast<ExtListBinding*>(wl_resource_get_user_data(resource));
    if (!l || l->stopped) {
        return;
    }
    l->stopped = true;
    // ext_foreign_toplevel_list_v1.finished is not a destructor event. The client calls destroy.
    ext_foreign_toplevel_list_v1_send_finished(resource);
}

void ForeignToplevelGlobal::extListDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ForeignToplevelGlobal::extHandleDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ForeignToplevelGlobal::bindWlr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ForeignToplevelGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client,
                                            "zwlr_foreign_toplevel_manager_v1 is restricted to privileged clients");
        return;
    }
    const std::uint32_t clamped = std::min(version, WlrVersion);
    wl_resource* const res =
        wl_resource_create(client, &zwlr_foreign_toplevel_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto binding = std::make_unique<WlrManagerBinding>();
    binding->owner = self;
    binding->resource = res;
    WlrManagerBinding* const raw = binding.get();
    self->m_wlrManagers.emplace(res, std::move(binding));

    static const struct zwlr_foreign_toplevel_manager_v1_interface kMgrIface = {
        .stop = &ForeignToplevelGlobal::wlrManagerStop,
    };
    wl_resource_set_implementation(res, &kMgrIface, raw, [](wl_resource* r) {
        auto* m = static_cast<WlrManagerBinding*>(wl_resource_get_user_data(r));
        if (m && m->owner) {
            m->owner->m_wlrManagers.erase(r);
        }
    });

    std::vector<ViewId> mappedViews;
    for (const ViewId vid : self->m_compositor->views().ids()) {
        if (const ViewHot* const vh = self->m_compositor->views().hot(vid);
            vh && vh->mapped && (vh->toplevel.isValid() || vh->isXwayland)) {
            mappedViews.push_back(vid);
            self->sendWlrHandleCreateAndUpdate(*raw, vid);
        }
    }
    if (clamped >= ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_PARENT_SINCE_VERSION) {
        for (const ViewId vid : mappedViews) {
            const ViewHot* const vh = self->m_compositor->views().hot(vid);
            const XdgToplevelHot* const tl =
                vh && vh->toplevel.isValid() ? self->m_compositor->xdgToplevels().hot(vh->toplevel) : nullptr;
            if (tl && (tl->parent.isValid() || tl->foreignParent.isValid())) {
                if (const auto it = raw->handlesByView.find(vid); it != raw->handlesByView.end()) {
                    if (const auto hit = self->m_wlrHandles.find(it->second);
                        hit != self->m_wlrHandles.end() && hit->second) {
                        self->sendWlrHandleUpdate(*raw, *hit->second, /*isInitial=*/false);
                    }
                }
            }
        }
    }
}

void ForeignToplevelGlobal::wlrManagerStop(wl_client*, wl_resource* resource)
{
    auto* m = static_cast<WlrManagerBinding*>(wl_resource_get_user_data(resource));
    if (!m || m->stopped) {
        return;
    }
    m->stopped = true;
    zwlr_foreign_toplevel_manager_v1_send_finished(resource);
    wl_resource_destroy(resource);
}

void ForeignToplevelGlobal::wlrHandleSetMaximized(wl_client*, wl_resource* resource)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    (void)h->owner->m_compositor->setViewMaximized(h->view, true);
}

void ForeignToplevelGlobal::wlrHandleUnsetMaximized(wl_client*, wl_resource* resource)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    (void)h->owner->m_compositor->setViewMaximized(h->view, false);
}

void ForeignToplevelGlobal::wlrHandleSetMinimized(wl_client*, wl_resource* resource)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    (void)h->owner->m_compositor->setViewMinimized(h->view, true);
}

void ForeignToplevelGlobal::wlrHandleUnsetMinimized(wl_client*, wl_resource* resource)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    (void)h->owner->m_compositor->setViewMinimized(h->view, false);
}

void ForeignToplevelGlobal::wlrHandleActivate(wl_client*, wl_resource* resource, wl_resource* /*seatRes*/)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    Compositor& comp = *h->owner->m_compositor;
    if (comp.isSessionLocked()) {
        return;
    }
    if (const ViewHot* const vh = comp.views().hot(h->view); vh && vh->minimized) {
        (void)comp.setViewMinimized(h->view, false);
    }
    comp.raiseView(h->view);
    comp.focusView(h->view);
}

void ForeignToplevelGlobal::wlrHandleClose(wl_client*, wl_resource* resource)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    h->owner->m_compositor->closeView(h->view);
}

void ForeignToplevelGlobal::wlrHandleSetRectangle(wl_client*, wl_resource* resource, wl_resource* /*surfaceRes*/,
                                                  std::int32_t /*x*/, std::int32_t /*y*/, std::int32_t width,
                                                  std::int32_t height)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || h->closed) {
        return;
    }
    if (width < 0 || height < 0) {
        wl_resource_post_error(resource, ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_ERROR_INVALID_RECTANGLE,
                               "set_rectangle width and height must be non-negative");
        return;
    }
}

void ForeignToplevelGlobal::wlrHandleDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ForeignToplevelGlobal::wlrHandleSetFullscreen(wl_client*, wl_resource* resource, wl_resource* outputRes)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    OutputId targetOutput;
    if (outputRes) {
        targetOutput = h->owner->m_compositor->outputManager().outputIdFromResource(outputRes);
    }
    (void)h->owner->m_compositor->setViewFullscreen(h->view, true, /*forceConfigure=*/false, targetOutput);
}

void ForeignToplevelGlobal::wlrHandleUnsetFullscreen(wl_client*, wl_resource* resource)
{
    auto* h = static_cast<WlrHandleBinding*>(wl_resource_get_user_data(resource));
    if (!h || !h->owner || !h->owner->m_compositor || h->closed || !h->view.isValid()) {
        return;
    }
    (void)h->owner->m_compositor->setViewFullscreen(h->view, false);
}

} // namespace Phosphor
