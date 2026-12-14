// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements zwlr_gamma_control_manager_v1 (v1, privileged).
 *
 * Grants exclusive per-output 1D RGB gamma LUT control. When the controlling
 * client destroys its gamma control or disconnects, the output resets to an
 * identity LUT.
 */
class WlrGammaControlGlobal
{
public:
    WlrGammaControlGlobal() = default;
    ~WlrGammaControlGlobal();

    WlrGammaControlGlobal(const WlrGammaControlGlobal&) = delete;
    WlrGammaControlGlobal& operator=(const WlrGammaControlGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return global != nullptr && global == m_global;
    }

    void onOutputRemoved(OutputId outputId);

    static constexpr std::uint32_t Version = 1;
    static constexpr std::uint32_t DefaultGammaSize = 256;

private:
    struct GammaBinding
    {
        WlrGammaControlGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        OutputId output;
        std::uint32_t gammaSize = DefaultGammaSize;
        bool active = false;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void managerGetGammaControl(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* outputRes);
    static void managerDestroy(wl_client* client, wl_resource* resource);
    static void gammaSetGamma(wl_client* client, wl_resource* resource, std::int32_t fd);
    static void gammaDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<GammaBinding>> m_bindings;
    std::unordered_map<OutputId, wl_resource*> m_activeByOutput;
};

} // namespace Phosphor
