// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Implements xdg_toplevel_tag_manager_v1 (v1) for client-provided
 *        toplevel tags and translated descriptions (workspace#185).
 */
class XdgToplevelTagGlobal
{
public:
    XdgToplevelTagGlobal() = default;
    ~XdgToplevelTagGlobal();

    XdgToplevelTagGlobal(const XdgToplevelTagGlobal&) = delete;
    XdgToplevelTagGlobal& operator=(const XdgToplevelTagGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isActive() const noexcept
    {
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        return m_global != nullptr;
#else
        return false;
#endif
    }

    static constexpr std::uint32_t Version = 1;
    static constexpr std::size_t kMaxTagBytes = 1024;
    /// Fits inside libwayland's default 4096-byte wire buffer alongside the request header.
    static constexpr std::size_t kMaxDescriptionBytes = 4000;

private:
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void setToplevelTag(wl_client* client, wl_resource* resource, wl_resource* toplevelResource,
                               const char* tag);
    static void setToplevelDescription(wl_client* client, wl_resource* resource, wl_resource* toplevelResource,
                                       const char* description);
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::vector<wl_resource*> m_managerResources;
};

} // namespace Phosphor
