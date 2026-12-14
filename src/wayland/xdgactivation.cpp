// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/XdgActivation.h>

#include <core/Compositor.h>
#include <xdg-activation-v1-server-protocol.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <sys/random.h>

namespace Phosphor {

namespace {

constexpr std::uint64_t kTokenLifetimeNs = 30'000'000'000ULL; // 30 s
constexpr std::size_t kMaxActiveTokens = 1024;

void resourceDestroy(wl_client* /*client*/, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace

XdgActivationGlobal::~XdgActivationGlobal()
{
    destroy();
}

bool XdgActivationGlobal::init(Compositor& compositor, wl_display* display)
{
    if (!display) {
        return false;
    }
    m_compositor = &compositor;
    m_global = wl_global_create(display, &xdg_activation_v1_interface, static_cast<int>(Version), this,
                                &XdgActivationGlobal::bind);
    return m_global != nullptr;
}

void XdgActivationGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void XdgActivationGlobal::clearBindings()
{
    m_tokenBindings.clear();
    m_tokens.clear();
}

void XdgActivationGlobal::onSurfaceDestroyed(SurfaceId surface)
{
    if (!surface.isValid()) {
        return;
    }
    for (auto& [res, binding] : m_tokenBindings) {
        (void)res;
        if (binding && binding->sourceSurface == surface) {
            binding->sourceSurface = {};
        }
    }
    for (auto& [tok, state] : m_tokens) {
        (void)tok;
        if (state.sourceSurface == surface) {
            state.sourceSurface = {};
        }
    }
}

std::string XdgActivationGlobal::generateToken()
{
    std::array<std::uint8_t, 16> bytes{};
    if (::getrandom(bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size())) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "phosphor-act-%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                      bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
                      bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
        return std::string(buf);
    }
    const std::uint64_t seq = m_tokenCounter++;
    const std::uint64_t ts = m_compositor ? m_compositor->currentMonotonicNs() : 0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "phosphor-act-%016llx-%08llx", static_cast<unsigned long long>(ts),
                  static_cast<unsigned long long>(seq));
    return std::string(buf);
}

void XdgActivationGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<XdgActivationGlobal*>(data);
    wl_resource* const res = wl_resource_create(client, &xdg_activation_v1_interface,
                                                static_cast<int>(version < Version ? version : Version), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct xdg_activation_v1_interface kImpl = {
        .destroy = resourceDestroy,
        .get_activation_token = &XdgActivationGlobal::getActivationToken,
        .activate = &XdgActivationGlobal::activate,
    };
    wl_resource_set_implementation(res, &kImpl, self, nullptr);
}

void XdgActivationGlobal::getActivationToken(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<XdgActivationGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource* const tokenRes =
        wl_resource_create(client, &xdg_activation_token_v1_interface, wl_resource_get_version(resource), id);
    if (!tokenRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<TokenBinding>();
    binding->owner = self;
    binding->compositor = self->m_compositor;
    binding->resource = tokenRes;
    TokenBinding* const raw = binding.get();
    self->m_tokenBindings.emplace(tokenRes, std::move(binding));

    static const struct xdg_activation_token_v1_interface kTokenImpl = {
        .set_serial =
            [](wl_client* /*c*/, wl_resource* r, std::uint32_t serial, wl_resource* /*seat*/) {
                auto* b = static_cast<TokenBinding*>(wl_resource_get_user_data(r));
                if (!b) {
                    return;
                }
                if (b->committed) {
                    wl_resource_post_error(r, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                                           "activation token has already been committed");
                    return;
                }
                b->serial = serial;
                b->hasSerial = true;
            },
        .set_app_id =
            [](wl_client* /*c*/, wl_resource* r, const char* appId) {
                auto* b = static_cast<TokenBinding*>(wl_resource_get_user_data(r));
                if (!b) {
                    return;
                }
                if (b->committed) {
                    wl_resource_post_error(r, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                                           "activation token has already been committed");
                    return;
                }
                b->appId = appId ? appId : "";
            },
        .set_surface =
            [](wl_client* /*c*/, wl_resource* r, wl_resource* surfaceResource) {
                auto* b = static_cast<TokenBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->compositor) {
                    return;
                }
                if (b->committed) {
                    wl_resource_post_error(r, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                                           "activation token has already been committed");
                    return;
                }
                b->sourceSurface =
                    surfaceResource ? b->compositor->surfaceIdFromResource(surfaceResource) : SurfaceId{};
            },
        .commit =
            [](wl_client* /*c*/, wl_resource* r) {
                auto* b = static_cast<TokenBinding*>(wl_resource_get_user_data(r));
                if (!b || !b->owner || !b->compositor) {
                    return;
                }
                if (b->committed) {
                    wl_resource_post_error(r, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
                                           "activation token has already been committed");
                    return;
                }
                b->committed = true;

                // Prune expired tokens before inserting.
                const std::uint64_t nowNs = b->compositor->currentMonotonicNs();
                for (auto it = b->owner->m_tokens.begin(); it != b->owner->m_tokens.end();) {
                    if (nowNs >= it->second.createdAtNs && (nowNs - it->second.createdAtNs) > kTokenLifetimeNs) {
                        it = b->owner->m_tokens.erase(it);
                    } else {
                        ++it;
                    }
                }

                if (b->owner->m_tokens.size() >= kMaxActiveTokens) {
                    auto oldest = std::min_element(b->owner->m_tokens.begin(), b->owner->m_tokens.end(),
                                                   [](const auto& lhs, const auto& rhs) {
                                                       return lhs.second.createdAtNs < rhs.second.createdAtNs;
                                                   });
                    if (oldest != b->owner->m_tokens.end()) {
                        b->owner->m_tokens.erase(oldest);
                    }
                }

                const std::string tokenStr = b->owner->generateToken();
                b->owner->m_tokens.emplace(tokenStr,
                                           TokenState{
                                               .appId = b->appId,
                                               .sourceSurface = b->sourceSurface,
                                               .serial = b->serial,
                                               .hasSerial = b->hasSerial,
                                               .createdAtNs = nowNs,
                                           });
                xdg_activation_token_v1_send_done(r, tokenStr.c_str());
            },
        .destroy = resourceDestroy,
    };

    wl_resource_set_implementation(tokenRes, &kTokenImpl, raw, [](wl_resource* r) {
        if (auto* b = static_cast<TokenBinding*>(wl_resource_get_user_data(r))) {
            if (b->owner) {
                b->owner->m_tokenBindings.erase(r);
            }
        }
    });
}

void XdgActivationGlobal::activate(wl_client* /*client*/, wl_resource* resource, const char* token,
                                   wl_resource* surfaceResource)
{
    auto* self = static_cast<XdgActivationGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor || !token || !surfaceResource) {
        return;
    }

    const auto it = self->m_tokens.find(token);
    if (it == self->m_tokens.end()) {
        return;
    }

    const TokenState state = std::move(it->second);
    self->m_tokens.erase(it);

    const std::uint64_t nowNs = self->m_compositor->currentMonotonicNs();
    if (nowNs >= state.createdAtNs && (nowNs - state.createdAtNs) > kTokenLifetimeNs) {
        return;
    }

    const SurfaceId targetSurface = self->m_compositor->surfaceIdFromResource(surfaceResource);
    if (!targetSurface.isValid()) {
        return;
    }
    self->m_compositor->handleSurfaceActivationRequest(targetSurface, state.sourceSurface, state.appId);
}

} // namespace Phosphor
