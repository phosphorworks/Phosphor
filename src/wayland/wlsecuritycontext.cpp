// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlSecurityContext.h>

#include <core/Compositor.h>

#include "security-context-v1-server-protocol.h"
#include <wayland-server-core.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace Phosphor {

namespace {

constexpr std::uint32_t kMaxSecurityContextVersion = 1;

void closeFdSafe(int& fd) noexcept
{
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

} // namespace

WlSecurityContextGlobal::PendingContext::~PendingContext()
{
    closeFdSafe(listenFd);
    closeFdSafe(closeFd);
}

WlSecurityContextGlobal::ActiveListener::~ActiveListener()
{
    if (listenSource) {
        wl_event_source_remove(listenSource);
        listenSource = nullptr;
    }
    if (closeSource) {
        wl_event_source_remove(closeSource);
        closeSource = nullptr;
    }
    closeFdSafe(listenFd);
    closeFdSafe(closeFd);
}

WlSecurityContextGlobal::~WlSecurityContextGlobal()
{
    destroy();
    clearBindings();
}

bool WlSecurityContextGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    clearBindings();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_display = display;
    m_global = wl_global_create(display, &wp_security_context_manager_v1_interface, kMaxSecurityContextVersion, this,
                                &bindManager);
    return m_global != nullptr;
}

void WlSecurityContextGlobal::destroy()
{
    m_activeListeners.clear();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
}

void WlSecurityContextGlobal::clearBindings()
{
    for (auto& [res, _] : m_pendingBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_pendingBindings.clear();
    m_activeListeners.clear();
    m_display = nullptr;
    m_compositor = nullptr;
}

void WlSecurityContextGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlSecurityContextGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_security_context_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxSecurityContextVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_security_context_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .create_listener = &mgrCreateListener,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlSecurityContextGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSecurityContextGlobal::mgrCreateListener(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                int listenFd, int closeFd)
{
    auto* self = static_cast<WlSecurityContextGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        closeFdSafe(listenFd);
        closeFdSafe(closeFd);
        return;
    }

    if (self->m_compositor->display().isClientSandboxed(client)) {
        closeFdSafe(listenFd);
        closeFdSafe(closeFd);
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_NESTED,
                               "sandboxed client cannot create a nested security context");
        return;
    }

    int isListening = 0;
    int domain = 0;
    int sockType = 0;
    socklen_t optLen = sizeof(isListening);
    socklen_t domainLen = sizeof(domain);
    socklen_t typeLen = sizeof(sockType);
    if (listenFd < 0 || ::getsockopt(listenFd, SOL_SOCKET, SO_ACCEPTCONN, &isListening, &optLen) != 0
        || isListening == 0 || ::getsockopt(listenFd, SOL_SOCKET, SO_DOMAIN, &domain, &domainLen) != 0
        || domain != AF_UNIX || ::getsockopt(listenFd, SOL_SOCKET, SO_TYPE, &sockType, &typeLen) != 0
        || sockType != SOCK_STREAM) {
        closeFdSafe(listenFd);
        closeFdSafe(closeFd);
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD,
                               "listen_fd must be a listening AF_UNIX SOCK_STREAM socket");
        return;
    }

    if (closeFd < 0 || ::fcntl(closeFd, F_GETFD) < 0) {
        closeFdSafe(listenFd);
        closeFdSafe(closeFd);
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_MANAGER_V1_ERROR_INVALID_LISTEN_FD,
                               "close_fd is not a valid file descriptor");
        return;
    }

    wl_resource* ctxRes =
        wl_resource_create(client, &wp_security_context_v1_interface, wl_resource_get_version(resource), id);
    if (!ctxRes) {
        closeFdSafe(listenFd);
        closeFdSafe(closeFd);
        wl_client_post_no_memory(client);
        return;
    }

    auto pending = std::make_unique<PendingContext>();
    pending->owner = self;
    pending->listenFd = listenFd;
    pending->closeFd = closeFd;
    PendingContext* raw = pending.get();
    self->m_pendingBindings[ctxRes] = std::move(pending);

    static constexpr struct wp_security_context_v1_interface kCtxIface = {
        .destroy = &ctxDestroy,
        .set_sandbox_engine = &ctxSetSandboxEngine,
        .set_app_id = &ctxSetAppId,
        .set_instance_id = &ctxSetInstanceId,
        .commit = &ctxCommit,
    };
    wl_resource_set_implementation(ctxRes, &kCtxIface, raw, [](wl_resource* r) {
        auto* ctx = static_cast<PendingContext*>(wl_resource_get_user_data(r));
        if (!ctx || !ctx->owner) {
            return;
        }
        ctx->owner->m_pendingBindings.erase(r);
    });
}

void WlSecurityContextGlobal::ctxDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlSecurityContextGlobal::ctxSetSandboxEngine(wl_client*, wl_resource* resource, const char* name)
{
    auto* ctx = static_cast<PendingContext*>(wl_resource_get_user_data(resource));
    if (!ctx) {
        return;
    }
    if (ctx->committed) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                               "security context has already been committed");
        return;
    }
    if (ctx->hasSandboxEngine) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_SET, "sandbox_engine is already set");
        return;
    }
    if (!name || name[0] == '\0') {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_INVALID_METADATA,
                               "sandbox_engine cannot be empty");
        return;
    }
    ctx->sandboxEngine = name;
    ctx->hasSandboxEngine = true;
}

void WlSecurityContextGlobal::ctxSetAppId(wl_client*, wl_resource* resource, const char* appId)
{
    auto* ctx = static_cast<PendingContext*>(wl_resource_get_user_data(resource));
    if (!ctx) {
        return;
    }
    if (ctx->committed) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                               "security context has already been committed");
        return;
    }
    if (ctx->hasAppId) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_SET, "app_id is already set");
        return;
    }
    if (!appId || appId[0] == '\0') {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_INVALID_METADATA, "app_id cannot be empty");
        return;
    }
    ctx->appId = appId;
    ctx->hasAppId = true;
}

void WlSecurityContextGlobal::ctxSetInstanceId(wl_client*, wl_resource* resource, const char* instanceId)
{
    auto* ctx = static_cast<PendingContext*>(wl_resource_get_user_data(resource));
    if (!ctx) {
        return;
    }
    if (ctx->committed) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                               "security context has already been committed");
        return;
    }
    if (ctx->hasInstanceId) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_SET, "instance_id is already set");
        return;
    }
    if (!instanceId || instanceId[0] == '\0') {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_INVALID_METADATA, "instance_id cannot be empty");
        return;
    }
    ctx->instanceId = instanceId;
    ctx->hasInstanceId = true;
}

void WlSecurityContextGlobal::ctxCommit(wl_client*, wl_resource* resource)
{
    auto* ctx = static_cast<PendingContext*>(wl_resource_get_user_data(resource));
    if (!ctx || !ctx->owner || !ctx->owner->m_display) {
        return;
    }
    if (ctx->committed) {
        wl_resource_post_error(resource, WP_SECURITY_CONTEXT_V1_ERROR_ALREADY_USED,
                               "security context has already been committed");
        return;
    }
    ctx->committed = true;

    // If close_fd is already hung up, close both FDs without arming a listener.
    struct pollfd pfd{};
    pfd.fd = ctx->closeFd;
    pfd.events = POLLHUP | POLLERR;
    if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
        closeFdSafe(ctx->listenFd);
        closeFdSafe(ctx->closeFd);
        return;
    }

    const int flags = ::fcntl(ctx->listenFd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(ctx->listenFd, F_SETFL, flags | O_NONBLOCK);
    }

    wl_event_loop* const loop = wl_display_get_event_loop(ctx->owner->m_display);
    if (!loop) {
        closeFdSafe(ctx->listenFd);
        closeFdSafe(ctx->closeFd);
        return;
    }

    auto active = std::make_unique<ActiveListener>();
    active->owner = ctx->owner;
    active->listenFd = ctx->listenFd;
    active->closeFd = ctx->closeFd;
    active->sandboxEngine = std::move(ctx->sandboxEngine);
    active->appId = std::move(ctx->appId);
    active->instanceId = std::move(ctx->instanceId);
    ctx->listenFd = -1;
    ctx->closeFd = -1;

    ActiveListener* const raw = active.get();
    active->listenSource = wl_event_loop_add_fd(loop, active->listenFd, WL_EVENT_READABLE, &onListenReadable, raw);
    active->closeSource =
        wl_event_loop_add_fd(loop, active->closeFd, WL_EVENT_HANGUP | WL_EVENT_ERROR, &onCloseHangup, raw);
    if (!active->listenSource || !active->closeSource) {
        return; // ~ActiveListener cleans up sources and closes both FDs.
    }
    ctx->owner->m_activeListeners.push_back(std::move(active));
}

int WlSecurityContextGlobal::onListenReadable(int fd, std::uint32_t mask, void* data)
{
    auto* listener = static_cast<ActiveListener*>(data);
    if (!listener || !listener->owner || !listener->owner->m_display || !listener->owner->m_compositor) {
        return 0;
    }
    if ((mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) != 0) {
        listener->owner->removeActiveListener(listener);
        return 0;
    }

    while (true) {
        const int clientFd = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (clientFd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        wl_client* const client = wl_client_create(listener->owner->m_display, clientFd);
        if (!client) {
            ::close(clientFd);
            continue;
        }
        listener->owner->m_compositor->display().setClientSandboxMetadata(client, listener->sandboxEngine,
                                                                          listener->appId, listener->instanceId);
    }
    return 0;
}

int WlSecurityContextGlobal::onCloseHangup(int, std::uint32_t mask, void* data)
{
    auto* listener = static_cast<ActiveListener*>(data);
    if (!listener || !listener->owner) {
        return 0;
    }
    if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) != 0) {
        listener->owner->removeActiveListener(listener);
    }
    return 0;
}

void WlSecurityContextGlobal::removeActiveListener(ActiveListener* listener)
{
    m_activeListeners.erase(std::remove_if(m_activeListeners.begin(), m_activeListeners.end(),
                                           [listener](const std::unique_ptr<ActiveListener>& ptr) {
                                               return ptr.get() == listener;
                                           }),
                            m_activeListeners.end());
}

} // namespace Phosphor
