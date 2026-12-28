// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/drm/DrmBackend.h>
#include <backend/drm/KmsDevice.h>
#include <backend/drm/KmsOps.h>
#include <backend/drm/SeatSession.h>
#include <core/Compositor.h>
#include <core/CursorTheme.h>
#include <core/FramePlan.h>
#include <core/Input.h>

#include "cursor-shape-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "tablet-v2-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace Phosphor;

namespace {

// ── Isolated XDG_RUNTIME_DIR guard ───────────────────────────────────────────

struct ScopedTestEnv
{
    QTemporaryDir tempDir;
    QByteArray prevRuntime;
    bool hadRuntime = false;

    ScopedTestEnv()
    {
        hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        prevRuntime = qgetenv("XDG_RUNTIME_DIR");
        if (tempDir.isValid()) {
            (void)::chmod(tempDir.path().toUtf8().constData(), 0700);
            qputenv("XDG_RUNTIME_DIR", tempDir.path().toUtf8());
        }
    }

    ~ScopedTestEnv()
    {
        if (hadRuntime) {
            qputenv("XDG_RUNTIME_DIR", prevRuntime);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

void pumpWayland(Compositor& comp, wl_display* clientDisp, int iterations = 12)
{
    for (int i = 0; i < iterations; ++i) {
        if (clientDisp) {
            (void)wl_display_flush(clientDisp);
            (void)wl_display_dispatch_pending(clientDisp);
        }
        wl_event_loop_dispatch(comp.display().eventLoop(), 0);
        comp.applyCommits();
        comp.display().flushClients();
        if (clientDisp) {
            if (wl_display_prepare_read(clientDisp) == 0) {
                (void)wl_display_flush(clientDisp);
                struct pollfd pfd{};
                pfd.fd = wl_display_get_fd(clientDisp);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 10) > 0 && (pfd.revents & POLLIN) != 0) {
                    (void)wl_display_read_events(clientDisp);
                } else {
                    wl_display_cancel_read(clientDisp);
                }
                (void)wl_display_dispatch_pending(clientDisp);
            } else {
                (void)wl_display_dispatch_pending(clientDisp);
            }
        }
    }
}

[[nodiscard]] int createMemFd(std::size_t bytes)
{
    const int fd = ::memfd_create("phosphor-p9-test", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(bytes)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// ── Fake Seat & KMS Ops for Direct Scanout Tests ─────────────────────────────

struct FakeSeatState
{
    SeatSessionCallbacks cbs{};
    bool active = true;
    int nextDevId = 1;
};

class FakeSeatOps final : public ISeatOps
{
public:
    explicit FakeSeatOps(std::shared_ptr<FakeSeatState> state)
        : m_state(std::move(state))
    {
    }

    bool open(const SeatSessionCallbacks& callbacks) override
    {
        m_state->cbs = callbacks;
        if (m_state->active && m_state->cbs.onEnableSeat) {
            m_state->cbs.onEnableSeat(m_state->cbs.userData);
        }
        return true;
    }

    void close() override
    {
    }

    int fd() const noexcept override
    {
        return -1;
    }

    std::string seatName() const override
    {
        return "seat0";
    }

    bool dispatch(int) override
    {
        return true;
    }

    int openDevice(const char*, int& outFd) override
    {
        outFd = createMemFd(4096);
        return outFd >= 0 ? m_state->nextDevId++ : -1;
    }

    bool closeDevice(int) override
    {
        return true;
    }

    bool acknowledgeDisable() override
    {
        m_state->active = false;
        return true;
    }

    bool switchSession(int) override
    {
        return true;
    }

private:
    std::shared_ptr<FakeSeatState> m_state;
};

struct FakeKmsState
{
    std::vector<KmsConnectorInfo> connectors;
    std::vector<KmsCrtcInfo> crtcs;
    std::vector<KmsPlaneInfo> planes;

    std::uint32_t nextBlobId = 100;
    std::uint32_t nextHandle = 500;
    std::uint32_t nextFbId = 900;
    bool failTestOnly = false;
    bool failCommit = false;

    std::vector<AtomicPropUpdate> lastCommitUpdates;
    std::uint64_t commitCount = 0;
    std::uint64_t testOnlyCount = 0;
    std::vector<KmsPageFlipEvent> queuedFlips;
    std::unordered_map<std::uint32_t, std::uint32_t> activeFbs;
    std::uint32_t closedHandles = 0;

    void populateSingleOutput(std::int32_t w = 1920, std::int32_t h = 1080, bool includeNv12 = true)
    {
        connectors.clear();
        crtcs.clear();
        planes.clear();

        KmsCrtcInfo crtc;
        crtc.crtcId = 31;
        crtc.pipeIndex = 0;
        crtc.active = true;
        crtc.props.active = 1001;
        crtc.props.modeId = 1002;
        crtc.props.vrrEnabled = 1005;
        crtcs.push_back(crtc);

        KmsConnectorInfo conn;
        conn.connectorId = 51;
        conn.connectorType = DRM_MODE_CONNECTOR_DisplayPort;
        conn.connectorTypeId = 1;
        conn.name = "DP-1";
        conn.connected = true;
        conn.currentCrtcId = 31;
        conn.possibleCrtcsMask = 0x1;
        conn.props.crtcId = 2001;
        conn.props.linkStatus = 2004;
        conn.hasLinkStatus = true;
        conn.linkStatus = DRM_MODE_LINK_STATUS_GOOD;

        KmsMode mode;
        mode.width = w;
        mode.height = h;
        mode.refreshMilliHz = 60000;
        mode.preferred = true;
        mode.name = "1920x1080";
        mode.raw.hdisplay = static_cast<std::uint16_t>(w);
        mode.raw.vdisplay = static_cast<std::uint16_t>(h);
        mode.raw.vrefresh = 60;
        conn.modes.push_back(mode);
        connectors.push_back(conn);

        KmsPlaneInfo primary;
        primary.planeId = 71;
        primary.possibleCrtcsMask = 0x1;
        primary.type = KmsPlaneType::Primary;
        primary.props.type = 3001;
        primary.props.fbId = 3002;
        primary.props.crtcId = 3003;
        primary.props.crtcX = 3004;
        primary.props.crtcY = 3005;
        primary.props.crtcW = 3006;
        primary.props.crtcH = 3007;
        primary.props.srcX = 3008;
        primary.props.srcY = 3009;
        primary.props.srcW = 3010;
        primary.props.srcH = 3011;
        primary.props.inFenceFd = 3013;
        primary.props.fbDamageClips = 3014;
        primary.formats = {
            DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
            DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
        };
        if (includeNv12) {
            primary.formats.push_back(DrmFormatModifier{DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR});
        }
        planes.push_back(primary);

        KmsPlaneInfo cursor;
        cursor.planeId = 81;
        cursor.possibleCrtcsMask = 0x1;
        cursor.type = KmsPlaneType::Cursor;
        cursor.props.type = 4001;
        cursor.props.fbId = 4002;
        cursor.props.crtcId = 4003;
        cursor.props.crtcX = 4004;
        cursor.props.crtcY = 4005;
        cursor.props.crtcW = 4006;
        cursor.props.crtcH = 4007;
        cursor.props.srcX = 4008;
        cursor.props.srcY = 4009;
        cursor.props.srcW = 4010;
        cursor.props.srcH = 4011;
        cursor.formats = {DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR}};
        planes.push_back(cursor);
    }

    [[nodiscard]] std::optional<std::uint64_t> lastPropValue(std::uint32_t objId, std::uint32_t propId) const noexcept
    {
        for (const AtomicPropUpdate& u : lastCommitUpdates) {
            if (u.objectId == objId && u.propId == propId) {
                return u.value;
            }
        }
        return std::nullopt;
    }
};

class FakeKmsOps final : public IKmsOps
{
public:
    explicit FakeKmsOps(std::shared_ptr<FakeKmsState> state)
        : m_state(std::move(state))
    {
    }

    bool initCaps(int, std::uint32_t& outCursorW, std::uint32_t& outCursorH, bool& outAddFb2Modifiers,
                  bool& outTimestampMonotonic) override
    {
        outCursorW = 64;
        outCursorH = 64;
        outAddFb2Modifiers = true;
        outTimestampMonotonic = true;
        return true;
    }

    bool probeResources(int, std::vector<KmsConnectorInfo>& outConnectors, std::vector<KmsCrtcInfo>& outCrtcs,
                        std::vector<KmsPlaneInfo>& outPlanes) override
    {
        outConnectors = m_state->connectors;
        outCrtcs = m_state->crtcs;
        outPlanes = m_state->planes;
        return true;
    }

    // This mock does not keep the routing.
    std::uint32_t connectorCrtc(int /*drmFd*/, const KmsConnectorInfo& /*connector*/) override
    {
        return 0;
    }

    std::uint32_t planeCrtc(int /*drmFd*/, std::uint32_t /*planeId*/) override
    {
        return 0;
    }

    bool createPropertyBlob(int, const void*, std::size_t, std::uint32_t& outBlobId) override
    {
        outBlobId = m_state->nextBlobId++;
        return true;
    }

    bool destroyPropertyBlob(int, std::uint32_t) override
    {
        return true;
    }

    int atomicCommit(int, std::span<const AtomicPropUpdate> updates, std::uint32_t flags, void*) override
    {
        if ((flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            ++m_state->testOnlyCount;
            return m_state->failTestOnly ? -EINVAL : 0;
        }
        if (m_state->failCommit) {
            return -EIO;
        }
        ++m_state->commitCount;
        m_state->lastCommitUpdates.assign(updates.begin(), updates.end());
        return 0;
    }

    bool primeFdToHandle(int, int, std::uint32_t& outHandle) override
    {
        outHandle = m_state->nextHandle++;
        return true;
    }

    bool closeBufferHandle(int, std::uint32_t) override
    {
        ++m_state->closedHandles;
        return true;
    }

    bool addFb2(int, std::uint32_t, std::uint32_t, std::uint32_t, const std::array<std::uint32_t, 4>&,
                const std::array<std::uint32_t, 4>&, const std::array<std::uint32_t, 4>&,
                const std::array<std::uint64_t, 4>&, bool, std::uint32_t& outFbId) override
    {
        outFbId = m_state->nextFbId++;
        m_state->activeFbs[outFbId] = 1;
        return true;
    }

    bool removeFb(int, std::uint32_t fbId) override
    {
        m_state->activeFbs.erase(fbId);
        return true;
    }

    bool createDumbBuffer(int, std::uint32_t width, std::uint32_t height, std::uint32_t, KmsDumbBuffer& outBuf) override
    {
        outBuf.handle = m_state->nextHandle++;
        outBuf.fbId = m_state->nextFbId++;
        outBuf.width = width;
        outBuf.height = height;
        outBuf.pitch = width * 4;
        outBuf.size = static_cast<std::uint64_t>(outBuf.pitch) * height;
        outBuf.mapped = new std::uint8_t[outBuf.size]();
        return true;
    }

    void destroyDumbBuffer(int, KmsDumbBuffer& buf) override
    {
        delete[] buf.mapped;
        buf = KmsDumbBuffer{};
    }

    bool handleDrmEvents(int, std::vector<KmsPageFlipEvent>& outFlips) override
    {
        outFlips.swap(m_state->queuedFlips);
        m_state->queuedFlips.clear();
        return true;
    }

private:
    std::shared_ptr<FakeKmsState> m_state;
};

// ── Headless backend spy for dynamic input config verification ───────────────

class ConfigSpyBackend final : public IBackend
{
public:
    explicit ConfigSpyBackend(std::vector<OutputSpec> specs)
        : m_inner(std::move(specs))
    {
    }

    std::string_view name() const noexcept override
    {
        return "config-spy";
    }

    bool start(Compositor& compositor) override
    {
        return m_inner.start(compositor);
    }

    void stop(Compositor& compositor) override
    {
        m_inner.stop(compositor);
    }

    using IBackend::applyInputDeviceConfig;
    void applyInputDeviceConfig(const TouchpadConfig& touchpad, const TabletConfig& tablet) override
    {
        lastTouchpad = touchpad;
        lastTablet = tablet;
        ++applyCount;
    }

    HeadlessBackend m_inner;
    TouchpadConfig lastTouchpad{};
    TabletConfig lastTablet{};
    int applyCount = 0;
};

// ── Wayland Client State ─────────────────────────────────────────────────────

struct FeedbackTrancheRecord
{
    std::uint32_t flags = 0;
    std::vector<DrmFormatModifier> formats;
};

struct FeedbackBatchRecord
{
    std::vector<DrmFormatModifier> table;
    std::vector<FeedbackTrancheRecord> tranches;
};

struct Phase9Client
{
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    wp_single_pixel_buffer_manager_v1* singlePixelMgr = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    wp_presentation* presentation = nullptr;
    zwp_pointer_gestures_v1* pointerGestures = nullptr;
    zwp_tablet_manager_v2* tabletMgr = nullptr;
    wp_cursor_shape_manager_v1* cursorShapeMgr = nullptr;

    // Feedback tracking
    std::vector<DrmFormatModifier> pendingTable;
    FeedbackTrancheRecord pendingTranche;
    std::vector<FeedbackTrancheRecord> pendingTranches;
    std::vector<FeedbackBatchRecord> feedbackBatches;

    // Preferred transform tracking
    std::vector<std::uint32_t> preferredTransforms;

    // Presentation tracking
    int presentedCount = 0;
    std::uint32_t lastPresentationFlags = 0;

    // Buffer release tracking
    int bufferAReleases = 0;
    int bufferBReleases = 0;

    // Pointer gestures tracking
    int swipeBegins = 0;
    int swipeUpdates = 0;
    int swipeEnds = 0;
    int swipeCancelled = 0;
    double lastSwipeDx = 0.0;
    double lastSwipeDy = 0.0;

    int pinchBegins = 0;
    int pinchUpdates = 0;
    int pinchEnds = 0;
    double lastPinchScale = 0.0;
    double lastPinchRotation = 0.0;

    int holdBegins = 0;
    int holdEnds = 0;
    int holdCancelled = 0;

    // Tablet v2 tracking
    zwp_tablet_seat_v2* tabletSeat = nullptr;
    std::vector<zwp_tablet_v2*> tablets;
    std::vector<zwp_tablet_tool_v2*> tools;
    std::vector<zwp_tablet_pad_v2*> pads;
    std::vector<zwp_tablet_pad_group_v2*> padGroups;
    std::vector<zwp_tablet_pad_ring_v2*> padRings;
    std::vector<zwp_tablet_pad_strip_v2*> padStrips;

    std::string tabletName;
    int tabletDoneCount = 0;
    int tabletRemovedCount = 0;
    int toolDoneCount = 0;
    int toolRemovedCount = 0;
    int toolCapabilitiesCount = 0;
    int toolProxInCount = 0;
    int toolProxOutCount = 0;
    std::uint32_t lastProxSerial = 0;
    int toolDownCount = 0;
    int toolUpCount = 0;
    int toolFrameCount = 0;
    double lastToolX = 0.0;
    double lastToolY = 0.0;
    std::uint32_t lastPressure = 0;
    std::uint32_t lastDistance = 0;
    double lastTiltX = 0.0;
    double lastTiltY = 0.0;
    double lastRotation = 0.0;
    std::int32_t lastSlider = 0;
    double lastWheelDeg = 0.0;
    std::int32_t lastWheelClicks = 0;
    int toolButtonCount = 0;

    int padDoneCount = 0;
    int padRemovedCount = 0;
    int padEnterCount = 0;
    int padLeaveCount = 0;
    int padButtonCount = 0;
    int padRingAngleCount = 0;
    double lastRingAngle = 0.0;
    int padStripPosCount = 0;
    std::uint32_t lastStripPos = 0;
    int padModeSwitchCount = 0;
    std::uint32_t lastPadMode = 0;
};

struct RawFormatEntry
{
    std::uint32_t format;
    std::uint32_t pad;
    std::uint64_t modifier;
};

const zwp_linux_dmabuf_feedback_v1_listener kFeedbackListener = {
    .done =
        [](void* data, zwp_linux_dmabuf_feedback_v1*) {
            auto* c = static_cast<Phase9Client*>(data);
            FeedbackBatchRecord batch;
            batch.table = c->pendingTable;
            batch.tranches = c->pendingTranches;
            c->feedbackBatches.push_back(std::move(batch));
            c->pendingTranches.clear();
        },
    .format_table =
        [](void* data, zwp_linux_dmabuf_feedback_v1*, int32_t fd, uint32_t size) {
            auto* c = static_cast<Phase9Client*>(data);
            c->pendingTable.clear();
            if (fd >= 0 && size >= sizeof(RawFormatEntry)) {
                void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
                if (mapped != MAP_FAILED) {
                    const std::size_t n = size / sizeof(RawFormatEntry);
                    const auto* entries = static_cast<const RawFormatEntry*>(mapped);
                    c->pendingTable.reserve(n);
                    for (std::size_t i = 0; i < n; ++i) {
                        c->pendingTable.push_back(DrmFormatModifier{entries[i].format, entries[i].modifier});
                    }
                    ::munmap(mapped, size);
                }
            }
            if (fd >= 0) {
                ::close(fd);
            }
        },
    .main_device = [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) { },
    .tranche_done =
        [](void* data, zwp_linux_dmabuf_feedback_v1*) {
            auto* c = static_cast<Phase9Client*>(data);
            c->pendingTranches.push_back(std::move(c->pendingTranche));
            c->pendingTranche = FeedbackTrancheRecord{};
        },
    .tranche_target_device = [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) { },
    .tranche_formats =
        [](void* data, zwp_linux_dmabuf_feedback_v1*, wl_array* indices) {
            auto* c = static_cast<Phase9Client*>(data);
            c->pendingTranche.formats.clear();
            const std::size_t n = indices->size / sizeof(std::uint16_t);
            const auto* idxPtr = static_cast<const std::uint16_t*>(indices->data);
            for (std::size_t i = 0; i < n; ++i) {
                if (idxPtr[i] < c->pendingTable.size()) {
                    c->pendingTranche.formats.push_back(c->pendingTable[idxPtr[i]]);
                }
            }
        },
    .tranche_flags =
        [](void* data, zwp_linux_dmabuf_feedback_v1*, uint32_t flags) {
            static_cast<Phase9Client*>(data)->pendingTranche.flags = flags;
        },
};

const wl_surface_listener kSurfaceListener = {
    .enter = [](void*, wl_surface*, wl_output*) { },
    .leave = [](void*, wl_surface*, wl_output*) { },
    .preferred_buffer_scale = [](void*, wl_surface*, int32_t) { },
    .preferred_buffer_transform =
        [](void* data, wl_surface*, uint32_t transform) {
            static_cast<Phase9Client*>(data)->preferredTransforms.push_back(transform);
        },
};

const wp_presentation_feedback_listener kPresListener = {
    .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
    .presented =
        [](void* data, struct wp_presentation_feedback* fb, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
           uint32_t flags) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->presentedCount;
            c->lastPresentationFlags = flags;
            wp_presentation_feedback_destroy(fb);
        },
    .discarded =
        [](void*, struct wp_presentation_feedback* fb) {
            wp_presentation_feedback_destroy(fb);
        },
};

const zwp_pointer_gesture_swipe_v1_listener kSwipeListener = {
    .begin =
        [](void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, uint32_t, wl_surface*, uint32_t) {
            ++static_cast<Phase9Client*>(data)->swipeBegins;
        },
    .update =
        [](void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, wl_fixed_t dx, wl_fixed_t dy) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->swipeUpdates;
            c->lastSwipeDx = wl_fixed_to_double(dx);
            c->lastSwipeDy = wl_fixed_to_double(dy);
        },
    .end =
        [](void* data, zwp_pointer_gesture_swipe_v1*, uint32_t, uint32_t, int32_t cancelled) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->swipeEnds;
            if (cancelled != 0) {
                ++c->swipeCancelled;
            }
        },
};

const zwp_pointer_gesture_pinch_v1_listener kPinchListener = {
    .begin =
        [](void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, wl_surface*, uint32_t) {
            ++static_cast<Phase9Client*>(data)->pinchBegins;
        },
    .update =
        [](void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, wl_fixed_t, wl_fixed_t, wl_fixed_t scale,
           wl_fixed_t rotation) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->pinchUpdates;
            c->lastPinchScale = wl_fixed_to_double(scale);
            c->lastPinchRotation = wl_fixed_to_double(rotation);
        },
    .end =
        [](void* data, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, int32_t) {
            ++static_cast<Phase9Client*>(data)->pinchEnds;
        },
};

const zwp_pointer_gesture_hold_v1_listener kHoldListener = {
    .begin =
        [](void* data, zwp_pointer_gesture_hold_v1*, uint32_t, uint32_t, wl_surface*, uint32_t) {
            ++static_cast<Phase9Client*>(data)->holdBegins;
        },
    .end =
        [](void* data, zwp_pointer_gesture_hold_v1*, uint32_t, uint32_t, int32_t cancelled) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->holdEnds;
            if (cancelled != 0) {
                ++c->holdCancelled;
            }
        },
};

const zwp_tablet_v2_listener kTabletListener = {
    .name =
        [](void* data, zwp_tablet_v2*, const char* name) {
            static_cast<Phase9Client*>(data)->tabletName = name ? name : "";
        },
    .id = [](void*, zwp_tablet_v2*, uint32_t, uint32_t) { },
    .path = [](void*, zwp_tablet_v2*, const char*) { },
    .done =
        [](void* data, zwp_tablet_v2*) {
            ++static_cast<Phase9Client*>(data)->tabletDoneCount;
        },
    .removed =
        [](void* data, zwp_tablet_v2*) {
            ++static_cast<Phase9Client*>(data)->tabletRemovedCount;
        },
#ifdef ZWP_TABLET_V2_BUSTYPE_SINCE_VERSION
    .bustype = [](void*, zwp_tablet_v2*, uint32_t) { },
#endif
};

const zwp_tablet_tool_v2_listener kToolListener = {
    .type = [](void*, zwp_tablet_tool_v2*, uint32_t) { },
    .hardware_serial = [](void*, zwp_tablet_tool_v2*, uint32_t, uint32_t) { },
    .hardware_id_wacom = [](void*, zwp_tablet_tool_v2*, uint32_t, uint32_t) { },
    .capability =
        [](void* data, zwp_tablet_tool_v2*, uint32_t) {
            ++static_cast<Phase9Client*>(data)->toolCapabilitiesCount;
        },
    .done =
        [](void* data, zwp_tablet_tool_v2*) {
            ++static_cast<Phase9Client*>(data)->toolDoneCount;
        },
    .removed =
        [](void* data, zwp_tablet_tool_v2*) {
            ++static_cast<Phase9Client*>(data)->toolRemovedCount;
        },
    .proximity_in =
        [](void* data, zwp_tablet_tool_v2*, uint32_t serial, zwp_tablet_v2*, wl_surface*) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->toolProxInCount;
            c->lastProxSerial = serial;
        },
    .proximity_out =
        [](void* data, zwp_tablet_tool_v2*) {
            ++static_cast<Phase9Client*>(data)->toolProxOutCount;
        },
    .down =
        [](void* data, zwp_tablet_tool_v2*, uint32_t) {
            ++static_cast<Phase9Client*>(data)->toolDownCount;
        },
    .up =
        [](void* data, zwp_tablet_tool_v2*) {
            ++static_cast<Phase9Client*>(data)->toolUpCount;
        },
    .motion =
        [](void* data, zwp_tablet_tool_v2*, wl_fixed_t x, wl_fixed_t y) {
            auto* c = static_cast<Phase9Client*>(data);
            c->lastToolX = wl_fixed_to_double(x);
            c->lastToolY = wl_fixed_to_double(y);
        },
    .pressure =
        [](void* data, zwp_tablet_tool_v2*, uint32_t p) {
            static_cast<Phase9Client*>(data)->lastPressure = p;
        },
    .distance =
        [](void* data, zwp_tablet_tool_v2*, uint32_t d) {
            static_cast<Phase9Client*>(data)->lastDistance = d;
        },
    .tilt =
        [](void* data, zwp_tablet_tool_v2*, wl_fixed_t tx, wl_fixed_t ty) {
            auto* c = static_cast<Phase9Client*>(data);
            c->lastTiltX = wl_fixed_to_double(tx);
            c->lastTiltY = wl_fixed_to_double(ty);
        },
    .rotation =
        [](void* data, zwp_tablet_tool_v2*, wl_fixed_t r) {
            static_cast<Phase9Client*>(data)->lastRotation = wl_fixed_to_double(r);
        },
    .slider =
        [](void* data, zwp_tablet_tool_v2*, int32_t s) {
            static_cast<Phase9Client*>(data)->lastSlider = s;
        },
    .wheel =
        [](void* data, zwp_tablet_tool_v2*, wl_fixed_t deg, int32_t clicks) {
            auto* c = static_cast<Phase9Client*>(data);
            c->lastWheelDeg = wl_fixed_to_double(deg);
            c->lastWheelClicks = clicks;
        },
    .button =
        [](void* data, zwp_tablet_tool_v2*, uint32_t, uint32_t, uint32_t) {
            ++static_cast<Phase9Client*>(data)->toolButtonCount;
        },
    .frame =
        [](void* data, zwp_tablet_tool_v2*, uint32_t) {
            ++static_cast<Phase9Client*>(data)->toolFrameCount;
        },
};

const zwp_tablet_pad_ring_v2_listener kPadRingListener = {
    .source = [](void*, zwp_tablet_pad_ring_v2*, uint32_t) { },
    .angle =
        [](void* data, zwp_tablet_pad_ring_v2*, wl_fixed_t deg) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->padRingAngleCount;
            c->lastRingAngle = wl_fixed_to_double(deg);
        },
    .stop = [](void*, zwp_tablet_pad_ring_v2*) { },
    .frame = [](void*, zwp_tablet_pad_ring_v2*, uint32_t) { },
};

const zwp_tablet_pad_strip_v2_listener kPadStripListener = {
    .source = [](void*, zwp_tablet_pad_strip_v2*, uint32_t) { },
    .position =
        [](void* data, zwp_tablet_pad_strip_v2*, uint32_t pos) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->padStripPosCount;
            c->lastStripPos = pos;
        },
    .stop = [](void*, zwp_tablet_pad_strip_v2*) { },
    .frame = [](void*, zwp_tablet_pad_strip_v2*, uint32_t) { },
};

const zwp_tablet_pad_group_v2_listener kPadGroupListener = {
    .buttons = [](void*, zwp_tablet_pad_group_v2*, wl_array*) { },
    .ring =
        [](void* data, zwp_tablet_pad_group_v2*, zwp_tablet_pad_ring_v2* ring) {
            auto* c = static_cast<Phase9Client*>(data);
            c->padRings.push_back(ring);
            zwp_tablet_pad_ring_v2_add_listener(ring, &kPadRingListener, c);
        },
    .strip =
        [](void* data, zwp_tablet_pad_group_v2*, zwp_tablet_pad_strip_v2* strip) {
            auto* c = static_cast<Phase9Client*>(data);
            c->padStrips.push_back(strip);
            zwp_tablet_pad_strip_v2_add_listener(strip, &kPadStripListener, c);
        },
    .modes = [](void*, zwp_tablet_pad_group_v2*, uint32_t) { },
    .done = [](void*, zwp_tablet_pad_group_v2*) { },
    .mode_switch =
        [](void* data, zwp_tablet_pad_group_v2*, uint32_t, uint32_t, uint32_t mode) {
            auto* c = static_cast<Phase9Client*>(data);
            ++c->padModeSwitchCount;
            c->lastPadMode = mode;
        },
#ifdef ZWP_TABLET_PAD_GROUP_V2_DIAL_SINCE_VERSION
    .dial = [](void*, zwp_tablet_pad_group_v2*, zwp_tablet_pad_dial_v2*) { },
#endif
};

const zwp_tablet_pad_v2_listener kPadListener = {
    .group =
        [](void* data, zwp_tablet_pad_v2*, zwp_tablet_pad_group_v2* grp) {
            auto* c = static_cast<Phase9Client*>(data);
            c->padGroups.push_back(grp);
            zwp_tablet_pad_group_v2_add_listener(grp, &kPadGroupListener, c);
        },
    .path = [](void*, zwp_tablet_pad_v2*, const char*) { },
    .buttons = [](void*, zwp_tablet_pad_v2*, uint32_t) { },
    .done =
        [](void* data, zwp_tablet_pad_v2*) {
            ++static_cast<Phase9Client*>(data)->padDoneCount;
        },
    .button =
        [](void* data, zwp_tablet_pad_v2*, uint32_t, uint32_t, uint32_t) {
            ++static_cast<Phase9Client*>(data)->padButtonCount;
        },
    .enter =
        [](void* data, zwp_tablet_pad_v2*, uint32_t, zwp_tablet_v2*, wl_surface*) {
            ++static_cast<Phase9Client*>(data)->padEnterCount;
        },
    .leave =
        [](void* data, zwp_tablet_pad_v2*, uint32_t, wl_surface*) {
            ++static_cast<Phase9Client*>(data)->padLeaveCount;
        },
    .removed =
        [](void* data, zwp_tablet_pad_v2*) {
            ++static_cast<Phase9Client*>(data)->padRemovedCount;
        },
};

const zwp_tablet_seat_v2_listener kTabletSeatListener = {
    .tablet_added =
        [](void* data, zwp_tablet_seat_v2*, zwp_tablet_v2* tab) {
            auto* c = static_cast<Phase9Client*>(data);
            c->tablets.push_back(tab);
            zwp_tablet_v2_add_listener(tab, &kTabletListener, c);
        },
    .tool_added =
        [](void* data, zwp_tablet_seat_v2*, zwp_tablet_tool_v2* tool) {
            auto* c = static_cast<Phase9Client*>(data);
            c->tools.push_back(tool);
            zwp_tablet_tool_v2_add_listener(tool, &kToolListener, c);
        },
    .pad_added =
        [](void* data, zwp_tablet_seat_v2*, zwp_tablet_pad_v2* pad) {
            auto* c = static_cast<Phase9Client*>(data);
            c->pads.push_back(pad);
            zwp_tablet_pad_v2_add_listener(pad, &kPadListener, c);
        },
};

const xdg_wm_base_listener kXdgWmListener = {
    .ping =
        [](void*, xdg_wm_base* wm, uint32_t serial) {
            xdg_wm_base_pong(wm, serial);
        },
};

const xdg_surface_listener kXdgSurfaceListener = {
    .configure =
        [](void*, xdg_surface* xs, uint32_t serial) {
            xdg_surface_ack_configure(xs, serial);
        },
};

const xdg_toplevel_listener kXdgToplevelListener = {
    .configure = [](void*, xdg_toplevel*, int32_t, int32_t, wl_array*) { },
    .close = [](void*, xdg_toplevel*) { },
    .configure_bounds = [](void*, xdg_toplevel*, int32_t, int32_t) { },
    .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
};

const wl_registry_listener kRegistryListener = {
    .global =
        [](void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
            auto* c = static_cast<Phase9Client*>(data);
            if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                c->compositor = static_cast<wl_compositor*>(
                    wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(ver, 6)));
            } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
            } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                c->seat =
                    static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min<uint32_t>(ver, 8)));
            } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                c->xdgWmBase = static_cast<xdg_wm_base*>(
                    wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 5)));
                xdg_wm_base_add_listener(c->xdgWmBase, &kXdgWmListener, c);
            } else if (std::strcmp(iface, wp_single_pixel_buffer_manager_v1_interface.name) == 0) {
                c->singlePixelMgr = static_cast<wp_single_pixel_buffer_manager_v1*>(
                    wl_registry_bind(reg, name, &wp_single_pixel_buffer_manager_v1_interface, 1));
            } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
                c->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
                    wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min<uint32_t>(ver, 5)));
            } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
                c->presentation = static_cast<wp_presentation*>(
                    wl_registry_bind(reg, name, &wp_presentation_interface, std::min<uint32_t>(ver, 2)));
            } else if (std::strcmp(iface, zwp_pointer_gestures_v1_interface.name) == 0) {
                c->pointerGestures = static_cast<zwp_pointer_gestures_v1*>(
                    wl_registry_bind(reg, name, &zwp_pointer_gestures_v1_interface, std::min<uint32_t>(ver, 3)));
            } else if (std::strcmp(iface, zwp_tablet_manager_v2_interface.name) == 0) {
                c->tabletMgr = static_cast<zwp_tablet_manager_v2*>(
                    wl_registry_bind(reg, name, &zwp_tablet_manager_v2_interface, 1));
            } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
                c->cursorShapeMgr = static_cast<wp_cursor_shape_manager_v1*>(
                    wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1));
            }
        },
    .global_remove = [](void*, wl_registry*, uint32_t) { },
};

void destroyClientGlobals(Phase9Client& c)
{
    for (auto* r : c.padRings) {
        zwp_tablet_pad_ring_v2_destroy(r);
    }
    for (auto* s : c.padStrips) {
        zwp_tablet_pad_strip_v2_destroy(s);
    }
    for (auto* g : c.padGroups) {
        zwp_tablet_pad_group_v2_destroy(g);
    }
    for (auto* p : c.pads) {
        zwp_tablet_pad_v2_destroy(p);
    }
    for (auto* t : c.tools) {
        zwp_tablet_tool_v2_destroy(t);
    }
    for (auto* tab : c.tablets) {
        zwp_tablet_v2_destroy(tab);
    }
    if (c.tabletSeat) {
        zwp_tablet_seat_v2_destroy(c.tabletSeat);
    }
    if (c.cursorShapeMgr) {
        wp_cursor_shape_manager_v1_destroy(c.cursorShapeMgr);
    }
    if (c.tabletMgr) {
        zwp_tablet_manager_v2_destroy(c.tabletMgr);
    }
    if (c.pointerGestures) {
        zwp_pointer_gestures_v1_release(c.pointerGestures);
    }
    if (c.presentation) {
        wp_presentation_destroy(c.presentation);
    }
    if (c.dmabuf) {
        zwp_linux_dmabuf_v1_destroy(c.dmabuf);
    }
    if (c.singlePixelMgr) {
        wp_single_pixel_buffer_manager_v1_destroy(c.singlePixelMgr);
    }
    if (c.xdgWmBase) {
        xdg_wm_base_destroy(c.xdgWmBase);
    }
    if (c.pointer) {
        wl_pointer_release(c.pointer);
    }
    if (c.seat) {
        wl_seat_release(c.seat);
    }
    if (c.shm) {
        wl_shm_destroy(c.shm);
    }
    if (c.compositor) {
        wl_compositor_destroy(c.compositor);
    }
}

[[nodiscard]] wl_buffer* createLinearDmabuf(zwp_linux_dmabuf_v1* dmabuf, std::int32_t w, std::int32_t h,
                                            std::uint32_t fourcc = DRM_FORMAT_XRGB8888)
{
    const std::uint32_t stride = static_cast<std::uint32_t>(w) * 4u;
    const int fd = createMemFd(static_cast<std::size_t>(stride) * static_cast<std::size_t>(h));
    if (fd < 0) {
        return nullptr;
    }
    zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, stride, 0, 0);
    wl_buffer* buf = zwp_linux_buffer_params_v1_create_immed(params, w, h, fourcc, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    ::close(fd);
    return buf;
}

[[nodiscard]] wl_buffer* createNv12Dmabuf(zwp_linux_dmabuf_v1* dmabuf, std::int32_t w, std::int32_t h)
{
    const std::uint32_t yStride = static_cast<std::uint32_t>(w);
    const std::size_t ySize = static_cast<std::size_t>(yStride) * static_cast<std::size_t>(h);
    const std::size_t uvSize = ySize / 2;
    const int fd = createMemFd(ySize + uvSize);
    if (fd < 0) {
        return nullptr;
    }
    zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, yStride, 0, 0);
    zwp_linux_buffer_params_v1_add(params, fd, 1, static_cast<std::uint32_t>(ySize), yStride, 0, 0);
    wl_buffer* buf = zwp_linux_buffer_params_v1_create_immed(params, w, h, DRM_FORMAT_NV12, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    ::close(fd);
    return buf;
}

[[nodiscard]] wl_buffer* createShmBuffer(wl_shm* shm, std::int32_t w, std::int32_t h)
{
    const std::int32_t stride = w * 4;
    const std::size_t bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
    const int fd = createMemFd(bytes);
    if (fd < 0) {
        return nullptr;
    }
    wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(bytes));
    wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    ::close(fd);
    return buf;
}

} // namespace

class TestPhase9ScanoutInput : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void blackBackgroundElisionAndIneligibility();
    void kmsDirectScanoutCacheAndZeroCopyPresentation();
    void directScanoutBufferReleaseOwnership();
    void debouncedScanoutDmabufFeedbackAndPreferredTransform();
    void pointerGesturesV3Protocol();
    void tabletV2ProtocolAndConfigMapping();
    void touchpadAndTabletConfigParsersAndDynamicApply();
    void inputOverridesPressureCurveAndXcursorParser();
    void defaultBrandingCursorThemesAndPrecedence();
    void focusKeyboardAndCursorPoliciesRuntime();
    void inactivityHidesAPointerThatNeverMoved();
    void bindingsActionsFlagsSubmapsAndSwitches();
    void gesturesHotCornersScreencastPrivacyAndDirectScanoutToggle();
};

void TestPhase9ScanoutInput::blackBackgroundElisionAndIneligibility()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1920;
    spec.height = 1080;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-elision"));

    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();
    DmabufBackendHooks hooks{};
    comp.setDmabufConfig(static_cast<dev_t>(0xE200), {},
                         {DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
                          DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR}},
                         hooks);

    wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    Phase9Client c;
    wl_registry* reg = wl_display_get_registry(cDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &c);
    pumpWayland(comp, cDisp);

    auto cleanup = qScopeGuard([&]() {
        destroyClientGlobals(c);
        wl_registry_destroy(reg);
        wl_display_disconnect(cDisp);
        comp.shutdown();
    });

    QVERIFY(c.compositor != nullptr);
    QVERIFY(c.dmabuf != nullptr);
    QVERIFY(c.singlePixelMgr != nullptr);

    // 1. Fullscreen opaque dma-buf surface -> Candidate.
    wl_surface* videoSurf = wl_compositor_create_surface(c.compositor);
    wl_buffer* fullBuf = createLinearDmabuf(c.dmabuf, 1920, 1080);
    QVERIFY(fullBuf != nullptr);
    wl_surface_attach(videoSurf, fullBuf, 0, 0);
    wl_surface_commit(videoSurf);
    pumpWayland(comp, cDisp);

    SurfaceId videoSid;
    comp.surfaces().forEach([&](SurfaceId sid, const SurfaceHot& sh, const SurfaceCold&) {
        if (sh.committed.mapped && sh.committed.isDmabuf) {
            videoSid = sid;
        }
    });
    QVERIFY(videoSid.isValid());
    const SurfaceHot* videoHot = comp.surfaces().hot(videoSid);
    QVERIFY(videoHot != nullptr);
    comp.scene().reparent(videoHot->containerNode, comp.scene().root());
    comp.scene().setEnabled(videoHot->containerNode, true);
    comp.scene().setEnabled(videoHot->contentNode, true);
    comp.scene().setGeometry(videoHot->containerNode, RectI{0, 0, 1920, 1080});
    comp.scene().setGeometry(videoHot->contentNode, RectI{0, 0, 1920, 1080});

    DirectScanoutPlan plan = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(plan.status, DirectScanoutStatus::Candidate);
    QVERIFY(plan.isDmabuf);
    QVERIFY(plan.transformMatchesOutput);
    QCOMPARE(plan.dstPixels, (RectI{0, 0, 1920, 1080}));
    QVERIFY(!plan.elidedBlackBackground);

    // 2. Letterboxed surface (1920x800 centered at y=140) over non-black desktop clear color -> Ineligible.
    wl_buffer* letterBuf = createLinearDmabuf(c.dmabuf, 1920, 800);
    QVERIFY(letterBuf != nullptr);
    wl_surface_attach(videoSurf, letterBuf, 0, 0);
    wl_surface_commit(videoSurf);
    pumpWayland(comp, cDisp);
    comp.scene().setEnabled(videoHot->containerNode, true);
    comp.scene().setEnabled(videoHot->contentNode, true);
    comp.scene().setGeometry(videoHot->containerNode, RectI{0, 140, 1920, 800});
    comp.scene().setGeometry(videoHot->contentNode, RectI{0, 0, 1920, 800});

    plan = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(plan.status, DirectScanoutStatus::Ineligible);

    // 3. Add a pure-black opaque NodeKind::Rect below -> Elided, Candidate with letterboxed CRTC rect!
    const NodeId blackRect = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(blackRect, RectI{0, 0, 1920, 1080});
    comp.scene().setColor(blackRect, {0.0f, 0.0f, 0.0f, 1.0f});
    // Keep blackRect strictly below videoHot->containerNode in stacking order.
    comp.scene().reparent(videoHot->containerNode, comp.scene().root());

    plan = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(plan.status, DirectScanoutStatus::Candidate);
    QVERIFY(plan.elidedBlackBackground);
    QCOMPARE(plan.dstPixels, (RectI{0, 140, 1920, 800}));
    QCOMPARE(plan.srcW, 1920.0);
    QCOMPARE(plan.srcH, 800.0);

    // 4. Non-black rect below -> Ineligible.
    comp.scene().setColor(blackRect, {0.1f, 0.0f, 0.0f, 1.0f});
    plan = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(plan.status, DirectScanoutStatus::Ineligible);
    comp.scene().destroyNode(blackRect);

    // 5. Pure-black opaque wp_single_pixel_buffer_v1 surface below -> Elided, Candidate!
    wl_surface* spSurf = wl_compositor_create_surface(c.compositor);
    wl_buffer* spBuf = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(c.singlePixelMgr, 0, 0, 0, 0xFFFFFFFFu);
    wl_surface_attach(spSurf, spBuf, 0, 0);
    wl_surface_commit(spSurf);
    pumpWayland(comp, cDisp);

    SurfaceId spSid;
    comp.surfaces().forEach([&](SurfaceId sid, const SurfaceHot& sh, const SurfaceCold&) {
        if (sh.committed.mapped && sh.committed.isSinglePixel) {
            spSid = sid;
        }
    });
    QVERIFY(spSid.isValid());
    const SurfaceHot* spHot = comp.surfaces().hot(spSid);
    QVERIFY(spHot != nullptr);
    comp.scene().reparent(spHot->containerNode, comp.scene().root());
    comp.scene().setEnabled(spHot->containerNode, true);
    comp.scene().setEnabled(spHot->contentNode, true);
    comp.scene().setGeometry(spHot->containerNode, RectI{0, 0, 1920, 1080});
    comp.scene().setGeometry(spHot->contentNode, RectI{0, 0, 1920, 1080});
    comp.scene().reparent(videoHot->containerNode, comp.scene().root());

    plan = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(plan.status, DirectScanoutStatus::Candidate);
    QVERIFY(plan.elidedBlackBackground);
    QCOMPARE(plan.dstPixels, (RectI{0, 140, 1920, 800}));

    // 6. Non-zero corner radii -> Ineligible.
    comp.scene().setCornerRadii(videoHot->contentNode, {8, 8, 8, 8});
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Ineligible);
    comp.scene().setCornerRadii(videoHot->contentNode, {0, 0, 0, 0});

    // 7. Active software gamma LUT -> Ineligible.
    std::vector<std::uint16_t> lut(256, 32768);
    QVERIFY(comp.setOutputGammaLut(outId, lut, lut, lut));
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Ineligible);
    QVERIFY(comp.clearOutputGammaLut(outId));

    // 8. Software cursor on output -> Ineligible.
    SoftwareCursorState swCur;
    swCur.visible = true;
    swCur.logicalX = 100;
    swCur.logicalY = 100;
    swCur.width = 16;
    swCur.height = 16;
    comp.setSoftwareCursor(swCur);
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Ineligible);
    swCur.visible = false;
    comp.setSoftwareCursor(swCur);

    // 9. DebugRenderMode::DamageHighlight -> Ineligible.
    comp.setDebugRenderMode(DebugRenderMode::DamageHighlight);
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Ineligible);
    comp.setDebugRenderMode(DebugRenderMode::None);

    // 10. Fractional scale with non-integer scaled letterbox edge -> Ineligible.
    QVERIFY(comp.setOutputScale(outId, 1.5));
    comp.scene().setGeometry(videoHot->containerNode, RectI{0, 1, 1280, 501});
    comp.scene().setGeometry(videoHot->contentNode, RectI{0, 0, 1280, 501});
    QCOMPARE(comp.evaluateOutputDirectScanout(outId).status, DirectScanoutStatus::Ineligible);

    wl_buffer_destroy(spBuf);
    wl_surface_destroy(spSurf);
    wl_buffer_destroy(letterBuf);
    wl_buffer_destroy(fullBuf);
    wl_surface_destroy(videoSurf);
    pumpWayland(comp, cDisp);
}

void TestPhase9ScanoutInput::kmsDirectScanoutCacheAndZeroCopyPresentation()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    auto seatState = std::make_shared<FakeSeatState>();
    auto kmsState = std::make_shared<FakeKmsState>();
    kmsState->populateSingleOutput(1920, 1080, true);

    DrmBackendOptions opts;
    opts.preferredCardPath = "/dev/dri/card0";
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<FakeSeatOps>(seatState);
    opts.kmsOps = std::make_unique<FakeKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts)), "phosphor-p9-kms"));
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    DmabufBackendHooks hooks{};
    comp.setDmabufConfig(drm->drmDeviceId(), {},
                         {DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
                          DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR}},
                         hooks);

    wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    Phase9Client c;
    wl_registry* reg = wl_display_get_registry(cDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &c);
    pumpWayland(comp, cDisp);

    auto cleanup = qScopeGuard([&]() {
        destroyClientGlobals(c);
        wl_registry_destroy(reg);
        wl_display_disconnect(cDisp);
        comp.shutdown();
    });

    QVERIFY(c.compositor != nullptr);
    QVERIFY(c.xdgWmBase != nullptr);
    QVERIFY(c.dmabuf != nullptr);
    QVERIFY(c.presentation != nullptr);

    // Letterboxed video (1920x800 centered at y=140) over pure-black opaque rect.
    const NodeId blackRect = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(blackRect, RectI{0, 0, 1920, 1080});
    comp.scene().setColor(blackRect, {0.0f, 0.0f, 0.0f, 1.0f});

    wl_surface* surf = wl_compositor_create_surface(c.compositor);
    xdg_surface* xSurf = xdg_wm_base_get_xdg_surface(c.xdgWmBase, surf);
    xdg_surface_add_listener(xSurf, &kXdgSurfaceListener, &c);
    xdg_toplevel* xTop = xdg_surface_get_toplevel(xSurf);
    xdg_toplevel_add_listener(xTop, &kXdgToplevelListener, &c);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    wl_buffer* buf = createLinearDmabuf(c.dmabuf, 1920, 800);
    QVERIFY(buf != nullptr);
    struct wp_presentation_feedback* fb1 = wp_presentation_feedback(c.presentation, surf);
    wp_presentation_feedback_add_listener(fb1, &kPresListener, &c);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{0, 140, 1920, 800}));
    const ViewHot* vh = comp.views().hot(vid);
    QVERIFY(vh != nullptr);
    comp.scene().placeBefore(blackRect, vh->viewRootNode);

    // Record a clean swapchain buffer key in OutputDamageRing first.
    comp.runVisibilityAndDamage();
    OutputDamageRing* ring = comp.outputDamageRing(outId);
    QVERIFY(ring != nullptr);
    ring->commitFrame(42);

    const DirectScanoutPlan plan = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(plan.status, DirectScanoutStatus::Candidate);
    QVERIFY(comp.trySubmitDirectScanout(outId, plan, 1'000'000'000ULL));

    // Verify primary plane CRTC_* and SRC_* properties in atomic commit!
    QCOMPARE(kmsState->lastPropValue(71, 3004).value_or(999), std::uint64_t{0});
    QCOMPARE(kmsState->lastPropValue(71, 3005).value_or(999), std::uint64_t{140});
    QCOMPARE(kmsState->lastPropValue(71, 3006).value_or(999), std::uint64_t{1920});
    QCOMPARE(kmsState->lastPropValue(71, 3007).value_or(999), std::uint64_t{800});
    QCOMPARE(kmsState->lastPropValue(71, 3010).value_or(999), std::uint64_t{1920} << 16);
    QCOMPARE(kmsState->lastPropValue(71, 3011).value_or(999), std::uint64_t{800} << 16);

    // OutputDamageRing must require full redraw for composed swapchain key 42 after direct scanout,
    // without leaving idle current-frame damage that would trigger redundant page flips.
    QVERIFY(!ring->hasCurrentDamage());
    OutputDamageRing::DamageList dmgAfterScanout;
    ring->acquireBufferDamage(42, dmgAfterScanout);
    QCOMPARE(dmgAfterScanout.extents(), (RectI{0, 0, 1920, 1080}));

    // Complete the page flip -> ZERO_COPY flag delivered on wp_presentation.presented.
    kmsState->queuedFlips.push_back(KmsPageFlipEvent{31, 1'016'666'667ULL, 10, false, false});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);
    QCOMPARE(c.presentedCount, 1);
    QVERIFY((c.lastPresentationFlags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) != 0);

    // Second flip establishes the steady-state (non-modeset) scanout config cache entry.
    // The third identical flip hits the cache with zero additional TEST_ONLY calls.
    QVERIFY(comp.trySubmitDirectScanout(outId, plan, 1'033'333'333ULL));
    kmsState->queuedFlips.push_back(KmsPageFlipEvent{31, 1'050'000'000ULL, 11, false, false});
    QVERIFY(drm->dispatchPageFlips());
    const std::uint64_t testsAfterSteadyState = drm->kms().scanoutTestOnlyCalls();
    QVERIFY(comp.trySubmitDirectScanout(outId, plan, 1'066'666'666ULL));
    QCOMPARE(drm->kms().scanoutTestOnlyCalls(), testsAfterSteadyState);
    kmsState->queuedFlips.push_back(KmsPageFlipEvent{31, 1'083'333'333ULL, 12, false, false});
    QVERIFY(drm->dispatchPageFlips());

    // Simulate KMS TEST_ONLY rejection on a new config -> trySubmitDirectScanout fails cleanly.
    drm->kms().clearScanoutConfigCache();
    kmsState->failTestOnly = true;
    QVERIFY(!comp.trySubmitDirectScanout(outId, plan, 1'066'666'666ULL));
    kmsState->failTestOnly = false;

    xdg_toplevel_destroy(xTop);
    xdg_surface_destroy(xSurf);
    wl_buffer_destroy(buf);
    wl_surface_destroy(surf);
    pumpWayland(comp, cDisp);
}

void TestPhase9ScanoutInput::directScanoutBufferReleaseOwnership()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    auto seatState = std::make_shared<FakeSeatState>();
    auto kmsState = std::make_shared<FakeKmsState>();
    kmsState->populateSingleOutput(1920, 1080, true);

    DrmBackendOptions opts;
    opts.preferredCardPath = "/dev/dri/card0";
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<FakeSeatOps>(seatState);
    opts.kmsOps = std::make_unique<FakeKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts)), "phosphor-p9-release"));
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    DmabufBackendHooks hooks{};
    comp.setDmabufConfig(drm->drmDeviceId(), {}, {DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}},
                         hooks);

    wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    Phase9Client c;
    wl_registry* reg = wl_display_get_registry(cDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &c);
    pumpWayland(comp, cDisp);

    auto cleanup = qScopeGuard([&]() {
        destroyClientGlobals(c);
        wl_registry_destroy(reg);
        wl_display_disconnect(cDisp);
        comp.shutdown();
    });

    static const wl_buffer_listener kBufAListener = {
        .release =
            [](void* data, wl_buffer*) {
                ++static_cast<Phase9Client*>(data)->bufferAReleases;
            },
    };
    static const wl_buffer_listener kBufBListener = {
        .release =
            [](void* data, wl_buffer*) {
                ++static_cast<Phase9Client*>(data)->bufferBReleases;
            },
    };

    QVERIFY(c.compositor != nullptr);
    QVERIFY(c.dmabuf != nullptr);

    wl_surface* surf = wl_compositor_create_surface(c.compositor);
    wl_buffer* bufA = createLinearDmabuf(c.dmabuf, 1920, 1080);
    wl_buffer* bufB = createLinearDmabuf(c.dmabuf, 1920, 1080);
    QVERIFY(bufA != nullptr);
    QVERIFY(bufB != nullptr);
    wl_buffer_add_listener(bufA, &kBufAListener, &c);
    wl_buffer_add_listener(bufB, &kBufBListener, &c);

    // Commit buffer A and scan it out directly.
    wl_surface_attach(surf, bufA, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId sid = comp.surfaces().ids().front();
    const SurfaceHot* sh = comp.surfaces().hot(sid);
    QVERIFY(sh != nullptr);
    comp.scene().reparent(sh->containerNode, comp.scene().root());
    comp.scene().setEnabled(sh->containerNode, true);
    comp.scene().setEnabled(sh->contentNode, true);
    comp.scene().setGeometry(sh->containerNode, RectI{0, 0, 1920, 1080});
    comp.scene().setGeometry(sh->contentNode, RectI{0, 0, 1920, 1080});

    const DirectScanoutPlan planA = comp.evaluateOutputDirectScanout(outId);
    QVERIFY(comp.trySubmitDirectScanout(outId, planA, 100));
    kmsState->queuedFlips.push_back(KmsPageFlipEvent{31, 200, 1, false, false});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);
    QCOMPARE(c.bufferAReleases, 0);

    // Client commits buffer B while buffer A is still active on the KMS plane!
    wl_surface_attach(surf, bufB, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);
    comp.scene().setEnabled(sh->containerNode, true);
    comp.scene().setEnabled(sh->contentNode, true);

    // Buffer A MUST NOT be released yet because KMS is still scanning it out!
    QCOMPARE(c.bufferAReleases, 0);

    // Submit buffer B for direct scanout. Before its flip completes, buffer A stays pinned.
    const DirectScanoutPlan planB = comp.evaluateOutputDirectScanout(outId);
    QVERIFY(comp.trySubmitDirectScanout(outId, planB, 300));
    pumpWayland(comp, cDisp);
    QCOMPARE(c.bufferAReleases, 0);

    // Complete buffer B's page flip -> NOW buffer A is replaced and released!
    kmsState->queuedFlips.push_back(KmsPageFlipEvent{31, 400, 2, false, false});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);
    QCOMPARE(c.bufferAReleases, 1);
    QCOMPARE(c.bufferBReleases, 0);

    // VT switch away releases active pin on buffer B once unreferenced by surface.
    wl_surface_attach(surf, nullptr, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.bufferBReleases, 0);
    if (seatState->cbs.onDisableSeat) {
        seatState->cbs.onDisableSeat(seatState->cbs.userData);
    }
    pumpWayland(comp, cDisp);
    QCOMPARE(c.bufferBReleases, 1);

    wl_buffer_destroy(bufB);
    wl_buffer_destroy(bufA);
    wl_surface_destroy(surf);
    pumpWayland(comp, cDisp);
}

void TestPhase9ScanoutInput::debouncedScanoutDmabufFeedbackAndPreferredTransform()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    auto seatState = std::make_shared<FakeSeatState>();
    auto kmsState = std::make_shared<FakeKmsState>();
    kmsState->populateSingleOutput(1920, 1080, /*includeNv12=*/true);

    DrmBackendOptions opts;
    opts.preferredCardPath = "/dev/dri/card0";
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<FakeSeatOps>(seatState);
    opts.kmsOps = std::make_unique<FakeKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts)), "phosphor-p9-feedback"));
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    // Rotate output 90 degrees so preferred_buffer_transform transitions are observable.
    QVERIFY(comp.setOutputTransform(outId, WL_OUTPUT_TRANSFORM_90));

    // Default QRhi tranche only supports XRGB8888 (not NV12). The primary plane also supports NV12.
    DmabufBackendHooks hooks{};
    hooks.importDmabuf = [](void*, BufferId, const ClientDmabufDesc& desc) -> bool {
        return desc.drmFormat != DRM_FORMAT_NV12; // Simulate QRhi refusing NV12
    };
    comp.setDmabufConfig(drm->drmDeviceId(), {}, {DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}},
                         hooks);

    wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    Phase9Client c;
    wl_registry* reg = wl_display_get_registry(cDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &c);
    pumpWayland(comp, cDisp);

    auto cleanup = qScopeGuard([&]() {
        destroyClientGlobals(c);
        wl_registry_destroy(reg);
        wl_display_disconnect(cDisp);
        comp.shutdown();
    });

    QVERIFY(c.compositor != nullptr);
    QVERIFY(c.dmabuf != nullptr);

    wl_surface* surf = wl_compositor_create_surface(c.compositor);
    wl_surface_add_listener(surf, &kSurfaceListener, &c);
    zwp_linux_dmabuf_feedback_v1* fb = zwp_linux_dmabuf_v1_get_surface_feedback(c.dmabuf, surf);
    zwp_linux_dmabuf_feedback_v1_add_listener(fb, &kFeedbackListener, &c);
    wl_buffer* buf = createLinearDmabuf(c.dmabuf, 1080, 1920);
    QVERIFY(buf != nullptr);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    // Initial feedback: 1 tranche (default composition only, no SCANOUT flag).
    QCOMPARE(c.feedbackBatches.size(), std::size_t{1});
    QCOMPARE(c.feedbackBatches.back().tranches.size(), std::size_t{1});
    QCOMPARE(c.feedbackBatches.back().tranches[0].flags, 0u);

    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId sid = comp.surfaces().ids().front();
    const SurfaceHot* sh = comp.surfaces().hot(sid);
    QVERIFY(sh != nullptr);
    comp.scene().reparent(sh->containerNode, comp.scene().root());
    comp.scene().setEnabled(sh->containerNode, true);
    comp.scene().setEnabled(sh->contentNode, true);
    const OutputHot* oh = comp.outputs().hot(outId);
    QVERIFY(oh != nullptr);
    const RectI outGeom = oh->logicalGeometry;
    comp.scene().setGeometry(sh->containerNode, outGeom);
    comp.scene().setGeometry(sh->contentNode, RectI{0, 0, outGeom.width, outGeom.height});

    // Run visibility first: not yet a scanout candidate -> preferred_buffer_transform is NORMAL (0).
    comp.runVisibilityAndDamage();
    pumpWayland(comp, cDisp);
    QVERIFY(!c.preferredTransforms.empty());
    QCOMPARE(c.preferredTransforms.back(), static_cast<std::uint32_t>(WL_OUTPUT_TRANSFORM_NORMAL));

    // Frames 1 & 2 of candidacy: debounce counter < 3 -> no feedback churn yet!
    (void)comp.evaluateOutputDirectScanout(outId);
    (void)comp.evaluateOutputDirectScanout(outId);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.feedbackBatches.size(), std::size_t{1});

    // Frame 3: debounce counter reaches 3 -> SCANOUT tranche (including plane-only NV12) + rotated transform!
    (void)comp.evaluateOutputDirectScanout(outId);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.feedbackBatches.size(), std::size_t{2});
    QCOMPARE(c.feedbackBatches.back().tranches.size(), std::size_t{2});
    QCOMPARE(c.feedbackBatches.back().tranches[0].flags,
             static_cast<std::uint32_t>(ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT));
    bool foundNv12 = false;
    for (const DrmFormatModifier& fm : c.feedbackBatches.back().tranches[0].formats) {
        if (fm.drmFormat == DRM_FORMAT_NV12) {
            foundNv12 = true;
            break;
        }
    }
    QVERIFY(foundNv12);
    QCOMPARE(c.preferredTransforms.back(), static_cast<std::uint32_t>(WL_OUTPUT_TRANSFORM_90));

    // Client can now allocate a plane-only NV12 dma-buf wl_buffer even though QRhi refuses NV12!
    wl_buffer* nv12Buf = createNv12Dmabuf(c.dmabuf, 1920, 1080);
    QVERIFY(nv12Buf != nullptr);
    pumpWayland(comp, cDisp);
    QVERIFY(wl_display_get_error(cDisp) == 0);

    // Frames 4 & 5: duplicate feedback MUST be suppressed!
    (void)comp.evaluateOutputDirectScanout(outId);
    (void)comp.evaluateOutputDirectScanout(outId);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.feedbackBatches.size(), std::size_t{2});

    // Transient 1-frame popup overlay: counter drops 3 -> 2, does NOT churn feedback!
    const NodeId popupRect = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(popupRect, RectI{50, 50, 100, 100});
    comp.scene().setColor(popupRect, {0.8f, 0.2f, 0.2f, 1.0f});
    (void)comp.evaluateOutputDirectScanout(outId);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.feedbackBatches.size(), std::size_t{2});

    // Sustained overlay for 2 more frames (counter 2 -> 1 -> 0): drops scanout tranche & restores NORMAL transform!
    (void)comp.evaluateOutputDirectScanout(outId);
    (void)comp.evaluateOutputDirectScanout(outId);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.feedbackBatches.size(), std::size_t{3});
    QCOMPARE(c.feedbackBatches.back().tranches.size(), std::size_t{1});
    QCOMPARE(c.feedbackBatches.back().tranches[0].flags, 0u);
    QCOMPARE(c.preferredTransforms.back(), static_cast<std::uint32_t>(WL_OUTPUT_TRANSFORM_NORMAL));

    // In-flight NV12 buffer creation right after tranche deactivation must not cause a protocol error.
    wl_buffer* lateNv12Buf = createNv12Dmabuf(c.dmabuf, 1920, 1080);
    QVERIFY(lateNv12Buf != nullptr);
    pumpWayland(comp, cDisp);
    QCOMPARE(wl_display_get_error(cDisp), 0);

    comp.scene().destroyNode(popupRect);
    wl_buffer_destroy(lateNv12Buf);
    wl_buffer_destroy(nv12Buf);
    zwp_linux_dmabuf_feedback_v1_destroy(fb);
    wl_buffer_destroy(buf);
    wl_surface_destroy(surf);
    pumpWayland(comp, cDisp);
}

void TestPhase9ScanoutInput::pointerGesturesV3Protocol()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-gestures"));

    wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    Phase9Client c;
    wl_registry* reg = wl_display_get_registry(cDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &c);
    pumpWayland(comp, cDisp);

    auto cleanup = qScopeGuard([&]() {
        destroyClientGlobals(c);
        wl_registry_destroy(reg);
        wl_display_disconnect(cDisp);
        comp.shutdown();
    });

    QVERIFY(c.compositor != nullptr);
    QVERIFY(c.shm != nullptr);
    QVERIFY(c.xdgWmBase != nullptr);
    QVERIFY(c.pointerGestures != nullptr);
    QVERIFY(c.seat != nullptr);
    c.pointer = wl_seat_get_pointer(c.seat);

    zwp_pointer_gesture_swipe_v1* swipe = zwp_pointer_gestures_v1_get_swipe_gesture(c.pointerGestures, c.pointer);
    zwp_pointer_gesture_pinch_v1* pinch = zwp_pointer_gestures_v1_get_pinch_gesture(c.pointerGestures, c.pointer);
    zwp_pointer_gesture_hold_v1* hold = zwp_pointer_gestures_v1_get_hold_gesture(c.pointerGestures, c.pointer);
    zwp_pointer_gesture_swipe_v1_add_listener(swipe, &kSwipeListener, &c);
    zwp_pointer_gesture_pinch_v1_add_listener(pinch, &kPinchListener, &c);
    zwp_pointer_gesture_hold_v1_add_listener(hold, &kHoldListener, &c);

    wl_surface* surf = wl_compositor_create_surface(c.compositor);
    xdg_surface* xSurf = xdg_wm_base_get_xdg_surface(c.xdgWmBase, surf);
    xdg_surface_add_listener(xSurf, &kXdgSurfaceListener, &c);
    xdg_toplevel* xTop = xdg_surface_get_toplevel(xSurf);
    xdg_toplevel_add_listener(xTop, &kXdgToplevelListener, &c);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    wl_buffer* shmBuf = createShmBuffer(c.shm, 400, 300);
    QVERIFY(shmBuf != nullptr);
    wl_surface_attach(surf, shmBuf, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    // Move pointer onto the mapped surface to acquire pointer focus.
    comp.injectPointerMotionAbsolute(10, 50.0, 50.0);
    comp.injectPointerFrame();
    pumpWayland(comp, cDisp);

    // 1. Swipe sequence.
    comp.injectPointerSwipeBegin(20, 3);
    comp.injectPointerSwipeUpdate(25, 12.5, -4.0);
    comp.injectPointerSwipeEnd(30, false);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.swipeBegins, 1);
    QCOMPARE(c.swipeUpdates, 1);
    QCOMPARE(c.swipeEnds, 1);
    QCOMPARE(c.swipeCancelled, 0);
    QVERIFY(std::abs(c.lastSwipeDx - 12.5) < 0.05);
    QVERIFY(std::abs(c.lastSwipeDy + 4.0) < 0.05);

    // 2. Pinch sequence.
    comp.injectPointerPinchBegin(40, 2);
    comp.injectPointerPinchUpdate(45, 1.0, 2.0, 1.5, 22.5);
    comp.injectPointerPinchEnd(50, false);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.pinchBegins, 1);
    QCOMPARE(c.pinchUpdates, 1);
    QCOMPARE(c.pinchEnds, 1);
    QVERIFY(std::abs(c.lastPinchScale - 1.5) < 0.05);
    QVERIFY(std::abs(c.lastPinchRotation - 22.5) < 0.05);

    // 3. Hold sequence (v3).
    comp.injectPointerHoldBegin(60, 3);
    comp.injectPointerHoldEnd(70, false);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.holdBegins, 1);
    QCOMPARE(c.holdEnds, 1);
    QCOMPARE(c.holdCancelled, 0);

    // 4. Focus loss mid-gesture cancels cleanly with cancelled=1!
    comp.injectPointerSwipeBegin(80, 3);
    comp.releaseAllPressedInput(85);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.swipeEnds, 2);
    QCOMPARE(c.swipeCancelled, 1);

    zwp_pointer_gesture_hold_v1_destroy(hold);
    zwp_pointer_gesture_pinch_v1_destroy(pinch);
    zwp_pointer_gesture_swipe_v1_destroy(swipe);
    xdg_toplevel_destroy(xTop);
    xdg_surface_destroy(xSurf);
    wl_buffer_destroy(shmBuf);
    wl_surface_destroy(surf);
    pumpWayland(comp, cDisp);
}

void TestPhase9ScanoutInput::tabletV2ProtocolAndConfigMapping()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec out1;
    out1.name = "DP-1";
    out1.width = 1000;
    out1.height = 800;
    out1.x = 0;
    out1.y = 0;
    out1.hasExplicitPosition = true;
    OutputSpec out2;
    out2.name = "DP-2";
    out2.width = 1000;
    out2.height = 800;
    out2.x = 1000;
    out2.y = 0;
    out2.hasExplicitPosition = true;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{out1, out2}), "phosphor-p9-tablet"));

    wl_display* cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    Phase9Client c;
    wl_registry* reg = wl_display_get_registry(cDisp);
    wl_registry_add_listener(reg, &kRegistryListener, &c);
    pumpWayland(comp, cDisp);

    auto cleanup = qScopeGuard([&]() {
        destroyClientGlobals(c);
        wl_registry_destroy(reg);
        wl_display_disconnect(cDisp);
        comp.shutdown();
    });

    QVERIFY(c.compositor != nullptr);
    QVERIFY(c.shm != nullptr);
    QVERIFY(c.seat != nullptr);
    QVERIFY(c.xdgWmBase != nullptr);
    QVERIFY(c.tabletMgr != nullptr);
    QVERIFY(c.cursorShapeMgr != nullptr);

    // Bind tablet seat and register tablet, tool, and pad.
    c.tabletSeat = zwp_tablet_manager_v2_get_tablet_seat(c.tabletMgr, c.seat);
    zwp_tablet_seat_v2_add_listener(c.tabletSeat, &kTabletSeatListener, &c);
    pumpWayland(comp, cDisp);

    TabletDeviceInfo tabInfo;
    tabInfo.id = 1;
    tabInfo.name = "Wacom Intuos Pro";
    tabInfo.vendorId = 0x056a;
    tabInfo.productId = 0x0357;
    tabInfo.path = "/dev/input/event12";
    comp.addTabletDevice(tabInfo);

    TabletToolInfo toolInfo;
    toolInfo.id = 10;
    toolInfo.type = ZWP_TABLET_TOOL_V2_TYPE_PEN;
    toolInfo.hardwareSerial = 0x123456789ULL;
    toolInfo.capabilities =
        TabletCapTilt | TabletCapDistance | TabletCapRotation | TabletCapSlider | TabletCapWheel | TabletCapPressure;
    comp.addTabletTool(toolInfo);

    TabletPadInfo padInfo;
    padInfo.id = 20;
    padInfo.tabletId = 1;
    padInfo.path = "/dev/input/event13";
    padInfo.buttonCount = 4;
    TabletPadGroupInfo grp;
    grp.buttons = {0, 1, 2, 3};
    grp.ringCount = 1;
    grp.stripCount = 1;
    grp.modeCount = 2;
    padInfo.groups.push_back(grp);
    comp.addTabletPad(padInfo);
    pumpWayland(comp, cDisp);

    QCOMPARE(c.tabletDoneCount, 1);
    QCOMPARE(c.tabletName, std::string("Wacom Intuos Pro"));
    QCOMPARE(c.toolDoneCount, 1);
    QCOMPARE(c.toolCapabilitiesCount, 6);
    QCOMPARE(c.padDoneCount, 1);
    QCOMPARE(c.padGroups.size(), std::size_t{1});
    QCOMPARE(c.padRings.size(), std::size_t{1});
    QCOMPARE(c.padStrips.size(), std::size_t{1});

    // Map a surface positioned on DP-2 at (1000, 0, 1000, 800).
    wl_surface* surf = wl_compositor_create_surface(c.compositor);
    xdg_surface* xSurf = xdg_wm_base_get_xdg_surface(c.xdgWmBase, surf);
    xdg_surface_add_listener(xSurf, &kXdgSurfaceListener, &c);
    xdg_toplevel* xTop = xdg_surface_get_toplevel(xSurf);
    xdg_toplevel_add_listener(xTop, &kXdgToplevelListener, &c);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    wl_buffer* shmBuf = createShmBuffer(c.shm, 1000, 800);
    QVERIFY(shmBuf != nullptr);
    wl_surface_attach(surf, shmBuf, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{1000, 0, 1000, 800}));

    // Bind tablet output to DP-2 with active sub-region [0.25..0.75] x [0.0..1.0].
    TabletConfig tCfg;
    tCfg.outputName = "DP-2";
    tCfg.regionX = 0.25;
    tCfg.regionW = 0.5;
    comp.setTabletConfig(tCfg);

    // normX = 0.5 -> center of [0.25..0.75] -> u = 0.5 -> global X = 1500 -> local X = 500.
    comp.injectTabletToolProximity(10, 1, true, 0.5, 0.25, 100);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.toolProxInCount, 1);
    QCOMPARE(c.padEnterCount, 1);
    QCOMPARE(c.padModeSwitchCount, 1);
    QCOMPARE(c.lastPadMode, 0u);
    QVERIFY(std::abs(c.lastToolX - 500.0) < 0.5);
    QVERIFY(std::abs(c.lastToolY - 200.0) < 0.5);

    // Verify wp_cursor_shape_manager_v1::get_tablet_tool_v2 accepts proximity serial.
    QVERIFY(!c.tools.empty());
    wp_cursor_shape_device_v1* toolShapeDev =
        wp_cursor_shape_manager_v1_get_tablet_tool_v2(c.cursorShapeMgr, c.tools[0]);
    wp_cursor_shape_device_v1_set_shape(toolShapeDev, c.lastProxSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
    pumpWayland(comp, cDisp);
    QCOMPARE(comp.input().cursorState().shape, static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR));

    // Verify zwp_tablet_tool_v2::set_cursor with a fresh cursor surface syncs SoftwareCursorState.
    wl_surface* curSurf = wl_compositor_create_surface(c.compositor);
    wl_buffer* curBuf = createShmBuffer(c.shm, 24, 24);
    QVERIFY(curBuf != nullptr);
    wl_surface_attach(curSurf, curBuf, 0, 0);
    wl_surface_commit(curSurf);
    zwp_tablet_tool_v2_set_cursor(c.tools[0], c.lastProxSerial, curSurf, 4, 5);
    pumpWayland(comp, cDisp);
    QVERIFY(comp.input().cursorState().hasSurface);
    QCOMPARE(comp.input().cursorState().hotspotX, 4);
    QCOMPARE(comp.input().cursorState().hotspotY, 5);
    QVERIFY(comp.softwareCursor().visible);
    QCOMPARE(comp.softwareCursor().hotspotX, 4);
    QCOMPARE(comp.softwareCursor().hotspotY, 5);

    // Inject full axis frame (motion, pressure, distance, tilt, rotation, slider, wheel), tip, button.
    TabletToolAxisEvent ax;
    ax.timeMs = 110;
    ax.hasPosition = true;
    ax.normX = 0.75; // maps to u=1.0 -> globalX=2000 (clamped 1999) -> localX ~ 999
    ax.normY = 0.5;
    ax.hasPressure = true;
    ax.pressure = 0.5;
    ax.hasDistance = true;
    ax.distance = 0.25;
    ax.hasTilt = true;
    ax.tiltX = 15.0;
    ax.tiltY = -10.0;
    ax.hasRotation = true;
    ax.rotation = 90.0;
    ax.hasSlider = true;
    ax.slider = -0.5;
    ax.hasWheel = true;
    ax.wheelDegrees = 30.0;
    ax.wheelClicks = 2;
    comp.injectTabletToolAxis(10, 1, ax);
    comp.injectTabletToolTip(10, true, 120);
    comp.injectTabletToolButton(10, 0x14b, true, 125);
    comp.injectTabletToolTip(10, false, 130);
    pumpWayland(comp, cDisp);

    QCOMPARE(c.toolDownCount, 1);
    QCOMPARE(c.toolUpCount, 1);
    QCOMPARE(c.toolButtonCount, 1);
    QVERIFY(c.lastPressure >= 32760u && c.lastPressure <= 32776u);
    QVERIFY(c.lastDistance >= 16380u && c.lastDistance <= 16390u);
    QVERIFY(std::abs(c.lastTiltX - 15.0) < 0.05);
    QVERIFY(std::abs(c.lastTiltY + 10.0) < 0.05);
    QVERIFY(std::abs(c.lastRotation - 90.0) < 0.05);
    QVERIFY(c.lastSlider <= -32760 && c.lastSlider >= -32776);
    QVERIFY(std::abs(c.lastWheelDeg - 30.0) < 0.05);
    QCOMPARE(c.lastWheelClicks, 2);

    // Pad button, ring, strip, mode switch.
    comp.injectTabletPadButton(20, 140, 0, true);
    comp.injectTabletPadRing(20, 0, 0, ZWP_TABLET_PAD_RING_V2_SOURCE_FINGER, 180.0, false, 145);
    comp.injectTabletPadStrip(20, 0, 0, ZWP_TABLET_PAD_STRIP_V2_SOURCE_FINGER, 0.5, false, 150);
    comp.injectTabletPadModeSwitch(20, 0, 155, 1);
    pumpWayland(comp, cDisp);

    QCOMPARE(c.padButtonCount, 1);
    QCOMPARE(c.padRingAngleCount, 1);
    QVERIFY(std::abs(c.lastRingAngle - 180.0) < 0.05);
    QCOMPARE(c.padStripPosCount, 1);
    QVERIFY(c.lastStripPos >= 32760u && c.lastStripPos <= 32776u);
    QCOMPARE(c.padModeSwitchCount, 2);
    QCOMPARE(c.lastPadMode, 1u);

    // Unmapping the focused surface sends zwp_tablet_pad_v2.leave cleanly.
    wl_surface_attach(surf, nullptr, 0, 0);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.padLeaveCount, 1);

    // Proximity out + device removals send clean protocol events.
    comp.injectTabletToolProximity(10, 1, false, 0.0, 0.0, 160);
    comp.removeTabletPad(20);
    comp.removeTabletTool(10);
    comp.removeTabletDevice(1);
    pumpWayland(comp, cDisp);

    QCOMPARE(c.toolProxOutCount, 1);
    QCOMPARE(c.padLeaveCount, 1);
    QCOMPARE(c.padRemovedCount, 1);
    QCOMPARE(c.toolRemovedCount, 1);
    QCOMPARE(c.tabletRemovedCount, 1);

    wp_cursor_shape_device_v1_destroy(toolShapeDev);
    wl_buffer_destroy(curBuf);
    wl_surface_destroy(curSurf);
    xdg_toplevel_destroy(xTop);
    xdg_surface_destroy(xSurf);
    wl_buffer_destroy(shmBuf);
    wl_surface_destroy(surf);
    pumpWayland(comp, cDisp);
}

void TestPhase9ScanoutInput::touchpadAndTabletConfigParsersAndDynamicApply()
{
    TapButtonMap tapMap = TapButtonMap::Lrm;
    QVERIFY(parseTapButtonMap("lmr", tapMap));
    QCOMPARE(tapMap, TapButtonMap::Lmr);
    QVERIFY(!parseTapButtonMap("bad", tapMap));

    ScrollMethod scroll = ScrollMethod::TwoFinger;
    QVERIFY(parseScrollMethod("edge", scroll));
    QCOMPARE(scroll, ScrollMethod::Edge);
    QVERIFY(parseScrollMethod("on-button-down", scroll));
    QCOMPARE(scroll, ScrollMethod::OnButtonDown);
    QVERIFY(parseScrollMethod("none", scroll));
    QCOMPARE(scroll, ScrollMethod::None);

    ClickMethod click = ClickMethod::ButtonAreas;
    QVERIFY(parseClickMethod("clickfinger", click));
    QCOMPARE(click, ClickMethod::Clickfinger);

    AccelProfile accel = AccelProfile::Adaptive;
    QVERIFY(parseAccelProfile("flat", accel));
    QCOMPARE(accel, AccelProfile::Flat);

    SendEventsMode sem = SendEventsMode::Enabled;
    QVERIFY(parseSendEventsMode("disabled-on-external-mouse", sem));
    QCOMPARE(sem, SendEventsMode::DisabledOnExternalMouse);

    // Calibration matrix for 90 deg + leftHanded (= 270 deg).
    TabletConfig tCfg;
    tCfg.rotationDegrees = 90;
    tCfg.leftHanded = true;
    const auto m = computeTabletCalibrationMatrix(tCfg);
    QVERIFY(std::abs(m[1] - 1.0f) < 1e-4f);
    QVERIFY(std::abs(m[3] + 1.0f) < 1e-4f);

    double gx = 0.0;
    double gy = 0.0;
    mapTabletNormalizedToGlobal(tCfg, 0.0, 1.0, RectI{0, 0, 1000, 500}, gx, gy);
    QVERIFY(std::abs(gx - 1000.0) < 0.5);
    QVERIFY(std::abs(gy - 500.0) < 0.5);

    // Degenerate sub-region (regionX == 1.0) and non-finite inputs clamp safely to finite bounds.
    TabletConfig edgeCfg;
    edgeCfg.regionX = 1.0;
    edgeCfg.regionW = 0.5;
    mapTabletNormalizedToGlobal(edgeCfg, 0.5, 0.5, RectI{0, 0, 1000, 500}, gx, gy);
    QVERIFY(std::isfinite(gx) && gx >= 0.0 && gx <= 1000.0);
    QVERIFY(std::isfinite(gy) && gy >= 0.0 && gy <= 500.0);
    mapTabletNormalizedToGlobal(edgeCfg, std::numeric_limits<double>::quiet_NaN(),
                                std::numeric_limits<double>::infinity(), RectI{0, 0, 1000, 500}, gx, gy);
    QVERIFY(std::isfinite(gx) && gx >= 0.0 && gx <= 1000.0);
    QVERIFY(std::isfinite(gy) && gy >= 0.0 && gy <= 500.0);

    // Dynamic backend notification + accelSpeed clamping.
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.width = 800;
    spec.height = 600;
    auto spy = std::make_unique<ConfigSpyBackend>(std::vector<OutputSpec>{spec});
    ConfigSpyBackend* spyRaw = spy.get();
    QVERIFY(comp.init(std::move(spy), "phosphor-p9-cfg"));

    TouchpadConfig tp;
    tp.naturalScroll = true;
    tp.accelProfile = AccelProfile::Flat;
    tp.accelSpeed = 5.0; // must clamp to 1.0
    tp.clickMethod = ClickMethod::Clickfinger;
    comp.setTouchpadConfig(tp);

    QCOMPARE(spyRaw->applyCount, 1);
    QVERIFY(spyRaw->lastTouchpad.naturalScroll);
    QCOMPARE(spyRaw->lastTouchpad.accelProfile, AccelProfile::Flat);
    QCOMPARE(spyRaw->lastTouchpad.accelSpeed, 1.0);
    QCOMPARE(spyRaw->lastTouchpad.clickMethod, ClickMethod::Clickfinger);

    comp.setTabletConfig(tCfg);
    QCOMPARE(spyRaw->applyCount, 2);
    QVERIFY(spyRaw->lastTablet.leftHanded);
    QCOMPARE(spyRaw->lastTablet.rotationDegrees, 90);

    comp.shutdown();
}

void TestPhase9ScanoutInput::inputOverridesPressureCurveAndXcursorParser()
{
    // 1. Per-device override matching (name substring case-insensitive + vendor/product IDs).
    InputDeviceOverride byName;
    byName.matchName = "logitech";
    QVERIFY(matchInputDeviceOverride(byName, "Logitech G Pro Wireless", 0x046d, 0xc088));
    QVERIFY(!matchInputDeviceOverride(byName, "SynPS/2 Synaptics TouchPad", 0x0002, 0x0007));

    InputDeviceOverride byIds;
    byIds.vendorId = 0x046d;
    byIds.productId = 0xc088;
    QVERIFY(matchInputDeviceOverride(byIds, "Any Name", 0x046d, 0xc088));
    QVERIFY(!matchInputDeviceOverride(byIds, "Any Name", 0x046d, 0xc089));

    InputDeviceOverride emptyRule;
    QVERIFY(!matchInputDeviceOverride(emptyRule, "Logitech", 0x046d, 0xc088));

    // 2. Tablet pressure curve mapping.
    TabletConfig tab;
    tab.pressureMin = 0.2f;
    tab.pressureMax = 0.8f;
    tab.pressureGamma = 2.0f;
    QCOMPARE(mapTabletPressure(tab, 0.0f), 0.0f);
    QCOMPARE(mapTabletPressure(tab, 0.2f), 0.0f);
    QVERIFY(std::abs(mapTabletPressure(tab, 0.5f) - 0.25f) < 1e-4f);
    QCOMPARE(mapTabletPressure(tab, 0.8f), 1.0f);
    QCOMPARE(mapTabletPressure(tab, 1.0f), 1.0f);

    // 3. Effective XKB options composition (deduplicates existing tokens).
    KeyboardConfig kb;
    kb.options = "ctrl:nocaps,grp:alt_shift_toggle";
    kb.layoutToggleShortcut = "grp:alt_shift_toggle";
    kb.composeKey = "compose:ralt";
    QCOMPARE(QString::fromStdString(buildEffectiveXkbOptions(kb)),
             QStringLiteral("ctrl:nocaps,grp:alt_shift_toggle,compose:ralt"));

    // 4. Binary XCursor parser (synthetic 2x2 image chunk + nearest-size selection).
    auto appendLe32 = [](std::vector<std::uint8_t>& buf, std::uint32_t v) {
        buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    };
    std::vector<std::uint8_t> xcur;
    // Header: "Xcur", headerSize=16, version=0x10000, ntoc=1
    xcur.insert(xcur.end(), {'X', 'c', 'u', 'r'});
    appendLe32(xcur, 16u);
    appendLe32(xcur, 0x00010000u);
    appendLe32(xcur, 1u);
    // TOC entry: type=0xFFFD0002 (image), subtype=24 (nominal size), position=28
    appendLe32(xcur, 0xFFFD0002u);
    appendLe32(xcur, 24u);
    appendLe32(xcur, 28u);
    // Image chunk at offset 28: headerSize=36, type=0xFFFD0002, subtype=24, version=1,
    // width=2, height=2, xhot=1, yhot=1, delay=0, followed by 4 ARGB pixels.
    appendLe32(xcur, 36u);
    appendLe32(xcur, 0xFFFD0002u);
    appendLe32(xcur, 24u);
    appendLe32(xcur, 1u);
    appendLe32(xcur, 2u);
    appendLe32(xcur, 2u);
    appendLe32(xcur, 1u);
    appendLe32(xcur, 1u);
    appendLe32(xcur, 0u);
    // ARGB8888: A=0xFF, R=0x12, G=0x34, B=0x56
    for (int i = 0; i < 4; ++i) {
        appendLe32(xcur, 0xFF123456u);
    }
    const CursorBitmap bmp = parseXcursorBytes(xcur.data(), xcur.size(), 24);
    QVERIFY(bmp.isValid());
    QCOMPARE(bmp.width, 2);
    QCOMPARE(bmp.height, 2);
    QCOMPARE(bmp.hotspotX, 1);
    QCOMPARE(bmp.hotspotY, 1);
    QCOMPARE(bmp.rgbaPixels[0], std::uint8_t{0x12});
    QCOMPARE(bmp.rgbaPixels[1], std::uint8_t{0x34});
    QCOMPARE(bmp.rgbaPixels[2], std::uint8_t{0x56});
    QCOMPARE(bmp.rgbaPixels[3], std::uint8_t{0xFF});

    QVERIFY(!parseXcursorBytes(xcur.data(), 8, 24).isValid());

    // Malformed XCursor with pos wraparound (0xFFFFFFF0) and huge subtype/hotspots must fail safely without UB.
    {
        std::vector<std::uint8_t> bad;
        bad.insert(bad.end(), {'X', 'c', 'u', 'r'});
        appendLe32(bad, 16u);
        appendLe32(bad, 0x00010000u);
        appendLe32(bad, 1u);
        appendLe32(bad, 0xFFFD0002u);
        appendLe32(bad, 0xFFFFFFFFu); // huge subtype
        appendLe32(bad, 0xFFFFFFF0u); // pos + 36 wraps in uint32
        QVERIFY(!parseXcursorBytes(bad.data(), bad.size(), 24).isValid());
    }
    for (std::uint32_t s = 1; s <= 34; ++s) {
        QVERIFY(!cursorShapeNames(s).empty());
    }
    QCOMPARE(normalizeCursorShape(0u), 1u);
    QCOMPARE(normalizeCursorShape(99u), 1u);
    QCOMPARE(normalizeCursorShape(9u), 9u);
    {
        const auto defNames = cursorShapeNames(1u);
        QVERIFY(std::find(defNames.begin(), defNames.end(), "default") != defNames.end());
        QVERIFY(std::find(defNames.begin(), defNames.end(), "left_ptr") != defNames.end());
        const auto ptrNames = cursorShapeNames(4u);
        QVERIFY(std::find(ptrNames.begin(), ptrNames.end(), "pointer") != ptrNames.end());
        QVERIFY(std::find(ptrNames.begin(), ptrNames.end(), "hand2") != ptrNames.end());
        const auto txtNames = cursorShapeNames(9u);
        QVERIFY(std::find(txtNames.begin(), txtNames.end(), "text") != txtNames.end());
        QVERIFY(std::find(txtNames.begin(), txtNames.end(), "xterm") != txtNames.end());
    }

    // 5. Multi-size XCursor selection, oversized/corrupt rejection, bounded file I/O, and theme inheritance.
    auto buildMultiSizeXcursor =
        [&](const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                                         std::uint32_t>>& specs) {
            std::vector<std::uint8_t> buf;
            buf.insert(buf.end(), {'X', 'c', 'u', 'r'});
            appendLe32(buf, 16u);
            appendLe32(buf, 0x00010000u);
            appendLe32(buf, static_cast<std::uint32_t>(specs.size()));
            const std::uint32_t tocBase = 16u;
            std::uint32_t curOffset = tocBase + static_cast<std::uint32_t>(specs.size()) * 12u;
            for (const auto& [nominal, w, h, hx, hy, argb] : specs) {
                (void)hx;
                (void)hy;
                (void)argb;
                appendLe32(buf, 0xFFFD0002u);
                appendLe32(buf, nominal);
                appendLe32(buf, curOffset);
                curOffset += 36u + w * h * 4u;
            }
            for (const auto& [nominal, w, h, hx, hy, argb] : specs) {
                appendLe32(buf, 36u);
                appendLe32(buf, 0xFFFD0002u);
                appendLe32(buf, nominal);
                appendLe32(buf, 1u);
                appendLe32(buf, w);
                appendLe32(buf, h);
                appendLe32(buf, hx);
                appendLe32(buf, hy);
                appendLe32(buf, 0u);
                for (std::uint32_t i = 0; i < w * h; ++i) {
                    appendLe32(buf, argb);
                }
            }
            return buf;
        };

    const std::vector<std::uint8_t> multiXcur = buildMultiSizeXcursor({
        {16u, 2u, 2u, 0u, 0u, 0xFF102030u},
        {24u, 3u, 3u, 1u, 2u, 0xFF405060u},
        {48u, 4u, 4u, 2u, 3u, 0xFF708090u},
    });
    const CursorBitmap picked16 = parseXcursorBytes(multiXcur.data(), multiXcur.size(), 18);
    QVERIFY(picked16.isValid());
    QCOMPARE(picked16.nominalSize, 16u);
    QCOMPARE(picked16.width, 2);
    QCOMPARE(picked16.rgbaPixels[0], std::uint8_t{0x10});

    const CursorBitmap picked24 = parseXcursorBytes(multiXcur.data(), multiXcur.size(), 24);
    QVERIFY(picked24.isValid());
    QCOMPARE(picked24.nominalSize, 24u);
    QCOMPARE(picked24.width, 3);
    QCOMPARE(picked24.hotspotX, 1);
    QCOMPARE(picked24.hotspotY, 2);
    QCOMPARE(picked24.rgbaPixels[0], std::uint8_t{0x40});

    // Equidistant between 24 and 48 (36) prefers larger 48 for crisper downscaling.
    const CursorBitmap picked48 = parseXcursorBytes(multiXcur.data(), multiXcur.size(), 36);
    QVERIFY(picked48.isValid());
    QCOMPARE(picked48.nominalSize, 48u);
    QCOMPARE(picked48.width, 4);
    QCOMPARE(picked48.rgbaPixels[0], std::uint8_t{0x70});

    // Oversized width (>256) and out-of-bounds hotspot must be rejected.
    {
        const std::vector<std::uint8_t> badHot = buildMultiSizeXcursor({{24u, 2u, 2u, 5u, 1u, 0xFFFFFFFFu}});
        QVERIFY(!parseXcursorBytes(badHot.data(), badHot.size(), 24).isValid());

        // Oversized 257x1 payload with full pixel data must fail on the 256px dimension cap.
        const std::vector<std::uint8_t> badDim = buildMultiSizeXcursor({{24u, 257u, 1u, 0u, 0u, 0xFFFFFFFFu}});
        QVERIFY(!parseXcursorBytes(badDim.data(), badDim.size(), 24).isValid());

        // Truncated pixel payload must fail.
        QVERIFY(!parseXcursorBytes(xcur.data(), xcur.size() - 4u, 24).isValid());
    }

    // Bounded file loader + theme Inherits= chain + FIFO non-blocking rejection.
    {
        QTemporaryDir iconRoot;
        QVERIFY(iconRoot.isValid());
        const QString childDir = iconRoot.path() + QStringLiteral("/child-theme");
        const QString parentDir = iconRoot.path() + QStringLiteral("/parent-theme");
        QVERIFY(QDir().mkpath(childDir + QStringLiteral("/cursors")));
        QVERIFY(QDir().mkpath(parentDir + QStringLiteral("/cursors")));

        {
            QFile idx(childDir + QStringLiteral("/index.theme"));
            QVERIFY(idx.open(QIODevice::WriteOnly));
            idx.write("[Icon Theme]\nName=Child\nInherits=../../etc, parent-theme\n");
        }
        const QString parentPtr = parentDir + QStringLiteral("/cursors/left_ptr");
        {
            QFile curFile(parentPtr);
            QVERIFY(curFile.open(QIODevice::WriteOnly));
            curFile.write(reinterpret_cast<const char*>(multiXcur.data()), static_cast<qint64>(multiXcur.size()));
        }

        const CursorBitmap fromDisk = loadXcursorFile(parentPtr.toStdString(), 48);
        QVERIFY(fromDisk.isValid());
        QCOMPARE(fromDisk.width, 4);
        QCOMPARE(fromDisk.hotspotX, 2);
        QCOMPARE(fromDisk.hotspotY, 3);
        QVERIFY(fromDisk.fromXCursor);

        // Non-regular files (directory and FIFO) must fail immediately without blocking.
        QVERIFY(!loadXcursorFile(parentDir.toStdString(), 24).isValid());
        const QString fifoPath = iconRoot.path() + QStringLiteral("/cursor.fifo");
        QCOMPARE(::mkfifo(fifoPath.toUtf8().constData(), 0600), 0);
        QVERIFY(!loadXcursorFile(fifoPath.toStdString(), 24).isValid());

        // Theme inheritance resolves child-theme -> parent-theme/cursors/left_ptr.
        CursorThemeCache cache;
        cache.setSearchPathsOverride({iconRoot.path().toStdString()});
        const CursorBitmap* inherited = cache.resolve("child-theme", 24, 1u);
        QVERIFY(inherited != nullptr);
        QVERIFY(inherited->isValid());
        QVERIFY(inherited->fromXCursor);
        QCOMPARE(inherited->width, 3);
        QCOMPARE(inherited->rgbaPixels[0], std::uint8_t{0x40});

        // Missing shape falls back via resolveOrFallback() to crisp built-in cursor (never null/square).
        const CursorBitmap& missingFb = cache.resolveOrFallback("child-theme", 24, 9u /* text */);
        QVERIFY(missingFb.isValid());
        QVERIFY(!missingFb.fromXCursor);
        QCOMPARE(missingFb.width, 24);
        QCOMPARE(missingFb.height, 24);
    }

    // 6. Built-in crisp antialiased arrow & shape fallback rasterizer invariants.
    {
        const CursorBitmap arrow24 = rasterizeFallbackCursor(1u, 24, 42u);
        QVERIFY(arrow24.isValid());
        QVERIFY(!arrow24.fromXCursor);
        QCOMPARE(arrow24.width, 24);
        QCOMPARE(arrow24.height, 24);
        QCOMPARE(arrow24.contentSerial, 42ULL);
        QVERIFY(arrow24.hotspotX > 0 && arrow24.hotspotX < 8);
        QVERIFY(arrow24.hotspotY > 0 && arrow24.hotspotY < 8);

        auto alphaAt = [](const CursorBitmap& b, int x, int y) -> std::uint8_t {
            return b.rgbaPixels[(static_cast<std::size_t>(y) * static_cast<std::size_t>(b.width)
                                 + static_cast<std::size_t>(x))
                                    * 4u
                                + 3u];
        };
        // All four corners must be fully transparent (proves non-square arrow).
        QCOMPARE(alphaAt(arrow24, 0, 0), std::uint8_t{0});
        QCOMPARE(alphaAt(arrow24, 23, 0), std::uint8_t{0});
        QCOMPARE(alphaAt(arrow24, 0, 23), std::uint8_t{0});
        QCOMPARE(alphaAt(arrow24, 23, 23), std::uint8_t{0});

        int whiteInteriorCount = 0;
        int darkOutlineCount = 0;
        int transparentCount = 0;
        for (std::size_t i = 0; i < arrow24.rgbaPixels.size(); i += 4u) {
            const std::uint8_t r = arrow24.rgbaPixels[i + 0u];
            const std::uint8_t g = arrow24.rgbaPixels[i + 1u];
            const std::uint8_t b = arrow24.rgbaPixels[i + 2u];
            const std::uint8_t a = arrow24.rgbaPixels[i + 3u];
            // Premultiplied alpha invariant.
            QVERIFY(r <= a && g <= a && b <= a);
            if (a == 0u) {
                ++transparentCount;
            } else if (a == 255u && r >= 245u && g >= 245u && b >= 245u) {
                ++whiteInteriorCount;
            } else if (a >= 200u && r <= 60u && g <= 60u && b <= 60u) {
                ++darkOutlineCount;
            }
        }
        QVERIFY(transparentCount > 200);
        QVERIFY(whiteInteriorCount >= 40);
        QVERIFY(darkOutlineCount >= 30);

        // HiDPI 48x48 fallback scales dimensions and hotspot cleanly.
        const CursorBitmap arrow48 = rasterizeFallbackCursor(1u, 48, 43u);
        QVERIFY(arrow48.isValid());
        QCOMPARE(arrow48.width, 48);
        QCOMPARE(arrow48.height, 48);
        QCOMPARE(alphaAt(arrow48, 0, 0), std::uint8_t{0});
        QCOMPARE(alphaAt(arrow48, 47, 47), std::uint8_t{0});

        // Distinct fallback shapes (text I-beam, crosshair, ew-resize) differ from default arrow and center hotspot.
        const CursorBitmap ibeam = rasterizeFallbackCursor(9u, 24, 44u);
        QVERIFY(ibeam.isValid());
        QCOMPARE(ibeam.hotspotX, 12);
        QCOMPARE(ibeam.hotspotY, 12);
        QVERIFY(ibeam.rgbaPixels != arrow24.rgbaPixels);

        const CursorBitmap ewResize = rasterizeFallbackCursor(26u, 24, 45u);
        QVERIFY(ewResize.isValid());
        QCOMPARE(ewResize.hotspotX, 12);
        QCOMPARE(ewResize.hotspotY, 12);
        QVERIFY(ewResize.rgbaPixels != arrow24.rgbaPixels);
        QVERIFY(ewResize.rgbaPixels != ibeam.rgbaPixels);
    }

    // 7. copyOrScaleRgbaPremul bilinear resampling (upsample, downsample, and stride padding).
    {
        CursorBitmap src;
        src.width = 2;
        src.height = 2;
        src.rgbaPixels = {
            // (0,0)=red, (1,0)=green
            255u,
            0u,
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
            // (0,1)=blue, (1,1)=white
            0u,
            0u,
            255u,
            255u,
            255u,
            255u,
            255u,
            255u,
        };

        // Upsample 2x2 -> 4x4 with padded stride (20 bytes/row instead of 16).
        constexpr int upW = 4;
        constexpr int upH = 4;
        constexpr int upStride = 20;
        std::vector<std::uint8_t> upBuf(static_cast<std::size_t>(upH * upStride), 0xCDu);
        copyOrScaleRgbaPremul(src.rgbaPixels.data(), src.width, src.height, upBuf.data(), upW, upH, upStride);

        // Corners clamp near source corners (exact center-mapped bilinear values).
        // For x=0: sx = 0.5*2/4 - 0.5 = -0.25 -> clamped to 0.0 -> (0,0) red.
        QCOMPARE(upBuf[0], std::uint8_t{255});
        QCOMPARE(upBuf[1], std::uint8_t{0});
        QCOMPARE(upBuf[2], std::uint8_t{0});
        QCOMPARE(upBuf[3], std::uint8_t{255});
        // Interior pixel (1,1): sx = 1.5*0.5 - 0.5 = 0.25, sy = 0.25.
        // R = 0.5625*255 + 0.0625*255 = 159.375 -> 159, G = 0.1875*255 + 0.0625*255 = 63.75 -> 64,
        // B = 0.1875*255 + 0.0625*255 = 63.75 -> 64, A = 255.
        const std::uint8_t* p11 = upBuf.data() + upStride + 4;
        QCOMPARE(p11[0], std::uint8_t{159});
        QCOMPARE(p11[1], std::uint8_t{64});
        QCOMPARE(p11[2], std::uint8_t{64});
        QCOMPARE(p11[3], std::uint8_t{255});
        // Stride padding sentinel bytes remain untouched.
        for (int y = 0; y < upH; ++y) {
            for (int pad = upW * 4; pad < upStride; ++pad) {
                QCOMPARE(upBuf[static_cast<std::size_t>(y * upStride + pad)], std::uint8_t{0xCD});
            }
        }

        // Downsample 2x2 -> 1x1 averages all four texels: R=128, G=128, B=128, A=255.
        std::vector<std::uint8_t> downBuf(8u, 0xEFu);
        copyOrScaleRgbaPremul(src.rgbaPixels.data(), src.width, src.height, downBuf.data(), 1, 1, 8);
        QCOMPARE(downBuf[0], std::uint8_t{128});
        QCOMPARE(downBuf[1], std::uint8_t{128});
        QCOMPARE(downBuf[2], std::uint8_t{128});
        QCOMPARE(downBuf[3], std::uint8_t{255});
        QCOMPARE(downBuf[4], std::uint8_t{0xEF});
    }

    // 8. XCURSOR_PATH, XCURSOR_THEME, XCURSOR_SIZE resolution and live theme-switch damage.
    {
        struct ScopedCursorEnv
        {
            struct SavedVar
            {
                const char* name;
                bool had = false;
                QByteArray value;
            };
            std::vector<SavedVar> saved;

            void set(const char* name, const QByteArray& val)
            {
                saveOnce(name);
                qputenv(name, val);
            }
            void unset(const char* name)
            {
                saveOnce(name);
                qunsetenv(name);
            }
            void saveOnce(const char* name)
            {
                for (const SavedVar& s : saved) {
                    if (std::strcmp(s.name, name) == 0) {
                        return;
                    }
                }
                SavedVar v{name, qEnvironmentVariableIsSet(name), qgetenv(name)};
                saved.push_back(std::move(v));
            }
            ~ScopedCursorEnv()
            {
                for (const SavedVar& s : saved) {
                    if (s.had) {
                        qputenv(s.name, s.value);
                    } else {
                        qunsetenv(s.name);
                    }
                }
            }
        };

        QTemporaryDir envRoot;
        QVERIFY(envRoot.isValid());
        const QString themeADir = envRoot.path() + QStringLiteral("/theme-alpha/cursors");
        const QString themeBDir = envRoot.path() + QStringLiteral("/theme-beta/cursors");
        QVERIFY(QDir().mkpath(themeADir));
        QVERIFY(QDir().mkpath(themeBDir));

        const std::vector<std::uint8_t> alphaXcur = buildMultiSizeXcursor({
            {24u, 24u, 24u, 4u, 4u, 0xFF102030u},
            {36u, 36u, 36u, 6u, 6u, 0xFF204060u},
        });
        const std::vector<std::uint8_t> betaXcur = buildMultiSizeXcursor({
            {24u, 24u, 24u, 4u, 4u, 0xFFA0B0C0u},
        });
        {
            QFile fa(themeADir + QStringLiteral("/left_ptr"));
            QVERIFY(fa.open(QIODevice::WriteOnly));
            fa.write(reinterpret_cast<const char*>(alphaXcur.data()), static_cast<qint64>(alphaXcur.size()));
            QFile fb(themeBDir + QStringLiteral("/left_ptr"));
            QVERIFY(fb.open(QIODevice::WriteOnly));
            fb.write(reinterpret_cast<const char*>(betaXcur.data()), static_cast<qint64>(betaXcur.size()));
        }

        ScopedCursorEnv curEnv;
        curEnv.set("XCURSOR_PATH", envRoot.path().toUtf8());
        curEnv.set("XCURSOR_THEME", QByteArrayLiteral("theme-alpha"));
        curEnv.set("XCURSOR_SIZE", QByteArrayLiteral("36"));

        // Default CursorThemeCache resolves XCURSOR_PATH without search path override.
        CursorThemeCache envCache;
        const CursorBitmap* envBmp = envCache.resolve("theme-alpha", 36, 1u);
        QVERIFY(envBmp != nullptr);
        QVERIFY(envBmp->isValid());
        QCOMPARE(envBmp->width, 36);
        QCOMPARE(envBmp->rgbaPixels[0], std::uint8_t{0x20});

        // Compositor inherits XCURSOR_THEME and XCURSOR_SIZE when CursorConfig.sizeExplicit is false.
        ScopedTestEnv rtEnv;
        QVERIFY(rtEnv.tempDir.isValid());
        Compositor comp;
        OutputSpec spec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-xcur-env"));
        OutputId outId;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
            outId = id;
        });
        QVERIFY(outId.isValid());

        comp.setCursorConfig(CursorConfig{});
        QCOMPARE(comp.effectiveCursorBaseSize(), 36);
        comp.injectPointerMotionAbsolute(10, 80.0, 80.0);
        comp.input().cursorState().shape = 1u;
        comp.notifyCursorChanged(/*ensureVisible=*/true);
        QCOMPARE(comp.softwareCursor().width, 36);
        QCOMPARE(comp.softwareCursor().height, 36);

        // Switching to explicit size 24 overrides XCURSOR_SIZE=36 and updates cursor size and serial.
        const std::uint64_t serialAt36 = comp.softwareCursor().spriteSerial;
        CursorConfig cfgAlpha24;
        cfgAlpha24.theme = "theme-alpha";
        cfgAlpha24.size = 24;
        cfgAlpha24.sizeExplicit = true;
        comp.setCursorConfig(cfgAlpha24);
        QCOMPARE(comp.effectiveCursorBaseSize(), 24);
        QCOMPARE(comp.softwareCursor().width, 24);
        QCOMPARE(comp.softwareCursor().height, 24);
        QVERIFY(comp.softwareCursor().spriteSerial != serialAt36);

        // Switching to theme-beta (identical 24x24 size and (4,4) hotspot) must emit damage and bump spriteSerial.
        OutputDamageRing* ring = comp.outputDamageRing(outId);
        QVERIFY(ring != nullptr);
        ring->commitFrame(1u);
        QVERIFY(!ring->hasCurrentDamage());
        const std::uint64_t serialAlpha24 = comp.softwareCursor().spriteSerial;

        CursorConfig cfgBeta24 = cfgAlpha24;
        cfgBeta24.theme = "theme-beta";
        comp.setCursorConfig(cfgBeta24);
        QCOMPARE(comp.softwareCursor().width, 24);
        QCOMPARE(comp.softwareCursor().height, 24);
        QCOMPARE(comp.softwareCursor().hotspotX, 4);
        QCOMPARE(comp.softwareCursor().hotspotY, 4);
        QVERIFY(comp.softwareCursor().spriteSerial != serialAlpha24);
        QVERIFY(ring->hasCurrentDamage());
        comp.shutdown();
    }
}

void TestPhase9ScanoutInput::defaultBrandingCursorThemesAndPrecedence()
{
    struct SavedEnvVar
    {
        const char* name;
        bool had = false;
        QByteArray value;
    };
    const std::array<SavedEnvVar, 3> savedVars{{
        {"XCURSOR_THEME", qEnvironmentVariableIsSet("XCURSOR_THEME"), qgetenv("XCURSOR_THEME")},
        {"XCURSOR_SIZE", qEnvironmentVariableIsSet("XCURSOR_SIZE"), qgetenv("XCURSOR_SIZE")},
        {"XCURSOR_PATH", qEnvironmentVariableIsSet("XCURSOR_PATH"), qgetenv("XCURSOR_PATH")},
    }};
    auto restoreEnv = qScopeGuard([&]() {
        for (const SavedEnvVar& v : savedVars) {
            if (v.had) {
                qputenv(v.name, v.value);
            } else {
                qunsetenv(v.name);
            }
        }
    });
    qunsetenv("XCURSOR_THEME");
    qunsetenv("XCURSOR_SIZE");
    qunsetenv("XCURSOR_PATH");

    // 1. Precedence: explicit cursor.theme > XCURSOR_THEME > built-in "Phosphor" default.
    {
        ScopedTestEnv rtEnv;
        QVERIFY(rtEnv.tempDir.isValid());
        Compositor comp;
        OutputSpec spec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-brand-cur"));

        // Neither config nor XCURSOR_THEME set -> "Phosphor".
        comp.setCursorConfig(CursorConfig{});
        QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("Phosphor"));
        QCOMPARE(QString::fromStdString(resolveEffectiveCursorTheme("")), QStringLiteral("Phosphor"));

        // Omitted config + XCURSOR_THEME -> honors XCURSOR_THEME.
        qputenv("XCURSOR_THEME", QByteArrayLiteral("CustomEnvTheme"));
        QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("CustomEnvTheme"));

        // Explicit config.theme overrides XCURSOR_THEME.
        CursorConfig explicitCfg;
        explicitCfg.theme = "Phosphor-Light";
        comp.setCursorConfig(explicitCfg);
        QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("Phosphor-Light"));

        // Reject unsafe traversal components in config or XCURSOR_THEME.
        static constexpr std::array<const char*, 6> kUnsafeThemes{".", "..", "a\\b", "/etc", "../etc", "../../etc"};
        for (const char* bad : kUnsafeThemes) {
            qputenv("XCURSOR_THEME", QByteArray(bad));
            comp.setCursorConfig(CursorConfig{});
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("Phosphor"));
            CursorConfig unsafeCfg;
            unsafeCfg.theme = bad;
            comp.setCursorConfig(unsafeCfg);
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("Phosphor"));
        }

        // Unsafe config.theme falls back to valid XCURSOR_THEME.
        qputenv("XCURSOR_THEME", QByteArrayLiteral("CustomEnvTheme"));
        for (const char* bad : kUnsafeThemes) {
            CursorConfig unsafeCfg;
            unsafeCfg.theme = bad;
            comp.setCursorConfig(unsafeCfg);
            QCOMPARE(QString::fromStdString(comp.effectiveCursorTheme()), QStringLiteral("CustomEnvTheme"));
        }

        comp.shutdown();
    }

    // 2. Real XCursor loading from extracted branding v0.4.0 Phosphor and Phosphor-Light trees.
#ifdef PHOSPHOR_BRAND_CURSORS_DIR
    const QString brandCursorsDir = QStringLiteral(PHOSPHOR_BRAND_CURSORS_DIR);
    QVERIFY2(QDir(brandCursorsDir).exists(), qPrintable(brandCursorsDir));
    {
        qunsetenv("XCURSOR_THEME");
        CursorThemeCache cache;
        cache.setSearchPathsOverride({brandCursorsDir.toStdString()});

        struct ExpectedShape
        {
            std::uint32_t wpShape;
            const char* name;
            std::int32_t hotX24;
            std::int32_t hotY24;
            std::int32_t hotX48;
            std::int32_t hotY48;
        };
        static constexpr std::array<ExpectedShape, 7> kKeyShapes{{
            {1u, "default", 4, 3, 8, 6},
            {4u, "pointer", 9, 3, 18, 6},
            {5u, "progress", 4, 3, 8, 6},
            {6u, "wait", 12, 12, 24, 24},
            {9u, "text", 12, 12, 24, 24},
            {15u, "not-allowed", 12, 12, 24, 24},
            {29u, "nwse-resize", 12, 12, 24, 24},
        }};

        auto hasNonTransparentPixels = [](const CursorBitmap& bmp) {
            for (std::size_t i = 3; i < bmp.rgbaPixels.size(); i += 4u) {
                if (bmp.rgbaPixels[i] > 0u) {
                    return true;
                }
            }
            return false;
        };

        for (const ExpectedShape& shape : kKeyShapes) {
            const CursorBitmap* dark24 = cache.resolve("Phosphor", 24, shape.wpShape);
            QVERIFY2(dark24 != nullptr && dark24->isValid(), shape.name);
            QVERIFY2(dark24->fromXCursor, shape.name);
            QCOMPARE(dark24->width, 24);
            QCOMPARE(dark24->height, 24);
            QCOMPARE(dark24->hotspotX, shape.hotX24);
            QCOMPARE(dark24->hotspotY, shape.hotY24);
            QVERIFY2(hasNonTransparentPixels(*dark24), shape.name);

            const CursorBitmap* light24 = cache.resolve("Phosphor-Light", 24, shape.wpShape);
            QVERIFY2(light24 != nullptr && light24->isValid(), shape.name);
            QVERIFY2(light24->fromXCursor, shape.name);
            QCOMPARE(light24->width, 24);
            QCOMPARE(light24->height, 24);
            QCOMPARE(light24->hotspotX, shape.hotX24);
            QCOMPARE(light24->hotspotY, shape.hotY24);
            QVERIFY2(hasNonTransparentPixels(*light24), shape.name);
            QVERIFY2(dark24->rgbaPixels != light24->rgbaPixels, shape.name);

            const CursorBitmap* dark48 = cache.resolve("Phosphor", 48, shape.wpShape);
            QVERIFY2(dark48 != nullptr && dark48->isValid(), shape.name);
            QVERIFY2(dark48->fromXCursor, shape.name);
            QCOMPARE(dark48->width, 48);
            QCOMPARE(dark48->height, 48);
            QCOMPARE(dark48->hotspotX, shape.hotX48);
            QCOMPARE(dark48->hotspotY, shape.hotY48);

            const CursorBitmap* light48 = cache.resolve("Phosphor-Light", 48, shape.wpShape);
            QVERIFY2(light48 != nullptr && light48->isValid(), shape.name);
            QVERIFY2(light48->fromXCursor, shape.name);
            QCOMPARE(light48->width, 48);
            QCOMPARE(light48->height, 48);
            QCOMPARE(light48->hotspotX, shape.hotX48);
            QCOMPARE(light48->hotspotY, shape.hotY48);
        }

        // Default Compositor resolves "Phosphor", and live toggles invalidate cache, serial, and damage.
        ScopedTestEnv rtEnv;
        QVERIFY(rtEnv.tempDir.isValid());
        Compositor comp;
        OutputSpec spec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-brand-def"));
        OutputId outId;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
            outId = id;
        });
        QVERIFY(outId.isValid());
        OutputDamageRing* ring = comp.outputDamageRing(outId);
        QVERIFY(ring != nullptr);

        comp.cursorThemeCache().setSearchPathsOverride({brandCursorsDir.toStdString()});
        comp.setCursorConfig(CursorConfig{});
        comp.injectPointerMotionAbsolute(10, 60.0, 60.0);
        comp.input().cursorState().shape = 1u;
        comp.notifyCursorChanged(/*ensureVisible=*/true);

        const CursorBitmap* expectedDark = cache.resolve("Phosphor", 24, 1u);
        const CursorBitmap* expectedLight = cache.resolve("Phosphor-Light", 24, 1u);
        QVERIFY(expectedDark != nullptr && expectedLight != nullptr);

        const CursorBitmap& defaultSprite = comp.resolveCursorSprite(1u, 1.0);
        QVERIFY(defaultSprite.isValid());
        QVERIFY(defaultSprite.fromXCursor);
        QCOMPARE(defaultSprite.width, 24);
        QCOMPARE(defaultSprite.hotspotX, 4);
        QCOMPARE(defaultSprite.hotspotY, 3);
        QCOMPARE(defaultSprite.rgbaPixels, expectedDark->rgbaPixels);

        // Toggle default "Phosphor" -> explicit "Phosphor-Light".
        ring->commitFrame(1u);
        QVERIFY(!ring->hasCurrentDamage());
        const std::uint64_t darkSerial = comp.softwareCursor().spriteSerial;
        CursorConfig lightCfg;
        lightCfg.theme = "Phosphor-Light";
        comp.setCursorConfig(lightCfg);
        QVERIFY(ring->hasCurrentDamage());
        QVERIFY(comp.softwareCursor().spriteSerial != darkSerial);
        QCOMPARE(comp.resolveCursorSprite(1u, 1.0).rgbaPixels, expectedLight->rgbaPixels);

        // Toggle back to empty config (default "Phosphor"), then switch via XCURSOR_THEME env change.
        ring->commitFrame(2u);
        QVERIFY(!ring->hasCurrentDamage());
        const std::uint64_t lightSerial = comp.softwareCursor().spriteSerial;
        comp.setCursorConfig(CursorConfig{});
        QVERIFY(ring->hasCurrentDamage());
        QVERIFY(comp.softwareCursor().spriteSerial != lightSerial);
        QCOMPARE(comp.resolveCursorSprite(1u, 1.0).rgbaPixels, expectedDark->rgbaPixels);

        ring->commitFrame(3u);
        QVERIFY(!ring->hasCurrentDamage());
        const std::uint64_t darkSerial2 = comp.softwareCursor().spriteSerial;
        qputenv("XCURSOR_THEME", QByteArrayLiteral("Phosphor-Light"));
        comp.setCursorConfig(CursorConfig{});
        QVERIFY(ring->hasCurrentDamage());
        QVERIFY(comp.softwareCursor().spriteSerial != darkSerial2);
        QCOMPARE(comp.resolveCursorSprite(1u, 1.0).rgbaPixels, expectedLight->rgbaPixels);

        comp.shutdown();
    }
#endif
}

// The inactivity timeout also hides a pointer that has not moved since the
// compositor started. Before, the timeout counted only from the first motion.
void TestPhase9ScanoutInput::inactivityHidesAPointerThatNeverMoved()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1280;
    spec.height = 720;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-idle-cursor"));
    comp.notifyCursorChanged(/*ensureVisible=*/true);
    QVERIFY(comp.softwareCursor().visible);

    CursorConfig cc;
    cc.hideAfterInactiveMs = 500;
    cc.hardwarePolicy = HardwareCursorPolicy::ForceSoftware;
    comp.setCursorConfig(cc);

    std::uint64_t t = 1'000'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QVERIFY(!comp.isCursorHiddenByInactivity());
    t += 600'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QVERIFY(comp.isCursorHiddenByInactivity());
    QVERIFY(!comp.softwareCursor().visible);

    // Motion shows it again.
    t += 10'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionRelative(30, 5.0, 0.0);
    QVERIFY(!comp.isCursorHiddenByInactivity());
    QVERIFY(comp.softwareCursor().visible);
}

void TestPhase9ScanoutInput::focusKeyboardAndCursorPoliciesRuntime()
{
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());

    Compositor comp;
    OutputSpec spec;
    spec.width = 1920;
    spec.height = 1080;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-tier2"));

    // Create two mapped views directly so we can exercise focus, warp, FFM, and per-window layout.
    const SurfaceId s1 = comp.createSurface(nullptr);
    const SurfaceId s2 = comp.createSurface(nullptr);
    if (SurfaceHot* sh1 = comp.surfaces().hot(s1)) {
        sh1->committed.mapped = true;
        sh1->committed.surfaceWidth = 400;
        sh1->committed.surfaceHeight = 300;
        comp.scene().setGeometry(sh1->contentNode, RectI{0, 0, 400, 300});
    }
    if (SurfaceHot* sh2 = comp.surfaces().hot(s2)) {
        sh2->committed.mapped = true;
        sh2->committed.surfaceWidth = 400;
        sh2->committed.surfaceHeight = 300;
        comp.scene().setGeometry(sh2->contentNode, RectI{0, 0, 400, 300});
    }
    const ViewId v1 = comp.createXwaylandView(s1, RectI{100, 100, 400, 300}, "Win1", "app.one", ViewSizeHints{});
    const ViewId v2 = comp.createXwaylandView(s2, RectI{700, 100, 400, 300}, "Win2", "app.two", ViewSizeHints{});
    comp.setXwaylandViewMapped(v1, true);
    comp.setXwaylandViewMapped(v2, true);
    comp.syncViewDecorations(v1);
    comp.syncViewDecorations(v2);

    // 1. NumLock on startup + per-window keyboard layout (2 layouts: us,de).
    KeyboardConfig kb;
    kb.layout = "us,de";
    kb.numlockOnStartup = true;
    kb.perWindowLayout = true;
    QVERIFY(comp.setKeyboardConfig(kb));
    QVERIFY(comp.input().keymap().layoutCount() >= 2u);
    QVERIFY(comp.input().keymap().wireState().locked != 0u);

    comp.focusView(v1);
    QCOMPARE(comp.activeView(), v1);
    QVERIFY(comp.input().keymap().setActiveGroup(1));
    QCOMPARE(comp.input().keymap().wireState().group, 1u);

    comp.focusView(v2);
    QCOMPARE(comp.activeView(), v2);
    QCOMPARE(comp.input().keymap().wireState().group, 0u);

    comp.focusView(v1);
    QCOMPARE(comp.input().keymap().wireState().group, 1u);

    // 2. Warp pointer to focused window + middle-click paste + focus-stealing prevention.
    FocusConfig fc;
    fc.policy = FocusPolicy::Click;
    fc.warpMouseToFocus = true;
    fc.middleClickPaste = false;
    fc.focusStealingPrevention = FocusStealingPrevention::Extreme;
    comp.setFocusConfig(fc);
    QCOMPARE(comp.dataDevice().isPrimarySelectionEnabled(), false);

    comp.input().setPointerPosition(10.0, 10.0);
    comp.focusView(v2);
    QCOMPARE(comp.activeView(), v2);
    // Center of v2 (700..1100, 100..400) is (900, 250).
    QVERIFY(std::abs(comp.input().pointerX() - 900.0) < 1.5);
    QVERIFY(std::abs(comp.input().pointerY() - 250.0) < 1.5);

    // A crop leaves the columns 700 to 800 of v2, so the center of that part is the target.
    comp.focusView(v1);
    RectI crop{0, 0, 800, 1080};
    const auto endOfCrop = qScopeGuard([&] {
        comp.setPlacementObserver(PlacementObserver{});
    });
    comp.setPlacementObserver(PlacementObserver{
        .userData = &crop,
        .viewCrop =
            [](void* data, ViewId) {
                return *static_cast<const RectI*>(data);
            },
    });
    comp.applyCommits();
    comp.input().setPointerPosition(900.0, 250.0);
    comp.focusView(v2);
    QVERIFY(std::abs(comp.input().pointerX() - 750.0) < 1.5);
    // A pointer just before the edge is on the window.
    comp.focusView(v1);
    comp.input().setPointerPosition(799.6, 250.0);
    comp.focusView(v2);
    QCOMPARE(comp.input().pointerX(), 799.6);
    // No part of v2 shows, as before a strip scrolls to it. The pointer goes to the screen of the strip.
    comp.focusView(v1);
    crop = RectI{0, 0, 600, 1080};
    comp.applyCommits();
    comp.input().setPointerPosition(10.0, 10.0);
    comp.focusView(v2);
    QCOMPARE(comp.input().pointerX(), 599.0);
    QVERIFY(std::abs(comp.input().pointerY() - 250.0) < 1.5);
    comp.setPlacementObserver(PlacementObserver{});
    comp.applyCommits();

    // Clicking inside v1's SSD titlebar must NOT warp pointer to window center.
    const RectI v1Frame = comp.viewFrameGeometry(v1);
    const double titleClickX = static_cast<double>(v1Frame.x + 20);
    const double titleClickY = static_cast<double>(v1Frame.y + 8);
    comp.injectPointerMotionAbsolute(5, titleClickX, titleClickY);
    comp.injectPointerButton(6, 272 /* BTN_LEFT */, true);
    QCOMPARE(comp.activeView(), v1);
    QVERIFY(std::abs(comp.input().pointerX() - titleClickX) < 1.5);
    QVERIFY(std::abs(comp.input().pointerY() - titleClickY) < 1.5);
    comp.injectPointerButton(7, 272 /* BTN_LEFT */, false);
    comp.focusView(v2);

    // Extreme focus-stealing prevention blocks activation of v1 while v2 is active and marks v1 urgent.
    comp.handleSurfaceActivationRequest(s1, SurfaceId{}, "app.one", /*byUserAction=*/false);
    QCOMPARE(comp.activeView(), v2);
    QVERIFY(comp.views().hot(v1)->urgent);

    // FocusStealingPrevention::None allows activation immediately.
    fc.focusStealingPrevention = FocusStealingPrevention::None;
    fc.warpMouseToFocus = false;
    comp.setFocusConfig(fc);
    comp.handleSurfaceActivationRequest(s1, SurfaceId{}, "app.one", /*byUserAction=*/false);
    QCOMPARE(comp.activeView(), v1);

    // 3. Focus-follows-mouse delay.
    std::uint64_t t = 10'000'000'000ULL;
    comp.setClockOverrideNs(t);
    fc.policy = FocusPolicy::Sloppy;
    fc.focusFollowsMouseDelayMs = 150;
    comp.setFocusConfig(fc);

    comp.injectPointerMotionAbsolute(10, 800.0, 200.0);
    QCOMPARE(comp.activeView(), v1); // deferred
    t += 100'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.activeView(), v1); // still before deadline
    t += 60'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.activeView(), v2); // now focused

    // 4. Cursor auto-hide on typing, inactivity timeout, force software, and shake-to-find.
    comp.notifyCursorChanged(/*ensureVisible=*/true);
    QVERIFY(comp.softwareCursor().visible);

    CursorConfig cc;
    cc.size = 32;
    cc.hideWhenTyping = true;
    cc.hideAfterInactiveMs = 500;
    cc.hardwarePolicy = HardwareCursorPolicy::ForceSoftware;
    cc.shakeToFind = true;
    comp.setCursorConfig(cc);
    QVERIFY(comp.isCursorEffectivelySoftwareForced());

    // Modifier key (KEY_LEFTSHIFT=42) does NOT hide cursor; regular key (KEY_A=30) hides it.
    comp.injectKey(20, 42, true);
    QVERIFY(!comp.isCursorHiddenByTyping());
    comp.injectKey(21, 30, true);
    QVERIFY(comp.isCursorHiddenByTyping());
    QVERIFY(!comp.softwareCursor().visible);
    comp.injectKey(22, 30, false);
    comp.injectKey(23, 42, false);

    // Pointer motion restores cursor.
    t += 10'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionRelative(25, 10.0, 0.0);
    QVERIFY(!comp.isCursorHiddenByTyping());
    QVERIFY(comp.softwareCursor().visible);

    // Inactivity timeout hides cursor after 500ms.
    t += 600'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QVERIFY(comp.isCursorHiddenByInactivity());
    QVERIFY(!comp.softwareCursor().visible);

    // Rapid alternating pointer shakes trigger shake-to-find enlargement and decay back to 1.0.
    for (int i = 0; i < 6; ++i) {
        t += 20'000'000ULL;
        comp.setClockOverrideNs(t);
        comp.injectPointerMotionRelative(static_cast<std::uint32_t>(100 + i * 20), (i % 2 == 0) ? 60.0 : -60.0, 0.0);
    }
    QVERIFY(comp.cursorShakeScale() > 2.0f);
    QVERIFY(comp.hasActiveEffects());

    t += 900'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.cursorShakeScale(), 1.0f);

    comp.setClockOverrideNs(std::nullopt);
    comp.shutdown();
}

void TestPhase9ScanoutInput::bindingsActionsFlagsSubmapsAndSwitches()
{
    // 1. Trigger parser: key, mouse, wheel, switch, and invalid inputs.
    BindTriggerKind kind = BindTriggerKind::Key;
    std::uint32_t mods = 0;
    std::uint32_t sym = 0;
    std::uint32_t btn = 0;
    WheelDirection wheel = WheelDirection::None;
    SwitchEventKind sw = SwitchEventKind::None;

    QVERIFY(parseBindTrigger("Super+MouseLeft", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::MouseButton);
    QCOMPARE(mods, ModSuper);
    QCOMPARE(btn, 272u);

    QVERIFY(parseBindTrigger("Alt+Mouse:277", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::MouseButton);
    QCOMPARE(mods, ModAlt);
    QCOMPARE(btn, 277u);

    QVERIFY(parseBindTrigger("Super+WheelUp", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::Wheel);
    QCOMPARE(mods, ModSuper);
    QCOMPARE(wheel, WheelDirection::Up);

    QVERIFY(parseBindTrigger("lid-close", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::Switch);
    QCOMPARE(sw, SwitchEventKind::LidClose);

    QVERIFY(parseBindTrigger("tablet-mode-on", kind, mods, sym, btn, wheel, sw));
    QCOMPARE(kind, BindTriggerKind::Switch);
    QCOMPARE(sw, SwitchEventKind::TabletModeOn);

    QVERIFY(!parseBindTrigger("Super+Mouse:999", kind, mods, sym, btn, wheel, sw));
    QVERIFY(!parseBindTrigger("Super+lid-close", kind, mods, sym, btn, wheel, sw));
    QVERIFY(!parseBindTrigger("", kind, mods, sym, btn, wheel, sw));

    // 2. Compositor action validator.
    QVERIFY(isValidCompositorAction("close"));
    QVERIFY(isValidCompositorAction("workspace 1"));
    QVERIFY(isValidCompositorAction("move-to-workspace 64"));
    QVERIFY(isValidCompositorAction("submap resize"));
    QVERIFY(isValidCompositorAction("submap-reset"));
    QVERIFY(!isValidCompositorAction("workspace 0"));
    QVERIFY(!isValidCompositorAction("workspace 65"));
    QVERIFY(!isValidCompositorAction("submap "));
    QVERIFY(!isValidCompositorAction("submap bad name"));
    QVERIFY(!isValidCompositorAction("unknown-action"));

    // 3. Runtime flags, submaps, mouse/wheel binds, repeat, on-release, and hardware switches.
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1920;
    spec.height = 1080;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-binds"));

    KeyboardConfig kc;
    kc.layout = "us";
    kc.repeatRate = 20; // 50ms interval
    kc.repeatDelayMs = 100;
    QVERIFY(comp.input().setKeyboardConfig(kc));

    std::vector<std::string> ranCommands;
    comp.input().setCommandRunner(
        [](void* ud, const std::vector<std::string>& cmd) {
            auto* log = static_cast<std::vector<std::string>*>(ud);
            if (!cmd.empty()) {
                log->push_back(cmd[0]);
            }
        },
        &ranCommands);

    int lockHooks = 0;
    int reloadHooks = 0;
    int quitHooks = 0;
    BindActionHooks hooks;
    hooks.userData = nullptr;
    hooks.onLock = [](void* ud) {
        ++(*static_cast<int*>(ud));
        return true;
    };
    hooks.userData = &lockHooks;
    comp.setBindActionHooks(hooks);

    std::vector<std::string> submapEvents;
    comp.input().setSubmapChangedCallback(
        [](void* ud, std::string_view sm) {
            static_cast<std::vector<std::string>*>(ud)->emplace_back(sm);
        },
        &submapEvents);

    auto addParsedBind = [&](std::string id, std::string_view trigger, std::string action, std::vector<std::string> cmd,
                             std::uint32_t flags, std::string submap = {}) {
        Keybind kb;
        kb.id = std::move(id);
        QVERIFY(parseBindTrigger(trigger, kb.trigger, kb.mods, kb.keysym, kb.mouseButton, kb.wheelDirection,
                                 kb.switchEvent));
        kb.action = std::move(action);
        kb.command = std::move(cmd);
        kb.flags = flags;
        kb.submap = std::move(submap);
        comp.input().addUserBind(std::move(kb));
    };

    // Normal bind (Super+a), allowWhenLocked bind (Super+b), onRelease bind (Super+c), repeat bind (Super+d).
    addParsedBind("norm", "Super+a", {}, {"cmd-normal"}, BindFlagNone);
    addParsedBind("locked", "Super+b", {}, {"cmd-locked"}, BindFlagAllowWhenLocked);
    addParsedBind("release", "Super+c", {}, {"cmd-release"}, BindFlagOnRelease);
    addParsedBind("rep", "Super+d", {}, {"cmd-repeat"}, BindFlagRepeat);
    addParsedBind("bypass", "Super+e", {}, {"cmd-bypass"}, BindFlagInhibitBypass);
    addParsedBind("enter-sm", "Super+r", "submap resize", {}, BindFlagNone);
    addParsedBind("in-sm", "h", "zoom-in", {}, BindFlagNone, "resize");
    addParsedBind("mouse-r", "Super+MouseRight", {}, {"cmd-mouse"}, BindFlagNone);
    addParsedBind("wheel-u", "Super+WheelUp", "zoom-in", {}, BindFlagNone);
    addParsedBind("lid", "lid-close", "lock", {}, BindFlagAllowWhenLocked);

    // Keycodes on US layout: Super_L=125, a=30, b=48, c=46, d=32, e=18, r=19, h=35, Esc=1.
    std::uint64_t t = 5'000'000'000ULL;
    comp.setClockOverrideNs(t);

    // Press Super.
    comp.injectKey(1, 125, true);

    // On-release bind: press does NOT fire, release fires.
    comp.injectKey(2, 46, true);
    QCOMPARE(ranCommands.size(), std::size_t{0});
    comp.injectKey(3, 46, false);
    QCOMPARE(ranCommands.size(), std::size_t{1});
    QCOMPARE(ranCommands.back(), std::string("cmd-release"));

    // Repeat bind: fires once on press, again after delay + interval, stops on release.
    comp.injectKey(4, 32, true);
    QCOMPARE(ranCommands.size(), std::size_t{2});
    QCOMPARE(ranCommands.back(), std::string("cmd-repeat"));
    QVERIFY(comp.input().hasActiveKeybindRepeat());

    t += 110'000'000ULL; // past 100ms delay
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(ranCommands.size(), std::size_t{3});

    t += 60'000'000ULL; // past 50ms interval
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(ranCommands.size(), std::size_t{4});

    comp.injectKey(5, 32, false);
    QVERIFY(!comp.input().hasActiveKeybindRepeat());
    t += 200'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(ranCommands.size(), std::size_t{4});

    // Lock gating via InputManager::interceptKey directly (sessionLocked = true).
    QVERIFY(!comp.input().interceptKey(30, true, /*shortcutsInhibited=*/false, /*sessionLocked=*/true, t));
    QVERIFY(comp.input().interceptKey(48, true, /*shortcutsInhibited=*/false, /*sessionLocked=*/true, t));
    QVERIFY(comp.input().interceptKey(48, false, /*shortcutsInhibited=*/false, /*sessionLocked=*/true, t));
    QCOMPARE(ranCommands.back(), std::string("cmd-locked"));

    // Inhibit bypass: normal bind blocked when inhibited, bypass bind fires.
    QVERIFY(!comp.input().interceptKey(30, true, /*shortcutsInhibited=*/true, /*sessionLocked=*/false, t));
    QVERIFY(comp.input().interceptKey(18, true, /*shortcutsInhibited=*/true, /*sessionLocked=*/false, t));
    QVERIFY(comp.input().interceptKey(18, false, /*shortcutsInhibited=*/true, /*sessionLocked=*/false, t));
    QCOMPARE(ranCommands.back(), std::string("cmd-bypass"));

    // Mouse button & wheel binds while Super is held.
    comp.injectPointerButton(10, 273 /* BTN_RIGHT */, true);
    comp.injectPointerButton(11, 273, false);
    QCOMPARE(ranCommands.back(), std::string("cmd-mouse"));

    const float zoomBefore = comp.accessibilityState().zoomFactor;
    comp.injectPointerAxis(12, /*axis=*/0 /* vertical */, /*value=*/-15.0);
    QVERIFY(comp.accessibilityState().zoomFactor > zoomBefore);

    // Submap: Super+r enters "resize", release Super, press h -> zoom-in, press Escape -> reset submap.
    comp.injectKey(13, 19, true);
    comp.injectKey(14, 19, false);
    comp.injectKey(15, 125, false); // release Super
    QCOMPARE(comp.input().activeSubmap(), std::string("resize"));
    QVERIFY(!submapEvents.empty());
    QCOMPARE(submapEvents.back(), std::string("resize"));

    const float zoomBeforeSubmapKey = comp.accessibilityState().zoomFactor;
    comp.injectKey(16, 35, true); // h
    comp.injectKey(17, 35, false);
    QVERIFY(comp.accessibilityState().zoomFactor > zoomBeforeSubmapKey);

    comp.injectKey(18, 1, true); // Escape exits submap
    comp.injectKey(19, 1, false);
    QCOMPARE(comp.input().activeSubmap(), std::string());
    QCOMPARE(submapEvents.back(), std::string());

    // Hardware switch toggle fires lid-close -> lock hook.
    QCOMPARE(lockHooks, 0);
    comp.injectSwitchToggle(SwitchEventKind::LidClose);
    QCOMPARE(lockHooks, 1);

    // Built-in zoom-reset and reload/quit hooks.
    (void)comp.executeBindAction("zoom-reset");
    QCOMPARE(comp.accessibilityState().zoomFactor, 1.0f);
    BindActionHooks reloadQuitHooks;
    struct HookCounts
    {
        int* reload;
        int* quit;
    } counts{&reloadHooks, &quitHooks};
    reloadQuitHooks.userData = &counts;
    reloadQuitHooks.onReloadConfig = [](void* ud) {
        ++(*static_cast<HookCounts*>(ud)->reload);
        return true;
    };
    reloadQuitHooks.onQuit = [](void* ud) {
        ++(*static_cast<HookCounts*>(ud)->quit);
        return true;
    };
    comp.setBindActionHooks(reloadQuitHooks);
    (void)comp.executeBindAction("reload-config");
    (void)comp.executeBindAction("quit");
    QCOMPARE(reloadHooks, 1);
    QCOMPARE(quitHooks, 1);

    // Regression: releasing Super while holding repeat key stops active repeat immediately.
    comp.injectKey(20, 125, true); // Super down
    comp.injectKey(21, 32, true); // d down (BindFlagRepeat)
    QVERIFY(comp.input().hasActiveKeybindRepeat());
    comp.injectKey(22, 125, false); // Super up -> repeat must stop
    QVERIFY(!comp.input().hasActiveKeybindRepeat());
    comp.injectKey(23, 32, false);

    // Regression: releaseAllPressedInput (VT switch) cancels pending onRelease binds without firing them.
    const std::size_t cmdsBeforeVt = ranCommands.size();
    comp.injectKey(24, 125, true);
    comp.injectKey(25, 46, true); // Super+c (BindFlagOnRelease)
    comp.releaseAllPressedInput(26);
    QCOMPARE(ranCommands.size(), cmdsBeforeVt);

    // Regression: locking session clears active submap & repeat, and blocks quit/reload-config/submap actions.
    comp.input().setActiveSubmap("resize");
    QCOMPARE(comp.input().activeSubmap(), std::string("resize"));
    comp.setSessionLocked(true);
    QCOMPARE(comp.input().activeSubmap(), std::string());
    QVERIFY(!comp.input().hasActiveKeybindRepeat());

    (void)comp.executeBindAction("quit");
    (void)comp.executeBindAction("reload-config");
    (void)comp.executeBindAction("submap resize");
    QCOMPARE(reloadHooks, 1);
    QCOMPARE(quitHooks, 1);
    QCOMPARE(comp.input().activeSubmap(), std::string());

    // Lock-safe actions (zoom-in / zoom-reset) still work while locked.
    (void)comp.executeBindAction("zoom-in");
    QVERIFY(comp.accessibilityState().zoomFactor > 1.0f);
    (void)comp.executeBindAction("zoom-reset");
    QCOMPARE(comp.accessibilityState().zoomFactor, 1.0f);
    comp.setSessionLocked(false);

    comp.setClockOverrideNs(std::nullopt);
    comp.shutdown();
}

void TestPhase9ScanoutInput::gesturesHotCornersScreencastPrivacyAndDirectScanoutToggle()
{
    // 1. Enum parsers.
    SwipeGestureAction sw = SwipeGestureAction::None;
    QVERIFY(parseSwipeGestureAction("workspace-switch", sw));
    QCOMPARE(sw, SwipeGestureAction::WorkspaceSwitch);
    QVERIFY(parseSwipeGestureAction("overview", sw));
    QCOMPARE(sw, SwipeGestureAction::Overview);
    QVERIFY(parseSwipeGestureAction("scrolling-pan", sw));
    QCOMPARE(sw, SwipeGestureAction::ScrollingPan);
    QVERIFY(!parseSwipeGestureAction("bogus", sw));

    HotCornerAction hc = HotCornerAction::None;
    QVERIFY(parseHotCornerAction("overview", hc));
    QCOMPARE(hc, HotCornerAction::Overview);
    QVERIFY(parseHotCornerAction("workspace-next", hc));
    QCOMPARE(hc, HotCornerAction::WorkspaceNext);
    QVERIFY(!parseHotCornerAction("bogus", hc));

    // 2. Runtime compositor: 4-finger swipe overview + workspace switch, hot corner with delay + latch,
    // screencast app-ID matching, and direct scanout toggle.
    ScopedTestEnv env;
    QVERIFY(env.tempDir.isValid());
    Compositor comp;
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 1920;
    spec.height = 1080;
    spec.scale = 1.0;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}), "phosphor-p9-tier2c"));

    WorkspaceConfig config{};
    config.wrap = true;
    comp.setWorkspaceConfig(config);
    (void)comp.createWorkspace("ws-2");
    (void)comp.createWorkspace("ws-3");
    const WorkspaceId ws0 = comp.activeWorkspace();

    GestureConfig gcfg;
    gcfg.swipe4Horizontal = SwipeGestureAction::WorkspaceSwitch;
    gcfg.swipe4Vertical = SwipeGestureAction::Overview;
    gcfg.swipeDistancePx = 80;
    gcfg.topLeft = HotCornerAction::Overview;
    gcfg.hotCornerDelayMs = 100;
    gcfg.hotCornerBarrierPx = 10;
    comp.setGestureConfig(gcfg);

    // 4-finger horizontal swipe switches workspace.
    comp.injectPointerSwipeBegin(10, 4);
    comp.injectPointerSwipeUpdate(15, 100.0, 5.0);
    comp.injectPointerSwipeEnd(20, false);
    QVERIFY(comp.activeWorkspace() != ws0);

    // 4-finger vertical swipe toggles overview on, and a second 4-finger swipe toggles overview back off.
    QCOMPARE(comp.isWorkspaceOverview(), false);
    comp.injectPointerSwipeBegin(30, 4);
    comp.injectPointerSwipeUpdate(35, 0.0, -100.0);
    comp.injectPointerSwipeEnd(40, false);
    QCOMPARE(comp.isWorkspaceOverview(), true);

    comp.injectPointerSwipeBegin(42, 4);
    comp.injectPointerSwipeUpdate(45, 0.0, 100.0);
    comp.injectPointerSwipeEnd(48, false);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // Swipe axis lock: once horizontal axis locks (>20px), subsequent vertical drift does not toggle overview.
    const WorkspaceId wsBeforeAxisLock = comp.activeWorkspace();
    comp.injectPointerSwipeBegin(49, 4);
    comp.injectPointerSwipeUpdate(50, -35.0, 2.0);
    comp.injectPointerSwipeUpdate(51, -60.0, -150.0);
    comp.injectPointerSwipeEnd(52, false);
    QVERIFY(comp.activeWorkspace() != wsBeforeAxisLock);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // Hot corner (top-left) fires after 100ms delay, latches until pointer leaves corner.
    std::uint64_t t = 10'000'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(50, 2.0, 2.0);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    t += 60'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    t += 60'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), true);

    // Turning overview off while still in corner does NOT re-trigger while latched.
    comp.setWorkspaceOverview(false);
    t += 200'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(60, 3.0, 3.0);
    comp.advanceInputTimers(t + 200'000'000ULL);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // Leaving corner and re-entering re-arms hot corner; VT switch (releaseAllPressedInput) cancels pending dwell.
    comp.injectPointerMotionAbsolute(70, 500.0, 500.0);
    t += 500'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.injectPointerMotionAbsolute(75, 1.0, 1.0);
    comp.releaseAllPressedInput(76);
    t += 200'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);

    // Re-enter after VT switch -> fires cleanly.
    comp.injectPointerMotionAbsolute(78, 500.0, 500.0);
    comp.injectPointerMotionAbsolute(80, 1.0, 1.0);
    t += 150'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), true);
    comp.setWorkspaceOverview(false);

    // Session lock suppresses hot-corner triggers.
    comp.injectPointerMotionAbsolute(82, 500.0, 500.0);
    comp.setSessionLocked(true);
    comp.injectPointerMotionAbsolute(83, 1.0, 1.0);
    t += 200'000'000ULL;
    comp.setClockOverrideNs(t);
    comp.advanceInputTimers(t);
    QCOMPARE(comp.isWorkspaceOverview(), false);
    comp.setSessionLocked(false);

    // A program that runs while explicit synchronization goes off can still bind what the registry announced to it.
    wl_display* const early = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(early != nullptr);
    std::uint32_t syncName = 0;
    static constexpr wl_registry_listener kEarlyListener = {
        .global =
            [](void* data, wl_registry*, std::uint32_t name, const char* iface, std::uint32_t) {
                if (std::strcmp(iface, "wp_linux_drm_syncobj_manager_v1") == 0) {
                    *static_cast<std::uint32_t*>(data) = name;
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry* const earlyRegistry = wl_display_get_registry(early);
    wl_registry_add_listener(earlyRegistry, &kEarlyListener, &syncName);
    pumpWayland(comp, early);

    // Direct scanout and explicit-sync compatibility toggles.
    RenderCompatibilityConfig rc;
    rc.directScanout = false;
    rc.explicitSync = false;
    rc.vfrIdle = true;
    rc.primaryGpu = "/dev/dri/card0";
    comp.setRenderCompatibilityConfig(rc);
    QCOMPARE(comp.renderCompatibilityConfig().directScanout, false);
    QCOMPARE(comp.renderCompatibilityConfig().explicitSync, false);
    QCOMPARE(comp.renderCompatibilityConfig().vfrIdle, true);
    const OutputId oid = comp.outputs().ids().front();
    QCOMPARE(comp.evaluateOutputDirectScanout(oid).status, DirectScanoutStatus::Ineligible);

    // Without a render node there is nothing to bind.
    if (syncName != 0) {
        static constexpr wl_interface kManager = {"wp_linux_drm_syncobj_manager_v1", 1, 0, nullptr, 0, nullptr};
        auto* const manager = static_cast<wl_proxy*>(wl_registry_bind(earlyRegistry, syncName, &kManager, 1));
        pumpWayland(comp, early);
        QCOMPARE(wl_display_get_error(early), 0);
        wl_proxy_destroy(manager);
    }
    wl_registry_destroy(earlyRegistry);
    wl_display_disconnect(early);

    // When explicitSync is false, filterGlobal hides wp_linux_drm_syncobj_manager_v1 from new clients.
    {
        wl_display* syncClientDisp = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(syncClientDisp != nullptr);
        bool sawSyncObj = false;
        static const wl_registry_listener kSyncCheckListener = {
            .global =
                [](void* data, wl_registry*, std::uint32_t, const char* iface, std::uint32_t) {
                    if (std::strcmp(iface, "wp_linux_drm_syncobj_manager_v1") == 0) {
                        *static_cast<bool*>(data) = true;
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry* syncReg = wl_display_get_registry(syncClientDisp);
        wl_registry_add_listener(syncReg, &kSyncCheckListener, &sawSyncObj);
        pumpWayland(comp, syncClientDisp);
        QCOMPARE(sawSyncObj, false);
        wl_registry_destroy(syncReg);
        wl_display_disconnect(syncClientDisp);
    }

    // Screencast privacy app-ID blocking (case-insensitive substring).
    const SurfaceId s1 = comp.createSurface(nullptr);
    const ViewId v1 =
        comp.createXwaylandView(s1, RectI{0, 0, 400, 300}, "Secrets", "org.keepassxc.KeePassXC", ViewSizeHints{});
    QVERIFY(v1.isValid());
    QCOMPARE(comp.isViewBlockedFromScreencast(v1), false);
    comp.setScreencastBlockAppIds({"keepassxc"});
    QCOMPARE(comp.isViewBlockedFromScreencast(v1), true);

    comp.setClockOverrideNs(std::nullopt);
    comp.shutdown();
}

QTEST_GUILESS_MAIN(TestPhase9ScanoutInput)
#include "test_phase9_scanout_input.moc"
