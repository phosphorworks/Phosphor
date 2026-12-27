// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements per-output wl_output (v4) globals and the shared
 *        zxdg_output_manager_v1 (v3) global.
 */
class WlOutputManager
{
public:
    WlOutputManager() = default;
    ~WlOutputManager();

    WlOutputManager(const WlOutputManager&) = delete;
    WlOutputManager& operator=(const WlOutputManager&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();

    bool publishOutput(OutputId outputId);
    void unpublishOutput(OutputId outputId);
    void notifyOutputUpdated(OutputId outputId);

    void setXwaylandClient(wl_client* client) noexcept;
    void setXwaylandScale(double scale);
    [[nodiscard]] double xwaylandScale() const noexcept
    {
        return m_xwaylandScale;
    }

    [[nodiscard]] std::vector<wl_resource*> outputResourcesForClient(OutputId outputId, wl_client* client) const;
    [[nodiscard]] OutputId outputIdFromResource(wl_resource* outputResource) const noexcept;

    static constexpr std::uint32_t WlOutputVersion = 4;
    static constexpr std::uint32_t XdgOutputManagerVersion = 3;

private:
    struct OutputBindingData
    {
        WlOutputManager* manager = nullptr;
        OutputId outputId;
        wl_global* global = nullptr;
        std::vector<wl_resource*> wlOutputResources;
        std::vector<wl_resource*> xdgOutputResources;
    };

    static void bindWlOutput(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindXdgOutputManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void sendWlOutputInfo(Compositor& compositor, OutputId outputId, wl_resource* resource, bool isInitial,
                                 bool sendDone, double xwaylandScale = 1.0);
    static void sendXdgOutputInfo(Compositor& compositor, OutputId outputId, wl_resource* xdgResource,
                                  wl_resource* wlOutputResource, bool isInitial, double xwaylandScale = 1.0);

    [[nodiscard]] double scaleForClient(const wl_client* client) const noexcept;

    Compositor* m_compositor = nullptr;
    wl_display* m_display = nullptr;
    wl_global* m_xdgOutputManagerGlobal = nullptr;
    wl_client* m_xwaylandClient = nullptr;
    double m_xwaylandScale = 1.0;
    std::unordered_map<OutputId, std::unique_ptr<OutputBindingData>> m_outputs;
    /// The globals of the last outputs that went away, the oldest first. A late bind of one gets an output without
    /// events.
    static constexpr std::size_t MaxWithdrawnGlobals = 64;
    std::deque<wl_global*> m_withdrawnGlobals;
};

} // namespace Phosphor
