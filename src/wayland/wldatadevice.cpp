// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlDataDevice.h>

#include <core/Compositor.h>

#include <wayland-server-protocol.h>

#include "primary-selection-unstable-v1-server-protocol.h"
#include "wlr-data-control-unstable-v1-server-protocol.h"
#include "xdg-toplevel-drag-v1-server-protocol.h"
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
#include "ext-data-control-v1-server-protocol.h"
#endif

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Phosphor {
namespace {

constexpr std::uint32_t kAllDndActions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
    | WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;

[[nodiscard]] std::uint32_t maxDataDeviceManagerVersion() noexcept
{
#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
    constexpr std::uint32_t kTarget = WlDataDeviceGlobal::DataDeviceManagerVersion;
#else
    constexpr std::uint32_t kTarget = 3;
#endif
    return std::min<std::uint32_t>(kTarget, static_cast<std::uint32_t>(wl_data_device_manager_interface.version));
}

bool isValidSingleDndAction(std::uint32_t action) noexcept
{
    return action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE || action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
        || action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE || action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
}

} // namespace

WlDataDeviceGlobal::~WlDataDeviceGlobal()
{
    destroy();
}

bool WlDataDeviceGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_dataManagerGlobal =
        wl_global_create(display, &wl_data_device_manager_interface, static_cast<int>(maxDataDeviceManagerVersion()),
                         this, &WlDataDeviceGlobal::bindDataManager);
    m_primaryManagerGlobal =
        wl_global_create(display, &zwp_primary_selection_device_manager_v1_interface,
                         static_cast<int>(PrimarySelectionVersion), this, &WlDataDeviceGlobal::bindPrimaryManager);
    m_wlrDataControlGlobal =
        wl_global_create(display, &zwlr_data_control_manager_v1_interface, static_cast<int>(WlrDataControlVersion),
                         this, &WlDataDeviceGlobal::bindWlrDataControl);
    m_toplevelDragGlobal =
        wl_global_create(display, &xdg_toplevel_drag_manager_v1_interface, static_cast<int>(ToplevelDragVersion), this,
                         &WlDataDeviceGlobal::bindToplevelDrag);
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
    m_extDataControlGlobal =
        wl_global_create(display, &ext_data_control_manager_v1_interface, static_cast<int>(ExtDataControlVersion), this,
                         &WlDataDeviceGlobal::bindExtDataControl);
#endif
    if (!m_dataManagerGlobal || !m_primaryManagerGlobal || !m_wlrDataControlGlobal || !m_toplevelDragGlobal
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        || !m_extDataControlGlobal
#endif
    ) {
        destroy();
        return false;
    }
    return true;
}

void WlDataDeviceGlobal::destroy()
{
    if (m_toplevelDragGlobal) {
        wl_global_destroy(m_toplevelDragGlobal);
        m_toplevelDragGlobal = nullptr;
    }
    if (m_extDataControlGlobal) {
        wl_global_destroy(m_extDataControlGlobal);
        m_extDataControlGlobal = nullptr;
    }
    if (m_wlrDataControlGlobal) {
        wl_global_destroy(m_wlrDataControlGlobal);
        m_wlrDataControlGlobal = nullptr;
    }
    if (m_primaryManagerGlobal) {
        wl_global_destroy(m_primaryManagerGlobal);
        m_primaryManagerGlobal = nullptr;
    }
    if (m_dataManagerGlobal) {
        wl_global_destroy(m_dataManagerGlobal);
        m_dataManagerGlobal = nullptr;
    }
    m_compositor = nullptr;
}

void WlDataDeviceGlobal::clearBindings()
{
    m_drag = ActiveDragState{};
    m_clipboardSource = nullptr;
    m_primarySource = nullptr;
    m_primarySelectionEnabled = true;
    m_droppedWaylandDragSource = nullptr;
    m_externalClipboard.reset();
    m_externalPrimary.reset();
    m_externalDrag.reset();
    m_hostClipboard.reset();
    m_focusedClient = nullptr;
    m_toplevelDrags.clear();
    m_offers.clear();
    m_devices.clear();
    m_sources.clear();
}

bool WlDataDeviceGlobal::isPrivilegedGlobal(const wl_global* global) const noexcept
{
    if (!global) {
        return false;
    }
    return global == m_wlrDataControlGlobal || global == m_extDataControlGlobal;
}

WlDataDeviceGlobal::DataSourceBinding* WlDataDeviceGlobal::findSource(wl_resource* res) noexcept
{
    if (!res) {
        return nullptr;
    }
    const auto it = m_sources.find(res);
    return it != m_sources.end() ? it->second.get() : nullptr;
}

void WlDataDeviceGlobal::sendSourceCancelled(DataSourceBinding& src)
{
    if (src.cancelled) {
        return;
    }
    src.cancelled = true;
    if (!src.resource) {
        return;
    }
    switch (src.kind) {
    case SourceKind::WlDataSource:
        wl_data_source_send_cancelled(src.resource);
        break;
    case SourceKind::PrimarySelection:
        zwp_primary_selection_source_v1_send_cancelled(src.resource);
        break;
    case SourceKind::WlrDataControl:
        zwlr_data_control_source_v1_send_cancelled(src.resource);
        break;
    case SourceKind::ExtDataControl:
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        ext_data_control_source_v1_send_cancelled(src.resource);
#endif
        break;
    case SourceKind::External:
    case SourceKind::HostBackend:
    case SourceKind::None:
        break;
    }
}

void WlDataDeviceGlobal::sendSourceSend(DataSourceBinding& src, const char* mimeType, std::int32_t fd)
{
    if (fd < 0) {
        return;
    }
    if (src.kind == SourceKind::HostBackend) {
        if (!mimeType) {
            ::close(fd);
            return;
        }
        if (m_hostClipboardHooks.onReceiveHostClipboard) {
            m_hostClipboardHooks.onReceiveHostClipboard(m_hostClipboardHooks.userData, mimeType, fd);
            return;
        }
        ::close(fd);
        return;
    }
    if (src.kind == SourceKind::External) {
        if (!mimeType) {
            ::close(fd);
            return;
        }
        if (src.isExternalDrag) {
            if (m_bridgeHooks.onExternalDragReceive) {
                m_bridgeHooks.onExternalDragReceive(m_bridgeHooks.userData, mimeType, fd);
                return;
            }
        } else if (m_bridgeHooks.onReceiveExternalSelection) {
            m_bridgeHooks.onReceiveExternalSelection(m_bridgeHooks.userData, src.isExternalPrimary, mimeType, fd);
            return;
        }
        ::close(fd);
        return;
    }
    if (!src.resource) {
        ::close(fd);
        return;
    }
    switch (src.kind) {
    case SourceKind::WlDataSource:
        wl_data_source_send_send(src.resource, mimeType, fd);
        break;
    case SourceKind::PrimarySelection:
        zwp_primary_selection_source_v1_send_send(src.resource, mimeType, fd);
        break;
    case SourceKind::WlrDataControl:
        zwlr_data_control_source_v1_send_send(src.resource, mimeType, fd);
        break;
    case SourceKind::ExtDataControl:
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
        ext_data_control_source_v1_send_send(src.resource, mimeType, fd);
#endif
        break;
    case SourceKind::External:
    case SourceKind::HostBackend:
    case SourceKind::None:
        break;
    }
    ::close(fd);
}

void WlDataDeviceGlobal::invalidateOffersForSource(DataSourceBinding* src, bool includeDnd)
{
    if (!src) {
        return;
    }
    for (auto& [ores, offer] : m_offers) {
        if (offer && offer->source == src && (includeDnd || !offer->isDnd)) {
            offer->source = nullptr;
        }
    }
}

void WlDataDeviceGlobal::invalidateClientSelectionOffers(wl_client* client)
{
    for (auto& [ores, offer] : m_offers) {
        if (!offer || offer->isDnd) {
            continue;
        }
        if (offer->offerKind != SourceKind::WlDataSource && offer->offerKind != SourceKind::PrimarySelection) {
            continue;
        }
        if (!client || wl_resource_get_client(ores) == client) {
            offer->source = nullptr;
        }
    }
}

void WlDataDeviceGlobal::setClipboardSource(DataSourceBinding* src, bool notifyBridge, bool notifyHost)
{
    if (m_clipboardSource == src) {
        return;
    }
    if (m_clipboardSource) {
        invalidateOffersForSource(m_clipboardSource, /*includeDnd=*/false);
        sendSourceCancelled(*m_clipboardSource);
    }
    m_clipboardSource = src;
    if (m_clipboardSource) {
        m_clipboardSource->used = true;
    }
    broadcastClipboardToFocused();
    broadcastClipboardToControls();
    if (notifyBridge && m_bridgeHooks.onWaylandClipboardChanged) {
        const bool isExternal = (src && src->kind == SourceKind::External);
        if (!isExternal && (!src || !m_xwaylandClient || src->client != m_xwaylandClient)) {
            const std::span<const std::string> mimes =
                src ? std::span<const std::string>(src->mimeTypes) : std::span<const std::string>{};
            m_bridgeHooks.onWaylandClipboardChanged(m_bridgeHooks.userData, mimes);
        }
    }
    if (notifyHost && m_hostClipboardHooks.onNestedClipboardChanged) {
        const bool isHost = (src && src->kind == SourceKind::HostBackend);
        if (!isHost) {
            const std::span<const std::string> mimes =
                src ? std::span<const std::string>(src->mimeTypes) : std::span<const std::string>{};
            m_hostClipboardHooks.onNestedClipboardChanged(m_hostClipboardHooks.userData, mimes);
        }
    }
}

void WlDataDeviceGlobal::setPrimarySelectionEnabled(bool enabled)
{
    if (m_primarySelectionEnabled == enabled) {
        return;
    }
    m_primarySelectionEnabled = enabled;
    if (!enabled) {
        setPrimarySource(nullptr, /*notifyBridge=*/true);
        m_externalPrimary.reset();
    }
}

void WlDataDeviceGlobal::setPrimarySource(DataSourceBinding* src, bool notifyBridge)
{
    if (!m_primarySelectionEnabled && src != nullptr) {
        sendSourceCancelled(*src);
        return;
    }
    if (m_primarySource == src) {
        return;
    }
    if (m_primarySource) {
        invalidateOffersForSource(m_primarySource, /*includeDnd=*/false);
        sendSourceCancelled(*m_primarySource);
    }
    m_primarySource = src;
    if (m_primarySource) {
        m_primarySource->used = true;
    }
    broadcastPrimaryToFocused();
    broadcastPrimaryToControls();
    if (notifyBridge && m_bridgeHooks.onWaylandPrimaryChanged) {
        const bool isExternal = (src && src->kind == SourceKind::External);
        if (!isExternal && (!src || !m_xwaylandClient || src->client != m_xwaylandClient)) {
            const std::span<const std::string> mimes =
                src ? std::span<const std::string>(src->mimeTypes) : std::span<const std::string>{};
            m_bridgeHooks.onWaylandPrimaryChanged(m_bridgeHooks.userData, mimes);
        }
    }
}

void WlDataDeviceGlobal::setExternalSelection(bool isPrimary, std::vector<std::string> mimeTypes)
{
    if (isPrimary && !m_primarySelectionEnabled) {
        return;
    }
    auto ext = std::make_unique<DataSourceBinding>();
    ext->owner = this;
    ext->kind = SourceKind::External;
    ext->isExternalPrimary = isPrimary;
    ext->mimeTypes = std::move(mimeTypes);
    DataSourceBinding* const raw = ext.get();
    if (isPrimary) {
        if (m_primarySource == m_externalPrimary.get()) {
            invalidateOffersForSource(m_primarySource, /*includeDnd=*/false);
            m_primarySource = nullptr;
        }
        m_externalPrimary = std::move(ext);
        setPrimarySource(raw, /*notifyBridge=*/false);
    } else {
        if (m_clipboardSource == m_externalClipboard.get()) {
            invalidateOffersForSource(m_clipboardSource, /*includeDnd=*/false);
            m_clipboardSource = nullptr;
        }
        m_externalClipboard = std::move(ext);
        setClipboardSource(raw, /*notifyBridge=*/false);
    }
}

void WlDataDeviceGlobal::clearExternalSelection(bool isPrimary)
{
    if (isPrimary) {
        if (m_primarySource && m_primarySource == m_externalPrimary.get()) {
            setPrimarySource(nullptr, /*notifyBridge=*/false);
        }
        m_externalPrimary.reset();
    } else {
        if (m_clipboardSource && m_clipboardSource == m_externalClipboard.get()) {
            setClipboardSource(nullptr, /*notifyBridge=*/false);
        }
        m_externalClipboard.reset();
    }
}

bool WlDataDeviceGlobal::requestWaylandSelectionData(bool isPrimary, std::string_view mimeType, int writeFd)
{
    if (writeFd < 0) {
        return false;
    }
    if (!m_compositor || m_compositor->isSessionLocked()) {
        ::close(writeFd);
        return false;
    }
    DataSourceBinding* const src = isPrimary ? m_primarySource : m_clipboardSource;
    if (!src || src->kind == SourceKind::External || (!src->resource && src->kind != SourceKind::HostBackend)
        || src->cancelled) {
        ::close(writeFd);
        return false;
    }
    const std::string mimeStr(mimeType);
    sendSourceSend(*src, mimeStr.c_str(), writeFd);
    return true;
}

void WlDataDeviceGlobal::setHostClipboardSelection(std::vector<std::string> mimeTypes)
{
    auto hostSrc = std::make_unique<DataSourceBinding>();
    hostSrc->owner = this;
    hostSrc->kind = SourceKind::HostBackend;
    hostSrc->mimeTypes = std::move(mimeTypes);
    DataSourceBinding* const raw = hostSrc.get();
    if (m_clipboardSource == m_hostClipboard.get()) {
        invalidateOffersForSource(m_clipboardSource, /*includeDnd=*/false);
        m_clipboardSource = nullptr;
    }
    m_hostClipboard = std::move(hostSrc);
    setClipboardSource(raw, /*notifyBridge=*/true, /*notifyHost=*/false);
}

void WlDataDeviceGlobal::clearHostClipboardSelection()
{
    if (m_clipboardSource && m_clipboardSource == m_hostClipboard.get()) {
        setClipboardSource(nullptr, /*notifyBridge=*/true, /*notifyHost=*/false);
    }
    m_hostClipboard.reset();
}

bool WlDataDeviceGlobal::requestNestedClipboardData(std::string_view mimeType, int writeFd)
{
    if (writeFd < 0) {
        return false;
    }
    if (!m_compositor || m_compositor->isSessionLocked()) {
        ::close(writeFd);
        return false;
    }
    DataSourceBinding* const src = m_clipboardSource;
    if (!src || src->kind == SourceKind::HostBackend || src->cancelled) {
        ::close(writeFd);
        return false;
    }
    if (src->kind != SourceKind::External && !src->resource) {
        ::close(writeFd);
        return false;
    }
    const std::string mimeStr(mimeType);
    sendSourceSend(*src, mimeStr.c_str(), writeFd);
    return true;
}

bool WlDataDeviceGlobal::requestWaylandDragData(std::string_view mimeType, int writeFd)
{
    if (writeFd < 0) {
        return false;
    }
    if (!m_compositor || m_compositor->isSessionLocked()) {
        ::close(writeFd);
        return false;
    }
    DataSourceBinding* src = m_drag.active ? m_drag.source : nullptr;
    if (!src) {
        src = m_droppedWaylandDragSource;
    }
    if (!src || src->kind == SourceKind::External || !src->resource || src->cancelled) {
        ::close(writeFd);
        return false;
    }
    const std::string mimeStr(mimeType);
    sendSourceSend(*src, mimeStr.c_str(), writeFd);
    return true;
}

void WlDataDeviceGlobal::notifyWaylandDragStatus(bool accepted, std::uint32_t chosenAction, const char* acceptedMime)
{
    if (!m_drag.active || !m_drag.hoveredIsXwayland) {
        return;
    }
    DataSourceBinding* const src = m_drag.source;
    std::uint32_t validatedAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    if (accepted && src) {
        const std::uint32_t allowed =
            src->actionsSet ? src->dndActions : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        const std::uint32_t masked = chosenAction & allowed;
        if (masked & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) {
            validatedAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        } else if (masked & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) {
            validatedAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
        } else if (masked & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
            validatedAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
        }
    }
    m_drag.xwaylandAccepted = accepted;
    m_drag.xwaylandChosenAction = validatedAction;
    if (src && src->kind == SourceKind::WlDataSource && src->resource) {
        const char* targetMime = nullptr;
        if (accepted) {
            if (acceptedMime && acceptedMime[0] != '\0') {
                targetMime = acceptedMime;
            } else if (!src->mimeTypes.empty()) {
                targetMime = src->mimeTypes.front().c_str();
            }
        }
        wl_data_source_send_target(src->resource, targetMime);
        if (wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION) {
            wl_data_source_send_action(src->resource, validatedAction);
        }
    }
}

void WlDataDeviceGlobal::notifyWaylandDragFinished(bool success)
{
    DataSourceBinding* const src = m_droppedWaylandDragSource;
    m_droppedWaylandDragSource = nullptr;
    if (!src || src->kind != SourceKind::WlDataSource || !src->resource) {
        return;
    }
    if (success) {
        if (wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION) {
            wl_data_source_send_dnd_finished(src->resource);
        }
    } else {
        sendSourceCancelled(*src);
    }
}

void WlDataDeviceGlobal::startExternalDrag(std::vector<std::string> mimeTypes, std::uint32_t sourceActions)
{
    if (!m_compositor || m_compositor->isSessionLocked()) {
        return;
    }
    if (m_drag.active) {
        cancelActiveDrag();
    }
    if (m_externalDrag) {
        invalidateOffersForSource(m_externalDrag.get(), /*includeDnd=*/true);
    }
    auto ext = std::make_unique<DataSourceBinding>();
    ext->owner = this;
    ext->kind = SourceKind::External;
    ext->isExternalDrag = true;
    ext->mimeTypes = std::move(mimeTypes);
    ext->dndActions =
        sourceActions != 0 ? sourceActions : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    ext->actionsSet = true;
    ext->used = true;
    m_externalDrag = std::move(ext);

    m_compositor->clearOverlayPointerFocus();
    m_compositor->seat().setPointerFocus(SurfaceId{}, 0.0, 0.0);

    m_drag = ActiveDragState{};
    m_drag.active = true;
    m_drag.source = m_externalDrag.get();
    onPointerMotion(0, m_compositor->input().pointerX(), m_compositor->input().pointerY());
}

void WlDataDeviceGlobal::updateExternalDragActions(std::uint32_t sourceActions)
{
    if (!m_drag.active || !m_externalDrag || m_drag.source != m_externalDrag.get()) {
        return;
    }
    const std::uint32_t effective =
        sourceActions != 0 ? sourceActions : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    if (m_externalDrag->dndActions == effective) {
        return;
    }
    m_externalDrag->dndActions = effective;
    if (m_drag.hoveredOffer) {
        if (const auto it = m_offers.find(m_drag.hoveredOffer); it != m_offers.end() && it->second) {
            if (wl_resource_get_version(m_drag.hoveredOffer) >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
                wl_data_offer_send_source_actions(m_drag.hoveredOffer, effective);
            }
            updateDragOfferActions(*it->second);
        }
    }
}

void WlDataDeviceGlobal::updateExternalDragMotion(std::uint32_t timeMs, double globalX, double globalY)
{
    if (!m_drag.active || m_drag.source != m_externalDrag.get()) {
        return;
    }
    onPointerMotion(timeMs, globalX, globalY);
}

void WlDataDeviceGlobal::dropExternalDrag()
{
    if (!m_drag.active || m_drag.source != m_externalDrag.get()) {
        return;
    }
    onPointerButtonReleased();
}

void WlDataDeviceGlobal::cancelExternalDrag()
{
    if (m_drag.active && m_drag.source == m_externalDrag.get()) {
        cancelActiveDrag();
    }
    if (m_externalDrag) {
        invalidateOffersForSource(m_externalDrag.get(), /*includeDnd=*/true);
        m_externalDrag.reset();
    }
}

void WlDataDeviceGlobal::broadcastClipboardToFocused()
{
    if (!m_compositor || !m_focusedClient) {
        return;
    }
    DataSourceBinding* const src = m_compositor->isSessionLocked() ? nullptr : m_clipboardSource;
    for (auto& [res, dev] : m_devices) {
        if (dev && dev->kind == SourceKind::WlDataSource && dev->client == m_focusedClient) {
            sendClipboardToDevice(*dev, src);
        }
    }
}

void WlDataDeviceGlobal::broadcastClipboardToControls()
{
    DataSourceBinding* const src = m_clipboardSource;
    for (auto& [res, dev] : m_devices) {
        if (dev && (dev->kind == SourceKind::WlrDataControl || dev->kind == SourceKind::ExtDataControl)) {
            sendControlSelectionToDevice(*dev, src, /*isPrimary=*/false);
        }
    }
}

void WlDataDeviceGlobal::broadcastPrimaryToFocused()
{
    if (!m_compositor || !m_focusedClient) {
        return;
    }
    DataSourceBinding* const src = m_compositor->isSessionLocked() ? nullptr : m_primarySource;
    for (auto& [res, dev] : m_devices) {
        if (dev && dev->kind == SourceKind::PrimarySelection && dev->client == m_focusedClient) {
            sendPrimaryToDevice(*dev, src);
        }
    }
}

void WlDataDeviceGlobal::broadcastPrimaryToControls()
{
    DataSourceBinding* const src = m_primarySource;
    for (auto& [res, dev] : m_devices) {
        if (dev && (dev->kind == SourceKind::WlrDataControl || dev->kind == SourceKind::ExtDataControl)) {
            sendControlSelectionToDevice(*dev, src, /*isPrimary=*/true);
        }
    }
}

void WlDataDeviceGlobal::sendClipboardToDevice(DeviceBinding& dev, DataSourceBinding* src)
{
    if (!src) {
        wl_data_device_send_selection(dev.resource, nullptr);
        return;
    }
    wl_resource* const offerRes =
        wl_resource_create(dev.client, &wl_data_offer_interface, wl_resource_get_version(dev.resource), 0);
    if (!offerRes) {
        return;
    }
    auto ob = std::make_unique<DataOfferBinding>();
    ob->owner = this;
    ob->resource = offerRes;
    ob->offerKind = SourceKind::WlDataSource;
    ob->source = src;
    DataOfferBinding* const raw = ob.get();
    m_offers.emplace(offerRes, std::move(ob));

    static const struct wl_data_offer_interface kOfferIface = {
        .accept = &WlDataDeviceGlobal::wlOfferAccept,
        .receive = &WlDataDeviceGlobal::wlOfferReceive,
        .destroy = &WlDataDeviceGlobal::wlOfferDestroy,
        .finish = &WlDataDeviceGlobal::wlOfferFinish,
        .set_actions = &WlDataDeviceGlobal::wlOfferSetActions,
    };
    wl_resource_set_implementation(offerRes, &kOfferIface, raw, [](wl_resource* r) {
        auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(r));
        if (o && o->owner) {
            o->owner->m_offers.erase(r);
        }
    });

    wl_data_device_send_data_offer(dev.resource, offerRes);
    for (const std::string& mime : src->mimeTypes) {
        wl_data_offer_send_offer(offerRes, mime.c_str());
    }
    wl_data_device_send_selection(dev.resource, offerRes);
}

void WlDataDeviceGlobal::sendPrimaryToDevice(DeviceBinding& dev, DataSourceBinding* src)
{
    if (!src) {
        zwp_primary_selection_device_v1_send_selection(dev.resource, nullptr);
        return;
    }
    wl_resource* const offerRes = wl_resource_create(dev.client, &zwp_primary_selection_offer_v1_interface,
                                                     wl_resource_get_version(dev.resource), 0);
    if (!offerRes) {
        return;
    }
    auto ob = std::make_unique<DataOfferBinding>();
    ob->owner = this;
    ob->resource = offerRes;
    ob->offerKind = SourceKind::PrimarySelection;
    ob->source = src;
    DataOfferBinding* const raw = ob.get();
    m_offers.emplace(offerRes, std::move(ob));

    static const struct zwp_primary_selection_offer_v1_interface kOfferIface = {
        .receive = &WlDataDeviceGlobal::psOfferReceive,
        .destroy = &WlDataDeviceGlobal::psOfferDestroy,
    };
    wl_resource_set_implementation(offerRes, &kOfferIface, raw, [](wl_resource* r) {
        auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(r));
        if (o && o->owner) {
            o->owner->m_offers.erase(r);
        }
    });

    zwp_primary_selection_device_v1_send_data_offer(dev.resource, offerRes);
    for (const std::string& mime : src->mimeTypes) {
        zwp_primary_selection_offer_v1_send_offer(offerRes, mime.c_str());
    }
    zwp_primary_selection_device_v1_send_selection(dev.resource, offerRes);
}

void WlDataDeviceGlobal::sendControlSelectionToDevice(DeviceBinding& dev, DataSourceBinding* src, bool isPrimary)
{
    if (dev.kind == SourceKind::WlrDataControl) {
        const int ver = wl_resource_get_version(dev.resource);
        if (isPrimary && ver < ZWLR_DATA_CONTROL_DEVICE_V1_PRIMARY_SELECTION_SINCE_VERSION) {
            return;
        }
        if (!src) {
            if (isPrimary) {
                zwlr_data_control_device_v1_send_primary_selection(dev.resource, nullptr);
            } else {
                zwlr_data_control_device_v1_send_selection(dev.resource, nullptr);
            }
            return;
        }
        wl_resource* const offerRes = wl_resource_create(dev.client, &zwlr_data_control_offer_v1_interface, 1, 0);
        if (!offerRes) {
            return;
        }
        auto ob = std::make_unique<DataOfferBinding>();
        ob->owner = this;
        ob->resource = offerRes;
        ob->offerKind = SourceKind::WlrDataControl;
        ob->source = src;
        DataOfferBinding* const raw = ob.get();
        m_offers.emplace(offerRes, std::move(ob));

        static const struct zwlr_data_control_offer_v1_interface kOfferIface = {
            .receive = &WlDataDeviceGlobal::wlrDcOfferReceive,
            .destroy = &WlDataDeviceGlobal::wlrDcOfferDestroy,
        };
        wl_resource_set_implementation(offerRes, &kOfferIface, raw, [](wl_resource* r) {
            auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(r));
            if (o && o->owner) {
                o->owner->m_offers.erase(r);
            }
        });

        zwlr_data_control_device_v1_send_data_offer(dev.resource, offerRes);
        for (const std::string& mime : src->mimeTypes) {
            zwlr_data_control_offer_v1_send_offer(offerRes, mime.c_str());
        }
        if (isPrimary) {
            zwlr_data_control_device_v1_send_primary_selection(dev.resource, offerRes);
        } else {
            zwlr_data_control_device_v1_send_selection(dev.resource, offerRes);
        }
        return;
    }
#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL
    if (dev.kind == SourceKind::ExtDataControl) {
        if (!src) {
            if (isPrimary) {
                ext_data_control_device_v1_send_primary_selection(dev.resource, nullptr);
            } else {
                ext_data_control_device_v1_send_selection(dev.resource, nullptr);
            }
            return;
        }
        wl_resource* const offerRes = wl_resource_create(dev.client, &ext_data_control_offer_v1_interface, 1, 0);
        if (!offerRes) {
            return;
        }
        auto ob = std::make_unique<DataOfferBinding>();
        ob->owner = this;
        ob->resource = offerRes;
        ob->offerKind = SourceKind::ExtDataControl;
        ob->source = src;
        DataOfferBinding* const raw = ob.get();
        m_offers.emplace(offerRes, std::move(ob));

        static const struct ext_data_control_offer_v1_interface kOfferIface = {
            .receive = &WlDataDeviceGlobal::extDcOfferReceive,
            .destroy = &WlDataDeviceGlobal::extDcOfferDestroy,
        };
        wl_resource_set_implementation(offerRes, &kOfferIface, raw, [](wl_resource* r) {
            auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(r));
            if (o && o->owner) {
                o->owner->m_offers.erase(r);
            }
        });

        ext_data_control_device_v1_send_data_offer(dev.resource, offerRes);
        for (const std::string& mime : src->mimeTypes) {
            ext_data_control_offer_v1_send_offer(offerRes, mime.c_str());
        }
        if (isPrimary) {
            ext_data_control_device_v1_send_primary_selection(dev.resource, offerRes);
        } else {
            ext_data_control_device_v1_send_selection(dev.resource, offerRes);
        }
    }
#endif
}

void WlDataDeviceGlobal::onKeyboardFocusChanged(SurfaceId surfaceId)
{
    if (!m_compositor) {
        return;
    }
    wl_client* newClient = nullptr;
    if (surfaceId.isValid()) {
        if (const SurfaceCold* const sc = m_compositor->surfaces().cold(surfaceId); sc && sc->resource) {
            newClient = wl_resource_get_client(sc->resource);
        }
    }
    if (newClient == m_focusedClient) {
        return;
    }
    wl_client* const oldClient = m_focusedClient;
    m_focusedClient = newClient;
    if (m_drag.hoveredDevice && m_drag.hoveredClient == newClient) {
        // It gets the modifiers with the focus, and from now on with each change.
        m_drag.modifiersClient = nullptr;
    } else if (m_drag.hoveredDevice && m_drag.hoveredClient == oldClient) {
        sendModifiersToDragTarget();
    }

    if (oldClient) {
        invalidateClientSelectionOffers(oldClient);
        for (auto& [res, dev] : m_devices) {
            if (!dev || dev->client != oldClient) {
                continue;
            }
            if (dev->kind == SourceKind::WlDataSource) {
                wl_data_device_send_selection(dev->resource, nullptr);
            } else if (dev->kind == SourceKind::PrimarySelection) {
                zwp_primary_selection_device_v1_send_selection(dev->resource, nullptr);
            }
        }
    }

    if (m_focusedClient && !m_compositor->isSessionLocked()) {
        broadcastClipboardToFocused();
        broadcastPrimaryToFocused();
    }
}

void WlDataDeviceGlobal::onSessionLockChanged(bool locked)
{
    if (!m_compositor) {
        return;
    }
    if (locked) {
        cancelActiveDrag();
        invalidateClientSelectionOffers(nullptr);
    }
    if (!m_focusedClient) {
        return;
    }
    broadcastClipboardToFocused();
    broadcastPrimaryToFocused();
}

void WlDataDeviceGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!m_drag.active || !surfaceId.isValid()) {
        return;
    }
    if (m_drag.hoveredSurface == surfaceId) {
        leaveDragTarget();
    }
    if (m_drag.iconSurface == surfaceId) {
        m_drag.iconSurface = SurfaceId{};
    }
    if (m_drag.originSurface == surfaceId) {
        cancelActiveDrag();
    }
}

void WlDataDeviceGlobal::moveDragIcon(std::int32_t dx, std::int32_t dy)
{
    if (dx == 0 && dy == 0) {
        return;
    }
    // A client can send any number, any number of times. The limit is far outside each output.
    static constexpr std::int64_t kLimit = 1 << 24;
    const auto moved = [](std::int32_t offset, std::int32_t by) {
        return static_cast<std::int32_t>(std::clamp(std::int64_t{offset} + by, -kLimit, kLimit));
    };
    m_drag.iconOffsetX = moved(m_drag.iconOffsetX, dx);
    m_drag.iconOffsetY = moved(m_drag.iconOffsetY, dy);
    placeDragIcon(m_compositor->input().pointerX(), m_compositor->input().pointerY());
}

void WlDataDeviceGlobal::placeDragIcon(double globalX, double globalY)
{
    if (!m_drag.iconSurface.isValid()) {
        return;
    }
    const SurfaceHot* const iconSh = m_compositor->surfaces().hot(m_drag.iconSurface);
    if (!iconSh || !iconSh->containerNode.isValid()) {
        return;
    }
    m_compositor->scene().setPosition(iconSh->containerNode,
                                      static_cast<std::int32_t>(std::floor(globalX)) + m_drag.iconOffsetX,
                                      static_cast<std::int32_t>(std::floor(globalY)) + m_drag.iconOffsetY);
    m_compositor->damageAllOutputs();
}

void WlDataDeviceGlobal::onToplevelUnmappedOrDestroyed(XdgToplevelId toplevelId)
{
    if (!toplevelId.isValid()) {
        return;
    }
    for (auto& [tdRes, td] : m_toplevelDrags) {
        if (td && td->attachedToplevel == toplevelId) {
            td->attachedToplevel = XdgToplevelId{};
        }
    }
}

ViewId WlDataDeviceGlobal::draggedToplevelView() const noexcept
{
    if (!m_drag.active || !m_drag.toplevelDragResource || !m_compositor) {
        return {};
    }
    const auto it = m_toplevelDrags.find(m_drag.toplevelDragResource);
    if (it == m_toplevelDrags.end() || !it->second || !it->second->attachedToplevel.isValid()) {
        return {};
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(it->second->attachedToplevel);
    return tl ? tl->view : ViewId{};
}

std::uint32_t WlDataDeviceGlobal::chooseDndAction(const DataSourceBinding* src,
                                                  const DataOfferBinding& offer) const noexcept
{
    if (!src) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }
    const std::uint32_t srcMask =
        src->actionsSet ? src->dndActions : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    const std::uint32_t common = srcMask & offer.dndActions;
    if (common == 0) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    }
    if ((offer.preferredAction & common) != 0) {
        return offer.preferredAction;
    }
    if ((common & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) != 0) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    }
    if ((common & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) != 0) {
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    }
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
}

void WlDataDeviceGlobal::updateDragOfferActions(DataOfferBinding& offer)
{
    DataSourceBinding* const src = offer.source;
    const std::uint32_t chosen = chooseDndAction(src, offer);
    if (chosen == offer.selectedAction) {
        return;
    }
    offer.selectedAction = chosen;
    if (wl_resource_get_version(offer.resource) >= WL_DATA_OFFER_ACTION_SINCE_VERSION) {
        wl_data_offer_send_action(offer.resource, chosen);
    }
    if (src && src->kind == SourceKind::WlDataSource && src->resource
        && wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION) {
        wl_data_source_send_action(src->resource, chosen);
    } else if (src && src->kind == SourceKind::External && src->isExternalDrag && m_bridgeHooks.onExternalDragStatus) {
        m_bridgeHooks.onExternalDragStatus(m_bridgeHooks.userData, offer.accepted, chosen);
    }
}

void WlDataDeviceGlobal::leaveDragTarget()
{
    if (m_drag.hoveredIsXwayland) {
        if (m_bridgeHooks.onWaylandDragLeave) {
            m_bridgeHooks.onWaylandDragLeave(m_bridgeHooks.userData);
        }
        m_drag.hoveredIsXwayland = false;
        m_drag.xwaylandAccepted = false;
        m_drag.xwaylandChosenAction = 0;
    }
    if (m_drag.hoveredDevice && m_devices.find(m_drag.hoveredDevice) != m_devices.end()) {
        wl_data_device_send_leave(m_drag.hoveredDevice);
    }
    resetModifiersOfDragTarget();
    if (m_drag.hoveredSurface.isValid() && m_drag.source && m_drag.source->kind == SourceKind::External
        && m_drag.source->isExternalDrag && m_bridgeHooks.onExternalDragStatus) {
        m_bridgeHooks.onExternalDragStatus(m_bridgeHooks.userData, false, WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
    }
    m_drag.hoveredSurface = SurfaceId{};
    m_drag.hoveredClient = nullptr;
    m_drag.hoveredDevice = nullptr;
    m_drag.hoveredOffer = nullptr;
}

void WlDataDeviceGlobal::onModifiersChanged()
{
    if (!m_drag.active || !m_drag.hoveredDevice || !m_compositor || m_compositor->isSessionLocked()) {
        return;
    }
    sendModifiersToDragTarget();
    // A client looks at the modifiers only when it handles an event of the drag, and the pointer can rest.
    onPointerMotion(static_cast<std::uint32_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL),
                    m_compositor->input().pointerX(), m_compositor->input().pointerY());
}

/// Tells the client below the drag which modifiers are down, so that Shift and Ctrl can choose what its drop does.
/// Without this, only the client with the keyboard focus knows them, and that is mostly the one that started the drag.
///
/// wl_keyboard.modifiers allows it: "The compositor may send this event without a surface of the client having keyboard
/// focus, for example to tie modifier information to pointer focus instead."
///
/// Other compositors choose the action from the modifiers, and send it with wl_data_offer.action. That is not enough
/// here. Qt gives this event to no program. The compositor can also choose only an action that the target allows, and
/// the source then hears of it. A target that moves files itself wants to answer "copy" always, because a source can
/// delete its files after a "move". So here the target chooses, and the source hears only what the target asked for.
///
/// An X11 target gets nothing, because in XDND the source chooses.
void WlDataDeviceGlobal::sendModifiersToDragTarget()
{
    if (!m_compositor || m_compositor->isSessionLocked() || !m_drag.hoveredClient
        || m_drag.hoveredClient == m_focusedClient) {
        return;
    }
    m_drag.modifiersClient = m_drag.hoveredClient;
    m_compositor->seat().sendModifiersTo(m_drag.modifiersClient, m_compositor->seat().modifiers());
}

/// "In order to reset the modifier state again, the compositor can send a wl_keyboard.modifiers event with no pressed
/// modifiers." The client hears of no release after the drag, so a modifier would stay down in it.
/// GTK handles the drop after this reset, so a GTK program knows the keys from the last motion.
void WlDataDeviceGlobal::resetModifiersOfDragTarget()
{
    wl_client* const client = std::exchange(m_drag.modifiersClient, nullptr);
    if (!client || !m_compositor) {
        return;
    }
    const XkbModifierWireState none{.group = m_compositor->seat().modifiers().group};
    m_compositor->seat().sendModifiersTo(client, none);
}

void WlDataDeviceGlobal::onPointerMotion(std::uint32_t timeMs, double globalX, double globalY)
{
    if (!m_drag.active || !m_compositor) {
        return;
    }

    // Move an attached xdg_toplevel_drag_v1 window with the pointer.
    if (m_drag.toplevelDragResource) {
        if (const auto tdit = m_toplevelDrags.find(m_drag.toplevelDragResource);
            tdit != m_toplevelDrags.end() && tdit->second && tdit->second->attachedToplevel.isValid()) {
            const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(tdit->second->attachedToplevel);
            if (tl && tl->view.isValid()) {
                if (const ViewHot* const vh = m_compositor->views().hot(tl->view)) {
                    const std::int32_t nx = static_cast<std::int32_t>(std::floor(globalX)) - tdit->second->xOffset;
                    const std::int32_t ny = static_cast<std::int32_t>(std::floor(globalY)) - tdit->second->yOffset;
                    RectI g = vh->geometry;
                    g.x = nx;
                    g.y = ny;
                    m_compositor->setViewGeometry(tl->view, g);
                }
            }
        }
    }

    placeDragIcon(globalX, globalY);

    double localX = 0.0;
    double localY = 0.0;
    ViewId hitView;
    const ViewId excludedView = draggedToplevelView();
    const SurfaceId hitSurf = m_compositor->surfaceAt(globalX, globalY, localX, localY, &hitView, excludedView);
    TabGroupId tabGroup;
    ViewId tab;
    if (!hitSurf.isValid() || hitSurf == m_drag.iconSurface
        || m_compositor->tabIndicatorUnder(globalX, globalY, hitSurf, hitView, tabGroup, tab)) {
        leaveDragTarget();
        return;
    }
    const SurfaceHot* const hitSh = m_compositor->surfaces().hot(hitSurf);
    const SurfaceCold* const sc = m_compositor->surfaces().cold(hitSurf);
    if (!hitSh || !sc || !sc->resource) {
        leaveDragTarget();
        return;
    }
    wl_client* const targetClient = wl_resource_get_client(sc->resource);
    // Per wl_data_device.start_drag, a NULL-source internal drag delivers events only
    // to the initiating client.
    if (!m_drag.source && targetClient != m_drag.originClient) {
        leaveDragTarget();
        return;
    }

    const bool targetIsXwayland =
        (hitSh->role == SurfaceRole::XwaylandSurface) || (m_xwaylandClient && targetClient == m_xwaylandClient);
    const bool sourceIsWayland = (m_drag.source && m_drag.source->kind != SourceKind::External);

    // X11 -> X11 drags are handled directly by the X11 clients without entering Wayland wl_data_device.
    if (targetIsXwayland && m_drag.source && m_drag.source->kind == SourceKind::External) {
        leaveDragTarget();
        return;
    }

    // Bridge Wayland-originated drags into X11 XDND when hovering an XWayland surface.
    if (targetIsXwayland && sourceIsWayland && m_bridgeHooks.onWaylandDragEnter) {
        const std::uint32_t srcActions = m_drag.source->actionsSet
            ? m_drag.source->dndActions
            : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        if (hitSurf == m_drag.hoveredSurface && m_drag.hoveredIsXwayland) {
            if (m_bridgeHooks.onWaylandDragMotion) {
                m_bridgeHooks.onWaylandDragMotion(m_bridgeHooks.userData, timeMs, localX, localY, srcActions);
            }
            return;
        }
        leaveDragTarget();
        const std::uint32_t enterSerial = m_compositor->display().nextSerial();
        m_drag.hoveredSurface = hitSurf;
        m_drag.hoveredClient = targetClient;
        m_drag.hoveredIsXwayland = true;
        m_drag.xwaylandAccepted = false;
        m_drag.xwaylandChosenAction = 0;
        m_bridgeHooks.onWaylandDragEnter(m_bridgeHooks.userData, hitSurf, enterSerial, localX, localY,
                                         m_drag.source->mimeTypes, srcActions);
        return;
    }

    const double scale = (hitSh->committed.xwaylandScale > 1.0001) ? hitSh->committed.xwaylandScale : 1.0;
    const double wireX = localX * scale;
    const double wireY = localY * scale;

    if (hitSurf == m_drag.hoveredSurface && m_drag.hoveredDevice) {
        wl_data_device_send_motion(m_drag.hoveredDevice, timeMs, wl_fixed_from_double(wireX),
                                   wl_fixed_from_double(wireY));
        return;
    }

    leaveDragTarget();

    // Find a wl_data_device owned by targetClient.
    DeviceBinding* targetDev = nullptr;
    for (auto& [res, dev] : m_devices) {
        if (dev && dev->kind == SourceKind::WlDataSource && dev->client == targetClient) {
            targetDev = dev.get();
            break;
        }
    }
    if (!targetDev) {
        return;
    }

    wl_resource* offerRes = nullptr;
    if (DataSourceBinding* const src = m_drag.source) {
        offerRes =
            wl_resource_create(targetClient, &wl_data_offer_interface, wl_resource_get_version(targetDev->resource), 0);
        if (offerRes) {
            auto ob = std::make_unique<DataOfferBinding>();
            ob->owner = this;
            ob->resource = offerRes;
            ob->offerKind = SourceKind::WlDataSource;
            ob->source = src;
            ob->isDnd = true;
            DataOfferBinding* const raw = ob.get();
            m_offers.emplace(offerRes, std::move(ob));

            static const struct wl_data_offer_interface kOfferIface = {
                .accept = &WlDataDeviceGlobal::wlOfferAccept,
                .receive = &WlDataDeviceGlobal::wlOfferReceive,
                .destroy = &WlDataDeviceGlobal::wlOfferDestroy,
                .finish = &WlDataDeviceGlobal::wlOfferFinish,
                .set_actions = &WlDataDeviceGlobal::wlOfferSetActions,
            };
            wl_resource_set_implementation(offerRes, &kOfferIface, raw, [](wl_resource* r) {
                auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(r));
                if (!o || !o->owner) {
                    return;
                }
                WlDataDeviceGlobal* const owner = o->owner;
                if (o->isDnd && o->dropPerformed && !o->finished) {
                    const bool hasFinishRequest = (wl_resource_get_version(r) >= WL_DATA_OFFER_FINISH_SINCE_VERSION);
                    if (DataSourceBinding* const s = o->source) {
                        if (s->kind == SourceKind::External && s->isExternalDrag) {
                            if (owner->m_bridgeHooks.onExternalDragFinished) {
                                // v1/v2 offers have no finish request, so destruction after drop completes the drop.
                                owner->m_bridgeHooks.onExternalDragFinished(owner->m_bridgeHooks.userData,
                                                                            !hasFinishRequest);
                            }
                        } else if (hasFinishRequest) {
                            owner->sendSourceCancelled(*s);
                        }
                    }
                }
                if (owner->m_drag.hoveredOffer == r) {
                    owner->m_drag.hoveredOffer = nullptr;
                }
                owner->m_offers.erase(r);
            });

            wl_data_device_send_data_offer(targetDev->resource, offerRes);
            for (const std::string& mime : src->mimeTypes) {
                wl_data_offer_send_offer(offerRes, mime.c_str());
            }
            if (wl_resource_get_version(offerRes) >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
                const std::uint32_t actions = src->actionsSet
                    ? src->dndActions
                    : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                wl_data_offer_send_source_actions(offerRes, actions);
            }
        }
    }

    m_drag.hoveredSurface = hitSurf;
    m_drag.hoveredClient = targetClient;
    m_drag.hoveredDevice = targetDev->resource;
    m_drag.hoveredOffer = offerRes;
    sendModifiersToDragTarget();
    const std::uint32_t enterSerial = m_compositor->display().nextSerial();
    wl_data_device_send_enter(targetDev->resource, enterSerial, sc->resource, wl_fixed_from_double(wireX),
                              wl_fixed_from_double(wireY), offerRes);
}

void WlDataDeviceGlobal::onPointerButtonReleased()
{
    if (!m_drag.active) {
        return;
    }
    DataSourceBinding* const src = m_drag.source;

    if (m_drag.hoveredIsXwayland) {
        const bool isV3Source = src && src->kind == SourceKind::WlDataSource && src->resource
            && wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION;
        const bool canDrop = m_drag.xwaylandAccepted && m_bridgeHooks.onWaylandDragDrop
            && (!isV3Source || m_drag.xwaylandChosenAction != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
        if (canDrop) {
            if (m_droppedWaylandDragSource && m_droppedWaylandDragSource != src) {
                sendSourceCancelled(*m_droppedWaylandDragSource);
            }
            m_droppedWaylandDragSource = src;
            m_bridgeHooks.onWaylandDragDrop(m_bridgeHooks.userData);
            if (src && src->kind == SourceKind::WlDataSource && src->resource
                && wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION) {
                wl_data_source_send_dnd_drop_performed(src->resource);
            }
            if (m_drag.iconSurface.isValid() && m_compositor) {
                if (const SurfaceHot* const iconSh = m_compositor->surfaces().hot(m_drag.iconSurface)) {
                    if (iconSh->containerNode.isValid()) {
                        m_compositor->scene().setEnabled(iconSh->containerNode, false);
                        m_compositor->scene().reparent(iconSh->containerNode, m_compositor->scene().root());
                        m_compositor->damageAllOutputs();
                    }
                }
            }
            m_drag = ActiveDragState{};
            return;
        }
        cancelActiveDrag();
        return;
    }

    DataOfferBinding* offer = nullptr;
    if (m_drag.hoveredOffer) {
        if (const auto it = m_offers.find(m_drag.hoveredOffer); it != m_offers.end()) {
            offer = it->second.get();
        }
    }

    bool canDrop = false;
    if (!src) {
        canDrop = (m_drag.hoveredDevice != nullptr && m_drag.hoveredClient == m_drag.originClient);
    } else if (m_drag.hoveredDevice && offer) {
        const int offerVer = wl_resource_get_version(offer->resource);
        canDrop = (offerVer >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
            ? (offer->accepted && offer->selectedAction != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE)
            : offer->accepted;
    }

    if (canDrop) {
        if (offer) {
            offer->dropPerformed = true;
        }
        wl_data_device_send_drop(m_drag.hoveredDevice);
        resetModifiersOfDragTarget();
        if (src && src->kind == SourceKind::WlDataSource && src->resource
            && wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION) {
            wl_data_source_send_dnd_drop_performed(src->resource);
        }
        // Clear icon and active motion. The offer stays alive until finish or destroy.
        if (m_drag.iconSurface.isValid() && m_compositor) {
            if (const SurfaceHot* const iconSh = m_compositor->surfaces().hot(m_drag.iconSurface)) {
                if (iconSh->containerNode.isValid()) {
                    m_compositor->scene().setEnabled(iconSh->containerNode, false);
                    m_compositor->scene().reparent(iconSh->containerNode, m_compositor->scene().root());
                    m_compositor->damageAllOutputs();
                }
            }
        }
        m_drag = ActiveDragState{};
        return;
    }

    cancelActiveDrag();
}

void WlDataDeviceGlobal::cancelActiveDrag()
{
    if (!m_drag.active) {
        return;
    }
    leaveDragTarget();
    if (DataSourceBinding* const src = m_drag.source) {
        if (src->kind == SourceKind::External && src->isExternalDrag) {
            if (m_bridgeHooks.onExternalDragFinished) {
                m_bridgeHooks.onExternalDragFinished(m_bridgeHooks.userData, false);
            }
        } else {
            sendSourceCancelled(*src);
        }
    }
    if (m_drag.iconSurface.isValid() && m_compositor) {
        if (const SurfaceHot* const iconSh = m_compositor->surfaces().hot(m_drag.iconSurface)) {
            if (iconSh->containerNode.isValid()) {
                m_compositor->scene().setEnabled(iconSh->containerNode, false);
                m_compositor->scene().reparent(iconSh->containerNode, m_compositor->scene().root());
                m_compositor->damageAllOutputs();
            }
        }
    }
    m_drag = ActiveDragState{};
}

void WlDataDeviceGlobal::onSourceDestroyed(wl_resource* sourceRes)
{
    DataSourceBinding* const src = findSource(sourceRes);
    if (!src) {
        return;
    }
    for (auto& [ores, offer] : m_offers) {
        if (offer && offer->source == src) {
            offer->source = nullptr;
        }
    }
    for (auto& [tdRes, td] : m_toplevelDrags) {
        if (td && td->sourceResource == sourceRes) {
            td->sourceResource = nullptr;
        }
    }
    if (m_droppedWaylandDragSource == src) {
        m_droppedWaylandDragSource = nullptr;
    }
    if (m_drag.active && m_drag.source == src) {
        m_drag.source = nullptr;
        cancelActiveDrag();
    }
    if (m_clipboardSource == src) {
        setClipboardSource(nullptr, /*notifyBridge=*/true);
    }
    if (m_primarySource == src) {
        setPrimarySource(nullptr, /*notifyBridge=*/true);
    }
}

// ── wl_data_device_manager ──────────────────────────────────────────────────

void WlDataDeviceGlobal::bindDataManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(data);
    if (!self) {
        wl_client_post_no_memory(client);
        return;
    }
    const std::uint32_t clamped = std::min(version, maxDataDeviceManagerVersion());
    wl_resource* const res =
        wl_resource_create(client, &wl_data_device_manager_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct wl_data_device_manager_interface kMgrIface = {
        .create_data_source = &WlDataDeviceGlobal::dmCreateDataSource,
        .get_data_device = &WlDataDeviceGlobal::dmGetDataDevice,
#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
        .release =
            [](wl_client*, wl_resource* r) {
                wl_resource_destroy(r);
            },
#endif
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlDataDeviceGlobal::dmCreateDataSource(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const srcRes =
        wl_resource_create(client, &wl_data_source_interface, wl_resource_get_version(resource), id);
    if (!srcRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto sb = std::make_unique<DataSourceBinding>();
    sb->owner = self;
    sb->resource = srcRes;
    sb->client = client;
    sb->kind = SourceKind::WlDataSource;
    DataSourceBinding* const raw = sb.get();
    self->m_sources.emplace(srcRes, std::move(sb));

    static const struct wl_data_source_interface kSrcIface = {
        .offer = &WlDataDeviceGlobal::wlSourceOffer,
        .destroy = &WlDataDeviceGlobal::wlSourceDestroy,
        .set_actions = &WlDataDeviceGlobal::wlSourceSetActions,
    };
    wl_resource_set_implementation(srcRes, &kSrcIface, raw, [](wl_resource* r) {
        auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(r));
        if (!s || !s->owner) {
            return;
        }
        WlDataDeviceGlobal* const owner = s->owner;
        owner->onSourceDestroyed(r);
        owner->m_sources.erase(r);
    });
}

void WlDataDeviceGlobal::dmGetDataDevice(wl_client* client, wl_resource* resource, std::uint32_t id,
                                         wl_resource* /*seatRes*/)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* const devRes =
        wl_resource_create(client, &wl_data_device_interface, wl_resource_get_version(resource), id);
    if (!devRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto db = std::make_unique<DeviceBinding>(DeviceBinding{self, devRes, client, SourceKind::WlDataSource});
    DeviceBinding* const raw = db.get();
    self->m_devices.emplace(devRes, std::move(db));

    static const struct wl_data_device_interface kDevIface = {
        .start_drag = &WlDataDeviceGlobal::wlDeviceStartDrag,
        .set_selection = &WlDataDeviceGlobal::wlDeviceSetSelection,
        .release = &WlDataDeviceGlobal::wlDeviceRelease,
    };
    wl_resource_set_implementation(devRes, &kDevIface, raw, [](wl_resource* r) {
        auto* d = static_cast<DeviceBinding*>(wl_resource_get_user_data(r));
        if (!d || !d->owner) {
            return;
        }
        if (d->owner->m_drag.hoveredDevice == r) {
            d->owner->m_drag.hoveredDevice = nullptr;
            d->owner->m_drag.hoveredOffer = nullptr;
            d->owner->resetModifiersOfDragTarget();
        }
        d->owner->m_devices.erase(r);
    });

    if (client == self->m_focusedClient && !self->m_compositor->isSessionLocked()) {
        self->sendClipboardToDevice(*raw, self->m_clipboardSource);
    }
}

void WlDataDeviceGlobal::wlSourceOffer(wl_client*, wl_resource* resource, const char* mimeType)
{
    auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(resource));
    if (!s || !mimeType) {
        return;
    }
    s->mimeTypes.emplace_back(mimeType);
}

void WlDataDeviceGlobal::wlSourceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::wlSourceSetActions(wl_client*, wl_resource* resource, std::uint32_t dndActions)
{
    auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->used) {
        wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                               "cannot set dnd actions after data source was used");
        return;
    }
    if ((dndActions & ~kAllDndActions) != 0) {
        wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "invalid dnd action mask");
        return;
    }
    if (s->actionsSet) {
        wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "dnd actions already set");
        return;
    }
    s->dndActions = dndActions;
    s->actionsSet = true;
}

void WlDataDeviceGlobal::wlOfferAccept(wl_client*, wl_resource* resource, std::uint32_t /*serial*/,
                                       const char* mimeType)
{
    auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(resource));
    if (!o || !o->owner || o->finished) {
        return;
    }
    o->accepted = (mimeType != nullptr);
    if (DataSourceBinding* const src = o->source) {
        if (src->kind == SourceKind::WlDataSource && src->resource) {
            wl_data_source_send_target(src->resource, mimeType);
        } else if (src->kind == SourceKind::External && src->isExternalDrag
                   && o->owner->m_bridgeHooks.onExternalDragStatus) {
            std::uint32_t reportedAction = o->selectedAction;
            if (o->accepted && wl_resource_get_version(resource) < WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
                const std::uint32_t srcActs = src->actionsSet
                    ? src->dndActions
                    : static_cast<std::uint32_t>(WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                if (srcActs & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) {
                    reportedAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
                } else if (srcActs & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) {
                    reportedAction = WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
                } else {
                    reportedAction = srcActs;
                }
            }
            o->owner->m_bridgeHooks.onExternalDragStatus(o->owner->m_bridgeHooks.userData, o->accepted, reportedAction);
        }
    }
}

void WlDataDeviceGlobal::wlOfferReceive(wl_client*, wl_resource* resource, const char* mimeType, std::int32_t fd)
{
    auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(resource));
    if (!o || !o->owner || (o->isDnd && o->finished)) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    DataSourceBinding* const src = o->source;
    if (!src || !mimeType || (!o->isDnd && src->cancelled)) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    o->owner->sendSourceSend(*src, mimeType, fd);
}

void WlDataDeviceGlobal::wlOfferDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::wlOfferFinish(wl_client*, wl_resource* resource)
{
    auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(resource));
    if (!o || !o->owner) {
        return;
    }
    if (!o->isDnd || !o->dropPerformed || o->finished || !o->accepted
        || o->selectedAction == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE
        || o->selectedAction == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_FINISH, "wl_data_offer.finish invalid in state");
        return;
    }
    o->finished = true;
    if (DataSourceBinding* const src = o->source) {
        if (src->kind == SourceKind::WlDataSource && src->resource
            && wl_resource_get_version(src->resource) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION) {
            wl_data_source_send_dnd_finished(src->resource);
        } else if (src->kind == SourceKind::External && src->isExternalDrag
                   && o->owner->m_bridgeHooks.onExternalDragFinished) {
            o->owner->m_bridgeHooks.onExternalDragFinished(o->owner->m_bridgeHooks.userData, true);
        }
    }
}

void WlDataDeviceGlobal::wlOfferSetActions(wl_client*, wl_resource* resource, std::uint32_t dndActions,
                                           std::uint32_t preferredAction)
{
    auto* o = static_cast<DataOfferBinding*>(wl_resource_get_user_data(resource));
    if (!o || !o->owner) {
        return;
    }
    if (!o->isDnd || o->finished) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_OFFER,
                               "set_actions is only valid on an active drag-and-drop offer");
        return;
    }
    if ((dndActions & ~kAllDndActions) != 0) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK, "invalid offer dnd action mask");
        return;
    }
    if (!isValidSingleDndAction(preferredAction)) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_ACTION, "invalid preferred dnd action");
        return;
    }
    o->dndActions = dndActions;
    o->preferredAction = preferredAction;
    o->owner->updateDragOfferActions(*o);
}

void WlDataDeviceGlobal::wlDeviceStartDrag(wl_client* client, wl_resource* resource, wl_resource* sourceRes,
                                           wl_resource* originRes, wl_resource* iconRes, std::uint32_t serial)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner || !dev->owner->m_compositor) {
        return;
    }
    WlDataDeviceGlobal* const self = dev->owner;
    Compositor& comp = *self->m_compositor;
    DataSourceBinding* const src = self->findSource(sourceRes);
    if (sourceRes && !src) {
        return;
    }
    if (src && src->used) {
        wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE, "data source was already used");
        return;
    }

    // Validate icon role without mutating it yet.
    SurfaceId iconId;
    SurfaceHot* iconSh = nullptr;
    if (iconRes) {
        iconId = comp.surfaceIdFromResource(iconRes);
        iconSh = iconId.isValid() ? comp.surfaces().hot(iconId) : nullptr;
        if (!iconSh) {
            return;
        }
        if (iconSh->role != SurfaceRole::None && iconSh->role != SurfaceRole::DragIcon) {
            wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_ROLE, "drag icon surface already has a role");
            return;
        }
    }

    if (comp.isSessionLocked() || !comp.seat().matchesLastButtonPress(client, serial)) {
        if (src) {
            self->sendSourceCancelled(*src);
        }
        return;
    }

    if (iconSh) {
        iconSh->role = SurfaceRole::DragIcon;
    }
    if (self->m_drag.active) {
        self->cancelActiveDrag();
    }
    if (src) {
        src->used = true;
    }

    comp.clearOverlayPointerFocus();
    comp.seat().setPointerFocus(SurfaceId{}, 0.0, 0.0);

    const SurfaceId originId = originRes ? comp.surfaceIdFromResource(originRes) : SurfaceId{};
    self->m_drag = ActiveDragState{};
    self->m_drag.active = true;
    ++self->m_dragCount;
    self->m_drag.originClient = client;
    self->m_drag.source = src;
    self->m_drag.toplevelDragResource = src ? src->toplevelDragResource : nullptr;
    self->m_drag.originSurface = originId;
    self->m_drag.iconSurface = iconId;
    self->m_drag.serial = serial;

    comp.attachDragIconNode(iconId);

    self->onPointerMotion(0, comp.input().pointerX(), comp.input().pointerY());
}

void WlDataDeviceGlobal::wlDeviceSetSelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes,
                                              std::uint32_t /*serial*/)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner || !dev->owner->m_compositor) {
        return;
    }
    WlDataDeviceGlobal* const self = dev->owner;
    DataSourceBinding* const s = self->findSource(sourceRes);
    if (s) {
        if (s->used) {
            wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE, "data source was already used");
            return;
        }
        if (s->actionsSet || s->toplevelDragResource != nullptr) {
            wl_resource_post_error(s->resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                                   "drag-and-drop data source cannot be used for selection");
            return;
        }
    }
    if (self->m_compositor->isSessionLocked() || client != self->m_focusedClient) {
        if (s) {
            self->sendSourceCancelled(*s);
        }
        return;
    }
    self->setClipboardSource(s, /*notifyBridge=*/true);
}

void WlDataDeviceGlobal::wlDeviceRelease(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

// ── zwp_primary_selection_device_manager_v1 ─────────────────────────────────

void WlDataDeviceGlobal::bindPrimaryManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(data);
    if (!self) {
        wl_client_post_no_memory(client);
        return;
    }
    const std::uint32_t clamped = std::min(version, PrimarySelectionVersion);
    wl_resource* const res =
        wl_resource_create(client, &zwp_primary_selection_device_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct zwp_primary_selection_device_manager_v1_interface kMgrIface = {
        .create_source = &WlDataDeviceGlobal::pmCreateSource,
        .get_device = &WlDataDeviceGlobal::pmGetDevice,
        .destroy = &WlDataDeviceGlobal::pmDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlDataDeviceGlobal::pmCreateSource(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const srcRes =
        wl_resource_create(client, &zwp_primary_selection_source_v1_interface, wl_resource_get_version(resource), id);
    if (!srcRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto sb = std::make_unique<DataSourceBinding>();
    sb->owner = self;
    sb->resource = srcRes;
    sb->client = client;
    sb->kind = SourceKind::PrimarySelection;
    DataSourceBinding* const raw = sb.get();
    self->m_sources.emplace(srcRes, std::move(sb));

    static const struct zwp_primary_selection_source_v1_interface kSrcIface = {
        .offer = &WlDataDeviceGlobal::psSourceOffer,
        .destroy = &WlDataDeviceGlobal::psSourceDestroy,
    };
    wl_resource_set_implementation(srcRes, &kSrcIface, raw, [](wl_resource* r) {
        auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(r));
        if (!s || !s->owner) {
            return;
        }
        WlDataDeviceGlobal* const owner = s->owner;
        owner->onSourceDestroyed(r);
        owner->m_sources.erase(r);
    });
}

void WlDataDeviceGlobal::pmGetDevice(wl_client* client, wl_resource* resource, std::uint32_t id,
                                     wl_resource* /*seatRes*/)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* const devRes =
        wl_resource_create(client, &zwp_primary_selection_device_v1_interface, wl_resource_get_version(resource), id);
    if (!devRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto db = std::make_unique<DeviceBinding>(DeviceBinding{self, devRes, client, SourceKind::PrimarySelection});
    DeviceBinding* const raw = db.get();
    self->m_devices.emplace(devRes, std::move(db));

    static const struct zwp_primary_selection_device_v1_interface kDevIface = {
        .set_selection = &WlDataDeviceGlobal::psDeviceSetSelection,
        .destroy = &WlDataDeviceGlobal::psDeviceDestroy,
    };
    wl_resource_set_implementation(devRes, &kDevIface, raw, [](wl_resource* r) {
        auto* d = static_cast<DeviceBinding*>(wl_resource_get_user_data(r));
        if (d && d->owner) {
            d->owner->m_devices.erase(r);
        }
    });

    if (client == self->m_focusedClient && !self->m_compositor->isSessionLocked()) {
        self->sendPrimaryToDevice(*raw, self->m_primarySource);
    }
}

void WlDataDeviceGlobal::pmDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::psSourceOffer(wl_client*, wl_resource* resource, const char* mimeType)
{
    auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(resource));
    if (s && mimeType) {
        s->mimeTypes.emplace_back(mimeType);
    }
}

void WlDataDeviceGlobal::psSourceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::psOfferReceive(wl_client*, wl_resource* resource, const char* mimeType, std::int32_t fd)
{
    wlOfferReceive(nullptr, resource, mimeType, fd);
}

void WlDataDeviceGlobal::psOfferDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::psDeviceSetSelection(wl_client* client, wl_resource* resource, wl_resource* sourceRes,
                                              std::uint32_t /*serial*/)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner || !dev->owner->m_compositor) {
        return;
    }
    WlDataDeviceGlobal* const self = dev->owner;
    if (self->m_compositor->isSessionLocked() || client != self->m_focusedClient) {
        if (DataSourceBinding* const s = self->findSource(sourceRes)) {
            self->sendSourceCancelled(*s);
        }
        return;
    }
    self->setPrimarySource(self->findSource(sourceRes), /*notifyBridge=*/true);
}

void WlDataDeviceGlobal::psDeviceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

// ── zwlr_data_control_manager_v1 (privileged) ───────────────────────────────

void WlDataDeviceGlobal::bindWlrDataControl(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "zwlr_data_control_manager_v1 is restricted to privileged clients");
        return;
    }
    const std::uint32_t clamped = std::min(version, WlrDataControlVersion);
    wl_resource* const res =
        wl_resource_create(client, &zwlr_data_control_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct zwlr_data_control_manager_v1_interface kMgrIface = {
        .create_data_source = &WlDataDeviceGlobal::wlrDcCreateSource,
        .get_data_device = &WlDataDeviceGlobal::wlrDcGetDevice,
        .destroy = &WlDataDeviceGlobal::wlrDcDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlDataDeviceGlobal::wlrDcCreateSource(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const srcRes = wl_resource_create(client, &zwlr_data_control_source_v1_interface, 1, id);
    if (!srcRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto sb = std::make_unique<DataSourceBinding>();
    sb->owner = self;
    sb->resource = srcRes;
    sb->client = client;
    sb->kind = SourceKind::WlrDataControl;
    DataSourceBinding* const raw = sb.get();
    self->m_sources.emplace(srcRes, std::move(sb));

    static const struct zwlr_data_control_source_v1_interface kSrcIface = {
        .offer = &WlDataDeviceGlobal::wlrDcSourceOffer,
        .destroy = &WlDataDeviceGlobal::wlrDcSourceDestroy,
    };
    wl_resource_set_implementation(srcRes, &kSrcIface, raw, [](wl_resource* r) {
        auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(r));
        if (!s || !s->owner) {
            return;
        }
        WlDataDeviceGlobal* const owner = s->owner;
        owner->onSourceDestroyed(r);
        owner->m_sources.erase(r);
    });
}

void WlDataDeviceGlobal::wlrDcGetDevice(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        wl_resource* /*seatRes*/)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const devRes =
        wl_resource_create(client, &zwlr_data_control_device_v1_interface, wl_resource_get_version(resource), id);
    if (!devRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto db = std::make_unique<DeviceBinding>(DeviceBinding{self, devRes, client, SourceKind::WlrDataControl});
    DeviceBinding* const raw = db.get();
    self->m_devices.emplace(devRes, std::move(db));

    static const struct zwlr_data_control_device_v1_interface kDevIface = {
        .set_selection = &WlDataDeviceGlobal::wlrDcDeviceSetSelection,
        .destroy = &WlDataDeviceGlobal::wlrDcDeviceDestroy,
        .set_primary_selection = &WlDataDeviceGlobal::wlrDcDeviceSetPrimarySelection,
    };
    wl_resource_set_implementation(devRes, &kDevIface, raw, [](wl_resource* r) {
        auto* d = static_cast<DeviceBinding*>(wl_resource_get_user_data(r));
        if (d && d->owner) {
            d->owner->m_devices.erase(r);
        }
    });

    self->sendControlSelectionToDevice(*raw, self->m_clipboardSource, /*isPrimary=*/false);
    self->sendControlSelectionToDevice(*raw, self->m_primarySource, /*isPrimary=*/true);
}

void WlDataDeviceGlobal::wlrDcDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::wlrDcSourceOffer(wl_client*, wl_resource* resource, const char* mimeType)
{
    auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(resource));
    if (!s || !mimeType) {
        return;
    }
    if (s->used) {
        wl_resource_post_error(resource, ZWLR_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER,
                               "cannot offer MIME type after data control source was used");
        return;
    }
    s->mimeTypes.emplace_back(mimeType);
}

void WlDataDeviceGlobal::wlrDcSourceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::wlrDcOfferReceive(wl_client*, wl_resource* resource, const char* mimeType, std::int32_t fd)
{
    wlOfferReceive(nullptr, resource, mimeType, fd);
}

void WlDataDeviceGlobal::wlrDcOfferDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::wlrDcDeviceSetSelection(wl_client*, wl_resource* resource, wl_resource* sourceRes)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner) {
        return;
    }
    if (DataSourceBinding* const s = dev->owner->findSource(sourceRes); s && s->used) {
        wl_resource_post_error(resource, ZWLR_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                               "data control source was already used");
        return;
    }
    dev->owner->setClipboardSource(dev->owner->findSource(sourceRes), /*notifyBridge=*/true);
}

void WlDataDeviceGlobal::wlrDcDeviceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::wlrDcDeviceSetPrimarySelection(wl_client*, wl_resource* resource, wl_resource* sourceRes)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner) {
        return;
    }
    if (DataSourceBinding* const s = dev->owner->findSource(sourceRes); s && s->used) {
        wl_resource_post_error(resource, ZWLR_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                               "data control source was already used");
        return;
    }
    dev->owner->setPrimarySource(dev->owner->findSource(sourceRes), /*notifyBridge=*/true);
}

// ── ext_data_control_manager_v1 (privileged) ────────────────────────────────

#ifdef PHOSPHOR_HAVE_EXT_DATA_CONTROL

void WlDataDeviceGlobal::bindExtDataControl(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client, "ext_data_control_manager_v1 is restricted to privileged clients");
        return;
    }
    const std::uint32_t clamped = std::min(version, ExtDataControlVersion);
    wl_resource* const res =
        wl_resource_create(client, &ext_data_control_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct ext_data_control_manager_v1_interface kMgrIface = {
        .create_data_source = &WlDataDeviceGlobal::extDcCreateSource,
        .get_data_device = &WlDataDeviceGlobal::extDcGetDevice,
        .destroy = &WlDataDeviceGlobal::extDcDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlDataDeviceGlobal::extDcCreateSource(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const srcRes = wl_resource_create(client, &ext_data_control_source_v1_interface, 1, id);
    if (!srcRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto sb = std::make_unique<DataSourceBinding>();
    sb->owner = self;
    sb->resource = srcRes;
    sb->client = client;
    sb->kind = SourceKind::ExtDataControl;
    DataSourceBinding* const raw = sb.get();
    self->m_sources.emplace(srcRes, std::move(sb));

    static const struct ext_data_control_source_v1_interface kSrcIface = {
        .offer = &WlDataDeviceGlobal::extDcSourceOffer,
        .destroy = &WlDataDeviceGlobal::extDcSourceDestroy,
    };
    wl_resource_set_implementation(srcRes, &kSrcIface, raw, [](wl_resource* r) {
        auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(r));
        if (!s || !s->owner) {
            return;
        }
        WlDataDeviceGlobal* const owner = s->owner;
        owner->onSourceDestroyed(r);
        owner->m_sources.erase(r);
    });
}

void WlDataDeviceGlobal::extDcGetDevice(wl_client* client, wl_resource* resource, std::uint32_t id,
                                        wl_resource* /*seatRes*/)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* const devRes =
        wl_resource_create(client, &ext_data_control_device_v1_interface, wl_resource_get_version(resource), id);
    if (!devRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto db = std::make_unique<DeviceBinding>(DeviceBinding{self, devRes, client, SourceKind::ExtDataControl});
    DeviceBinding* const raw = db.get();
    self->m_devices.emplace(devRes, std::move(db));

    static const struct ext_data_control_device_v1_interface kDevIface = {
        .set_selection = &WlDataDeviceGlobal::extDcDeviceSetSelection,
        .destroy = &WlDataDeviceGlobal::extDcDeviceDestroy,
        .set_primary_selection = &WlDataDeviceGlobal::extDcDeviceSetPrimarySelection,
    };
    wl_resource_set_implementation(devRes, &kDevIface, raw, [](wl_resource* r) {
        auto* d = static_cast<DeviceBinding*>(wl_resource_get_user_data(r));
        if (d && d->owner) {
            d->owner->m_devices.erase(r);
        }
    });

    self->sendControlSelectionToDevice(*raw, self->m_clipboardSource, /*isPrimary=*/false);
    self->sendControlSelectionToDevice(*raw, self->m_primarySource, /*isPrimary=*/true);
}

void WlDataDeviceGlobal::extDcDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::extDcSourceOffer(wl_client*, wl_resource* resource, const char* mimeType)
{
    auto* s = static_cast<DataSourceBinding*>(wl_resource_get_user_data(resource));
    if (!s || !mimeType) {
        return;
    }
    if (s->used) {
        wl_resource_post_error(resource, EXT_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER,
                               "cannot offer MIME type after data control source was used");
        return;
    }
    s->mimeTypes.emplace_back(mimeType);
}

void WlDataDeviceGlobal::extDcSourceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::extDcOfferReceive(wl_client*, wl_resource* resource, const char* mimeType, std::int32_t fd)
{
    wlOfferReceive(nullptr, resource, mimeType, fd);
}

void WlDataDeviceGlobal::extDcOfferDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::extDcDeviceSetSelection(wl_client*, wl_resource* resource, wl_resource* sourceRes)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner) {
        return;
    }
    if (DataSourceBinding* const s = dev->owner->findSource(sourceRes); s && s->used) {
        wl_resource_post_error(resource, EXT_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                               "data control source was already used");
        return;
    }
    dev->owner->setClipboardSource(dev->owner->findSource(sourceRes), /*notifyBridge=*/true);
}

void WlDataDeviceGlobal::extDcDeviceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::extDcDeviceSetPrimarySelection(wl_client*, wl_resource* resource, wl_resource* sourceRes)
{
    auto* dev = static_cast<DeviceBinding*>(wl_resource_get_user_data(resource));
    if (!dev || !dev->owner) {
        return;
    }
    if (DataSourceBinding* const s = dev->owner->findSource(sourceRes); s && s->used) {
        wl_resource_post_error(resource, EXT_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                               "data control source was already used");
        return;
    }
    dev->owner->setPrimarySource(dev->owner->findSource(sourceRes), /*notifyBridge=*/true);
}

#endif

// ── xdg_toplevel_drag_manager_v1 ────────────────────────────────────────────

void WlDataDeviceGlobal::bindToplevelDrag(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(data);
    if (!self) {
        wl_client_post_no_memory(client);
        return;
    }
    const std::uint32_t clamped = std::min(version, ToplevelDragVersion);
    wl_resource* const res =
        wl_resource_create(client, &xdg_toplevel_drag_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct xdg_toplevel_drag_manager_v1_interface kMgrIface = {
        .destroy = &WlDataDeviceGlobal::tdManagerDestroy,
        .get_xdg_toplevel_drag = &WlDataDeviceGlobal::tdManagerGetDrag,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlDataDeviceGlobal::tdManagerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::tdManagerGetDrag(wl_client* client, wl_resource* resource, std::uint32_t id,
                                          wl_resource* sourceRes)
{
    auto* self = static_cast<WlDataDeviceGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    DataSourceBinding* const src = self->findSource(sourceRes);
    const bool validSource = src && src->kind == SourceKind::WlDataSource && src->toplevelDragResource == nullptr
        && (!src->used || (self->m_drag.active && self->m_drag.source == src));
    if (!validSource) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE,
                               "data_source is invalid or already bound to an xdg_toplevel_drag");
        return;
    }

    wl_resource* const tdRes =
        wl_resource_create(client, &xdg_toplevel_drag_v1_interface, wl_resource_get_version(resource), id);
    if (!tdRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto tdb = std::make_unique<ToplevelDragBinding>();
    tdb->owner = self;
    tdb->resource = tdRes;
    tdb->sourceResource = sourceRes;
    ToplevelDragBinding* const raw = tdb.get();
    self->m_toplevelDrags.emplace(tdRes, std::move(tdb));
    src->toplevelDragResource = tdRes;
    if (self->m_drag.active && self->m_drag.source == src) {
        self->m_drag.toplevelDragResource = tdRes;
    }

    static const struct xdg_toplevel_drag_v1_interface kTdIface = {
        .destroy = &WlDataDeviceGlobal::tdDestroy,
        .attach = &WlDataDeviceGlobal::tdAttach,
    };
    wl_resource_set_implementation(tdRes, &kTdIface, raw, [](wl_resource* r) {
        auto* td = static_cast<ToplevelDragBinding*>(wl_resource_get_user_data(r));
        if (!td || !td->owner) {
            return;
        }
        WlDataDeviceGlobal* const owner = td->owner;
        if (DataSourceBinding* const s = owner->findSource(td->sourceResource); s && s->toplevelDragResource == r) {
            s->toplevelDragResource = nullptr;
        }
        if (owner->m_drag.toplevelDragResource == r) {
            owner->m_drag.toplevelDragResource = nullptr;
        }
        owner->m_toplevelDrags.erase(r);
    });
}

void WlDataDeviceGlobal::tdDestroy(wl_client*, wl_resource* resource)
{
    auto* td = static_cast<ToplevelDragBinding*>(wl_resource_get_user_data(resource));
    if (td && td->owner && td->owner->m_drag.active && td->owner->m_drag.toplevelDragResource == resource) {
        wl_resource_post_error(resource, XDG_TOPLEVEL_DRAG_V1_ERROR_ONGOING_DRAG,
                               "cannot destroy xdg_toplevel_drag while drag is ongoing");
        return;
    }
    wl_resource_destroy(resource);
}

void WlDataDeviceGlobal::tdAttach(wl_client*, wl_resource* resource, wl_resource* toplevelRes, std::int32_t xOffset,
                                  std::int32_t yOffset)
{
    auto* td = static_cast<ToplevelDragBinding*>(wl_resource_get_user_data(resource));
    if (!td || !td->owner || !td->owner->m_compositor) {
        return;
    }
    if (td->attachedToplevel.isValid()) {
        const XdgToplevelHot* const existingTl = td->owner->m_compositor->xdgToplevels().hot(td->attachedToplevel);
        if (existingTl != nullptr) {
            wl_resource_post_error(resource, XDG_TOPLEVEL_DRAG_V1_ERROR_TOPLEVEL_ATTACHED,
                                   "xdg_toplevel_drag already has an attached toplevel");
            return;
        }
        td->attachedToplevel = XdgToplevelId{};
    }
    const XdgToplevelId tlId = td->owner->m_compositor->xdgShell().toplevelIdFromResource(toplevelRes);
    if (!tlId.isValid()) {
        return;
    }
    td->attachedToplevel = tlId;
    td->xOffset = xOffset;
    td->yOffset = yOffset;
}

} // namespace Phosphor
