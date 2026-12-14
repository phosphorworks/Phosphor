// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <xwayland/XwaylandTypes.h>

#include <sys/types.h>
#include <wayland-server-core.h>

#include <cstdint>
#include <string>

namespace Phosphor {

struct XwaylandServerCallbacks
{
    void* userData = nullptr;
    /// Called immediately after the Xwayland Wayland client is created (before Xwayland finishes booting).
    void (*onClientCreated)(void* userData, wl_client* client) = nullptr;
    /// Called when Xwayland signals readiness (SIGUSR1) with the parent end of the -wm socketpair.
    /// Ownership of @p wmFd transfers to the callback.
    void (*onReady)(void* userData, int wmFd, std::int32_t displayNumber) = nullptr;
    /// Called when Xwayland exits unexpectedly (before backoff restart or permanent failure).
    void (*onExited)(void* userData, bool willRestart, std::uint32_t restartAttempt) = nullptr;
};

/**
 * @brief Manages the Xwayland child process, X11 display socket/lockfile,
 *        Wayland socketpair, -wm socketpair, SIGUSR1 readiness, and
 *        crash-restart with exponential backoff (up to 3 restarts).
 *
 * Qt-free; integrates purely with libwayland-server's wl_event_loop.
 */
class XwaylandServer
{
public:
    XwaylandServer() = default;
    ~XwaylandServer();

    XwaylandServer(const XwaylandServer&) = delete;
    XwaylandServer& operator=(const XwaylandServer&) = delete;

    [[nodiscard]] bool start(wl_display* display, const XwaylandOptions& options,
                             const XwaylandServerCallbacks& callbacks);
    void stop();

    /// Simulate/handle a process exit status for deterministic backoff policy testing or SIGCHLD dispatch.
    void handleChildExit(int waitStatus);

    [[nodiscard]] XwaylandState state() const noexcept
    {
        return m_state;
    }
    [[nodiscard]] std::int32_t displayNumber() const noexcept
    {
        return m_displayNumber;
    }
    [[nodiscard]] std::string displayName() const;
    [[nodiscard]] const std::string& authFilePath() const noexcept
    {
        return m_authFilePath;
    }
    [[nodiscard]] pid_t pid() const noexcept
    {
        return m_pid;
    }
    [[nodiscard]] wl_client* waylandClient() const noexcept
    {
        return m_waylandClient;
    }
    [[nodiscard]] std::uint32_t crashCount() const noexcept
    {
        return m_crashCount;
    }
    [[nodiscard]] std::uint32_t restartCount() const noexcept
    {
        return m_restartCount;
    }

private:
    struct ClientDestroyNode
    {
        wl_listener listener{};
        XwaylandServer* owner = nullptr;
    };

    [[nodiscard]] bool acquireDisplaySockets();
    [[nodiscard]] bool createAuthFile();
    void releaseDisplaySockets();
    [[nodiscard]] bool spawnProcess();
    void teardownProcess(bool terminateChild);
    void installSignalSources();
    void removeSignalSources();
    void cancelRestartTimer();

    static int onSigUsr1(int signalNumber, void* data);
    static int onSigChld(int signalNumber, void* data);
    static int onRestartTimer(void* data);
    static void onWaylandClientDestroyed(wl_listener* listener, void* data);

    wl_display* m_display = nullptr;
    XwaylandOptions m_options{};
    XwaylandServerCallbacks m_callbacks{};
    XwaylandState m_state = XwaylandState::Stopped;

    std::int32_t m_displayNumber = -1;
    std::string m_lockFilePath;
    std::string m_unixSocketPath;
    std::string m_authFilePath;
    int m_unixListenFd = -1;
    int m_abstractListenFd = -1;

    pid_t m_pid = -1;
    int m_wmFd = -1;
    wl_client* m_waylandClient = nullptr;
    ClientDestroyNode m_clientDestroyNode{};
    bool m_clientDestroyHooked = false;

    wl_event_source* m_sigUsr1Source = nullptr;
    wl_event_source* m_sigChldSource = nullptr;
    wl_event_source* m_restartTimer = nullptr;

    std::uint32_t m_crashCount = 0;
    std::uint32_t m_restartCount = 0;
    bool m_stopping = false;
};

} // namespace Phosphor
