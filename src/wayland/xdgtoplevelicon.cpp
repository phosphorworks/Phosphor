// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgToplevelIcon.h>

#include <core/Compositor.h>
#include <wayland-server-protocol.h>
#include <xdg-toplevel-icon-v1-server-protocol.h>

#include <cstring>
#include <vector>

namespace Phosphor {

namespace {

void resourceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

XdgToplevelIconGlobal::~XdgToplevelIconGlobal()
{
    destroy();
}

bool XdgToplevelIconGlobal::init(Compositor& compositor, wl_display* display)
{
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xdg_toplevel_icon_manager_v1_interface, static_cast<int>(Version), this,
                                &XdgToplevelIconGlobal::bind);
    return m_global != nullptr;
}

void XdgToplevelIconGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void XdgToplevelIconGlobal::clearBindings()
{
    m_iconBindings.clear();
}

void XdgToplevelIconGlobal::onBufferDestroyed(BufferId buffer)
{
    if (!m_compositor || !buffer.isValid()) {
        return;
    }
    std::vector<wl_resource*> offending;
    for (const auto& [res, binding] : m_iconBindings) {
        if (!binding || !binding->resource) {
            continue;
        }
        for (const ToplevelIconBufferEntry& entry : binding->data.buffers) {
            if (entry.buffer == buffer) {
                offending.push_back(res);
                break;
            }
        }
    }
    for (wl_resource* res : offending) {
        if (m_iconBindings.contains(res)) {
            wl_resource_post_error(res, XDG_TOPLEVEL_ICON_V1_ERROR_NO_BUFFER,
                                   "wl_buffer destroyed while still attached to xdg_toplevel_icon_v1");
        }
    }
}

void XdgToplevelIconGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgToplevelIconGlobal*>(data);
    wl_resource* const res = wl_resource_create(client, &xdg_toplevel_icon_manager_v1_interface,
                                                static_cast<int>(version < Version ? version : Version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct xdg_toplevel_icon_manager_v1_interface kImpl = {
        .destroy = resourceDestroy,
        .create_icon = &XdgToplevelIconGlobal::createIcon,
        .set_icon = &XdgToplevelIconGlobal::setIcon,
    };
    wl_resource_set_implementation(res, &kImpl, self, nullptr);

    // Advertise standard icon sizes then done, per protocol specification.
    for (const std::int32_t sz : {16, 24, 32, 48, 64}) {
        xdg_toplevel_icon_manager_v1_send_icon_size(res, sz);
    }
    xdg_toplevel_icon_manager_v1_send_done(res);
}

void XdgToplevelIconGlobal::createIcon(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<XdgToplevelIconGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource* const iconRes =
        wl_resource_create(client, &xdg_toplevel_icon_v1_interface, wl_resource_get_version(resource), id);
    if (!iconRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<IconBinding>();
    binding->owner = self;
    binding->compositor = self->m_compositor;
    binding->resource = iconRes;
    IconBinding* const raw = binding.get();
    self->m_iconBindings.emplace(iconRes, std::move(binding));

    static const struct xdg_toplevel_icon_v1_interface kIconImpl = {
        .destroy = resourceDestroy,
        .set_name =
            [](wl_client* /*c*/, wl_resource* r, const char* iconName) {
                auto* b = static_cast<IconBinding*>(wl_resource_get_user_data(r));
                if (!b) {
                    return;
                }
                if (b->immutable) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                                           "icon has already been assigned to a toplevel");
                    return;
                }
                b->data.name = iconName ? iconName : "";
            },
        .add_buffer =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* bufferResource, std::int32_t scale) {
                auto* b = static_cast<IconBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (b->immutable) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
                                           "icon has already been assigned to a toplevel");
                    return;
                }
                if (!bufferResource || scale <= 0) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                                           "icon buffer or scale is invalid");
                    return;
                }
                const BufferId bufId = b->compositor->resolveBufferResource(bufferResource);
                const BufferHot* const bh = b->compositor->buffers().hot(bufId);
                wl_shm_buffer* const shmBuf = wl_shm_buffer_get(bufferResource);
                if (!bh || !bh->isShm || !shmBuf || bh->width <= 0 || bh->height <= 0 || bh->width != bh->height) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                                           "icon buffer must be a square wl_shm buffer");
                    return;
                }
                const std::int32_t stride = wl_shm_buffer_get_stride(shmBuf);
                const std::int32_t height = wl_shm_buffer_get_height(shmBuf);
                const std::uint32_t format = wl_shm_buffer_get_format(shmBuf);
                constexpr std::size_t kMaxIconBytes = 16u * 1024u * 1024u;
                if (stride <= 0 || height <= 0
                    || static_cast<std::size_t>(stride) > kMaxIconBytes / static_cast<std::size_t>(height)) {
                    wl_resource_post_error(r, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
                                           "icon buffer dimensions exceed limits");
                    return;
                }
                ToplevelIconBufferEntry entry;
                entry.buffer = bufId;
                entry.width = bh->width;
                entry.height = bh->height;
                entry.stride = stride;
                entry.shmFormat = format;
                entry.scale = scale;
                const std::size_t totalBytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
                entry.pixels.resize(totalBytes);
                wl_shm_buffer_begin_access(shmBuf);
                const void* const src = wl_shm_buffer_get_data(shmBuf);
                if (src) {
                    std::memcpy(entry.pixels.data(), src, totalBytes);
                }
                wl_shm_buffer_end_access(shmBuf);

                // Per xdg-toplevel-icon-v1 spec, an entry of the same size and scale overrides the previous one.
                for (ToplevelIconBufferEntry& existing : b->data.buffers) {
                    if (existing.width == entry.width && existing.scale == entry.scale) {
                        existing = std::move(entry);
                        return;
                    }
                }
                b->data.buffers.push_back(std::move(entry));
            },
    };

    wl_resource_set_implementation(iconRes, &kIconImpl, raw, [](wl_resource* r) {
        if (auto* b = static_cast<IconBinding*>(wl_resource_get_user_data(r))) {
            if (b->owner) {
                b->owner->m_iconBindings.erase(r);
            }
        }
    });
}

void XdgToplevelIconGlobal::setIcon(wl_client* /*client*/, wl_resource* resource, wl_resource* toplevelResource,
                                    wl_resource* iconResource)
{
    auto* self = static_cast<XdgToplevelIconGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor || !toplevelResource) {
        return;
    }
    const XdgToplevelId toplevelId = self->m_compositor->xdgShell().toplevelIdFromResource(toplevelResource);
    if (!toplevelId.isValid()) {
        return;
    }
    const XdgToplevelHot* const tl = self->m_compositor->xdgToplevels().hot(toplevelId);
    if (!tl) {
        return;
    }
    SurfaceCold* const sc = self->m_compositor->surfaces().cold(tl->surface);
    if (!sc) {
        return;
    }

    if (!iconResource) {
        sc->pending.xdgState.hasIcon = true;
        sc->pending.xdgState.icon = ToplevelIconData{};
        return;
    }

    const auto it = self->m_iconBindings.find(iconResource);
    if (it == self->m_iconBindings.end() || !it->second) {
        return;
    }
    it->second->immutable = true;
    sc->pending.xdgState.hasIcon = true;
    sc->pending.xdgState.icon = it->second->data;
}

} // namespace Phosphor
