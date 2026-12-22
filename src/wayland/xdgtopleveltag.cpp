// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgToplevelTag.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
#include "xdg-toplevel-tag-v1-server-protocol.h"
#endif

#include <algorithm>
#include <cstring>
#include <string>

namespace Phosphor {

#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
namespace {

/// Truncate UTF-8 text to at most @p maxBytes without splitting a multi-byte sequence.
[[nodiscard]] std::string clampUtf8Bytes(const char* text, std::size_t maxBytes)
{
    if (!text || text[0] == '\0') {
        return {};
    }
    const std::size_t len = std::strlen(text);
    if (len <= maxBytes) {
        return std::string(text, len);
    }
    std::size_t cut = maxBytes;
    // Back up past any UTF-8 continuation bytes (10xxxxxx).
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(text, cut);
}

} // namespace
#endif

XdgToplevelTagGlobal::~XdgToplevelTagGlobal()
{
    destroy();
    clearBindings();
}

bool XdgToplevelTagGlobal::init(Compositor& compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!display) {
        return false;
    }
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xdg_toplevel_tag_manager_v1_interface, static_cast<int>(Version), this,
                                &XdgToplevelTagGlobal::bind);
    if (!m_global) {
        m_compositor = nullptr;
        return false;
    }
    return true;
#else
    (void)compositor;
    return true;
#endif
}

void XdgToplevelTagGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void XdgToplevelTagGlobal::clearBindings()
{
    for (wl_resource* res : m_managerResources) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_managerResources.clear();
    m_compositor = nullptr;
}

#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG

void XdgToplevelTagGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgToplevelTagGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* const res = wl_resource_create(client, &xdg_toplevel_tag_manager_v1_interface,
                                                static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct xdg_toplevel_tag_manager_v1_interface kImpl = {
        .destroy = &XdgToplevelTagGlobal::mgrDestroy,
        .set_toplevel_tag = &XdgToplevelTagGlobal::setToplevelTag,
        .set_toplevel_description = &XdgToplevelTagGlobal::setToplevelDescription,
    };
    self->m_managerResources.push_back(res);
    wl_resource_set_implementation(res, &kImpl, self, [](wl_resource* r) {
        auto* owner = static_cast<XdgToplevelTagGlobal*>(wl_resource_get_user_data(r));
        if (!owner) {
            return;
        }
        owner->m_managerResources.erase(
            std::remove(owner->m_managerResources.begin(), owner->m_managerResources.end(), r),
            owner->m_managerResources.end());
    });
}

void XdgToplevelTagGlobal::mgrDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void XdgToplevelTagGlobal::setToplevelTag(wl_client* /*client*/, wl_resource* resource, wl_resource* toplevelResource,
                                          const char* tag)
{
    auto* self = static_cast<XdgToplevelTagGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor || !toplevelResource) {
        return;
    }
    const XdgToplevelId toplevelId = self->m_compositor->xdgShell().toplevelIdFromResource(toplevelResource);
    if (!toplevelId.isValid()) {
        return;
    }
    self->m_compositor->setToplevelTag(toplevelId, clampUtf8Bytes(tag, kMaxTagBytes));
}

void XdgToplevelTagGlobal::setToplevelDescription(wl_client* /*client*/, wl_resource* resource,
                                                  wl_resource* toplevelResource, const char* description)
{
    auto* self = static_cast<XdgToplevelTagGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor || !toplevelResource) {
        return;
    }
    const XdgToplevelId toplevelId = self->m_compositor->xdgShell().toplevelIdFromResource(toplevelResource);
    if (!toplevelId.isValid()) {
        return;
    }
    self->m_compositor->setToplevelDescription(toplevelId, clampUtf8Bytes(description, kMaxDescriptionBytes));
}

#endif // PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG

} // namespace Phosphor
