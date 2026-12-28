// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <wayland-server-core.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Phosphor {

class Compositor;

/**
 * @brief Implements xdg_activation_v1 (v1) for focus requests and startup
 *        notification (workspace#6 Phase 6).
 *
 * Non-QObject core protocol global. Tracks one-shot activation tokens in flat
 * maps keyed by token string and dispatches activation requests into Compositor.
 */
class XdgActivationGlobal
{
public:
    XdgActivationGlobal() = default;
    ~XdgActivationGlobal();

    XdgActivationGlobal(const XdgActivationGlobal&) = delete;
    XdgActivationGlobal& operator=(const XdgActivationGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    /// Clear sourceSurface on pending tokens referencing @p surface (called on surface destroy).
    void onSurfaceDestroyed(SurfaceId surface);

    /// Makes a token for a command of the user, which has no input event and so no serial. It counts as a user action.
    [[nodiscard]] std::string createTokenForCommand(std::string appId);

    /// Removes a pending activation token when launching the target command fails.
    void revokeToken(std::string_view token);

    [[nodiscard]] std::size_t activeTokenCount() const noexcept
    {
        return m_tokens.size();
    }

    static constexpr std::uint32_t Version = 1;

private:
    struct TokenState
    {
        std::string appId;
        SurfaceId sourceSurface;
        /// The client asked for the token with the serial of a recent input event, or a command made it.
        bool byUserAction = false;
        /// The client that asked, or null for a command. Only to compare: the client can be gone.
        const wl_client* client = nullptr;
        std::uint64_t createdAtNs = 0;
    };

    struct TokenBinding
    {
        XdgActivationGlobal* owner = nullptr;
        Compositor* compositor = nullptr;
        wl_resource* resource = nullptr;
        std::string appId;
        SurfaceId sourceSurface;
        std::uint32_t serial = 0;
        bool hasSerial = false;
        bool committed = false;
    };

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void getActivationToken(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void activate(wl_client* client, wl_resource* resource, const char* token, wl_resource* surfaceResource);

    [[nodiscard]] std::string generateToken();
    [[nodiscard]] std::string issueToken(std::string appId, SurfaceId sourceSurface, bool byUserAction,
                                         const wl_client* client);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::uint64_t m_tokenCounter = 1;
    std::unordered_map<wl_resource*, std::unique_ptr<TokenBinding>> m_tokenBindings;
    std::unordered_map<std::string, TokenState> m_tokens;
};

} // namespace Phosphor
