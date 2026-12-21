// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>
#include <xwayland/XwaylandSelection.h>
#include <xwayland/XwaylandServer.h>
#include <xwayland/XwaylandTypes.h>
#include <xwayland/XwaylandWm.h>

#include <cstdint>
#include <string>

namespace Phosphor {

struct XwaylandManagerCallbacks
{
    void* userData = nullptr;
    void (*onReady)(void* userData, std::string_view displayName) = nullptr;
    void (*onStopped)(void* userData) = nullptr;
};

/**
 * @brief High-level coordinator owning XwaylandServer, XwaylandWm, and
 *        XwaylandSelection and wiring them into Compositor and WlDataDeviceGlobal.
 *
 * Qt-free; operates purely on libwayland-server's wl_event_loop.
 */
class XwaylandManager
{
public:
    XwaylandManager() = default;
    ~XwaylandManager();

    XwaylandManager(const XwaylandManager&) = delete;
    XwaylandManager& operator=(const XwaylandManager&) = delete;

    [[nodiscard]] bool start(Compositor& compositor, const XwaylandOptions& options = {},
                             const XwaylandManagerCallbacks& callbacks = {});
    void stop();

    void setScaleMode(XwaylandScaleMode mode);
    void refreshRootProperties();
    [[nodiscard]] XwaylandScaleMode scaleMode() const noexcept
    {
        return m_options.scaleMode;
    }
    [[nodiscard]] double effectiveScale() const noexcept
    {
        return m_effectiveScale;
    }
    [[nodiscard]] XwaylandState state() const noexcept
    {
        return m_server.state();
    }
    [[nodiscard]] bool isReady() const noexcept
    {
        return m_server.state() == XwaylandState::Ready && m_wm.isConnected();
    }
    [[nodiscard]] std::string displayName() const
    {
        return m_server.displayName();
    }
    [[nodiscard]] const std::string& authFilePath() const noexcept
    {
        return m_server.authFilePath();
    }
    [[nodiscard]] XwaylandServer& server() noexcept
    {
        return m_server;
    }
    [[nodiscard]] XwaylandWm& wm() noexcept
    {
        return m_wm;
    }
    [[nodiscard]] XwaylandSelection& selection() noexcept
    {
        return m_selection;
    }

    /// Recompute effective XWayland scale from active outputs and push updates.
    void syncOutputScale();

private:
    void installCompositorHooks();
    void removeCompositorHooks();
    /// The largest scale of the enabled outputs. With no enabled output it is the last value it
    /// gave: a configuration that applies one output at a time can pass through a state with no
    /// enabled output, and a scale that bounces would resize the X11 windows for nothing.
    [[nodiscard]] double computeMaxOutputScale() noexcept;

    static void handleServerClientCreated(void* userData, wl_client* client);
    static void handleServerReady(void* userData, int wmFd, std::int32_t displayNumber);
    static void handleServerExited(void* userData, bool willRestart, std::uint32_t restartAttempt);

    Compositor* m_compositor = nullptr;
    XwaylandOptions m_options{};
    XwaylandManagerCallbacks m_callbacks{};
    XwaylandServer m_server;
    XwaylandWm m_wm;
    XwaylandSelection m_selection;
    double m_effectiveScale = 1.0;
    double m_lastMaxOutputScale = 1.0;
};

} // namespace Phosphor
