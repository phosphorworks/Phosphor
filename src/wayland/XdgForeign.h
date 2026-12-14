// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements zxdg_exporter_v2 (v1) and zxdg_importer_v2 (v1) for
 *        cross-client foreign toplevel parenting (workspace#6 Phase 6).
 */
class XdgForeignGlobal
{
public:
    XdgForeignGlobal() = default;
    ~XdgForeignGlobal();

    XdgForeignGlobal(const XdgForeignGlobal&) = delete;
    XdgForeignGlobal& operator=(const XdgForeignGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Revoke all exported handles for @p surface when the surface is destroyed.
    void onSurfaceDestroyed(SurfaceId surface);
    /// Revoke all exported handles for @p toplevel when the xdg_toplevel is destroyed.
    void onToplevelDestroyed(XdgToplevelId toplevel);

    [[nodiscard]] std::size_t exportedCount() const noexcept
    {
        return m_exportsByHandle.size();
    }

    static constexpr std::uint32_t Version = 1;

private:
    struct ExportedBinding
    {
        XdgForeignGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        SurfaceId surface;
        XdgToplevelId toplevel;
        std::string handle;
        std::vector<wl_resource*> importers;
    };

    struct ImportedBinding
    {
        XdgForeignGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        std::string handle;
        XdgToplevelId parentToplevel;
        std::vector<XdgToplevelId> childToplevels;
        bool revoked = false;
    };

    static void bindExporter(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindImporter(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void exportToplevel(wl_client* client, wl_resource* resource, std::uint32_t id,
                               wl_resource* surfaceResource);
    static void importToplevel(wl_client* client, wl_resource* resource, std::uint32_t id, const char* handle);

    void revokeExport(ExportedBinding* exp);
    [[nodiscard]] std::string generateHandle();

    Compositor* m_compositor = nullptr;
    wl_global* m_exporterGlobal = nullptr;
    wl_global* m_importerGlobal = nullptr;
    std::uint64_t m_handleCounter = 1;
    std::unordered_map<wl_resource*, std::unique_ptr<ExportedBinding>> m_exportedBindings;
    std::unordered_map<std::string, ExportedBinding*> m_exportsByHandle;
    std::unordered_map<wl_resource*, std::unique_ptr<ImportedBinding>> m_importedBindings;
};

} // namespace Phosphor
