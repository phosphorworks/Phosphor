// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgForeign.h>

#include <core/Compositor.h>
#include <xdg-foreign-unstable-v2-server-protocol.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <sys/random.h>

namespace Phosphor {

namespace {

void resourceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

XdgForeignGlobal::~XdgForeignGlobal()
{
    destroy();
}

bool XdgForeignGlobal::init(Compositor& compositor, wl_display* display)
{
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_exporterGlobal = wl_global_create(display, &zxdg_exporter_v2_interface, static_cast<int>(Version), this,
                                        &XdgForeignGlobal::bindExporter);
    if (!m_exporterGlobal) {
        return false;
    }
    m_importerGlobal = wl_global_create(display, &zxdg_importer_v2_interface, static_cast<int>(Version), this,
                                        &XdgForeignGlobal::bindImporter);
    if (!m_importerGlobal) {
        destroy();
        return false;
    }
    return true;
}

void XdgForeignGlobal::destroy()
{
    if (m_importerGlobal) {
        wl_global_destroy(m_importerGlobal);
        m_importerGlobal = nullptr;
    }
    if (m_exporterGlobal) {
        wl_global_destroy(m_exporterGlobal);
        m_exporterGlobal = nullptr;
    }
    m_compositor = nullptr;
}

void XdgForeignGlobal::clearBindings()
{
    m_exportsByHandle.clear();
    m_exportedBindings.clear();
    m_importedBindings.clear();
}

void XdgForeignGlobal::revokeExport(ExportedBinding* exp)
{
    if (!exp) {
        return;
    }
    if (!exp->handle.empty()) {
        m_exportsByHandle.erase(exp->handle);
    }
    const auto importers = std::move(exp->importers);
    exp->importers.clear();
    for (wl_resource* impRes : importers) {
        const auto it = m_importedBindings.find(impRes);
        if (it == m_importedBindings.end() || !it->second) {
            continue;
        }
        ImportedBinding* const imp = it->second.get();
        if (imp->revoked) {
            continue;
        }
        imp->revoked = true;
        if (m_compositor) {
            for (const XdgToplevelId child : imp->childToplevels) {
                if (child.isValid()) {
                    m_compositor->clearForeignParent(child, imp->parentToplevel);
                }
            }
        }
        imp->childToplevels.clear();
        imp->parentToplevel = {};
        if (m_compositor) {
            zxdg_imported_v2_send_destroyed(impRes);
        }
    }
}

void XdgForeignGlobal::onSurfaceDestroyed(SurfaceId surface)
{
    if (!surface.isValid()) {
        return;
    }
    std::vector<ExportedBinding*> toRevoke;
    for (auto& [res, exp] : m_exportedBindings) {
        (void)res;
        if (exp && exp->surface == surface) {
            toRevoke.push_back(exp.get());
        }
    }
    for (ExportedBinding* exp : toRevoke) {
        revokeExport(exp);
        exp->surface = {};
        exp->toplevel = {};
    }
}

void XdgForeignGlobal::onToplevelDestroyed(XdgToplevelId toplevel)
{
    if (!toplevel.isValid()) {
        return;
    }
    std::vector<ExportedBinding*> toRevoke;
    for (auto& [res, exp] : m_exportedBindings) {
        (void)res;
        if (exp && exp->toplevel == toplevel) {
            toRevoke.push_back(exp.get());
        }
    }
    for (ExportedBinding* exp : toRevoke) {
        revokeExport(exp);
        exp->toplevel = {};
    }
    for (auto& [res, imp] : m_importedBindings) {
        (void)res;
        if (!imp) {
            continue;
        }
        auto& children = imp->childToplevels;
        children.erase(std::remove(children.begin(), children.end(), toplevel), children.end());
    }
}

std::string XdgForeignGlobal::generateHandle()
{
    std::array<std::uint8_t, 16> bytes{};
    if (::getrandom(bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size())) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "phosphor-fgn-%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                      bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
                      bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
        return std::string(buf);
    }
    const std::uint64_t seq = m_handleCounter++;
    const std::uint64_t ts = m_compositor ? m_compositor->currentMonotonicNs() : 0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "phosphor-fgn-%016llx-%08llx", static_cast<unsigned long long>(ts),
                  static_cast<unsigned long long>(seq));
    return std::string(buf);
}

void XdgForeignGlobal::bindExporter(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgForeignGlobal*>(data);
    wl_resource* const res = wl_resource_create(client, &zxdg_exporter_v2_interface,
                                                static_cast<int>(version < Version ? version : Version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct zxdg_exporter_v2_interface kImpl = {
        .destroy = resourceDestroy,
        .export_toplevel = &XdgForeignGlobal::exportToplevel,
    };
    wl_resource_set_implementation(res, &kImpl, self, nullptr);
}

void XdgForeignGlobal::bindImporter(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgForeignGlobal*>(data);
    wl_resource* const res = wl_resource_create(client, &zxdg_importer_v2_interface,
                                                static_cast<int>(version < Version ? version : Version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct zxdg_importer_v2_interface kImpl = {
        .destroy = resourceDestroy,
        .import_toplevel = &XdgForeignGlobal::importToplevel,
    };
    wl_resource_set_implementation(res, &kImpl, self, nullptr);
}

void XdgForeignGlobal::exportToplevel(wl_client* client, wl_resource* resource, std::uint32_t id,
                                      wl_resource* surfaceResource)
{
    auto* self = static_cast<XdgForeignGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor || !surfaceResource) {
        wl_client_post_no_memory(client);
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceResource);
    const SurfaceHot* const sh = self->m_compositor->surfaces().hot(surfId);
    const XdgSurfaceHot* const xdg =
        (sh && sh->xdgSurface.isValid()) ? self->m_compositor->xdgSurfaces().hot(sh->xdgSurface) : nullptr;
    if (!sh || sh->role != SurfaceRole::XdgToplevel || !xdg || !xdg->toplevel.isValid()) {
        wl_resource_post_error(resource, ZXDG_EXPORTER_V2_ERROR_INVALID_SURFACE,
                               "exported surface must have the xdg_toplevel role");
        return;
    }

    wl_resource* const expRes =
        wl_resource_create(client, &zxdg_exported_v2_interface, wl_resource_get_version(resource), id);
    if (!expRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<ExportedBinding>();
    binding->owner = self;
    binding->compositor = self->m_compositor;
    binding->resource = expRes;
    binding->surface = surfId;
    binding->toplevel = xdg->toplevel;
    binding->handle = self->generateHandle();

    ExportedBinding* const raw = binding.get();
    self->m_exportsByHandle.emplace(raw->handle, raw);
    self->m_exportedBindings.emplace(expRes, std::move(binding));

    static const struct zxdg_exported_v2_interface kExportedImpl = {
        .destroy = resourceDestroy,
    };
    wl_resource_set_implementation(expRes, &kExportedImpl, raw, [](wl_resource* r) {
        auto* b = static_cast<ExportedBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        XdgForeignGlobal* const owner = b->owner;
        owner->revokeExport(b);
        owner->m_exportedBindings.erase(r);
    });

    zxdg_exported_v2_send_handle(expRes, raw->handle.c_str());
}

void XdgForeignGlobal::importToplevel(wl_client* client, wl_resource* resource, std::uint32_t id, const char* handle)
{
    auto* self = static_cast<XdgForeignGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource* const impRes =
        wl_resource_create(client, &zxdg_imported_v2_interface, wl_resource_get_version(resource), id);
    if (!impRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<ImportedBinding>();
    binding->owner = self;
    binding->compositor = self->m_compositor;
    binding->resource = impRes;
    binding->handle = handle ? handle : "";

    ExportedBinding* exp = nullptr;
    if (const auto it = self->m_exportsByHandle.find(binding->handle); it != self->m_exportsByHandle.end()) {
        exp = it->second;
    }

    if (exp && exp->toplevel.isValid() && self->m_compositor->xdgToplevels().alive(exp->toplevel)) {
        binding->parentToplevel = exp->toplevel;
        exp->importers.push_back(impRes);
    } else {
        binding->revoked = true;
    }

    ImportedBinding* const raw = binding.get();
    self->m_importedBindings.emplace(impRes, std::move(binding));

    static const struct zxdg_imported_v2_interface kImportedImpl = {
        .destroy = resourceDestroy,
        .set_parent_of =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* childSurfaceResource) {
                auto* b = static_cast<ImportedBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor || !childSurfaceResource) {
                    return;
                }
                const SurfaceId childSurf = b->compositor->surfaceIdFromResource(childSurfaceResource);
                const SurfaceHot* const sh = b->compositor->surfaces().hot(childSurf);
                const XdgSurfaceHot* const xdg =
                    (sh && sh->xdgSurface.isValid()) ? b->compositor->xdgSurfaces().hot(sh->xdgSurface) : nullptr;
                if (!sh || sh->role != SurfaceRole::XdgToplevel || !xdg || !xdg->toplevel.isValid()) {
                    wl_resource_post_error(r, ZXDG_IMPORTED_V2_ERROR_INVALID_SURFACE,
                                           "child surface must have the xdg_toplevel role");
                    return;
                }
                if (b->revoked || !b->parentToplevel.isValid()) {
                    return;
                }
                if (xdg->toplevel == b->parentToplevel
                    || b->compositor->isToplevelAncestor(xdg->toplevel, b->parentToplevel)) {
                    return;
                }
                if (std::find(b->childToplevels.begin(), b->childToplevels.end(), xdg->toplevel)
                    == b->childToplevels.end()) {
                    b->childToplevels.push_back(xdg->toplevel);
                }
                b->compositor->setForeignParent(xdg->toplevel, b->parentToplevel);
            },
    };

    wl_resource_set_implementation(impRes, &kImportedImpl, raw, [](wl_resource* r) {
        auto* b = static_cast<ImportedBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        XdgForeignGlobal* const owner = b->owner;
        if (b->compositor && b->parentToplevel.isValid()) {
            for (const XdgToplevelId child : b->childToplevels) {
                if (child.isValid()) {
                    b->compositor->clearForeignParent(child, b->parentToplevel);
                }
            }
        }
        if (!b->revoked && !b->handle.empty()) {
            if (const auto it = owner->m_exportsByHandle.find(b->handle);
                it != owner->m_exportsByHandle.end() && it->second) {
                auto& vec = it->second->importers;
                vec.erase(std::remove(vec.begin(), vec.end(), r), vec.end());
            }
        }
        owner->m_importedBindings.erase(r);
    });

    if (raw->revoked) {
        zxdg_imported_v2_send_destroyed(impRes);
    }
}

} // namespace Phosphor
