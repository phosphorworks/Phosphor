// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements zwlr_output_manager_v1 (v4, privileged).
 *
 * Advertises output heads and modes, and handles atomic multi-output
 * test/apply configurations with serial checking and rollback-free validation.
 */
class WlrOutputManagementGlobal
{
public:
    WlrOutputManagementGlobal() = default;
    ~WlrOutputManagementGlobal();

    WlrOutputManagementGlobal(const WlrOutputManagementGlobal&) = delete;
    WlrOutputManagementGlobal& operator=(const WlrOutputManagementGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return global != nullptr && global == m_global;
    }

    /// Re-advertise current output topology and advance configuration serial.
    void notifyOutputsChanged();

    static constexpr std::uint32_t Version = 4;

private:
    struct ModeBinding
    {
        WlrOutputManagementGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* headResource = nullptr;
        OutputId output;
        OutputModeInfo mode;
    };

    struct HeadBinding
    {
        WlrOutputManagementGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* managerResource = nullptr;
        OutputId output;
        bool finished = false;
        std::vector<wl_resource*> modeResources;
    };

    struct ManagerBinding
    {
        WlrOutputManagementGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        bool stopped = false;
        std::unordered_map<OutputId, wl_resource*> headsByOutput;
    };

    struct ConfigHeadState
    {
        OutputId output;
        bool enabled = false;
        bool hasMode = false;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::int32_t refreshMilliHz = 0;
        bool hasPosition = false;
        std::int32_t x = 0;
        std::int32_t y = 0;
        bool hasTransform = false;
        std::int32_t transform = 0;
        bool hasScale = false;
        double scale = 1.0;
        bool hasAdaptiveSync = false;
        bool adaptiveSync = false;
    };

    struct ConfigBinding
    {
        WlrOutputManagementGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        std::uint32_t serial = 0;
        bool used = false;
        std::unordered_map<OutputId, ConfigHeadState> configuredHeads;
        std::unordered_set<OutputId> expectedOutputs;
    };

    struct ConfigHeadBinding
    {
        WlrOutputManagementGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* configResource = nullptr;
        OutputId output;
    };

    void syncManager(ManagerBinding& mgr);
    void sendHeadState(ManagerBinding& mgr, HeadBinding& head, bool isInitial);

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void managerCreateConfig(wl_client* client, wl_resource* resource, std::uint32_t id, std::uint32_t serial);
    static void managerStop(wl_client* client, wl_resource* resource);

    static void headRelease(wl_client* client, wl_resource* resource);
    static void modeRelease(wl_client* client, wl_resource* resource);

    static void configEnableHead(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* headRes);
    static void configDisableHead(wl_client* client, wl_resource* resource, wl_resource* headRes);
    static void configApply(wl_client* client, wl_resource* resource);
    static void configTest(wl_client* client, wl_resource* resource);
    static void configDestroy(wl_client* client, wl_resource* resource);

    static void configHeadSetMode(wl_client* client, wl_resource* resource, wl_resource* modeRes);
    static void configHeadSetCustomMode(wl_client* client, wl_resource* resource, std::int32_t width,
                                        std::int32_t height, std::int32_t refresh);
    static void configHeadSetPosition(wl_client* client, wl_resource* resource, std::int32_t x, std::int32_t y);
    static void configHeadSetTransform(wl_client* client, wl_resource* resource, std::int32_t transform);
    static void configHeadSetScale(wl_client* client, wl_resource* resource, wl_fixed_t scale);
    static void configHeadSetAdaptiveSync(wl_client* client, wl_resource* resource, std::uint32_t state);

    void executeConfig(ConfigBinding& cfg, bool commit);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::uint32_t m_serial = 1;
    bool m_inApply = false;
    std::unordered_map<wl_resource*, std::unique_ptr<ManagerBinding>> m_managers;
    std::unordered_map<wl_resource*, std::unique_ptr<HeadBinding>> m_heads;
    std::unordered_map<wl_resource*, std::unique_ptr<ModeBinding>> m_modes;
    std::unordered_map<wl_resource*, std::unique_ptr<ConfigBinding>> m_configs;
    std::unordered_map<wl_resource*, std::unique_ptr<ConfigHeadBinding>> m_configHeads;
};

} // namespace Phosphor
