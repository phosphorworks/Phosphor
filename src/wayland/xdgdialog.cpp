// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgDialog.h>

#include <core/Compositor.h>
#include <xdg-dialog-v1-server-protocol.h>

namespace Phosphor {

namespace {

void resourceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

XdgDialogGlobal::~XdgDialogGlobal()
{
    destroy();
}

bool XdgDialogGlobal::init(Compositor& compositor, wl_display* display)
{
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_global =
        wl_global_create(display, &xdg_wm_dialog_v1_interface, static_cast<int>(Version), this, &XdgDialogGlobal::bind);
    return m_global != nullptr;
}

void XdgDialogGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void XdgDialogGlobal::clearBindings()
{
    m_dialogBindings.clear();
    m_toplevelDialogs.clear();
}

void XdgDialogGlobal::onToplevelDestroyed(XdgToplevelId toplevel)
{
    if (!toplevel.isValid()) {
        return;
    }
    const auto it = m_toplevelDialogs.find(toplevel);
    if (it != m_toplevelDialogs.end()) {
        if (const auto bit = m_dialogBindings.find(it->second); bit != m_dialogBindings.end() && bit->second) {
            bit->second->toplevel = {};
        }
        m_toplevelDialogs.erase(it);
    }
}

void XdgDialogGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgDialogGlobal*>(data);
    wl_resource* const res = wl_resource_create(client, &xdg_wm_dialog_v1_interface,
                                                static_cast<int>(version < Version ? version : Version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct xdg_wm_dialog_v1_interface kImpl = {
        .destroy = resourceDestroy,
        .get_xdg_dialog = &XdgDialogGlobal::getXdgDialog,
    };
    wl_resource_set_implementation(res, &kImpl, self, nullptr);
}

void XdgDialogGlobal::getXdgDialog(wl_client* client, wl_resource* resource, std::uint32_t id,
                                   wl_resource* toplevelResource)
{
    auto* self = static_cast<XdgDialogGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor || !toplevelResource) {
        wl_client_post_no_memory(client);
        return;
    }

    const XdgToplevelId toplevelId = self->m_compositor->xdgShell().toplevelIdFromResource(toplevelResource);
    if (toplevelId.isValid() && self->m_toplevelDialogs.contains(toplevelId)) {
        wl_resource_post_error(resource, XDG_WM_DIALOG_V1_ERROR_ALREADY_USED,
                               "xdg_toplevel already has an xdg_dialog_v1 object");
        return;
    }

    wl_resource* const dialogRes =
        wl_resource_create(client, &xdg_dialog_v1_interface, wl_resource_get_version(resource), id);
    if (!dialogRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<DialogBinding>();
    binding->owner = self;
    binding->compositor = self->m_compositor;
    binding->toplevel = toplevelId;
    DialogBinding* const raw = binding.get();
    self->m_dialogBindings.emplace(dialogRes, std::move(binding));
    if (toplevelId.isValid()) {
        self->m_toplevelDialogs.emplace(toplevelId, dialogRes);
        self->m_compositor->setToplevelDialog(toplevelId, true);
    }

    static const struct xdg_dialog_v1_interface kDialogImpl = {
        .destroy = resourceDestroy,
        .set_modal =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* b = static_cast<DialogBinding*>(wl_resource_get_user_data(r));
                if (b && b->compositor && b->toplevel.isValid()) {
                    b->compositor->setToplevelModal(b->toplevel, true);
                }
            },
        .unset_modal =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* b = static_cast<DialogBinding*>(wl_resource_get_user_data(r));
                if (b && b->compositor && b->toplevel.isValid()) {
                    b->compositor->setToplevelModal(b->toplevel, false);
                }
            },
    };

    wl_resource_set_implementation(dialogRes, &kDialogImpl, raw, [](wl_resource* r) {
        auto* b = static_cast<DialogBinding*>(wl_resource_get_user_data(r));
        if (!b) {
            return;
        }
        XdgDialogGlobal* const owner = b->owner;
        if (b->compositor && b->toplevel.isValid()) {
            b->compositor->setToplevelModal(b->toplevel, false, /*roleEnds=*/true);
            b->compositor->setToplevelDialog(b->toplevel, false);
        }
        if (owner) {
            if (b->toplevel.isValid()) {
                owner->m_toplevelDialogs.erase(b->toplevel);
            }
            owner->m_dialogBindings.erase(r);
        }
    });
}

} // namespace Phosphor
