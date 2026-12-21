// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <xwayland/XwaylandManager.h>

#include <algorithm>
#include <cmath>
#include <unistd.h>

namespace Phosphor {

XwaylandManager::~XwaylandManager()
{
    stop();
}

double XwaylandManager::computeMaxOutputScale() noexcept
{
    if (!m_compositor) {
        return 1.0;
    }
    double maxScale = 1.0;
    bool anyEnabled = false;
    m_compositor->outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        // A disabled output shows no window, so its scale does not count.
        if (!oh.enabled) {
            return;
        }
        anyEnabled = true;
        if (std::isfinite(oh.fractionalScale) && oh.fractionalScale > maxScale) {
            maxScale = oh.fractionalScale;
        }
    });
    if (anyEnabled) {
        m_lastMaxOutputScale = maxScale;
    }
    return m_lastMaxOutputScale;
}

void XwaylandManager::syncOutputScale()
{
    if (!m_compositor) {
        return;
    }
    const double nextScale = computeXwaylandScaleFactor(m_options.scaleMode, computeMaxOutputScale());
    m_effectiveScale = nextScale;
    m_compositor->setXwaylandScale(nextScale);
    if (m_wm.isConnected()) {
        m_wm.setXwaylandScale(nextScale, m_options.scaleMode);
        m_wm.updateOutputsAndRootProperties();
    }
}

void XwaylandManager::setScaleMode(XwaylandScaleMode mode)
{
    if (m_options.scaleMode == mode) {
        return;
    }
    m_options.scaleMode = mode;
    // Through the compositor, so that an output change scope holds it with the output changes
    // of the same configuration.
    if (m_compositor) {
        m_compositor->notifyXwaylandOutputsChanged();
    }
}

void XwaylandManager::refreshRootProperties()
{
    if (m_wm.isConnected()) {
        m_wm.updateOutputsAndRootProperties();
    }
}

void XwaylandManager::installCompositorHooks()
{
    if (!m_compositor) {
        return;
    }
    XwaylandHooks xwHooks{};
    xwHooks.userData = this;
    xwHooks.onSurfaceSerialCommitted = [](void* ud, SurfaceId sid, std::uint64_t serial) {
        static_cast<XwaylandManager*>(ud)->m_wm.onSurfaceSerialCommitted(sid, serial);
    };
    xwHooks.onSurfaceCommitted = [](void* ud, SurfaceId sid) {
        static_cast<XwaylandManager*>(ud)->m_wm.onSurfaceCommitted(sid);
    };
    xwHooks.onSurfaceDestroyed = [](void* ud, SurfaceId sid) {
        static_cast<XwaylandManager*>(ud)->m_wm.onSurfaceDestroyed(sid);
    };
    xwHooks.onViewActivated = [](void* ud, ViewId vid, bool active) {
        static_cast<XwaylandManager*>(ud)->m_wm.onViewActivated(vid, active);
    };
    xwHooks.onViewConfigure = [](void* ud, ViewId vid, const RectI& geom, bool interactive) {
        static_cast<XwaylandManager*>(ud)->m_wm.onViewConfigure(vid, geom, interactive);
    };
    xwHooks.onBeginTransactionConfigure = [](void* ud, ViewId vid, const RectI& geom, bool resizing,
                                             std::uint64_t* outSerial) -> bool {
        std::uint64_t serial = 0;
        const bool waiting =
            static_cast<XwaylandManager*>(ud)->m_wm.onBeginTransactionConfigure(vid, geom, resizing, serial);
        if (outSerial) {
            *outSerial = serial;
        }
        return waiting;
    };
    xwHooks.onViewStateChanged = [](void* ud, ViewId vid, bool maximized, bool fullscreen, bool minimized) {
        static_cast<XwaylandManager*>(ud)->m_wm.onViewStateChanged(vid, maximized, fullscreen, minimized);
    };
    xwHooks.onViewClose = [](void* ud, ViewId vid) {
        static_cast<XwaylandManager*>(ud)->m_wm.onViewClose(vid);
    };
    xwHooks.onOutputsChanged = [](void* ud) {
        static_cast<XwaylandManager*>(ud)->syncOutputScale();
    };
    xwHooks.onEndTransactionConfigure = [](void* ud, ViewId vid, std::uint64_t syncSerial) {
        static_cast<XwaylandManager*>(ud)->m_wm.onEndTransactionConfigure(vid, syncSerial);
    };
    m_compositor->setXwaylandHooks(xwHooks);

    DataBridgeHooks dataHooks{};
    dataHooks.userData = this;
    dataHooks.onWaylandClipboardChanged = [](void* ud, std::span<const std::string> mimes) {
        static_cast<XwaylandManager*>(ud)->m_selection.onWaylandClipboardChanged(mimes);
    };
    dataHooks.onWaylandPrimaryChanged = [](void* ud, std::span<const std::string> mimes) {
        static_cast<XwaylandManager*>(ud)->m_selection.onWaylandPrimaryChanged(mimes);
    };
    dataHooks.onReceiveExternalSelection = [](void* ud, bool isPrimary, std::string_view mime, int fd) {
        static_cast<XwaylandManager*>(ud)->m_selection.onReceiveExternalSelection(isPrimary, mime, fd);
    };
    dataHooks.onWaylandDragEnter = [](void* ud, SurfaceId surf, std::uint32_t serial, double lx, double ly,
                                      std::span<const std::string> mimes, std::uint32_t actions) {
        static_cast<XwaylandManager*>(ud)->m_selection.onWaylandDragEnter(surf, serial, lx, ly, mimes, actions);
    };
    dataHooks.onWaylandDragMotion = [](void* ud, std::uint32_t timeMs, double lx, double ly, std::uint32_t actions) {
        static_cast<XwaylandManager*>(ud)->m_selection.onWaylandDragMotion(timeMs, lx, ly, actions);
    };
    dataHooks.onWaylandDragLeave = [](void* ud) {
        static_cast<XwaylandManager*>(ud)->m_selection.onWaylandDragLeave();
    };
    dataHooks.onWaylandDragDrop = [](void* ud) {
        static_cast<XwaylandManager*>(ud)->m_selection.onWaylandDragDrop();
    };
    dataHooks.onExternalDragReceive = [](void* ud, std::string_view mime, int fd) {
        static_cast<XwaylandManager*>(ud)->m_selection.onExternalDragReceive(mime, fd);
    };
    dataHooks.onExternalDragStatus = [](void* ud, bool accepted, std::uint32_t action) {
        static_cast<XwaylandManager*>(ud)->m_selection.onExternalDragStatus(accepted, action);
    };
    dataHooks.onExternalDragFinished = [](void* ud, bool performed) {
        static_cast<XwaylandManager*>(ud)->m_selection.onExternalDragFinished(performed);
    };
    m_compositor->dataDevice().setBridgeHooks(dataHooks);
}

void XwaylandManager::removeCompositorHooks()
{
    if (!m_compositor) {
        return;
    }
    m_compositor->dataDevice().setBridgeHooks(DataBridgeHooks{});
    m_compositor->setXwaylandHooks(XwaylandHooks{});
    m_compositor->setXwaylandClient(nullptr);
    m_compositor->setXwaylandScale(1.0);
}

bool XwaylandManager::start(Compositor& compositor, const XwaylandOptions& options,
                            const XwaylandManagerCallbacks& callbacks)
{
    stop();
    m_compositor = &compositor;
    m_options = options;
    m_callbacks = callbacks;
    m_effectiveScale = computeXwaylandScaleFactor(m_options.scaleMode, computeMaxOutputScale());
    m_compositor->setXwaylandScale(m_effectiveScale);
    installCompositorHooks();

    XwaylandServerCallbacks srvCbs{};
    srvCbs.userData = this;
    srvCbs.onClientCreated = &XwaylandManager::handleServerClientCreated;
    srvCbs.onReady = &XwaylandManager::handleServerReady;
    srvCbs.onExited = &XwaylandManager::handleServerExited;

    if (!m_server.start(compositor.display().wlDisplay(), m_options, srvCbs)) {
        removeCompositorHooks();
        m_compositor = nullptr;
        return false;
    }
    return true;
}

void XwaylandManager::stop()
{
    m_selection.shutdown();
    m_wm.shutdown();
    m_server.stop();
    removeCompositorHooks();
    if (m_callbacks.onStopped) {
        m_callbacks.onStopped(m_callbacks.userData);
    }
    m_callbacks = XwaylandManagerCallbacks{};
    m_compositor = nullptr;
    m_effectiveScale = 1.0;
    m_lastMaxOutputScale = 1.0;
}

void XwaylandManager::handleServerClientCreated(void* userData, wl_client* client)
{
    auto* self = static_cast<XwaylandManager*>(userData);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->setXwaylandClient(client);
    self->m_compositor->setXwaylandScale(self->m_effectiveScale);
}

void XwaylandManager::handleServerReady(void* userData, int wmFd, std::int32_t /*displayNumber*/)
{
    auto* self = static_cast<XwaylandManager*>(userData);
    if (!self || !self->m_compositor) {
        if (wmFd >= 0) {
            ::close(wmFd);
        }
        return;
    }
    self->m_effectiveScale = computeXwaylandScaleFactor(self->m_options.scaleMode, self->computeMaxOutputScale());
    self->m_compositor->setXwaylandScale(self->m_effectiveScale);

    if (!self->m_wm.init(*self->m_compositor, wmFd, self->m_effectiveScale, &self->m_selection,
                         self->m_options.scaleMode)) {
        return;
    }
    (void)self->m_selection.init(*self->m_compositor, self->m_wm, self->m_options.incrChunkThresholdBytes);

    if (self->m_callbacks.onReady) {
        const std::string disp = self->m_server.displayName();
        self->m_callbacks.onReady(self->m_callbacks.userData, disp);
    }
}

void XwaylandManager::handleServerExited(void* userData, bool willRestart, std::uint32_t /*restartAttempt*/)
{
    auto* self = static_cast<XwaylandManager*>(userData);
    if (!self) {
        return;
    }
    self->m_selection.shutdown();
    self->m_wm.shutdown();
    if (self->m_compositor) {
        self->m_compositor->setXwaylandClient(nullptr);
    }
    if (!willRestart && self->m_callbacks.onStopped) {
        self->m_callbacks.onStopped(self->m_callbacks.userData);
    }
}

} // namespace Phosphor
