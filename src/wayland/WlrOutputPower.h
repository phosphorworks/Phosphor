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
 * @brief Implements zwlr_output_power_manager_v1 (v1, privileged).
 *
 * Lets privileged shell/power clients read and set per-output DPMS power mode.
 */
class WlrOutputPowerGlobal
{
public:
    WlrOutputPowerGlobal() = default;
    ~WlrOutputPowerGlobal();

    WlrOutputPowerGlobal(const WlrOutputPowerGlobal&) = delete;
    WlrOutputPowerGlobal& operator=(const WlrOutputPowerGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return global != nullptr && global == m_global;
    }

    void onOutputPowerChanged(OutputId outputId, bool powerOn);
    void onOutputRemoved(OutputId outputId);

    static constexpr std::uint32_t Version = 1;

private:
    struct PowerBinding
    {
        WlrOutputPowerGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        OutputId output;
        bool failed = false;
        /// This object asked for the dark output, and nothing turned it on since.
        bool madeDark = false;
    };

    /// The object no longer holds its output dark. Without another one that does, the next input turns the output on.
    void releaseDarkOutput(PowerBinding& binding);

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void managerGetOutputPower(wl_client* client, wl_resource* resource, std::uint32_t id,
                                      wl_resource* outputRes);
    static void managerDestroy(wl_client* client, wl_resource* resource);
    static void powerSetMode(wl_client* client, wl_resource* resource, std::uint32_t mode);
    static void powerDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<PowerBinding>> m_bindings;
};

} // namespace Phosphor
