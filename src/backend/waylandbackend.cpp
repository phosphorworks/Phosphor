// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/WaylandBackend.h>
#include <core/Compositor.h>

#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
#include "linux-drm-syncobj-v1-client-protocol.h"
#include <xf86drm.h>
#endif
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <utility>

namespace Phosphor {

namespace {

constexpr std::int32_t MaxOutputPixels = 16384;
constexpr std::uint32_t MinScale120 = 60u;
constexpr std::uint32_t MaxScale120 = 1920u;
constexpr std::uint64_t MinRefreshPeriodNs = 1'000'000ULL;
constexpr std::uint64_t MaxRefreshPeriodNs = 1'000'000'000ULL;
constexpr std::uint32_t MaxFormatTableBytes = 16u * 1024u * 1024u;

struct FormatTableEntry
{
    std::uint32_t format;
    std::uint32_t pad;
    std::uint64_t modifier;
};
static_assert(sizeof(FormatTableEntry) == 16);

struct ScopedFd
{
    int fd = -1;
    explicit ScopedFd(int f) noexcept
        : fd(f)
    {
    }
    ~ScopedFd()
    {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

[[nodiscard]] std::int32_t clampPixelDim(double value) noexcept
{
    if (!std::isfinite(value)) {
        return 1;
    }
    const double clamped = std::clamp(value, 1.0, static_cast<double>(MaxOutputPixels));
    return static_cast<std::int32_t>(std::lround(clamped));
}

[[nodiscard]] bool flushHostDisplay(wl_display* display) noexcept
{
    if (!display) {
        return false;
    }
    while (wl_display_flush(display) < 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN) {
            return true;
        }
        return false;
    }
    return true;
}

int createAnonymousShmFile(std::size_t size)
{
    const int fd = ::memfd_create("phosphor-nested-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void appendUniqueFormat(std::vector<DrmFormatModifier>& list, const DrmFormatModifier& pair)
{
    if (std::find(list.begin(), list.end(), pair) == list.end()) {
        list.push_back(pair);
    }
}

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
int openAnyDrmRenderNode() noexcept
{
    for (int i = 128; i < 136; ++i) {
        const std::string path = "/dev/dri/renderD" + std::to_string(i);
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        std::uint64_t cap = 0;
        if (drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap != 0) {
            return fd;
        }
        ::close(fd);
    }
    return -1;
}
#endif

} // namespace

struct WaylandBackendListeners
{
    static constexpr wl_registry_listener kRegistryListener = {
        .global = &WaylandBackend::onRegistryGlobal,
        .global_remove = &WaylandBackend::onRegistryRemove,
    };

    static constexpr xdg_wm_base_listener kWmBaseListener = {
        .ping = &WaylandBackend::onWmBasePing,
    };

    static constexpr xdg_surface_listener kXdgSurfaceListener = {
        .configure = &WaylandBackend::onXdgSurfaceConfigure,
    };

    static constexpr xdg_toplevel_listener kToplevelListener = {
        .configure = &WaylandBackend::onToplevelConfigure,
        .close = &WaylandBackend::onToplevelClose,
        .configure_bounds = &WaylandBackend::onToplevelConfigureBounds,
        .wm_capabilities = &WaylandBackend::onToplevelWmCapabilities,
    };

    static constexpr zxdg_toplevel_decoration_v1_listener kDecorationListener = {
        .configure = &WaylandBackend::onDecorationConfigure,
    };

    static constexpr wp_fractional_scale_v1_listener kFractionalScaleListener = {
        .preferred_scale = &WaylandBackend::onPreferredScale,
    };

    static constexpr wl_callback_listener kFrameCallbackListener = {
        .done = &WaylandBackend::onFrameDone,
    };

    static constexpr wl_buffer_listener kBufferListener = {
        .release = &WaylandBackend::onBufferRelease,
    };

    static constexpr wl_buffer_listener kDmabufBufferListener = {
        .release = &WaylandBackend::onDmabufBufferRelease,
    };

    static constexpr zwp_linux_dmabuf_v1_listener kLinuxDmabufListener = {
        .format = &WaylandBackend::onDmabufFormat,
        .modifier = &WaylandBackend::onDmabufModifier,
    };

    static constexpr zwp_linux_dmabuf_feedback_v1_listener kDmabufFeedbackListener = {
        .done = &WaylandBackend::onDmabufFeedbackDone,
        .format_table = &WaylandBackend::onDmabufFeedbackFormatTable,
        .main_device = &WaylandBackend::onDmabufFeedbackMainDevice,
        .tranche_done = &WaylandBackend::onDmabufFeedbackTrancheDone,
        .tranche_target_device = &WaylandBackend::onDmabufFeedbackTrancheTargetDevice,
        .tranche_formats = &WaylandBackend::onDmabufFeedbackTrancheFormats,
        .tranche_flags = &WaylandBackend::onDmabufFeedbackTrancheFlags,
    };

    static constexpr wp_presentation_listener kPresentationListener = {
        .clock_id = &WaylandBackend::onPresentationClockId,
    };

    static constexpr wp_presentation_feedback_listener kFeedbackListener = {
        .sync_output = &WaylandBackend::onFeedbackSyncOutput,
        .presented = &WaylandBackend::onFeedbackPresented,
        .discarded = &WaylandBackend::onFeedbackDiscarded,
    };

    static constexpr wl_seat_listener kSeatListener = {
        .capabilities = &WaylandBackend::onSeatCapabilities,
        .name = &WaylandBackend::onSeatName,
    };

    static const wl_pointer_listener& pointerListener() noexcept
    {
        static const wl_pointer_listener listener = []() {
            wl_pointer_listener v{};
            v.enter = &WaylandBackend::onPointerEnter;
            v.leave = &WaylandBackend::onPointerLeave;
            v.motion = &WaylandBackend::onPointerMotion;
            v.button = &WaylandBackend::onPointerButton;
            v.axis = &WaylandBackend::onPointerAxis;
            v.frame = &WaylandBackend::onPointerFrame;
            v.axis_source = &WaylandBackend::onPointerAxisSource;
            v.axis_stop = &WaylandBackend::onPointerAxisStop;
            v.axis_discrete = &WaylandBackend::onPointerAxisDiscrete;
            v.axis_value120 = &WaylandBackend::onPointerAxisValue120;
            v.axis_relative_direction = &WaylandBackend::onPointerAxisRelDir;
            return v;
        }();
        return listener;
    }

    static constexpr wl_keyboard_listener kKeyboardListener = {
        .keymap = &WaylandBackend::onKeyboardKeymap,
        .enter = &WaylandBackend::onKeyboardEnter,
        .leave = &WaylandBackend::onKeyboardLeave,
        .key = &WaylandBackend::onKeyboardKey,
        .modifiers = &WaylandBackend::onKeyboardModifiers,
        .repeat_info = &WaylandBackend::onKeyboardRepeatInfo,
    };

    static constexpr wl_touch_listener kTouchListener = {
        .down = &WaylandBackend::onTouchDown,
        .up = &WaylandBackend::onTouchUp,
        .motion = &WaylandBackend::onTouchMotion,
        .frame = &WaylandBackend::onTouchFrame,
        .cancel = &WaylandBackend::onTouchCancel,
        .shape = &WaylandBackend::onTouchShape,
        .orientation = &WaylandBackend::onTouchOrientation,
    };

    static constexpr zwp_keyboard_shortcuts_inhibitor_v1_listener kShortcutsInhibitorListener = {
        .active = &WaylandBackend::onShortcutsInhibitorActive,
        .inactive = &WaylandBackend::onShortcutsInhibitorInactive,
    };

    static constexpr zwp_relative_pointer_v1_listener kRelativePointerListener = {
        .relative_motion = &WaylandBackend::onRelativePointerMotion,
    };

    static constexpr zwp_locked_pointer_v1_listener kLockedPointerListener = {
        .locked = &WaylandBackend::onLockedPointerLocked,
        .unlocked = &WaylandBackend::onLockedPointerUnlocked,
    };

    static constexpr zwp_confined_pointer_v1_listener kConfinedPointerListener = {
        .confined = &WaylandBackend::onConfinedPointerConfined,
        .unconfined = &WaylandBackend::onConfinedPointerUnconfined,
    };

    static constexpr wl_data_offer_listener kDataOfferListener = {
        .offer = &WaylandBackend::onDataOfferOffer,
        .source_actions = &WaylandBackend::onDataOfferSourceActions,
        .action = &WaylandBackend::onDataOfferAction,
    };

    static constexpr wl_data_device_listener kDataDeviceListener = {
        .data_offer = &WaylandBackend::onDataDeviceDataOffer,
        .enter = &WaylandBackend::onDataDeviceEnter,
        .leave = &WaylandBackend::onDataDeviceLeave,
        .motion = &WaylandBackend::onDataDeviceMotion,
        .drop = &WaylandBackend::onDataDeviceDrop,
        .selection = &WaylandBackend::onDataDeviceSelection,
    };

    static constexpr wl_data_source_listener kDataSourceListener = {
        .target = &WaylandBackend::onDataSourceTarget,
        .send = &WaylandBackend::onDataSourceSend,
        .cancelled = &WaylandBackend::onDataSourceCancelled,
        .dnd_drop_performed = &WaylandBackend::onDataSourceDndDropPerformed,
        .dnd_finished = &WaylandBackend::onDataSourceDndFinished,
        .action = &WaylandBackend::onDataSourceAction,
    };
};

WaylandBackend::WaylandBackend(std::vector<OutputSpec> outputs, std::string hostDisplayName, bool forceShmPresent)
    : m_initialSpecs(std::move(outputs))
    , m_hostDisplayName(std::move(hostDisplayName))
    , m_forceShmPresent(forceShmPresent)
{
    if (!m_forceShmPresent) {
        if (const char* env = std::getenv("PHOSPHOR_FORCE_SHM_PRESENT"); env && std::strcmp(env, "1") == 0) {
            m_forceShmPresent = true;
        }
    }
}

WaylandBackend::~WaylandBackend()
{
    if (m_compositor) {
        stop(*m_compositor);
    } else if (m_hostDisplay || !m_windows.empty()) {
        disconnectHost();
    }
}

void WaylandBackend::destroyFeedbackState(DmabufFeedbackState& state)
{
    if (state.feedback) {
        zwp_linux_dmabuf_feedback_v1_destroy(state.feedback);
        state.feedback = nullptr;
    }
    state.formatTable.clear();
    state.pendingFormats.clear();
    state.activeFormats.clear();
    state.doneOnce = false;
}

void WaylandBackend::initWindowSyncobj(HostOutputWindow& win)
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    if (m_forceShmPresent || !m_linuxDmabuf || !m_syncobjManager || !win.surface || win.syncobjSurface
        || win.syncobjFailed) {
        return;
    }
    const int drmFd = openAnyDrmRenderNode();
    if (drmFd < 0) {
        win.syncobjFailed = true;
        return;
    }
    std::uint32_t acqHandle = 0;
    if (drmSyncobjCreate(drmFd, 0, &acqHandle) != 0) {
        ::close(drmFd);
        win.syncobjFailed = true;
        return;
    }

    int acqFd = -1;
    if (drmSyncobjHandleToFD(drmFd, acqHandle, &acqFd) != 0 || acqFd < 0) {
        drmSyncobjDestroy(drmFd, acqHandle);
        ::close(drmFd);
        win.syncobjFailed = true;
        return;
    }

    auto* acqTl = wp_linux_drm_syncobj_manager_v1_import_timeline(m_syncobjManager, acqFd);
    ::close(acqFd);
    auto* surf = wp_linux_drm_syncobj_manager_v1_get_surface(m_syncobjManager, win.surface);
    if (!acqTl || !surf) {
        if (surf) {
            wp_linux_drm_syncobj_surface_v1_destroy(surf);
        }
        if (acqTl) {
            wp_linux_drm_syncobj_timeline_v1_destroy(acqTl);
        }
        drmSyncobjDestroy(drmFd, acqHandle);
        ::close(drmFd);
        win.syncobjFailed = true;
        return;
    }

    win.drmFd = drmFd;
    win.acquireSyncobjHandle = acqHandle;
    win.acquireTimeline = acqTl;
    win.syncobjSurface = surf;
    win.nextAcquirePoint = 0;
#else
    (void)win;
    (void)waitPendingReleases;
#endif
}

bool WaylandBackend::ensureEntryReleaseTimeline(HostOutputWindow& win, DmabufBufferEntry& entry)
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    if (entry.releaseTimeline && entry.releaseSyncobjHandle != 0) {
        return true;
    }
    if (!m_syncobjManager || win.drmFd < 0) {
        return false;
    }
    std::uint32_t relHandle = 0;
    if (drmSyncobjCreate(win.drmFd, 0, &relHandle) != 0) {
        return false;
    }
    int relFd = -1;
    if (drmSyncobjHandleToFD(win.drmFd, relHandle, &relFd) != 0 || relFd < 0) {
        drmSyncobjDestroy(win.drmFd, relHandle);
        return false;
    }
    auto* relTl = wp_linux_drm_syncobj_manager_v1_import_timeline(m_syncobjManager, relFd);
    ::close(relFd);
    if (!relTl) {
        drmSyncobjDestroy(win.drmFd, relHandle);
        return false;
    }
    entry.releaseSyncobjHandle = relHandle;
    entry.releaseTimeline = relTl;
    entry.nextReleasePoint = 0;
    return true;
#else
    (void)win;
    (void)entry;
    return false;
#endif
}

void WaylandBackend::destroyEntrySyncobj(HostOutputWindow& win, DmabufBufferEntry& entry)
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    if (entry.releaseTimeline) {
        wp_linux_drm_syncobj_timeline_v1_destroy(entry.releaseTimeline);
        entry.releaseTimeline = nullptr;
    }
    if (win.drmFd >= 0 && entry.releaseSyncobjHandle != 0) {
        drmSyncobjDestroy(win.drmFd, entry.releaseSyncobjHandle);
    }
    entry.releaseSyncobjHandle = 0;
    entry.nextReleasePoint = 0;
    entry.releasePoint = 0;
#else
    (void)win;
    (void)entry;
#endif
}

void WaylandBackend::destroyWindowSyncobj(HostOutputWindow& win, bool waitPendingReleases)
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    for (auto& entry : win.dmabufBuffers) {
        if (!entry) {
            continue;
        }
        if (waitPendingReleases && entry->busy && entry->releasePoint > 0 && win.drmFd >= 0
            && entry->releaseSyncobjHandle != 0) {
            std::uint32_t handle = entry->releaseSyncobjHandle;
            std::uint64_t point = entry->releasePoint;
            struct timespec ts{};
            ::clock_gettime(CLOCK_MONOTONIC, &ts);
            const std::int64_t absTimeoutNs =
                static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec + 1'000'000'000LL;
            (void)drmSyncobjTimelineWait(win.drmFd, &handle, &point, 1, absTimeoutNs,
                                         DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr);
        }
        const bool hadExplicitRelease = (entry->releasePoint > 0);
        destroyEntrySyncobj(win, *entry);
        if (waitPendingReleases && hadExplicitRelease) {
            entry->busy = false;
        }
    }
    if (win.syncobjSurface) {
        wp_linux_drm_syncobj_surface_v1_destroy(win.syncobjSurface);
        win.syncobjSurface = nullptr;
    }
    if (win.acquireTimeline) {
        wp_linux_drm_syncobj_timeline_v1_destroy(win.acquireTimeline);
        win.acquireTimeline = nullptr;
    }
    if (win.drmFd >= 0) {
        if (win.acquireSyncobjHandle != 0) {
            drmSyncobjDestroy(win.drmFd, win.acquireSyncobjHandle);
            win.acquireSyncobjHandle = 0;
        }
        ::close(win.drmFd);
        win.drmFd = -1;
    }
    win.nextAcquirePoint = 0;
#else
    (void)win;
    (void)waitPendingReleases;
#endif
}

bool WaylandBackend::isEntryBusy(const HostOutputWindow& win, const DmabufBufferEntry& entry) noexcept
{
    if (!entry.busy) {
        return false;
    }
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    if (entry.releasePoint > 0 && win.drmFd >= 0 && entry.releaseSyncobjHandle != 0) {
        std::uint32_t handle = entry.releaseSyncobjHandle;
        std::uint64_t point = entry.releasePoint;
        if (drmSyncobjTimelineWait(win.drmFd, &handle, &point, 1, /*timeout_nsec=*/0, /*flags=*/0, nullptr) == 0) {
            entry.releasePoint = 0;
            entry.busy = false;
            return false;
        }
    }
#else
    (void)win;
#endif
    return true;
}

void WaylandBackend::releaseHostPressedKeys()
{
    if (m_hostPressedKeys.empty()) {
        return;
    }
    if (!m_stopping && m_compositor) {
        m_compositor->input().clearKeybindRepeat();
        m_compositor->input().clearPendingReleaseBinds();
        for (const std::uint32_t key : m_hostPressedKeys) {
            m_compositor->injectKey(0, key, false);
        }
        m_compositor->display().flushClients();
    }
    m_hostPressedKeys.clear();
}

void WaylandBackend::releaseHostPressedButtons()
{
    if (m_hostPressedButtons.empty()) {
        return;
    }
    if (!m_stopping && m_compositor) {
        m_compositor->input().clearPendingReleaseBinds();
        for (const std::uint32_t btn : m_hostPressedButtons) {
            m_compositor->injectPointerButton(0, btn, false);
        }
        m_compositor->injectPointerFrame();
        m_compositor->display().flushClients();
    }
    m_hostPressedButtons.clear();
}

void WaylandBackend::resetHostCursorCache() noexcept
{
    m_hasLastHostCursor = false;
    m_lastHostCursorHidden = false;
    m_lastHostCursorShape = 0;
    m_lastHostCursorSerial = 0;
}

void WaylandBackend::destroyHostSeat()
{
    releaseHostPressedKeys();
    releaseHostPressedButtons();
    for (auto& win : m_windows) {
        if (win) {
            destroyHostShortcutsInhibitor(*win);
        }
    }
    destroyHostPointerConstraint();
    destroyHostRelativePointer();
    destroyHostDataDevice();
    if (m_hostCursorShapeDevice) {
        wp_cursor_shape_device_v1_destroy(m_hostCursorShapeDevice);
        m_hostCursorShapeDevice = nullptr;
    }
    if (m_hostPointer) {
        if (wl_pointer_get_version(m_hostPointer) >= WL_POINTER_RELEASE_SINCE_VERSION) {
            wl_pointer_release(m_hostPointer);
        } else {
            wl_pointer_destroy(m_hostPointer);
        }
        m_hostPointer = nullptr;
    }
    if (m_hostKeyboard) {
        if (wl_keyboard_get_version(m_hostKeyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
            wl_keyboard_release(m_hostKeyboard);
        } else {
            wl_keyboard_destroy(m_hostKeyboard);
        }
        m_hostKeyboard = nullptr;
    }
    destroyHostTouch();
    if (m_hostSeat) {
        if (wl_seat_get_version(m_hostSeat) >= WL_SEAT_RELEASE_SINCE_VERSION) {
            wl_seat_release(m_hostSeat);
        } else {
            wl_seat_destroy(m_hostSeat);
        }
        m_hostSeat = nullptr;
    }
    m_hostSeatName = 0;
    m_pointerWindow = nullptr;
    m_keyboardWindow = nullptr;
    m_pointerEnterSerial = 0;
    m_lastInputSerial = 0;
    m_pendingNestedClipboardMimes.clear();
    m_hasPendingNestedClipboard = false;
    const bool hadSoftwareCursor = m_softwareCursorActive;
    m_softwareCursorActive = false;
    resetHostCursorCache();
    if (hadSoftwareCursor && m_compositor) {
        m_compositor->damageAllOutputs();
    }
}

void WaylandBackend::destroyHostTouch()
{
    m_hostTouchPoints.clear();
    if (m_hostTouch) {
        if (wl_touch_get_version(m_hostTouch) >= WL_TOUCH_RELEASE_SINCE_VERSION) {
            wl_touch_release(m_hostTouch);
        } else {
            wl_touch_destroy(m_hostTouch);
        }
        m_hostTouch = nullptr;
    }
    if (!m_stopping && m_compositor) {
        m_compositor->setHostTouchCapability(false);
        m_compositor->display().flushClients();
    }
}

void WaylandBackend::attachHostCursorShapeDevice()
{
    if (m_hostCursorShapeDevice || !m_hostCursorShapeMgr || !m_hostPointer) {
        return;
    }
    m_hostCursorShapeDevice = wp_cursor_shape_manager_v1_get_pointer(m_hostCursorShapeMgr, m_hostPointer);
    if (m_hostCursorShapeDevice && m_pointerWindow && m_compositor) {
        resetHostCursorCache();
        onCursorChanged(m_compositor->effectiveCursorState());
    }
}

void WaylandBackend::attachHostShortcutsInhibitor(HostOutputWindow& win)
{
    if (win.shortcutsInhibitor || !m_shortcutsInhibitMgr || !m_hostSeat || !win.surface) {
        return;
    }
    win.shortcutsInhibitor =
        zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(m_shortcutsInhibitMgr, win.surface, m_hostSeat);
    if (win.shortcutsInhibitor) {
        zwp_keyboard_shortcuts_inhibitor_v1_add_listener(win.shortcutsInhibitor,
                                                         &WaylandBackendListeners::kShortcutsInhibitorListener, &win);
    }
}

void WaylandBackend::destroyHostShortcutsInhibitor(HostOutputWindow& win)
{
    if (win.shortcutsInhibitor) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(win.shortcutsInhibitor);
        win.shortcutsInhibitor = nullptr;
    }
    win.shortcutsInhibited = false;
}

void WaylandBackend::attachHostRelativePointer()
{
    if (m_hostRelativePointer || !m_relativePointerMgr || !m_hostPointer) {
        return;
    }
    m_hostRelativePointer = zwp_relative_pointer_manager_v1_get_relative_pointer(m_relativePointerMgr, m_hostPointer);
    if (m_hostRelativePointer) {
        zwp_relative_pointer_v1_add_listener(m_hostRelativePointer, &WaylandBackendListeners::kRelativePointerListener,
                                             this);
    }
}

void WaylandBackend::destroyHostRelativePointer()
{
    if (m_hostRelativePointer) {
        zwp_relative_pointer_v1_destroy(m_hostRelativePointer);
        m_hostRelativePointer = nullptr;
    }
    m_pendingRelDx = 0.0;
    m_pendingRelDy = 0.0;
    m_pendingRelUnaccelX = 0.0;
    m_pendingRelUnaccelY = 0.0;
    m_pendingRelTimeUsec = 0;
    m_hasPendingRelUnaccel = false;
    m_hadPointerMotionInFrame = false;
}

void WaylandBackend::destroyHostPointerConstraint()
{
    if (m_hostLockedPointer) {
        zwp_locked_pointer_v1_destroy(m_hostLockedPointer);
        m_hostLockedPointer = nullptr;
    }
    if (m_hostConfinedPointer) {
        zwp_confined_pointer_v1_destroy(m_hostConfinedPointer);
        m_hostConfinedPointer = nullptr;
    }
    m_hostConstraintWindow = nullptr;
    m_hostPointerLocked = false;
    m_hostPointerConfined = false;
}

void WaylandBackend::syncHostPointerConstraint()
{
    if (!m_hostDisplay || !m_pointerConstraintsMgr || !m_hostPointer || !m_pointerWindow || !m_pointerWindow->surface
        || m_desiredHostConstraint == HostPointerConstraint::None) {
        const bool hadAny = (m_hostLockedPointer != nullptr || m_hostConfinedPointer != nullptr);
        destroyHostPointerConstraint();
        if (hadAny && m_hostDisplay) {
            (void)flushHostDisplay(m_hostDisplay);
        }
        return;
    }

    const bool wantLock = (m_desiredHostConstraint == HostPointerConstraint::Locked);
    if (m_hostConstraintWindow == m_pointerWindow
        && ((wantLock && m_hostLockedPointer != nullptr) || (!wantLock && m_hostConfinedPointer != nullptr))) {
        return;
    }

    destroyHostPointerConstraint();
    if (wantLock) {
        m_hostLockedPointer =
            zwp_pointer_constraints_v1_lock_pointer(m_pointerConstraintsMgr, m_pointerWindow->surface, m_hostPointer,
                                                    nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        if (m_hostLockedPointer) {
            m_hostConstraintWindow = m_pointerWindow;
            zwp_locked_pointer_v1_add_listener(m_hostLockedPointer, &WaylandBackendListeners::kLockedPointerListener,
                                               this);
        }
    } else {
        m_hostConfinedPointer =
            zwp_pointer_constraints_v1_confine_pointer(m_pointerConstraintsMgr, m_pointerWindow->surface, m_hostPointer,
                                                       nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        if (m_hostConfinedPointer) {
            m_hostConstraintWindow = m_pointerWindow;
            zwp_confined_pointer_v1_add_listener(m_hostConfinedPointer,
                                                 &WaylandBackendListeners::kConfinedPointerListener, this);
        }
    }
    (void)flushHostDisplay(m_hostDisplay);
}

void WaylandBackend::destroyHostDataOffer(HostDataOffer* offer)
{
    if (!offer) {
        return;
    }
    if (m_hostSelectionOffer == offer) {
        m_hostSelectionOffer = nullptr;
    }
    if (offer->offer) {
        wl_data_offer_destroy(offer->offer);
        offer->offer = nullptr;
    }
    m_hostDataOffers.erase(std::remove_if(m_hostDataOffers.begin(), m_hostDataOffers.end(),
                                          [offer](const std::unique_ptr<HostDataOffer>& entry) {
                                              return entry.get() == offer;
                                          }),
                           m_hostDataOffers.end());
}

void WaylandBackend::destroyHostDataSource()
{
    if (m_hostDataSource) {
        wl_data_source_destroy(m_hostDataSource);
        m_hostDataSource = nullptr;
    }
}

void WaylandBackend::attachHostDataDevice()
{
    if (m_hostDataDevice || !m_hostDataDeviceMgr || !m_hostSeat) {
        return;
    }
    m_hostDataDevice = wl_data_device_manager_get_data_device(m_hostDataDeviceMgr, m_hostSeat);
    if (m_hostDataDevice) {
        wl_data_device_add_listener(m_hostDataDevice, &WaylandBackendListeners::kDataDeviceListener, this);
    }
}

void WaylandBackend::destroyHostDataDevice()
{
    destroyHostDataSource();
    m_hostSelectionOffer = nullptr;
    for (auto& entry : m_hostDataOffers) {
        if (entry && entry->offer) {
            wl_data_offer_destroy(entry->offer);
            entry->offer = nullptr;
        }
    }
    m_hostDataOffers.clear();
    if (m_hostDataDevice) {
        if (wl_data_device_get_version(m_hostDataDevice) >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION) {
            wl_data_device_release(m_hostDataDevice);
        } else {
            wl_data_device_destroy(m_hostDataDevice);
        }
        m_hostDataDevice = nullptr;
    }
    if (!m_stopping && m_compositor) {
        m_compositor->dataDevice().clearHostClipboardSelection();
    }
}

void WaylandBackend::publishNestedClipboardToHost(std::span<const std::string> mimeTypes)
{
    if (m_stopping || !m_hostDisplay || !m_hostDataDeviceMgr || !m_hostDataDevice) {
        return;
    }
    if (mimeTypes.empty()) {
        m_hasPendingNestedClipboard = false;
        m_pendingNestedClipboardMimes.clear();
        destroyHostDataSource();
        if (m_keyboardWindow && m_lastInputSerial != 0) {
            wl_data_device_set_selection(m_hostDataDevice, nullptr, m_lastInputSerial);
            (void)flushHostDisplay(m_hostDisplay);
        }
        return;
    }
    if (!m_keyboardWindow || m_lastInputSerial == 0) {
        m_pendingNestedClipboardMimes.assign(mimeTypes.begin(), mimeTypes.end());
        m_hasPendingNestedClipboard = true;
        return;
    }
    m_hasPendingNestedClipboard = false;
    m_pendingNestedClipboardMimes.clear();

    destroyHostDataSource();

    m_hostDataSource = wl_data_device_manager_create_data_source(m_hostDataDeviceMgr);
    if (!m_hostDataSource) {
        return;
    }
    wl_data_source_add_listener(m_hostDataSource, &WaylandBackendListeners::kDataSourceListener, this);
    for (const std::string& mime : mimeTypes) {
        if (!mime.empty()) {
            wl_data_source_offer(m_hostDataSource, mime.c_str());
        }
    }
    wl_data_device_set_selection(m_hostDataDevice, m_hostDataSource, m_lastInputSerial);
    (void)flushHostDisplay(m_hostDisplay);
}

void WaylandBackend::receiveHostClipboardToFd(std::string_view mimeType, int writeFd)
{
    ScopedFd fdGuard(writeFd);
    if (fdGuard.fd < 0 || !m_hostDisplay || !m_hostSelectionOffer || !m_hostSelectionOffer->offer || mimeType.empty()) {
        return;
    }
    const std::string mimeStr(mimeType);
    wl_data_offer_receive(m_hostSelectionOffer->offer, mimeStr.c_str(), fdGuard.fd);
    (void)flushHostDisplay(m_hostDisplay);
}

void WaylandBackend::onNestedClipboardChangedHook(void* userData, std::span<const std::string> mimeTypes)
{
    if (auto* self = static_cast<WaylandBackend*>(userData)) {
        self->publishNestedClipboardToHost(mimeTypes);
    }
}

void WaylandBackend::onReceiveHostClipboardHook(void* userData, std::string_view mimeType, int writeFd)
{
    if (auto* self = static_cast<WaylandBackend*>(userData)) {
        self->receiveHostClipboardToFd(mimeType, writeFd);
    } else if (writeFd >= 0) {
        ::close(writeFd);
    }
}

void WaylandBackend::disconnectHost()
{
    for (auto& win : m_windows) {
        if (win) {
            destroyHostWindow(*win);
        }
    }
    m_windows.clear();

    destroyHostSeat();
    if (m_hostDataDeviceMgr) {
        wl_data_device_manager_destroy(m_hostDataDeviceMgr);
        m_hostDataDeviceMgr = nullptr;
    }
    m_hostDataDeviceMgrName = 0;
    if (m_relativePointerMgr) {
        zwp_relative_pointer_manager_v1_destroy(m_relativePointerMgr);
        m_relativePointerMgr = nullptr;
    }
    m_relativePointerMgrName = 0;
    if (m_pointerConstraintsMgr) {
        zwp_pointer_constraints_v1_destroy(m_pointerConstraintsMgr);
        m_pointerConstraintsMgr = nullptr;
    }
    m_pointerConstraintsMgrName = 0;
    if (m_shortcutsInhibitMgr) {
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(m_shortcutsInhibitMgr);
        m_shortcutsInhibitMgr = nullptr;
    }
    m_shortcutsInhibitMgrName = 0;
    if (m_hostCursorShapeMgr) {
        wp_cursor_shape_manager_v1_destroy(m_hostCursorShapeMgr);
        m_hostCursorShapeMgr = nullptr;
    }
    m_hostCursorShapeMgrName = 0;

    destroyFeedbackState(m_defaultDmabufFeedback);
    m_v3DmabufFormats.clear();

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    if (m_syncobjManager) {
        wp_linux_drm_syncobj_manager_v1_destroy(m_syncobjManager);
        m_syncobjManager = nullptr;
    }
    m_syncobjManagerName = 0;
#endif
    if (m_linuxDmabuf) {
        zwp_linux_dmabuf_v1_destroy(m_linuxDmabuf);
        m_linuxDmabuf = nullptr;
    }
    if (m_viewporter) {
        wp_viewporter_destroy(m_viewporter);
        m_viewporter = nullptr;
    }
    if (m_fractionalScaleMgr) {
        wp_fractional_scale_manager_v1_destroy(m_fractionalScaleMgr);
        m_fractionalScaleMgr = nullptr;
    }
    if (m_presentation) {
        wp_presentation_destroy(m_presentation);
        m_presentation = nullptr;
    }
    if (m_decoManager) {
        zxdg_decoration_manager_v1_destroy(m_decoManager);
        m_decoManager = nullptr;
    }
    if (m_xdgWmBase) {
        xdg_wm_base_destroy(m_xdgWmBase);
        m_xdgWmBase = nullptr;
    }
    if (m_wlShm) {
        if (wl_shm_get_version(m_wlShm) >= WL_SHM_RELEASE_SINCE_VERSION) {
            wl_shm_release(m_wlShm);
        } else {
            wl_shm_destroy(m_wlShm);
        }
        m_wlShm = nullptr;
    }
    if (m_wlCompositor) {
        wl_compositor_destroy(m_wlCompositor);
        m_wlCompositor = nullptr;
    }
    if (m_registry) {
        wl_registry_destroy(m_registry);
        m_registry = nullptr;
    }
    if (m_hostDisplay) {
        wl_display_disconnect(m_hostDisplay);
        m_hostDisplay = nullptr;
    }
    m_decoManagerName = 0;
    m_presentationName = 0;
    m_fractionalScaleMgrName = 0;
    m_viewporterName = 0;
    m_linuxDmabufName = 0;
}

bool WaylandBackend::start(Compositor& compositor)
{
    if (m_hostDisplay || !m_windows.empty()) {
        stop(compositor);
    }
    m_compositor = &compositor;
    m_stopping = false;
    m_framesPresented = 0;
    m_dmabufFramesPresented = 0;
    m_shmFramesPresented = 0;
    m_desiredHostConstraint = HostPointerConstraint::None;

    const char* displayArg = m_hostDisplayName.empty() ? nullptr : m_hostDisplayName.c_str();
    m_hostDisplay = wl_display_connect(displayArg);
    if (!m_hostDisplay) {
        m_compositor = nullptr;
        return false;
    }

    HostClipboardHooks clipboardHooks{};
    clipboardHooks.userData = this;
    clipboardHooks.onNestedClipboardChanged = &WaylandBackend::onNestedClipboardChangedHook;
    clipboardHooks.onReceiveHostClipboard = &WaylandBackend::onReceiveHostClipboardHook;
    compositor.dataDevice().setHostClipboardHooks(clipboardHooks);

    m_registry = wl_display_get_registry(m_hostDisplay);
    if (!m_registry) {
        stop(compositor);
        return false;
    }
    wl_registry_add_listener(m_registry, &WaylandBackendListeners::kRegistryListener, this);
    if (wl_display_roundtrip(m_hostDisplay) < 0) {
        stop(compositor);
        return false;
    }

    if (!m_wlCompositor || !m_wlShm || !m_xdgWmBase) {
        stop(compositor);
        return false;
    }

    std::vector<OutputSpec> specs = m_initialSpecs;
    if (specs.empty()) {
        OutputSpec def;
        def.name = "WL-1";
        def.width = 1280;
        def.height = 720;
        def.refreshMilliHz = 60000;
        def.x = 0;
        def.y = 0;
        def.scale = 1.0;
        specs.push_back(std::move(def));
    }

    std::int32_t nextX = 0;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        OutputSpec spec = specs[i];
        if (spec.name.empty()) {
            spec.name = "WL-" + std::to_string(i + 1);
        }
        if (!spec.hasExplicitPosition && i > 0) {
            spec.x = nextX;
        }
        const double scale = (std::isfinite(spec.scale) && spec.scale > 0.0) ? spec.scale : 1.0;
        const std::int32_t logicalW = clampPixelDim(static_cast<double>(spec.width) / scale);
        nextX = spec.x + logicalW;

        if (!createHostWindow(spec, spec.hasExplicitScale)) {
            stop(compositor);
            return false;
        }
    }

    // Roundtrip so the host delivers initial xdg_surface.configure, preferred_scale,
    // and zwp_linux_dmabuf_v1 feedback / modifier events before start() returns.
    if (wl_display_roundtrip(m_hostDisplay) < 0) {
        stop(compositor);
        return false;
    }
    if (!flushHostDisplay(m_hostDisplay)) {
        stop(compositor);
        return false;
    }
    return true;
}

void WaylandBackend::stop(Compositor& compositor)
{
    m_stopping = true;
    compositor.dataDevice().setHostClipboardHooks(HostClipboardHooks{});
    compositor.dataDevice().clearHostClipboardSelection();
    m_desiredHostConstraint = HostPointerConstraint::None;

    std::vector<OutputId> outputIds;
    outputIds.reserve(m_windows.size());
    for (auto& win : m_windows) {
        if (win && win->outputId.isValid()) {
            outputIds.push_back(win->outputId);
        }
    }

    disconnectHost();

    for (const OutputId oid : outputIds) {
        compositor.removeOutput(oid);
    }

    m_compositor = nullptr;
}

int WaylandBackend::eventFd() const noexcept
{
    return m_hostDisplay ? wl_display_get_fd(m_hostDisplay) : -1;
}

bool WaylandBackend::dispatchEvents()
{
    if (!m_hostDisplay) {
        return false;
    }

    while (wl_display_prepare_read(m_hostDisplay) != 0) {
        if (wl_display_dispatch_pending(m_hostDisplay) < 0) {
            return false;
        }
    }

    struct pollfd pfd{};
    pfd.fd = wl_display_get_fd(m_hostDisplay);
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 0);
    if (ready < 0) {
        wl_display_cancel_read(m_hostDisplay);
        return errno == EINTR;
    }
    if (ready > 0 && (pfd.revents & POLLNVAL) != 0) {
        wl_display_cancel_read(m_hostDisplay);
        return false;
    }
    if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        if (wl_display_read_events(m_hostDisplay) < 0) {
            return false;
        }
    } else {
        wl_display_cancel_read(m_hostDisplay);
    }

    if (wl_display_dispatch_pending(m_hostDisplay) < 0) {
        return false;
    }
    const bool quitRequested = processPendingCloses();
    if (m_hostDisplay) {
        if (!flushHostDisplay(m_hostDisplay) || wl_display_get_error(m_hostDisplay) != 0) {
            return false;
        }
    }
    if (quitRequested && m_quitCallback) {
        auto* const fn = m_quitCallback;
        void* const ud = m_quitUserData;
        fn(ud);
    }
    return true;
}

bool WaylandBackend::supportsDmabufPresent() const noexcept
{
    if (m_forceShmPresent || !m_linuxDmabuf) {
        return false;
    }
    if (!m_defaultDmabufFeedback.activeFormats.empty() || !m_v3DmabufFormats.empty()) {
        return true;
    }
    for (const auto& win : m_windows) {
        if (win && !win->surfaceFeedback.activeFormats.empty()) {
            return true;
        }
    }
    return false;
}

bool WaylandBackend::needsReadbackPresent() const noexcept
{
    return !supportsDmabufPresent();
}

bool WaylandBackend::hasExplicitSyncobj() const noexcept
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    for (const auto& win : m_windows) {
        if (win && win->syncobjSurface != nullptr) {
            return true;
        }
    }
#endif
    return false;
}

std::vector<DrmFormatModifier> WaylandBackend::preferredDmabufFormats(OutputId outputId) const
{
    if (const HostOutputWindow* win = findWindow(outputId)) {
        if (!win->surfaceFeedback.activeFormats.empty()) {
            return win->surfaceFeedback.activeFormats;
        }
    }
    if (!m_defaultDmabufFeedback.activeFormats.empty()) {
        return m_defaultDmabufFeedback.activeFormats;
    }
    return m_v3DmabufFormats;
}

bool WaylandBackend::isDmabufBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept
{
    const HostOutputWindow* win = findWindow(outputId);
    if (!win || bufferKey == 0) {
        return false;
    }
    for (const auto& entry : win->dmabufBuffers) {
        if (entry && entry->bufferKey == bufferKey) {
            return isEntryBusy(*win, *entry);
        }
    }
    return false;
}

void WaylandBackend::waitForDmabufRelease(OutputId outputId, std::uint64_t bufferKey)
{
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    HostOutputWindow* win = findWindow(outputId);
    if (!win || win->drmFd < 0 || bufferKey == 0) {
        return;
    }
    for (auto& entry : win->dmabufBuffers) {
        if (entry && entry->bufferKey == bufferKey && entry->releasePoint > 0 && entry->releaseSyncobjHandle != 0) {
            std::uint64_t point = entry->releasePoint;
            if (drmSyncobjTimelineWait(win->drmFd, &entry->releaseSyncobjHandle, &point, 1, /*timeout_nsec=*/0,
                                       /*flags=*/0, nullptr)
                == 0) {
                entry->releasePoint = 0;
                entry->busy = false;
                return;
            }
            struct timespec ts{};
            ::clock_gettime(CLOCK_MONOTONIC, &ts);
            const std::int64_t absTimeoutNs =
                static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec + 1'000'000'000LL;
            if (drmSyncobjTimelineWait(win->drmFd, &entry->releaseSyncobjHandle, &point, 1, absTimeoutNs,
                                       DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr)
                == 0) {
                entry->releasePoint = 0;
                entry->busy = false;
                ++m_hostBufferWaits.released;
            } else {
                ++m_hostBufferWaits.timedOut;
            }
            return;
        }
    }
#else
    (void)outputId;
    (void)bufferKey;
#endif
}

void WaylandBackend::retireDmabufBuffer(OutputId outputId, std::uint64_t bufferKey)
{
    HostOutputWindow* win = findWindow(outputId);
    if (!win || bufferKey == 0) {
        return;
    }
    auto& list = win->dmabufBuffers;
    for (auto it = list.begin(); it != list.end();) {
        if (*it && (*it)->bufferKey == bufferKey) {
            destroyEntrySyncobj(*win, *(*it));
            if ((*it)->buffer) {
                wl_buffer_destroy((*it)->buffer);
                (*it)->buffer = nullptr;
            }
            it = list.erase(it);
        } else {
            ++it;
        }
    }
    if (m_hostDisplay) {
        (void)flushHostDisplay(m_hostDisplay);
    }
}

bool WaylandBackend::canPresentOutput(OutputId outputId) const noexcept
{
    const HostOutputWindow* win = findWindow(outputId);
    if (!win || !win->configured || win->pendingClose) {
        return false;
    }
    if (win->framePending) {
        return false;
    }
    if (supportsDmabufPresent()) {
        return true;
    }
    for (const ShmSlot& slot : win->slots) {
        if (!slot.busy) {
            return true;
        }
    }
    return false;
}

void WaylandBackend::applySurfaceScaleAndDamage(HostOutputWindow& win, std::int32_t width, std::int32_t height,
                                                bool forceFullDamage, const OutputDamageRing::DamageList& damagePx)
{
    const double scale = (std::isfinite(win.effectiveScale) && win.effectiveScale > 0.0) ? win.effectiveScale : 1.0;
    const std::int32_t expectedPxW = clampPixelDim(static_cast<double>(win.currentLogicalW) * scale);
    const std::int32_t expectedPxH = clampPixelDim(static_cast<double>(win.currentLogicalH) * scale);
    std::int32_t logicalW = (width == expectedPxW && height == expectedPxH && win.currentLogicalW > 0)
        ? win.currentLogicalW
        : clampPixelDim(static_cast<double>(width) / scale);
    std::int32_t logicalH = (width == expectedPxW && height == expectedPxH && win.currentLogicalH > 0)
        ? win.currentLogicalH
        : clampPixelDim(static_cast<double>(height) / scale);

    if (win.viewport) {
        wp_viewport_set_destination(win.viewport, logicalW, logicalH);
    } else if (wl_surface_get_version(win.surface) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) {
        const std::int32_t intScale = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(scale)));
        const std::int32_t appliedScale = ((width % intScale) == 0 && (height % intScale) == 0) ? intScale : 1;
        wl_surface_set_buffer_scale(win.surface, appliedScale);
        logicalW = width / appliedScale;
        logicalH = height / appliedScale;
    } else {
        logicalW = width;
        logicalH = height;
    }

    const bool damageBufferSupported = wl_surface_get_version(win.surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION;
    if (forceFullDamage || win.needsFullDamage || damagePx.isEmpty()) {
        if (damageBufferSupported) {
            wl_surface_damage_buffer(win.surface, 0, 0, width, height);
        } else {
            wl_surface_damage(win.surface, 0, 0, logicalW, logicalH);
        }
    } else {
        for (std::size_t i = 0; i < damagePx.size(); ++i) {
            const RectI& r = damagePx[i];
            if (damageBufferSupported) {
                wl_surface_damage_buffer(win.surface, r.x, r.y, r.width, r.height);
            } else {
                wl_surface_damage(win.surface, 0, 0, logicalW, logicalH);
                break;
            }
        }
    }
}

void WaylandBackend::commitPresentedSurface(HostOutputWindow& win)
{
    if (win.frameCallback) {
        wl_callback_destroy(win.frameCallback);
        win.frameCallback = nullptr;
        win.framePending = false;
    }
    win.frameCallback = wl_surface_frame(win.surface);
    if (win.frameCallback) {
        wl_callback_add_listener(win.frameCallback, &WaylandBackendListeners::kFrameCallbackListener, &win);
        win.framePending = true;
    }

    if (m_presentation) {
        if (struct wp_presentation_feedback* fb = wp_presentation_feedback(m_presentation, win.surface)) {
            auto rec = std::make_unique<FeedbackRecord>();
            rec->window = &win;
            rec->feedback = fb;
            wp_presentation_feedback_add_listener(fb, &WaylandBackendListeners::kFeedbackListener, rec.get());
            win.activeFeedbacks.push_back(std::move(rec));
        }
    }

    wl_surface_commit(win.surface);
    win.hasPresentedOnce = true;
    win.needsFullDamage = false;
}

bool WaylandBackend::presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                                        const OutputDamageRing::DamageList& damagePx, bool /*allowAsyncFlip*/)
{
    ScopedFd ownedSyncFd(renderDoneSyncFd);
    if (m_forceShmPresent || !m_hostDisplay || !m_linuxDmabuf || buffer.bufferKey == 0 || buffer.width <= 0
        || buffer.height <= 0 || buffer.planeCount == 0 || buffer.planeCount > 4) {
        return false;
    }

    HostOutputWindow* const win = findWindow(outputId);
    if (!win || !win->surface || !win->configured || win->pendingClose) {
        return false;
    }

    DmabufBufferEntry* entry = nullptr;
    for (auto& existing : win->dmabufBuffers) {
        if (existing && existing->bufferKey == buffer.bufferKey) {
            entry = existing.get();
            break;
        }
    }

    bool createdNow = false;
    if (!entry) {
        zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(m_linuxDmabuf);
        if (!params) {
            win->needsFullDamage = true;
            return false;
        }
        const std::uint32_t modHi = static_cast<std::uint32_t>(buffer.modifier >> 32);
        const std::uint32_t modLo = static_cast<std::uint32_t>(buffer.modifier & 0xFFFFFFFFu);
        for (std::uint32_t p = 0; p < buffer.planeCount; ++p) {
            const DmabufPlane& plane = buffer.planes[p];
            if (plane.fd < 0 || plane.stride == 0) {
                zwp_linux_buffer_params_v1_destroy(params);
                win->needsFullDamage = true;
                return false;
            }
            zwp_linux_buffer_params_v1_add(params, plane.fd, p, plane.offset, plane.stride, modHi, modLo);
        }
        wl_buffer* wlBuf =
            zwp_linux_buffer_params_v1_create_immed(params, buffer.width, buffer.height, buffer.drmFormat, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        if (!wlBuf) {
            win->needsFullDamage = true;
            return false;
        }

        auto ownedEntry = std::make_unique<DmabufBufferEntry>();
        ownedEntry->window = win;
        ownedEntry->bufferKey = buffer.bufferKey;
        ownedEntry->buffer = wlBuf;
        ownedEntry->busy = false;
        ownedEntry->hasCommittedOnce = false;
        wl_buffer_add_listener(wlBuf, &WaylandBackendListeners::kDmabufBufferListener, ownedEntry.get());
        entry = ownedEntry.get();
        win->dmabufBuffers.push_back(std::move(ownedEntry));
        createdNow = true;
    }

    if (isEntryBusy(*win, *entry) || !entry->buffer) {
        win->needsFullDamage = true;
        return false;
    }

    bool usedExplicitSync = false;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    initWindowSyncobj(*win);
    if (win->syncobjSurface && win->acquireTimeline && win->drmFd >= 0) {
        bool explicitOk = ensureEntryReleaseTimeline(*win, *entry);
        std::uint64_t acqPoint = 0;
        std::uint64_t relPoint = 0;
        if (explicitOk) {
            acqPoint = ++win->nextAcquirePoint;
            if (ownedSyncFd.fd >= 0) {
                std::uint32_t tmpHandle = 0;
                if (drmSyncobjCreate(win->drmFd, 0, &tmpHandle) == 0) {
                    explicitOk = (drmSyncobjImportSyncFile(win->drmFd, tmpHandle, ownedSyncFd.fd) == 0)
                        && (drmSyncobjTransfer(win->drmFd, win->acquireSyncobjHandle, acqPoint, tmpHandle, 0, 0) == 0);
                    drmSyncobjDestroy(win->drmFd, tmpHandle);
                } else {
                    explicitOk = false;
                }
            } else {
                // Rendering already completed via fence wait; signal acquire point immediately.
                explicitOk = (drmSyncobjTimelineSignal(win->drmFd, &win->acquireSyncobjHandle, &acqPoint, 1) == 0);
            }
        }
        if (explicitOk) {
            relPoint = ++entry->nextReleasePoint;
            const std::uint32_t acqHi = static_cast<std::uint32_t>(acqPoint >> 32);
            const std::uint32_t acqLo = static_cast<std::uint32_t>(acqPoint & 0xFFFFFFFFu);
            const std::uint32_t relHi = static_cast<std::uint32_t>(relPoint >> 32);
            const std::uint32_t relLo = static_cast<std::uint32_t>(relPoint & 0xFFFFFFFFu);
            wp_linux_drm_syncobj_surface_v1_set_acquire_point(win->syncobjSurface, win->acquireTimeline, acqHi, acqLo);
            wp_linux_drm_syncobj_surface_v1_set_release_point(win->syncobjSurface, entry->releaseTimeline, relHi,
                                                              relLo);
            entry->releasePoint = relPoint;
            usedExplicitSync = true;
        } else {
            // Destroy syncobj surface before committing without acquire/release points
            // to avoid protocol no_acquire_point/no_release_point errors.
            destroyWindowSyncobj(*win, /*waitPendingReleases=*/true);
            win->syncobjFailed = true;
        }
    }
#endif

    if (!usedExplicitSync && ownedSyncFd.fd >= 0) {
        // Attach our Vulkan render-done fence as a dma-buf write fence on each
        // distinct plane fd; if the kernel rejects import, wait before committing.
        bool allImported = true;
        for (std::uint32_t p = 0; p < buffer.planeCount; ++p) {
            const int planeFd = buffer.planes[p].fd;
            bool duplicate = false;
            for (std::uint32_t prev = 0; prev < p; ++prev) {
                if (buffer.planes[prev].fd == planeFd) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate && !importDmabufSyncFile(planeFd, ownedSyncFd.fd, /*writeFence=*/true)) {
                allImported = false;
                break;
            }
        }
        if (!allImported) {
            (void)waitSyncFile(ownedSyncFd.fd, 1000);
        }
    }

    wl_surface_attach(win->surface, entry->buffer, 0, 0);
    entry->busy = true;
    applySurfaceScaleAndDamage(*win, buffer.width, buffer.height, createdNow || !entry->hasCommittedOnce, damagePx);
    entry->hasCommittedOnce = true;

    commitPresentedSurface(*win);
    if (!flushHostDisplay(m_hostDisplay)) {
        win->needsFullDamage = true;
        return false;
    }
    ++m_framesPresented;
    ++m_dmabufFramesPresented;
    return true;
}

bool WaylandBackend::presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width,
                                     std::int32_t height, std::int32_t strideBytes,
                                     const OutputDamageRing::DamageList& damagePx)
{
    if (!m_hostDisplay || !rgbaPremul || width <= 0 || height <= 0
        || static_cast<std::int64_t>(strideBytes) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    HostOutputWindow* const win = findWindow(outputId);
    if (!win || !win->surface || !win->configured || win->pendingClose) {
        return false;
    }

    ShmSlot* chosen = nullptr;
    for (ShmSlot& slot : win->slots) {
        if (!slot.busy) {
            chosen = &slot;
            break;
        }
    }
    if (!chosen) {
        win->needsFullDamage = true;
        return false;
    }

    const bool recreated = (chosen->width != width || chosen->height != height || !chosen->buffer);
    if (!ensureSlotSize(*chosen, width, height)) {
        win->needsFullDamage = true;
        return false;
    }

    // Convert RGBA8888 (premultiplied) -> little-endian WL_SHM_FORMAT_XRGB8888 (B, G, R, 0xFF).
    for (std::int32_t y = 0; y < height; ++y) {
        const std::uint8_t* srcRow = rgbaPremul + static_cast<std::size_t>(y) * static_cast<std::size_t>(strideBytes);
        std::uint8_t* dstRow = chosen->mapped + static_cast<std::size_t>(y) * static_cast<std::size_t>(chosen->stride);
        for (std::int32_t x = 0; x < width; ++x) {
            const std::size_t off = static_cast<std::size_t>(x) * 4;
            dstRow[off + 0] = srcRow[off + 2]; // B
            dstRow[off + 1] = srcRow[off + 1]; // G
            dstRow[off + 2] = srcRow[off + 0]; // R
            dstRow[off + 3] = 0xFFu; // X (opaque)
        }
    }

    // Detach any wp_linux_drm_syncobj_surface_v1 before attaching a wl_shm buffer
    // (linux-drm-syncobj-v1 raises unsupported_buffer on non-dmabuf buffers).
    destroyWindowSyncobj(*win, /*waitPendingReleases=*/true);

    wl_surface_attach(win->surface, chosen->buffer, 0, 0);
    chosen->busy = true;
    applySurfaceScaleAndDamage(*win, width, height, recreated || !chosen->hasCommittedOnce, damagePx);
    chosen->hasCommittedOnce = true;

    commitPresentedSurface(*win);
    if (!flushHostDisplay(m_hostDisplay)) {
        win->needsFullDamage = true;
        return false;
    }
    ++m_framesPresented;
    ++m_shmFramesPresented;
    return true;
}

void WaylandBackend::setQuitCallback(void (*fn)(void*), void* userData)
{
    m_quitCallback = fn;
    m_quitUserData = userData;
}

void WaylandBackend::setFrameReadyCallback(void (*fn)(void*, OutputId), void* userData)
{
    m_frameReadyCallback = fn;
    m_frameReadyUserData = userData;
}

void WaylandBackend::setHostCursorShape(std::uint32_t shape)
{
    if (!m_hostDisplay || !m_hostCursorShapeDevice || !m_pointerWindow) {
        return;
    }
    std::uint32_t maxHostShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT;
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
    if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(m_hostCursorShapeDevice))
        >= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION) {
        maxHostShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE;
    }
#endif
    if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT || shape > maxHostShape) {
        return;
    }
    if (m_hasLastHostCursor && !m_lastHostCursorHidden && m_lastHostCursorSerial == m_pointerEnterSerial
        && m_lastHostCursorShape == shape) {
        return;
    }
    wp_cursor_shape_device_v1_set_shape(m_hostCursorShapeDevice, m_pointerEnterSerial, shape);
    m_hasLastHostCursor = true;
    m_lastHostCursorHidden = false;
    m_lastHostCursorShape = shape;
    m_lastHostCursorSerial = m_pointerEnterSerial;
    (void)flushHostDisplay(m_hostDisplay);
}

void WaylandBackend::setHostPointerConstraint(HostPointerConstraint constraint)
{
    m_desiredHostConstraint = constraint;
    syncHostPointerConstraint();
}

bool WaylandBackend::hasHostShortcutsInhibitor() const noexcept
{
    for (const auto& win : m_windows) {
        if (win && win->shortcutsInhibitor) {
            return true;
        }
    }
    return false;
}

bool WaylandBackend::hasActiveHostShortcutsInhibitor() const noexcept
{
    for (const auto& win : m_windows) {
        if (win && win->shortcutsInhibitor && win->shortcutsInhibited) {
            return true;
        }
    }
    return false;
}

bool WaylandBackend::hasHostRelativePointer() const noexcept
{
    return m_hostRelativePointer != nullptr;
}

bool WaylandBackend::hasHostPointerConstraint() const noexcept
{
    return m_hostLockedPointer != nullptr || m_hostConfinedPointer != nullptr;
}

bool WaylandBackend::isHostPointerLocked() const noexcept
{
    return m_hostPointerLocked;
}

bool WaylandBackend::isHostPointerConfined() const noexcept
{
    return m_hostPointerConfined;
}

bool WaylandBackend::hasHostDataDevice() const noexcept
{
    return m_hostDataDevice != nullptr;
}

bool WaylandBackend::usesHardwareCursor(OutputId /*outputId*/) const noexcept
{
    // The host Wayland compositor displays shape cursors when wp_cursor_shape_manager_v1
    // is available, and hides cursors when hidden or outside nested windows. Fall back to
    // software cursor compositing when a nested client attaches a mapped custom cursor
    // surface or when the host lacks wp_cursor_shape_manager_v1 for a visible cursor.
    return !m_pointerWindow || !m_softwareCursorActive;
}

void WaylandBackend::onCursorChanged(const PointerCursorState& cursor)
{
    bool hasMappedClientSurface = false;
    if (!cursor.hidden && cursor.hasSurface && cursor.surface.isValid() && m_compositor) {
        if (const SurfaceHot* const sh = m_compositor->surfaces().hot(cursor.surface); sh && sh->committed.mapped) {
            hasMappedClientSurface = true;
        }
    }

    const bool shapeCursorWithoutHostProtocol = !cursor.hidden && !cursor.hasSurface && !m_hostCursorShapeDevice;
    const bool wantSoftwareCursor = hasMappedClientSurface || shapeCursorWithoutHostProtocol;
    const bool swModeChanged = (m_softwareCursorActive != wantSoftwareCursor);
    m_softwareCursorActive = wantSoftwareCursor;
    if (swModeChanged && m_compositor) {
        m_compositor->damageAllOutputs();
    }

    if (!m_hostDisplay || !m_pointerWindow || !m_hostPointer) {
        return;
    }

    if (cursor.hidden || cursor.hasSurface || !m_hostCursorShapeDevice) {
        if (!m_hasLastHostCursor || !m_lastHostCursorHidden || m_lastHostCursorSerial != m_pointerEnterSerial) {
            wl_pointer_set_cursor(m_hostPointer, m_pointerEnterSerial, nullptr, 0, 0);
            m_hasLastHostCursor = true;
            m_lastHostCursorHidden = true;
            m_lastHostCursorShape = 0;
            m_lastHostCursorSerial = m_pointerEnterSerial;
            (void)flushHostDisplay(m_hostDisplay);
        }
        return;
    }

    std::uint32_t maxHostShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT;
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
    if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(m_hostCursorShapeDevice))
        >= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION) {
        maxHostShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE;
    }
#endif
    const std::uint32_t shape =
        (cursor.shape >= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT && cursor.shape <= maxHostShape)
        ? cursor.shape
        : std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT};
    setHostCursorShape(shape);
}

WaylandBackend::HostOutputWindow* WaylandBackend::findWindowBySurface(wl_surface* surface) noexcept
{
    if (!surface) {
        return nullptr;
    }
    for (auto& win : m_windows) {
        if (win && win->surface == surface) {
            return win.get();
        }
    }
    return nullptr;
}

WaylandBackend::HostOutputWindow* WaylandBackend::findWindow(OutputId outputId) noexcept
{
    for (auto& win : m_windows) {
        if (win && win->outputId == outputId) {
            return win.get();
        }
    }
    return nullptr;
}

const WaylandBackend::HostOutputWindow* WaylandBackend::findWindow(OutputId outputId) const noexcept
{
    for (const auto& win : m_windows) {
        if (win && win->outputId == outputId) {
            return win.get();
        }
    }
    return nullptr;
}

bool WaylandBackend::createHostWindow(const OutputSpec& spec, bool explicitScale)
{
    auto win = std::make_unique<HostOutputWindow>();
    win->backend = this;
    win->initialSpec = spec;
    win->hasExplicitScale = explicitScale;
    win->effectiveScale = (std::isfinite(spec.scale) && spec.scale > 0.0) ? spec.scale : 1.0;
    win->currentLogicalW = clampPixelDim(static_cast<double>(spec.width) / win->effectiveScale);
    win->currentLogicalH = clampPixelDim(static_cast<double>(spec.height) / win->effectiveScale);

    win->surface = wl_compositor_create_surface(m_wlCompositor);
    if (!win->surface) {
        return false;
    }
    win->xdgSurface = xdg_wm_base_get_xdg_surface(m_xdgWmBase, win->surface);
    if (!win->xdgSurface) {
        destroyHostWindow(*win);
        return false;
    }
    xdg_surface_add_listener(win->xdgSurface, &WaylandBackendListeners::kXdgSurfaceListener, win.get());

    win->toplevel = xdg_surface_get_toplevel(win->xdgSurface);
    if (!win->toplevel) {
        destroyHostWindow(*win);
        return false;
    }
    xdg_toplevel_add_listener(win->toplevel, &WaylandBackendListeners::kToplevelListener, win.get());

    const std::string title = "Phosphor (" + spec.name + ")";
    xdg_toplevel_set_title(win->toplevel, title.c_str());
    xdg_toplevel_set_app_id(win->toplevel, "org.phosphor_works.phosphor");

    if (m_decoManager) {
        win->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(m_decoManager, win->toplevel);
        if (win->decoration) {
            zxdg_toplevel_decoration_v1_add_listener(win->decoration, &WaylandBackendListeners::kDecorationListener,
                                                     win.get());
            zxdg_toplevel_decoration_v1_set_mode(win->decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
    }

    if (m_viewporter) {
        win->viewport = wp_viewporter_get_viewport(m_viewporter, win->surface);
    }
    if (win->viewport && m_fractionalScaleMgr) {
        win->fractionalScale = wp_fractional_scale_manager_v1_get_fractional_scale(m_fractionalScaleMgr, win->surface);
        if (win->fractionalScale) {
            wp_fractional_scale_v1_add_listener(win->fractionalScale,
                                                &WaylandBackendListeners::kFractionalScaleListener, win.get());
        }
    }
    if (!win->viewport) {
        if (wl_surface_get_version(win->surface) < WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) {
            win->effectiveScale = 1.0;
        } else {
            win->effectiveScale = std::max(1.0, std::round(win->effectiveScale));
        }
        win->currentLogicalW = clampPixelDim(static_cast<double>(spec.width) / win->effectiveScale);
        win->currentLogicalH = clampPixelDim(static_cast<double>(spec.height) / win->effectiveScale);
    }

    if (m_linuxDmabuf && zwp_linux_dmabuf_v1_get_version(m_linuxDmabuf) >= 4) {
        win->surfaceFeedback.feedback = zwp_linux_dmabuf_v1_get_surface_feedback(m_linuxDmabuf, win->surface);
        if (win->surfaceFeedback.feedback) {
            zwp_linux_dmabuf_feedback_v1_add_listener(win->surfaceFeedback.feedback,
                                                      &WaylandBackendListeners::kDmabufFeedbackListener,
                                                      &win->surfaceFeedback);
        }
    }

    OutputSpec outputSpec = spec;
    outputSpec.scale = win->effectiveScale;
    const OutputId outputId = m_compositor->addOutput(outputSpec);
    if (!outputId.isValid()) {
        destroyHostWindow(*win);
        return false;
    }
    win->outputId = outputId;

    attachHostShortcutsInhibitor(*win);
    wl_surface_commit(win->surface);
    m_windows.push_back(std::move(win));
    return true;
}

void WaylandBackend::destroySlot(ShmSlot& slot)
{
    if (slot.buffer) {
        wl_buffer_destroy(slot.buffer);
        slot.buffer = nullptr;
    }
    if (slot.pool) {
        wl_shm_pool_destroy(slot.pool);
        slot.pool = nullptr;
    }
    if (slot.mapped) {
        ::munmap(slot.mapped, slot.byteSize);
        slot.mapped = nullptr;
    }
    slot.byteSize = 0;
    slot.width = 0;
    slot.height = 0;
    slot.stride = 0;
    slot.busy = false;
    slot.hasCommittedOnce = false;
}

bool WaylandBackend::ensureSlotSize(ShmSlot& slot, std::int32_t width, std::int32_t height)
{
    if (slot.buffer && slot.width == width && slot.height == height) {
        return true;
    }
    destroySlot(slot);

    constexpr std::int32_t kMaxInt32 = std::numeric_limits<std::int32_t>::max();
    if (width <= 0 || height <= 0 || width > kMaxInt32 / 4) {
        return false;
    }
    const std::int32_t stride = width * 4;
    if (height > kMaxInt32 / stride) {
        return false;
    }
    const std::int32_t size32 = stride * height;
    const std::size_t byteSize = static_cast<std::size_t>(size32);
    const int fd = createAnonymousShmFile(byteSize);
    if (fd < 0) {
        return false;
    }

    void* const mapped = ::mmap(nullptr, byteSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        ::close(fd);
        return false;
    }

    wl_shm_pool* const pool = wl_shm_create_pool(m_wlShm, fd, size32);
    ::close(fd);
    if (!pool) {
        ::munmap(mapped, byteSize);
        return false;
    }

    wl_buffer* const buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    if (!buffer) {
        wl_shm_pool_destroy(pool);
        ::munmap(mapped, byteSize);
        return false;
    }

    slot.pool = pool;
    slot.buffer = buffer;
    slot.mapped = static_cast<std::uint8_t*>(mapped);
    slot.byteSize = byteSize;
    slot.width = width;
    slot.height = height;
    slot.stride = stride;
    slot.busy = false;
    slot.hasCommittedOnce = false;
    wl_buffer_add_listener(slot.buffer, &WaylandBackendListeners::kBufferListener, &slot);
    return true;
}

void WaylandBackend::destroyHostWindow(HostOutputWindow& win)
{
    if (m_hostConstraintWindow == &win) {
        destroyHostPointerConstraint();
    }
    if (m_pointerWindow == &win) {
        releaseHostPressedButtons();
        m_pointerWindow = nullptr;
        m_pointerEnterSerial = 0;
        m_pendingRelDx = 0.0;
        m_pendingRelDy = 0.0;
        m_pendingRelUnaccelX = 0.0;
        m_pendingRelUnaccelY = 0.0;
        m_pendingRelTimeUsec = 0;
        m_hasPendingRelUnaccel = false;
        m_hadPointerMotionInFrame = false;
        resetHostCursorCache();
        if (m_softwareCursorActive && m_compositor) {
            m_compositor->damageAllOutputs();
        }
    }
    if (m_keyboardWindow == &win) {
        releaseHostPressedKeys();
        m_keyboardWindow = nullptr;
    }
    const bool hadWinTouches = std::ranges::any_of(m_hostTouchPoints, [&win](const HostTouchPoint& pt) {
        return pt.window == &win;
    });
    if (hadWinTouches) {
        m_hostTouchPoints.clear();
        if (!m_stopping && m_compositor) {
            m_compositor->cancelTouchesForDevice(0);
            m_compositor->display().flushClients();
        }
    }
    destroyHostShortcutsInhibitor(win);

    for (auto& rec : win.activeFeedbacks) {
        if (rec && rec->feedback) {
            wp_presentation_feedback_destroy(rec->feedback);
            rec->feedback = nullptr;
        }
    }
    win.activeFeedbacks.clear();

    if (win.frameCallback) {
        wl_callback_destroy(win.frameCallback);
        win.frameCallback = nullptr;
    }
    win.framePending = false;

    destroyWindowSyncobj(win);

    for (auto& entry : win.dmabufBuffers) {
        if (entry && entry->buffer) {
            wl_buffer_destroy(entry->buffer);
            entry->buffer = nullptr;
        }
    }
    win.dmabufBuffers.clear();

    for (ShmSlot& slot : win.slots) {
        destroySlot(slot);
    }

    destroyFeedbackState(win.surfaceFeedback);

    if (win.viewport) {
        wp_viewport_destroy(win.viewport);
        win.viewport = nullptr;
    }
    if (win.fractionalScale) {
        wp_fractional_scale_v1_destroy(win.fractionalScale);
        win.fractionalScale = nullptr;
    }
    if (win.decoration) {
        zxdg_toplevel_decoration_v1_destroy(win.decoration);
        win.decoration = nullptr;
    }
    if (win.toplevel) {
        xdg_toplevel_destroy(win.toplevel);
        win.toplevel = nullptr;
    }
    if (win.xdgSurface) {
        xdg_surface_destroy(win.xdgSurface);
        win.xdgSurface = nullptr;
    }
    if (win.surface) {
        wl_surface_destroy(win.surface);
        win.surface = nullptr;
    }
    win.outputId = {};
}

bool WaylandBackend::processPendingCloses()
{
    if (m_stopping) {
        return false;
    }
    bool removedAny = false;
    for (std::size_t i = 0; i < m_windows.size();) {
        if (m_windows[i] && m_windows[i]->pendingClose) {
            const OutputId oid = m_windows[i]->outputId;
            destroyHostWindow(*m_windows[i]);
            m_windows.erase(m_windows.begin() + static_cast<std::ptrdiff_t>(i));
            if (m_compositor && oid.isValid()) {
                m_compositor->removeOutput(oid);
            }
            removedAny = true;
        } else {
            ++i;
        }
    }
    return removedAny && m_windows.empty();
}

void WaylandBackend::onRegistryGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                                      std::uint32_t version)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !interface || version == 0) {
        return;
    }
    if (std::strcmp(interface, wl_compositor_interface.name) == 0 && !self->m_wlCompositor) {
        self->m_wlCompositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0 && !self->m_wlShm) {
        self->m_wlShm =
            static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, std::min(version, 2u)));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0 && !self->m_xdgWmBase) {
        self->m_xdgWmBase =
            static_cast<xdg_wm_base*>(wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 6u)));
        if (self->m_xdgWmBase) {
            xdg_wm_base_add_listener(self->m_xdgWmBase, &WaylandBackendListeners::kWmBaseListener, self);
        }
    } else if (std::strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0 && !self->m_decoManager) {
        self->m_decoManager = static_cast<zxdg_decoration_manager_v1*>(
            wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, std::min(version, 1u)));
        self->m_decoManagerName = name;
    } else if (std::strcmp(interface, wp_presentation_interface.name) == 0 && !self->m_presentation) {
        self->m_presentation = static_cast<wp_presentation*>(
            wl_registry_bind(registry, name, &wp_presentation_interface, std::min(version, 1u)));
        self->m_presentationName = name;
        if (self->m_presentation) {
            wp_presentation_add_listener(self->m_presentation, &WaylandBackendListeners::kPresentationListener, self);
        }
    } else if (std::strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0
               && !self->m_fractionalScaleMgr) {
        self->m_fractionalScaleMgr = static_cast<wp_fractional_scale_manager_v1*>(
            wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, std::min(version, 1u)));
        self->m_fractionalScaleMgrName = name;
    } else if (std::strcmp(interface, wp_viewporter_interface.name) == 0 && !self->m_viewporter) {
        self->m_viewporter = static_cast<wp_viewporter*>(
            wl_registry_bind(registry, name, &wp_viewporter_interface, std::min(version, 1u)));
        self->m_viewporterName = name;
    } else if (std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0 && !self->m_linuxDmabuf
               && version >= 3u) {
        const std::uint32_t bindVer = std::min(version, 4u);
        self->m_linuxDmabuf = static_cast<zwp_linux_dmabuf_v1*>(
            wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, bindVer));
        self->m_linuxDmabufName = name;
        if (self->m_linuxDmabuf) {
            zwp_linux_dmabuf_v1_add_listener(self->m_linuxDmabuf, &WaylandBackendListeners::kLinuxDmabufListener, self);
            if (bindVer >= 4u) {
                self->m_defaultDmabufFeedback.feedback = zwp_linux_dmabuf_v1_get_default_feedback(self->m_linuxDmabuf);
                if (self->m_defaultDmabufFeedback.feedback) {
                    zwp_linux_dmabuf_feedback_v1_add_listener(self->m_defaultDmabufFeedback.feedback,
                                                              &WaylandBackendListeners::kDmabufFeedbackListener,
                                                              &self->m_defaultDmabufFeedback);
                }
            }
        }
    }
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    else if (std::strcmp(interface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0 && !self->m_syncobjManager) {
        self->m_syncobjManager = static_cast<wp_linux_drm_syncobj_manager_v1*>(
            wl_registry_bind(registry, name, &wp_linux_drm_syncobj_manager_v1_interface, std::min(version, 1u)));
        self->m_syncobjManagerName = name;
    }
#endif
    else if (std::strcmp(interface, wl_seat_interface.name) == 0 && !self->m_hostSeat) {
        self->m_hostSeat =
            static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 9u)));
        self->m_hostSeatName = name;
        if (self->m_hostSeat) {
            wl_seat_add_listener(self->m_hostSeat, &WaylandBackendListeners::kSeatListener, self);
            self->attachHostDataDevice();
            for (auto& win : self->m_windows) {
                if (win) {
                    self->attachHostShortcutsInhibitor(*win);
                }
            }
        }
    } else if (std::strcmp(interface, wp_cursor_shape_manager_v1_interface.name) == 0 && !self->m_hostCursorShapeMgr) {
#ifdef WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE_SINCE_VERSION
        const std::uint32_t maxShapeMgrVer =
            std::min<std::uint32_t>(2u, static_cast<std::uint32_t>(wp_cursor_shape_manager_v1_interface.version));
#else
        constexpr std::uint32_t maxShapeMgrVer = 1u;
#endif
        self->m_hostCursorShapeMgr = static_cast<wp_cursor_shape_manager_v1*>(
            wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, std::min(version, maxShapeMgrVer)));
        self->m_hostCursorShapeMgrName = name;
        self->attachHostCursorShapeDevice();
    } else if (std::strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0
               && !self->m_shortcutsInhibitMgr) {
        self->m_shortcutsInhibitMgr = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1*>(wl_registry_bind(
            registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, std::min(version, 1u)));
        self->m_shortcutsInhibitMgrName = name;
        for (auto& win : self->m_windows) {
            if (win) {
                self->attachHostShortcutsInhibitor(*win);
            }
        }
    } else if (std::strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0
               && !self->m_pointerConstraintsMgr) {
        self->m_pointerConstraintsMgr = static_cast<zwp_pointer_constraints_v1*>(
            wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, std::min(version, 1u)));
        self->m_pointerConstraintsMgrName = name;
        self->syncHostPointerConstraint();
    } else if (std::strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0
               && !self->m_relativePointerMgr) {
        self->m_relativePointerMgr = static_cast<zwp_relative_pointer_manager_v1*>(
            wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, std::min(version, 1u)));
        self->m_relativePointerMgrName = name;
        self->attachHostRelativePointer();
    } else if (std::strcmp(interface, wl_data_device_manager_interface.name) == 0 && !self->m_hostDataDeviceMgr) {
        self->m_hostDataDeviceMgr = static_cast<wl_data_device_manager*>(
            wl_registry_bind(registry, name, &wl_data_device_manager_interface, std::min(version, 3u)));
        self->m_hostDataDeviceMgrName = name;
        self->attachHostDataDevice();
    }
}

void WaylandBackend::onRegistryRemove(void* data, wl_registry* /*registry*/, std::uint32_t name)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || name == 0) {
        return;
    }
    if (self->m_decoManager && name == self->m_decoManagerName) {
        zxdg_decoration_manager_v1_destroy(self->m_decoManager);
        self->m_decoManager = nullptr;
        self->m_decoManagerName = 0;
    } else if (self->m_presentation && name == self->m_presentationName) {
        wp_presentation_destroy(self->m_presentation);
        self->m_presentation = nullptr;
        self->m_presentationName = 0;
    } else if (self->m_fractionalScaleMgr && name == self->m_fractionalScaleMgrName) {
        wp_fractional_scale_manager_v1_destroy(self->m_fractionalScaleMgr);
        self->m_fractionalScaleMgr = nullptr;
        self->m_fractionalScaleMgrName = 0;
    } else if (self->m_viewporter && name == self->m_viewporterName) {
        wp_viewporter_destroy(self->m_viewporter);
        self->m_viewporter = nullptr;
        self->m_viewporterName = 0;
    } else if (self->m_linuxDmabuf && name == self->m_linuxDmabufName) {
        for (auto& win : self->m_windows) {
            if (win) {
                self->destroyFeedbackState(win->surfaceFeedback);
                self->destroyWindowSyncobj(*win, /*waitPendingReleases=*/true);
            }
        }
        self->destroyFeedbackState(self->m_defaultDmabufFeedback);
        self->m_v3DmabufFormats.clear();
        zwp_linux_dmabuf_v1_destroy(self->m_linuxDmabuf);
        self->m_linuxDmabuf = nullptr;
        self->m_linuxDmabufName = 0;
    }
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    else if (self->m_syncobjManager && name == self->m_syncobjManagerName) {
        for (auto& win : self->m_windows) {
            if (win) {
                self->destroyWindowSyncobj(*win, /*waitPendingReleases=*/true);
            }
        }
        wp_linux_drm_syncobj_manager_v1_destroy(self->m_syncobjManager);
        self->m_syncobjManager = nullptr;
        self->m_syncobjManagerName = 0;
    }
#endif
    else if (self->m_hostSeat && name == self->m_hostSeatName) {
        self->destroyHostSeat();
    } else if (self->m_hostCursorShapeMgr && name == self->m_hostCursorShapeMgrName) {
        if (self->m_hostCursorShapeDevice) {
            wp_cursor_shape_device_v1_destroy(self->m_hostCursorShapeDevice);
            self->m_hostCursorShapeDevice = nullptr;
        }
        wp_cursor_shape_manager_v1_destroy(self->m_hostCursorShapeMgr);
        self->m_hostCursorShapeMgr = nullptr;
        self->m_hostCursorShapeMgrName = 0;
        self->resetHostCursorCache();
        if (self->m_compositor) {
            self->onCursorChanged(self->m_compositor->effectiveCursorState());
        }
    } else if (self->m_shortcutsInhibitMgr && name == self->m_shortcutsInhibitMgrName) {
        for (auto& win : self->m_windows) {
            if (win) {
                self->destroyHostShortcutsInhibitor(*win);
            }
        }
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(self->m_shortcutsInhibitMgr);
        self->m_shortcutsInhibitMgr = nullptr;
        self->m_shortcutsInhibitMgrName = 0;
    } else if (self->m_pointerConstraintsMgr && name == self->m_pointerConstraintsMgrName) {
        self->destroyHostPointerConstraint();
        zwp_pointer_constraints_v1_destroy(self->m_pointerConstraintsMgr);
        self->m_pointerConstraintsMgr = nullptr;
        self->m_pointerConstraintsMgrName = 0;
    } else if (self->m_relativePointerMgr && name == self->m_relativePointerMgrName) {
        self->destroyHostRelativePointer();
        zwp_relative_pointer_manager_v1_destroy(self->m_relativePointerMgr);
        self->m_relativePointerMgr = nullptr;
        self->m_relativePointerMgrName = 0;
    } else if (self->m_hostDataDeviceMgr && name == self->m_hostDataDeviceMgrName) {
        self->destroyHostDataDevice();
        wl_data_device_manager_destroy(self->m_hostDataDeviceMgr);
        self->m_hostDataDeviceMgr = nullptr;
        self->m_hostDataDeviceMgrName = 0;
    }
}

void WaylandBackend::onWmBasePing(void* /*data*/, xdg_wm_base* base, std::uint32_t serial)
{
    xdg_wm_base_pong(base, serial);
}

void WaylandBackend::onToplevelConfigure(void* data, xdg_toplevel* /*toplevel*/, std::int32_t width,
                                         std::int32_t height, wl_array* /*states*/)
{
    auto* win = static_cast<HostOutputWindow*>(data);
    if (!win) {
        return;
    }
    win->pendingLogicalW = width;
    win->pendingLogicalH = height;
}

void WaylandBackend::onToplevelClose(void* data, xdg_toplevel* /*toplevel*/)
{
    auto* win = static_cast<HostOutputWindow*>(data);
    if (!win) {
        return;
    }
    win->pendingClose = true;
}

void WaylandBackend::onToplevelConfigureBounds(void* /*data*/, xdg_toplevel* /*toplevel*/, std::int32_t /*width*/,
                                               std::int32_t /*height*/)
{
}

void WaylandBackend::onToplevelWmCapabilities(void* /*data*/, xdg_toplevel* /*toplevel*/, wl_array* /*capabilities*/)
{
}

void WaylandBackend::onXdgSurfaceConfigure(void* data, xdg_surface* xdgSurface, std::uint32_t serial)
{
    auto* win = static_cast<HostOutputWindow*>(data);
    if (!win || !win->backend) {
        return;
    }
    xdg_surface_ack_configure(xdgSurface, serial);
    win->configured = true;

    const std::int32_t pendingW = win->pendingLogicalW;
    const std::int32_t pendingH = win->pendingLogicalH;
    win->pendingLogicalW = 0;
    win->pendingLogicalH = 0;

    const std::int32_t targetLogicalW = pendingW > 0 ? clampPixelDim(pendingW) : win->currentLogicalW;
    const std::int32_t targetLogicalH = pendingH > 0 ? clampPixelDim(pendingH) : win->currentLogicalH;
    win->currentLogicalW = targetLogicalW;
    win->currentLogicalH = targetLogicalH;

    const double scale = (std::isfinite(win->effectiveScale) && win->effectiveScale > 0.0) ? win->effectiveScale : 1.0;
    const std::int32_t pixelW = clampPixelDim(static_cast<double>(targetLogicalW) * scale);
    const std::int32_t pixelH = clampPixelDim(static_cast<double>(targetLogicalH) * scale);

    if (win->backend->m_compositor && win->outputId.isValid()) {
        bool outputChanged = false;
        if (const OutputHot* oh = win->backend->m_compositor->outputs().hot(win->outputId)) {
            outputChanged = (oh->pixelWidth != pixelW || oh->pixelHeight != pixelH
                             || std::abs(oh->fractionalScale - scale) >= 1e-4);
        }
        if (outputChanged) {
            win->needsFullDamage = true;
            (void)win->backend->m_compositor->resizeOutput(win->outputId, pixelW, pixelH, scale);
        }
        if (!win->hasPresentedOnce) {
            win->needsFullDamage = true;
            win->backend->m_compositor->invalidateOutputBuffers(win->outputId);
        } else if (!outputChanged && win->surface) {
            wl_surface_commit(win->surface);
            if (win->backend->m_hostDisplay) {
                (void)flushHostDisplay(win->backend->m_hostDisplay);
            }
        }
    }
    if (win->backend->m_frameReadyCallback && win->outputId.isValid()) {
        win->backend->m_frameReadyCallback(win->backend->m_frameReadyUserData, win->outputId);
    }
}

void WaylandBackend::onDecorationConfigure(void* /*data*/, zxdg_toplevel_decoration_v1* /*deco*/,
                                           std::uint32_t /*mode*/)
{
}

void WaylandBackend::onPreferredScale(void* data, wp_fractional_scale_v1* /*fs*/, std::uint32_t scale120)
{
    auto* win = static_cast<HostOutputWindow*>(data);
    if (!win || !win->backend || !win->viewport || win->hasExplicitScale || scale120 == 0) {
        return;
    }
    const std::uint32_t clampedScale120 = std::clamp(scale120, MinScale120, MaxScale120);
    const double newScale = static_cast<double>(clampedScale120) / 120.0;
    if (std::abs(newScale - win->effectiveScale) < 1e-4) {
        return;
    }
    win->effectiveScale = newScale;
    win->needsFullDamage = true;
    const std::int32_t pixelW = clampPixelDim(static_cast<double>(win->currentLogicalW) * newScale);
    const std::int32_t pixelH = clampPixelDim(static_cast<double>(win->currentLogicalH) * newScale);
    if (win->backend->m_compositor && win->outputId.isValid()) {
        (void)win->backend->m_compositor->resizeOutput(win->outputId, pixelW, pixelH, newScale);
    }
    if (win->backend->m_frameReadyCallback && win->outputId.isValid()) {
        win->backend->m_frameReadyCallback(win->backend->m_frameReadyUserData, win->outputId);
    }
}

void WaylandBackend::onFrameDone(void* data, wl_callback* callback, std::uint32_t /*callbackData*/)
{
    auto* win = static_cast<HostOutputWindow*>(data);
    if (win && win->frameCallback == callback) {
        win->frameCallback = nullptr;
        win->framePending = false;
    }
    wl_callback_destroy(callback);
    if (win && win->backend && win->backend->m_frameReadyCallback && win->outputId.isValid()) {
        win->backend->m_frameReadyCallback(win->backend->m_frameReadyUserData, win->outputId);
    }
}

void WaylandBackend::onBufferRelease(void* data, wl_buffer* /*buffer*/)
{
    auto* slot = static_cast<ShmSlot*>(data);
    if (slot) {
        slot->busy = false;
    }
}

void WaylandBackend::onDmabufBufferRelease(void* data, wl_buffer* /*buffer*/)
{
    auto* entry = static_cast<DmabufBufferEntry*>(data);
    if (!entry) {
        return;
    }
    // With explicit sync, the release point tells when the host is done. The event can come later, when the buffer
    // already waits for the point of its next frame.
    if (entry->releasePoint == 0) {
        entry->busy = false;
    }
    if (HostOutputWindow* win = entry->window) {
        if (win->backend && win->backend->m_frameReadyCallback && !win->framePending && win->outputId.isValid()) {
            win->backend->m_frameReadyCallback(win->backend->m_frameReadyUserData, win->outputId);
        }
    }
}

void WaylandBackend::onDmabufFormat(void* /*data*/, zwp_linux_dmabuf_v1* /*dmabuf*/, std::uint32_t /*format*/)
{
}

void WaylandBackend::onDmabufModifier(void* data, zwp_linux_dmabuf_v1* /*dmabuf*/, std::uint32_t format,
                                      std::uint32_t modHi, std::uint32_t modLo)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        return;
    }
    const std::uint64_t mod = (static_cast<std::uint64_t>(modHi) << 32) | static_cast<std::uint64_t>(modLo);
    appendUniqueFormat(self->m_v3DmabufFormats, DrmFormatModifier{format, mod});
}

void WaylandBackend::onDmabufFeedbackFormatTable(void* data, zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                                 std::int32_t fd, std::uint32_t size)
{
    ScopedFd tableFd(fd);
    auto* state = static_cast<DmabufFeedbackState*>(data);
    if (!state) {
        return;
    }
    state->formatTable.clear();
    if (tableFd.fd < 0 || size == 0 || (size % sizeof(FormatTableEntry)) != 0 || size > MaxFormatTableBytes) {
        return;
    }
    const std::size_t count = size / sizeof(FormatTableEntry);
    std::vector<FormatTableEntry> raw(count);
    auto* dst = reinterpret_cast<std::uint8_t*>(raw.data());
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t rc = ::pread(tableFd.fd, dst + offset, size - offset, static_cast<off_t>(offset));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (rc == 0) {
            return;
        }
        offset += static_cast<std::size_t>(rc);
    }
    state->formatTable.reserve(count);
    for (const FormatTableEntry& entry : raw) {
        state->formatTable.push_back(DrmFormatModifier{entry.format, entry.modifier});
    }
}

void WaylandBackend::onDmabufFeedbackMainDevice(void* /*data*/, zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                                wl_array* /*device*/)
{
}

void WaylandBackend::onDmabufFeedbackTrancheDone(void* /*data*/, zwp_linux_dmabuf_feedback_v1* /*feedback*/)
{
}

void WaylandBackend::onDmabufFeedbackTrancheTargetDevice(void* /*data*/, zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                                         wl_array* /*device*/)
{
}

void WaylandBackend::onDmabufFeedbackTrancheFormats(void* data, zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                                    wl_array* indices)
{
    auto* state = static_cast<DmabufFeedbackState*>(data);
    if (!state || !indices || !indices->data) {
        return;
    }
    const std::size_t count = indices->size / sizeof(std::uint16_t);
    const auto* idx = static_cast<const std::uint16_t*>(indices->data);
    for (std::size_t i = 0; i < count; ++i) {
        if (idx[i] < state->formatTable.size()) {
            appendUniqueFormat(state->pendingFormats, state->formatTable[idx[i]]);
        }
    }
}

void WaylandBackend::onDmabufFeedbackTrancheFlags(void* /*data*/, zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                                  std::uint32_t /*flags*/)
{
}

void WaylandBackend::onDmabufFeedbackDone(void* data, zwp_linux_dmabuf_feedback_v1* /*feedback*/)
{
    auto* state = static_cast<DmabufFeedbackState*>(data);
    if (!state) {
        return;
    }
    state->activeFormats = std::move(state->pendingFormats);
    state->pendingFormats.clear();
    state->doneOnce = true;
}

void WaylandBackend::onPresentationClockId(void* /*data*/, wp_presentation* /*pres*/, std::uint32_t /*clkId*/)
{
}

void WaylandBackend::onFeedbackSyncOutput(void* /*data*/, struct wp_presentation_feedback* /*fb*/,
                                          wl_output* /*output*/)
{
}

void WaylandBackend::onFeedbackPresented(void* data, struct wp_presentation_feedback* fb, std::uint32_t /*tvSecHi*/,
                                         std::uint32_t /*tvSecLo*/, std::uint32_t /*tvNsec*/, std::uint32_t refreshNs,
                                         std::uint32_t /*seqHi*/, std::uint32_t /*seqLo*/, std::uint32_t /*flags*/)
{
    auto* rec = static_cast<FeedbackRecord*>(data);
    if (rec && rec->window) {
        HostOutputWindow* const win = rec->window;
        if (refreshNs > 0 && win->backend && win->backend->m_compositor) {
            if (OutputFrameScheduler* sched = win->backend->m_compositor->outputScheduler(win->outputId)) {
                sched->refreshPeriodNs = std::clamp<std::uint64_t>(refreshNs, MinRefreshPeriodNs, MaxRefreshPeriodNs);
            }
        }
        auto& list = win->activeFeedbacks;
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [rec](const std::unique_ptr<FeedbackRecord>& item) {
                                      return item.get() == rec;
                                  }),
                   list.end());
    }
    wp_presentation_feedback_destroy(fb);
}

void WaylandBackend::onFeedbackDiscarded(void* data, struct wp_presentation_feedback* fb)
{
    auto* rec = static_cast<FeedbackRecord*>(data);
    if (rec && rec->window) {
        auto& list = rec->window->activeFeedbacks;
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [rec](const std::unique_ptr<FeedbackRecord>& item) {
                                      return item.get() == rec;
                                  }),
                   list.end());
    }
    wp_presentation_feedback_destroy(fb);
}

void WaylandBackend::onSeatCapabilities(void* data, wl_seat* seat, std::uint32_t caps)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || seat != self->m_hostSeat) {
        return;
    }
    const bool hasPointer = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
    const bool hasKeyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    const bool hasTouch = (caps & WL_SEAT_CAPABILITY_TOUCH) != 0;

    if (hasPointer && !self->m_hostPointer) {
        self->m_hostPointer = wl_seat_get_pointer(seat);
        if (self->m_hostPointer) {
            wl_pointer_add_listener(self->m_hostPointer, &WaylandBackendListeners::pointerListener(), self);
            self->attachHostCursorShapeDevice();
            self->attachHostRelativePointer();
            self->syncHostPointerConstraint();
        }
    } else if (!hasPointer && self->m_hostPointer) {
        self->releaseHostPressedButtons();
        self->destroyHostPointerConstraint();
        self->destroyHostRelativePointer();
        if (self->m_hostCursorShapeDevice) {
            wp_cursor_shape_device_v1_destroy(self->m_hostCursorShapeDevice);
            self->m_hostCursorShapeDevice = nullptr;
        }
        if (wl_pointer_get_version(self->m_hostPointer) >= WL_POINTER_RELEASE_SINCE_VERSION) {
            wl_pointer_release(self->m_hostPointer);
        } else {
            wl_pointer_destroy(self->m_hostPointer);
        }
        self->m_hostPointer = nullptr;
        self->m_pointerWindow = nullptr;
        self->m_pointerEnterSerial = 0;
        self->resetHostCursorCache();
        if (self->m_softwareCursorActive && self->m_compositor) {
            self->m_compositor->damageAllOutputs();
        }
    }

    if (hasKeyboard && !self->m_hostKeyboard) {
        self->m_hostKeyboard = wl_seat_get_keyboard(seat);
        if (self->m_hostKeyboard) {
            wl_keyboard_add_listener(self->m_hostKeyboard, &WaylandBackendListeners::kKeyboardListener, self);
        }
    } else if (!hasKeyboard && self->m_hostKeyboard) {
        self->releaseHostPressedKeys();
        if (wl_keyboard_get_version(self->m_hostKeyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
            wl_keyboard_release(self->m_hostKeyboard);
        } else {
            wl_keyboard_destroy(self->m_hostKeyboard);
        }
        self->m_hostKeyboard = nullptr;
        self->m_keyboardWindow = nullptr;
    }

    if (hasTouch && !self->m_hostTouch) {
        self->m_hostTouch = wl_seat_get_touch(seat);
        if (self->m_hostTouch) {
            wl_touch_add_listener(self->m_hostTouch, &WaylandBackendListeners::kTouchListener, self);
            if (!self->m_stopping && self->m_compositor) {
                self->m_compositor->setHostTouchCapability(true);
                self->m_compositor->display().flushClients();
            }
        }
    } else if (!hasTouch && self->m_hostTouch) {
        self->destroyHostTouch();
    }
}

void WaylandBackend::onSeatName(void* /*data*/, wl_seat* /*seat*/, const char* /*name*/)
{
}

void WaylandBackend::onTouchDown(void* data, wl_touch* /*touch*/, std::uint32_t serial, std::uint32_t time,
                                 wl_surface* surface, std::int32_t id, std::int32_t x, std::int32_t y)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    HostOutputWindow* const win = self->findWindowBySurface(surface);
    if (!win) {
        return;
    }
    self->m_lastInputSerial = serial;
    const auto it = std::ranges::find_if(self->m_hostTouchPoints, [id](const HostTouchPoint& pt) {
        return pt.id == id;
    });
    if (it != self->m_hostTouchPoints.end()) {
        it->window = win;
    } else {
        self->m_hostTouchPoints.push_back(HostTouchPoint{.id = id, .window = win});
    }
    double ox = 0.0;
    double oy = 0.0;
    if (const OutputHot* const oh = self->m_compositor->outputs().hot(win->outputId)) {
        ox = static_cast<double>(oh->logicalGeometry.x);
        oy = static_cast<double>(oh->logicalGeometry.y);
    }
    self->m_compositor->injectTouchDownGlobal(time, id, ox + wl_fixed_to_double(x), oy + wl_fixed_to_double(y),
                                              win->outputId, /*touchDeviceId=*/0);
}

void WaylandBackend::onTouchUp(void* data, wl_touch* /*touch*/, std::uint32_t /*serial*/, std::uint32_t time,
                               std::int32_t id)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    const std::size_t removed = std::erase_if(self->m_hostTouchPoints, [id](const HostTouchPoint& pt) {
        return pt.id == id;
    });
    if (removed > 0) {
        self->m_compositor->injectTouchUp(time, id);
    }
}

void WaylandBackend::onTouchMotion(void* data, wl_touch* /*touch*/, std::uint32_t time, std::int32_t id, std::int32_t x,
                                   std::int32_t y)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    const auto it = std::ranges::find_if(self->m_hostTouchPoints, [id](const HostTouchPoint& pt) {
        return pt.id == id;
    });
    if (it == self->m_hostTouchPoints.end() || !it->window) {
        return;
    }
    double ox = 0.0;
    double oy = 0.0;
    if (const OutputHot* const oh = self->m_compositor->outputs().hot(it->window->outputId)) {
        ox = static_cast<double>(oh->logicalGeometry.x);
        oy = static_cast<double>(oh->logicalGeometry.y);
    }
    self->m_compositor->injectTouchMotionGlobal(time, id, ox + wl_fixed_to_double(x), oy + wl_fixed_to_double(y));
}

void WaylandBackend::onTouchFrame(void* data, wl_touch* /*touch*/)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectTouchFrame();
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onTouchCancel(void* data, wl_touch* /*touch*/)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_hostTouchPoints.clear();
    self->m_compositor->cancelTouchesForDevice(0);
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onTouchShape(void* /*data*/, wl_touch* /*touch*/, std::int32_t /*id*/, std::int32_t /*major*/,
                                  std::int32_t /*minor*/)
{
}

void WaylandBackend::onTouchOrientation(void* /*data*/, wl_touch* /*touch*/, std::int32_t /*id*/,
                                        std::int32_t /*orientation*/)
{
}

void WaylandBackend::onPointerEnter(void* data, wl_pointer* /*ptr*/, std::uint32_t serial, wl_surface* surface,
                                    std::int32_t sx, std::int32_t sy)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        return;
    }
    self->m_pointerWindow = self->findWindowBySurface(surface);
    self->m_pointerEnterSerial = serial;
    if (!self->m_pointerWindow || !self->m_compositor) {
        return;
    }
    self->syncHostPointerConstraint();
    double ox = 0.0;
    double oy = 0.0;
    if (const OutputHot* oh = self->m_compositor->outputs().hot(self->m_pointerWindow->outputId)) {
        ox = static_cast<double>(oh->logicalGeometry.x);
        oy = static_cast<double>(oh->logicalGeometry.y);
    }
    self->m_compositor->injectPointerMotionAbsolute(0, ox + wl_fixed_to_double(sx), oy + wl_fixed_to_double(sy));
    self->m_compositor->injectPointerFrame();
    self->m_compositor->display().flushClients();
    self->onCursorChanged(self->m_compositor->effectiveCursorState());
    if (self->m_softwareCursorActive) {
        self->m_compositor->damageAllOutputs();
    }
}

void WaylandBackend::onPointerLeave(void* data, wl_pointer* /*ptr*/, std::uint32_t /*serial*/, wl_surface* surface)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        return;
    }
    if (self->m_pointerWindow && self->m_pointerWindow->surface == surface) {
        self->destroyHostPointerConstraint();
        self->m_pointerWindow = nullptr;
        self->m_pointerEnterSerial = 0;
        self->m_pendingRelDx = 0.0;
        self->m_pendingRelDy = 0.0;
        self->m_pendingRelUnaccelX = 0.0;
        self->m_pendingRelUnaccelY = 0.0;
        self->m_pendingRelTimeUsec = 0;
        self->m_hasPendingRelUnaccel = false;
        self->m_hadPointerMotionInFrame = false;
        self->resetHostCursorCache();
        if (self->m_softwareCursorActive && self->m_compositor) {
            self->m_compositor->damageAllOutputs();
        }
    }
}

void WaylandBackend::onPointerMotion(void* data, wl_pointer* ptr, std::uint32_t time, std::int32_t sx, std::int32_t sy)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_pointerWindow || !self->m_compositor) {
        return;
    }
    if (self->m_hostRelativePointer && (self->m_hostPointerLocked || self->m_compositor->seat().isPointerLocked())) {
        self->m_pendingRelDx = 0.0;
        self->m_pendingRelDy = 0.0;
        self->m_pendingRelUnaccelX = 0.0;
        self->m_pendingRelUnaccelY = 0.0;
        self->m_pendingRelTimeUsec = 0;
        self->m_hasPendingRelUnaccel = false;
        return;
    }
    double ox = 0.0;
    double oy = 0.0;
    if (const OutputHot* oh = self->m_compositor->outputs().hot(self->m_pointerWindow->outputId)) {
        ox = static_cast<double>(oh->logicalGeometry.x);
        oy = static_cast<double>(oh->logicalGeometry.y);
    }
    double dxUnaccel = 0.0;
    double dyUnaccel = 0.0;
    if (self->m_hasPendingRelUnaccel) {
        dxUnaccel = self->m_pendingRelUnaccelX;
        dyUnaccel = self->m_pendingRelUnaccelY;
        self->m_pendingRelDx = 0.0;
        self->m_pendingRelDy = 0.0;
        self->m_pendingRelUnaccelX = 0.0;
        self->m_pendingRelUnaccelY = 0.0;
        self->m_pendingRelTimeUsec = 0;
        self->m_hasPendingRelUnaccel = false;
    }
    self->m_hadPointerMotionInFrame = true;
    self->m_compositor->injectPointerMotionAbsolute(time, ox + wl_fixed_to_double(sx), oy + wl_fixed_to_double(sy),
                                                    dxUnaccel, dyUnaccel);
    if (ptr && wl_pointer_get_version(ptr) < WL_POINTER_FRAME_SINCE_VERSION) {
        self->m_compositor->injectPointerFrame();
        self->m_compositor->display().flushClients();
    }
}

void WaylandBackend::onPointerButton(void* data, wl_pointer* ptr, std::uint32_t serial, std::uint32_t time,
                                     std::uint32_t button, std::uint32_t state)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    if (self->m_keyboardWindow) {
        self->m_lastInputSerial = serial;
        if (self->m_hasPendingNestedClipboard) {
            auto mimes = std::move(self->m_pendingNestedClipboardMimes);
            self->publishNestedClipboardToHost(mimes);
        }
    }
    const bool pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
    auto it = std::find(self->m_hostPressedButtons.begin(), self->m_hostPressedButtons.end(), button);
    if (pressed) {
        if (it == self->m_hostPressedButtons.end()
            && self->m_hostPressedButtons.size() < InputManager::MaxPressedButtons) {
            self->m_hostPressedButtons.push_back(button);
        }
    } else if (it != self->m_hostPressedButtons.end()) {
        self->m_hostPressedButtons.erase(it);
    }
    self->m_compositor->injectPointerButton(time, button, pressed);
    if (ptr && wl_pointer_get_version(ptr) < WL_POINTER_FRAME_SINCE_VERSION) {
        self->m_compositor->injectPointerFrame();
        self->m_compositor->display().flushClients();
    }
}

void WaylandBackend::onPointerAxis(void* data, wl_pointer* ptr, std::uint32_t time, std::uint32_t axis,
                                   std::int32_t value)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectPointerAxis(time, axis, wl_fixed_to_double(value));
    if (ptr && wl_pointer_get_version(ptr) < WL_POINTER_FRAME_SINCE_VERSION) {
        self->m_compositor->injectPointerFrame();
        self->m_compositor->display().flushClients();
    }
}

void WaylandBackend::onPointerFrame(void* data, wl_pointer* /*ptr*/)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    if (self->m_hasPendingRelUnaccel && !self->m_hadPointerMotionInFrame) {
        self->m_compositor->seat().sendRelativeMotion(self->m_pendingRelTimeUsec, self->m_pendingRelDx,
                                                      self->m_pendingRelDy, self->m_pendingRelUnaccelX,
                                                      self->m_pendingRelUnaccelY);
    }
    self->m_pendingRelDx = 0.0;
    self->m_pendingRelDy = 0.0;
    self->m_pendingRelUnaccelX = 0.0;
    self->m_pendingRelUnaccelY = 0.0;
    self->m_pendingRelTimeUsec = 0;
    self->m_hasPendingRelUnaccel = false;
    self->m_hadPointerMotionInFrame = false;
    self->m_compositor->injectPointerFrame();
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onPointerAxisSource(void* data, wl_pointer* /*ptr*/, std::uint32_t source)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectPointerAxisSource(source);
}

void WaylandBackend::onPointerAxisStop(void* data, wl_pointer* /*ptr*/, std::uint32_t time, std::uint32_t axis)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectPointerAxisStop(time, axis);
}

void WaylandBackend::onPointerAxisDiscrete(void* data, wl_pointer* /*ptr*/, std::uint32_t axis, std::int32_t discrete)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectPointerAxisDiscrete(axis, discrete);
}

void WaylandBackend::onPointerAxisValue120(void* data, wl_pointer* /*ptr*/, std::uint32_t axis, std::int32_t value120)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectPointerAxisValue120(axis, value120);
}

void WaylandBackend::onPointerAxisRelDir(void* /*data*/, wl_pointer* /*ptr*/, std::uint32_t /*axis*/,
                                         std::uint32_t /*direction*/)
{
}

void WaylandBackend::onKeyboardKeymap(void* data, wl_keyboard* /*kb*/, std::uint32_t format, std::int32_t fd,
                                      std::uint32_t size)
{
    ScopedFd keymapFd(fd);
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || keymapFd.fd < 0 || size == 0
        || size > MaxFormatTableBytes) {
        return;
    }
    std::string text(size, '\0');
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t rc = ::pread(keymapFd.fd, text.data() + offset, size - offset, static_cast<off_t>(offset));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (rc == 0) {
            break;
        }
        offset += static_cast<std::size_t>(rc);
    }
    if (offset == 0) {
        return;
    }
    text.resize(offset);
    if (self->m_compositor->input().keymap().setKeymapFromString(text)) {
        self->m_compositor->seat().broadcastKeymap();
        self->m_compositor->display().flushClients();
    }
}

void WaylandBackend::onKeyboardEnter(void* data, wl_keyboard* /*kb*/, std::uint32_t serial, wl_surface* surface,
                                     wl_array* /*keys*/)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        return;
    }
    self->m_keyboardWindow = self->findWindowBySurface(surface);
    if (self->m_keyboardWindow) {
        self->m_lastInputSerial = serial;
        if (self->m_hasPendingNestedClipboard) {
            auto mimes = std::move(self->m_pendingNestedClipboardMimes);
            self->publishNestedClipboardToHost(mimes);
        }
    }
}

void WaylandBackend::onKeyboardLeave(void* data, wl_keyboard* /*kb*/, std::uint32_t /*serial*/, wl_surface* surface)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        return;
    }
    if (self->m_keyboardWindow && self->m_keyboardWindow->surface == surface) {
        self->releaseHostPressedKeys();
        self->m_keyboardWindow = nullptr;
    }
}

void WaylandBackend::onKeyboardKey(void* data, wl_keyboard* /*kb*/, std::uint32_t serial, std::uint32_t time,
                                   std::uint32_t key, std::uint32_t state)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    if (self->m_keyboardWindow) {
        self->m_lastInputSerial = serial;
        if (self->m_hasPendingNestedClipboard) {
            auto mimes = std::move(self->m_pendingNestedClipboardMimes);
            self->publishNestedClipboardToHost(mimes);
        }
    }
    const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
    auto it = std::find(self->m_hostPressedKeys.begin(), self->m_hostPressedKeys.end(), key);
    if (pressed) {
        if (it == self->m_hostPressedKeys.end() && self->m_hostPressedKeys.size() < InputManager::MaxPressedKeys) {
            self->m_hostPressedKeys.push_back(key);
        }
    } else if (it != self->m_hostPressedKeys.end()) {
        self->m_hostPressedKeys.erase(it);
    }
    self->m_compositor->injectKey(time, key, pressed);
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onKeyboardModifiers(void* data, wl_keyboard* /*kb*/, std::uint32_t /*serial*/,
                                         std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked,
                                         std::uint32_t group)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    self->m_compositor->injectModifiers(depressed, latched, locked, group);
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onKeyboardRepeatInfo(void* data, wl_keyboard* /*kb*/, std::int32_t rate, std::int32_t delay)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor) {
        return;
    }
    const KeyboardConfig& cfg = self->m_compositor->input().keyboardConfig();
    if (cfg.repeatRate == rate && cfg.repeatDelayMs == delay) {
        return;
    }
    self->m_compositor->setKeyboardRepeat(rate, delay);
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onShortcutsInhibitorActive(void* data, zwp_keyboard_shortcuts_inhibitor_v1* /*inhibitor*/)
{
    if (auto* win = static_cast<HostOutputWindow*>(data)) {
        win->shortcutsInhibited = true;
    }
}

void WaylandBackend::onShortcutsInhibitorInactive(void* data, zwp_keyboard_shortcuts_inhibitor_v1* /*inhibitor*/)
{
    if (auto* win = static_cast<HostOutputWindow*>(data)) {
        win->shortcutsInhibited = false;
    }
}

void WaylandBackend::onRelativePointerMotion(void* data, zwp_relative_pointer_v1* /*relPtr*/, std::uint32_t utimeHi,
                                             std::uint32_t utimeLo, std::int32_t dx, std::int32_t dy,
                                             std::int32_t dxUnaccel, std::int32_t dyUnaccel)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor || !self->m_pointerWindow) {
        return;
    }
    const double dxd = wl_fixed_to_double(dx);
    const double dyd = wl_fixed_to_double(dy);
    const double dxu = wl_fixed_to_double(dxUnaccel);
    const double dyu = wl_fixed_to_double(dyUnaccel);
    const std::uint64_t utime = (static_cast<std::uint64_t>(utimeHi) << 32u) | static_cast<std::uint64_t>(utimeLo);
    if (self->m_hostPointerLocked || self->m_compositor->seat().isPointerLocked()) {
        const std::uint32_t timeMs = static_cast<std::uint32_t>((utime / 1000ULL) & 0xFFFFFFFFULL);
        self->m_compositor->injectPointerMotionRelative(timeMs, dxd, dyd, dxu, dyu);
        self->m_compositor->injectPointerFrame();
        self->m_compositor->display().flushClients();
        return;
    }
    self->m_pendingRelDx += dxd;
    self->m_pendingRelDy += dyd;
    self->m_pendingRelUnaccelX += dxu;
    self->m_pendingRelUnaccelY += dyu;
    self->m_pendingRelTimeUsec = utime;
    self->m_hasPendingRelUnaccel = true;
}

void WaylandBackend::onLockedPointerLocked(void* data, zwp_locked_pointer_v1* /*locked*/)
{
    if (auto* self = static_cast<WaylandBackend*>(data)) {
        self->m_hostPointerLocked = true;
    }
}

void WaylandBackend::onLockedPointerUnlocked(void* data, zwp_locked_pointer_v1* /*locked*/)
{
    if (auto* self = static_cast<WaylandBackend*>(data)) {
        self->m_hostPointerLocked = false;
    }
}

void WaylandBackend::onConfinedPointerConfined(void* data, zwp_confined_pointer_v1* /*confined*/)
{
    if (auto* self = static_cast<WaylandBackend*>(data)) {
        self->m_hostPointerConfined = true;
    }
}

void WaylandBackend::onConfinedPointerUnconfined(void* data, zwp_confined_pointer_v1* /*confined*/)
{
    if (auto* self = static_cast<WaylandBackend*>(data)) {
        self->m_hostPointerConfined = false;
    }
}

void WaylandBackend::onDataOfferOffer(void* data, wl_data_offer* /*offer*/, const char* mimeType)
{
    auto* entry = static_cast<HostDataOffer*>(data);
    if (!entry || !mimeType || mimeType[0] == '\0') {
        return;
    }
    constexpr std::size_t kMaxHostMimeTypes = 256;
    if (entry->mimeTypes.size() >= kMaxHostMimeTypes) {
        return;
    }
    const std::string mime(mimeType);
    if (std::find(entry->mimeTypes.begin(), entry->mimeTypes.end(), mime) == entry->mimeTypes.end()) {
        entry->mimeTypes.push_back(mime);
    }
}

void WaylandBackend::onDataOfferSourceActions(void* /*data*/, wl_data_offer* /*offer*/, std::uint32_t /*sourceActions*/)
{
}

void WaylandBackend::onDataOfferAction(void* /*data*/, wl_data_offer* /*offer*/, std::uint32_t /*dndAction*/)
{
}

void WaylandBackend::onDataDeviceDataOffer(void* data, wl_data_device* /*dev*/, wl_data_offer* offer)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !offer) {
        return;
    }
    auto entry = std::make_unique<HostDataOffer>();
    entry->backend = self;
    entry->offer = offer;
    HostDataOffer* const raw = entry.get();
    self->m_hostDataOffers.push_back(std::move(entry));
    wl_data_offer_add_listener(offer, &WaylandBackendListeners::kDataOfferListener, raw);
}

void WaylandBackend::onDataDeviceEnter(void* data, wl_data_device* /*dev*/, std::uint32_t /*serial*/,
                                       wl_surface* /*surface*/, std::int32_t /*x*/, std::int32_t /*y*/,
                                       wl_data_offer* offer)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !offer) {
        return;
    }
    for (const auto& entry : self->m_hostDataOffers) {
        if (entry && entry->offer == offer) {
            self->destroyHostDataOffer(entry.get());
            return;
        }
    }
    wl_data_offer_destroy(offer);
}

void WaylandBackend::onDataDeviceLeave(void* /*data*/, wl_data_device* /*dev*/)
{
}

void WaylandBackend::onDataDeviceMotion(void* /*data*/, wl_data_device* /*dev*/, std::uint32_t /*time*/,
                                        std::int32_t /*x*/, std::int32_t /*y*/)
{
}

void WaylandBackend::onDataDeviceDrop(void* /*data*/, wl_data_device* /*dev*/)
{
}

void WaylandBackend::onDataDeviceSelection(void* data, wl_data_device* /*dev*/, wl_data_offer* offer)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        return;
    }
    HostDataOffer* matched = nullptr;
    if (offer) {
        for (const auto& entry : self->m_hostDataOffers) {
            if (entry && entry->offer == offer) {
                matched = entry.get();
                break;
            }
        }
    }

    if (self->m_hostSelectionOffer && self->m_hostSelectionOffer != matched) {
        self->destroyHostDataOffer(self->m_hostSelectionOffer);
    }

    // While we own the host clipboard via m_hostDataSource, the host echoes our own source
    // back in wl_data_device.selection. Drop the echoed offer so nested selection stays intact.
    if (self->m_hostDataSource) {
        if (matched) {
            self->destroyHostDataOffer(matched);
        } else if (offer) {
            wl_data_offer_destroy(offer);
        }
        return;
    }

    if (!offer || !matched) {
        if (offer) {
            wl_data_offer_destroy(offer);
        }
        if (!self->m_stopping && self->m_compositor) {
            self->m_compositor->dataDevice().clearHostClipboardSelection();
            self->m_compositor->display().flushClients();
        }
        return;
    }

    matched->isSelection = true;
    self->m_hostSelectionOffer = matched;
    self->m_hasPendingNestedClipboard = false;
    self->m_pendingNestedClipboardMimes.clear();
    if (!self->m_stopping && self->m_compositor) {
        self->m_compositor->dataDevice().setHostClipboardSelection(matched->mimeTypes);
        self->m_compositor->display().flushClients();
    }
}

void WaylandBackend::onDataSourceTarget(void* /*data*/, wl_data_source* /*source*/, const char* /*mimeType*/)
{
}

void WaylandBackend::onDataSourceSend(void* data, wl_data_source* /*source*/, const char* mimeType, std::int32_t fd)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self || !self->m_compositor || !mimeType || mimeType[0] == '\0') {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    (void)self->m_compositor->dataDevice().requestNestedClipboardData(mimeType, fd);
    self->m_compositor->display().flushClients();
}

void WaylandBackend::onDataSourceCancelled(void* data, wl_data_source* source)
{
    auto* self = static_cast<WaylandBackend*>(data);
    if (!self) {
        if (source) {
            wl_data_source_destroy(source);
        }
        return;
    }
    if (source && source == self->m_hostDataSource) {
        self->destroyHostDataSource();
    } else if (source) {
        wl_data_source_destroy(source);
    }
}

void WaylandBackend::onDataSourceDndDropPerformed(void* /*data*/, wl_data_source* /*source*/)
{
}

void WaylandBackend::onDataSourceDndFinished(void* /*data*/, wl_data_source* /*source*/)
{
}

void WaylandBackend::onDataSourceAction(void* /*data*/, wl_data_source* /*source*/, std::uint32_t /*dndAction*/)
{
}

} // namespace Phosphor
