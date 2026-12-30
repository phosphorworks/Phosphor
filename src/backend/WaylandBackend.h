// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct wl_array;
struct wl_buffer;
struct wl_callback;
struct wl_compositor;
struct wl_data_device;
struct wl_data_device_manager;
struct wl_data_offer;
struct wl_data_source;
struct wl_display;
struct wl_keyboard;
struct wl_output;
struct wl_pointer;
struct wl_registry;
struct wl_seat;
struct wl_shm;
struct wl_shm_pool;
struct wl_surface;
struct wl_touch;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;
struct wp_cursor_shape_manager_v1;
struct wp_cursor_shape_device_v1;
struct wp_presentation;
struct wp_presentation_feedback;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_viewporter;
struct wp_viewport;
struct zwp_linux_dmabuf_v1;
struct zwp_linux_dmabuf_feedback_v1;
struct zwp_keyboard_shortcuts_inhibit_manager_v1;
struct zwp_keyboard_shortcuts_inhibitor_v1;
struct zwp_pointer_constraints_v1;
struct zwp_locked_pointer_v1;
struct zwp_confined_pointer_v1;
struct zwp_relative_pointer_manager_v1;
struct zwp_relative_pointer_v1;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
struct wp_linux_drm_syncobj_manager_v1;
struct wp_linux_drm_syncobj_surface_v1;
struct wp_linux_drm_syncobj_timeline_v1;
#endif

namespace Phosphor {

/**
 * @brief Nested Wayland client backend (workspace#32 section 10, Phases 3a & 3b).
 *
 * Connects to a parent Wayland compositor using libwayland-client on the main
 * thread (no QWayland QPA, keeping Qt on the static `phosphor` QPA plugin):
 *   - One host xdg_toplevel window per output (with optional server-side
 *     xdg-decoration, wp_fractional_scale_v1, and wp_viewporter).
 *   - Host configure resizes the nested Phosphor output; host close removes
 *     the output and requests compositor exit when the last window closes.
 *   - Phase 3b zero-copy presentation via zwp_linux_dmabuf_v1 (v4 feedback or
 *     v3 modifiers) with wp_linux_drm_syncobj_v1 explicit sync or
 *     DMA_BUF_IOCTL_IMPORT_SYNC_FILE implicit sync fallback.
 *   - Phase 3a triple-buffered host wl_shm readback presentation as automatic
 *     fallback when the host lacks linux-dmabuf.
 */
class WaylandBackend final : public IBackend
{
    friend struct WaylandBackendListeners;

public:
    explicit WaylandBackend(std::vector<OutputSpec> outputs = {}, std::string hostDisplayName = {},
                            bool forceShmPresent = false);
    ~WaylandBackend() override;

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "wayland";
    }

    [[nodiscard]] bool start(Compositor& compositor) override;
    void stop(Compositor& compositor) override;

    [[nodiscard]] int eventFd() const noexcept override;
    bool dispatchEvents() override;

    [[nodiscard]] bool canPresentOutput(OutputId outputId) const noexcept override;
    [[nodiscard]] FramePacing framePacing() const noexcept override
    {
        return FramePacing::HostCallback;
    }
    [[nodiscard]] bool supportsDmabufPresent() const noexcept override;
    [[nodiscard]] std::vector<DrmFormatModifier> preferredDmabufFormats(OutputId outputId) const override;
    [[nodiscard]] bool isDmabufBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept override;
    void waitForDmabufRelease(OutputId outputId, std::uint64_t bufferKey) override;
    [[nodiscard]] HostBufferWaits hostBufferWaits() const noexcept override
    {
        return m_hostBufferWaits;
    }
    void retireDmabufBuffer(OutputId outputId, std::uint64_t bufferKey) override;
    bool presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                            const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip = false) override;

    [[nodiscard]] bool needsReadbackPresent() const noexcept override;
    bool presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width, std::int32_t height,
                         std::int32_t strideBytes, const OutputDamageRing::DamageList& damagePx) override;

    void setQuitCallback(void (*fn)(void*), void* userData) override;
    void setFrameReadyCallback(void (*fn)(void*, OutputId), void* userData) override;
    void setHostCursorShape(std::uint32_t shape) override;
    void setHostPointerConstraint(HostPointerConstraint constraint) override;
    void onCursorChanged(const PointerCursorState& cursor) override;
    [[nodiscard]] bool usesHardwareCursor(OutputId outputId) const noexcept override;

    [[nodiscard]] bool hasHostShortcutsInhibitor() const noexcept;
    [[nodiscard]] bool hasActiveHostShortcutsInhibitor() const noexcept;
    [[nodiscard]] bool hasHostRelativePointer() const noexcept;
    [[nodiscard]] bool hasHostPointerConstraint() const noexcept;
    [[nodiscard]] bool isHostPointerLocked() const noexcept;
    [[nodiscard]] bool isHostPointerConfined() const noexcept;
    [[nodiscard]] bool hasHostDataDevice() const noexcept;

    [[nodiscard]] std::size_t hostWindowCount() const noexcept
    {
        return m_windows.size();
    }

    [[nodiscard]] std::uint64_t framesPresentedCount() const noexcept
    {
        return m_framesPresented;
    }

    [[nodiscard]] std::uint64_t dmabufFramesPresentedCount() const noexcept
    {
        return m_dmabufFramesPresented;
    }

    [[nodiscard]] std::uint64_t shmFramesPresentedCount() const noexcept
    {
        return m_shmFramesPresented;
    }

    [[nodiscard]] bool hasExplicitSyncobj() const noexcept;

private:
    struct ShmSlot
    {
        wl_shm_pool* pool = nullptr;
        wl_buffer* buffer = nullptr;
        std::uint8_t* mapped = nullptr;
        std::size_t byteSize = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::int32_t stride = 0;
        bool busy = false;
        bool hasCommittedOnce = false;
    };

    struct DmabufFeedbackState
    {
        zwp_linux_dmabuf_feedback_v1* feedback = nullptr;
        std::vector<DrmFormatModifier> formatTable;
        std::vector<DrmFormatModifier> pendingFormats;
        std::vector<DrmFormatModifier> activeFormats;
        bool doneOnce = false;
    };

    struct HostOutputWindow;
    struct DmabufBufferEntry
    {
        HostOutputWindow* window = nullptr;
        std::uint64_t bufferKey = 0;
        wl_buffer* buffer = nullptr;
        mutable bool busy = false;
        bool hasCommittedOnce = false;
        mutable std::uint64_t releasePoint = 0;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        wp_linux_drm_syncobj_timeline_v1* releaseTimeline = nullptr;
        std::uint32_t releaseSyncobjHandle = 0;
        std::uint64_t nextReleasePoint = 0;
#endif
    };

    struct FeedbackRecord
    {
        HostOutputWindow* window = nullptr;
        struct wp_presentation_feedback* feedback = nullptr;
    };

    struct HostDataOffer
    {
        WaylandBackend* backend = nullptr;
        wl_data_offer* offer = nullptr;
        std::vector<std::string> mimeTypes;
        bool isSelection = false;
    };

    struct HostOutputWindow
    {
        WaylandBackend* backend = nullptr;
        OutputId outputId;
        OutputSpec initialSpec;
        bool hasExplicitScale = false;
        double effectiveScale = 1.0;

        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_toplevel* toplevel = nullptr;
        zxdg_toplevel_decoration_v1* decoration = nullptr;
        wp_fractional_scale_v1* fractionalScale = nullptr;
        wp_viewport* viewport = nullptr;
        zwp_keyboard_shortcuts_inhibitor_v1* shortcutsInhibitor = nullptr;
        bool shortcutsInhibited = false;
        wl_callback* frameCallback = nullptr;
        DmabufFeedbackState surfaceFeedback;

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        wp_linux_drm_syncobj_surface_v1* syncobjSurface = nullptr;
        wp_linux_drm_syncobj_timeline_v1* acquireTimeline = nullptr;
        int drmFd = -1;
        std::uint32_t acquireSyncobjHandle = 0;
        std::uint64_t nextAcquirePoint = 0;
        bool syncobjFailed = false;
#endif

        std::int32_t pendingLogicalW = 0;
        std::int32_t pendingLogicalH = 0;
        std::int32_t currentLogicalW = 0;
        std::int32_t currentLogicalH = 0;
        bool configured = false;
        bool hasPresentedOnce = false;
        bool needsFullDamage = false;
        bool framePending = false;
        bool pendingClose = false;

        ShmSlot slots[3]{};
        std::vector<std::unique_ptr<DmabufBufferEntry>> dmabufBuffers;
        std::vector<std::unique_ptr<FeedbackRecord>> activeFeedbacks;
    };

    [[nodiscard]] HostOutputWindow* findWindow(OutputId outputId) noexcept;
    [[nodiscard]] const HostOutputWindow* findWindow(OutputId outputId) const noexcept;
    [[nodiscard]] HostOutputWindow* findWindowBySurface(wl_surface* surface) noexcept;
    void destroyHostSeat();
    void destroyHostTouch();
    void attachHostCursorShapeDevice();
    void attachHostShortcutsInhibitor(HostOutputWindow& win);
    void destroyHostShortcutsInhibitor(HostOutputWindow& win);
    void attachHostRelativePointer();
    void destroyHostRelativePointer();
    void syncHostPointerConstraint();
    void destroyHostPointerConstraint();
    void attachHostDataDevice();
    void destroyHostDataDevice();
    void destroyHostDataOffer(HostDataOffer* offer);
    void destroyHostDataSource();
    void publishNestedClipboardToHost(std::span<const std::string> mimeTypes);
    void receiveHostClipboardToFd(std::string_view mimeType, int writeFd);
    void resetHostCursorCache() noexcept;
    void releaseHostPressedKeys();
    void releaseHostPressedButtons();
    [[nodiscard]] bool createHostWindow(const OutputSpec& spec, bool explicitScale);
    void destroyHostWindow(HostOutputWindow& win);
    void destroySlot(ShmSlot& slot);
    void destroyFeedbackState(DmabufFeedbackState& state);
    void disconnectHost();
    void initWindowSyncobj(HostOutputWindow& win);
    void destroyWindowSyncobj(HostOutputWindow& win, bool waitPendingReleases = false);
    [[nodiscard]] bool ensureEntryReleaseTimeline(HostOutputWindow& win, DmabufBufferEntry& entry);
    void destroyEntrySyncobj(HostOutputWindow& win, DmabufBufferEntry& entry);
    [[nodiscard]] static bool isEntryBusy(const HostOutputWindow& win, const DmabufBufferEntry& entry) noexcept;
    void applySurfaceScaleAndDamage(HostOutputWindow& win, std::int32_t width, std::int32_t height,
                                    bool forceFullDamage, const OutputDamageRing::DamageList& damagePx);
    void commitPresentedSurface(HostOutputWindow& win);
    [[nodiscard]] bool ensureSlotSize(ShmSlot& slot, std::int32_t width, std::int32_t height);
    [[nodiscard]] bool processPendingCloses();

    // libwayland-client listeners
    static void onRegistryGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                                 std::uint32_t version);
    static void onRegistryRemove(void* data, wl_registry* registry, std::uint32_t name);
    static void onWmBasePing(void* data, xdg_wm_base* base, std::uint32_t serial);
    static void onXdgSurfaceConfigure(void* data, xdg_surface* xdgSurface, std::uint32_t serial);
    static void onToplevelConfigure(void* data, xdg_toplevel* toplevel, std::int32_t width, std::int32_t height,
                                    wl_array* states);
    static void onToplevelClose(void* data, xdg_toplevel* toplevel);
    static void onToplevelConfigureBounds(void* data, xdg_toplevel* toplevel, std::int32_t width, std::int32_t height);
    static void onToplevelWmCapabilities(void* data, xdg_toplevel* toplevel, wl_array* capabilities);
    static void onDecorationConfigure(void* data, zxdg_toplevel_decoration_v1* deco, std::uint32_t mode);
    static void onPreferredScale(void* data, wp_fractional_scale_v1* fs, std::uint32_t scale120);
    static void onFrameDone(void* data, wl_callback* callback, std::uint32_t callbackData);
    static void onBufferRelease(void* data, wl_buffer* buffer);
    static void onDmabufBufferRelease(void* data, wl_buffer* buffer);
    static void onDmabufFormat(void* data, zwp_linux_dmabuf_v1* dmabuf, std::uint32_t format);
    static void onDmabufModifier(void* data, zwp_linux_dmabuf_v1* dmabuf, std::uint32_t format, std::uint32_t modHi,
                                 std::uint32_t modLo);
    static void onDmabufFeedbackDone(void* data, zwp_linux_dmabuf_feedback_v1* feedback);
    static void onDmabufFeedbackFormatTable(void* data, zwp_linux_dmabuf_feedback_v1* feedback, std::int32_t fd,
                                            std::uint32_t size);
    static void onDmabufFeedbackMainDevice(void* data, zwp_linux_dmabuf_feedback_v1* feedback, wl_array* device);
    static void onDmabufFeedbackTrancheDone(void* data, zwp_linux_dmabuf_feedback_v1* feedback);
    static void onDmabufFeedbackTrancheTargetDevice(void* data, zwp_linux_dmabuf_feedback_v1* feedback,
                                                    wl_array* device);
    static void onDmabufFeedbackTrancheFormats(void* data, zwp_linux_dmabuf_feedback_v1* feedback, wl_array* indices);
    static void onDmabufFeedbackTrancheFlags(void* data, zwp_linux_dmabuf_feedback_v1* feedback, std::uint32_t flags);
    static void onPresentationClockId(void* data, wp_presentation* pres, std::uint32_t clkId);
    static void onFeedbackSyncOutput(void* data, struct wp_presentation_feedback* fb, wl_output* output);
    static void onFeedbackPresented(void* data, struct wp_presentation_feedback* fb, std::uint32_t tvSecHi,
                                    std::uint32_t tvSecLo, std::uint32_t tvNsec, std::uint32_t refreshNs,
                                    std::uint32_t seqHi, std::uint32_t seqLo, std::uint32_t flags);
    static void onFeedbackDiscarded(void* data, struct wp_presentation_feedback* fb);
    static void onSeatCapabilities(void* data, wl_seat* seat, std::uint32_t caps);
    static void onSeatName(void* data, wl_seat* seat, const char* name);
    static void onPointerEnter(void* data, wl_pointer* ptr, std::uint32_t serial, wl_surface* surface, std::int32_t sx,
                               std::int32_t sy);
    static void onPointerLeave(void* data, wl_pointer* ptr, std::uint32_t serial, wl_surface* surface);
    static void onPointerMotion(void* data, wl_pointer* ptr, std::uint32_t time, std::int32_t sx, std::int32_t sy);
    static void onPointerButton(void* data, wl_pointer* ptr, std::uint32_t serial, std::uint32_t time,
                                std::uint32_t button, std::uint32_t state);
    static void onPointerAxis(void* data, wl_pointer* ptr, std::uint32_t time, std::uint32_t axis, std::int32_t value);
    static void onPointerFrame(void* data, wl_pointer* ptr);
    static void onPointerAxisSource(void* data, wl_pointer* ptr, std::uint32_t source);
    static void onPointerAxisStop(void* data, wl_pointer* ptr, std::uint32_t time, std::uint32_t axis);
    static void onPointerAxisDiscrete(void* data, wl_pointer* ptr, std::uint32_t axis, std::int32_t discrete);
    static void onPointerAxisValue120(void* data, wl_pointer* ptr, std::uint32_t axis, std::int32_t value120);
    static void onPointerAxisRelDir(void* data, wl_pointer* ptr, std::uint32_t axis, std::uint32_t direction);
    static void onKeyboardKeymap(void* data, wl_keyboard* kb, std::uint32_t format, std::int32_t fd,
                                 std::uint32_t size);
    static void onKeyboardEnter(void* data, wl_keyboard* kb, std::uint32_t serial, wl_surface* surface, wl_array* keys);
    static void onKeyboardLeave(void* data, wl_keyboard* kb, std::uint32_t serial, wl_surface* surface);
    static void onKeyboardKey(void* data, wl_keyboard* kb, std::uint32_t serial, std::uint32_t time, std::uint32_t key,
                              std::uint32_t state);
    static void onKeyboardModifiers(void* data, wl_keyboard* kb, std::uint32_t serial, std::uint32_t depressed,
                                    std::uint32_t latched, std::uint32_t locked, std::uint32_t group);
    static void onKeyboardRepeatInfo(void* data, wl_keyboard* kb, std::int32_t rate, std::int32_t delay);
    static void onTouchDown(void* data, wl_touch* touch, std::uint32_t serial, std::uint32_t time, wl_surface* surface,
                            std::int32_t id, std::int32_t x, std::int32_t y);
    static void onTouchUp(void* data, wl_touch* touch, std::uint32_t serial, std::uint32_t time, std::int32_t id);
    static void onTouchMotion(void* data, wl_touch* touch, std::uint32_t time, std::int32_t id, std::int32_t x,
                              std::int32_t y);
    static void onTouchFrame(void* data, wl_touch* touch);
    static void onTouchCancel(void* data, wl_touch* touch);
    static void onTouchShape(void* data, wl_touch* touch, std::int32_t id, std::int32_t major, std::int32_t minor);
    static void onTouchOrientation(void* data, wl_touch* touch, std::int32_t id, std::int32_t orientation);
    static void onShortcutsInhibitorActive(void* data, zwp_keyboard_shortcuts_inhibitor_v1* inhibitor);
    static void onShortcutsInhibitorInactive(void* data, zwp_keyboard_shortcuts_inhibitor_v1* inhibitor);
    static void onRelativePointerMotion(void* data, zwp_relative_pointer_v1* relPtr, std::uint32_t utimeHi,
                                        std::uint32_t utimeLo, std::int32_t dx, std::int32_t dy, std::int32_t dxUnaccel,
                                        std::int32_t dyUnaccel);
    static void onLockedPointerLocked(void* data, zwp_locked_pointer_v1* locked);
    static void onLockedPointerUnlocked(void* data, zwp_locked_pointer_v1* locked);
    static void onConfinedPointerConfined(void* data, zwp_confined_pointer_v1* confined);
    static void onConfinedPointerUnconfined(void* data, zwp_confined_pointer_v1* confined);
    static void onDataOfferOffer(void* data, wl_data_offer* offer, const char* mimeType);
    static void onDataOfferSourceActions(void* data, wl_data_offer* offer, std::uint32_t sourceActions);
    static void onDataOfferAction(void* data, wl_data_offer* offer, std::uint32_t dndAction);
    static void onDataDeviceDataOffer(void* data, wl_data_device* dev, wl_data_offer* offer);
    static void onDataDeviceEnter(void* data, wl_data_device* dev, std::uint32_t serial, wl_surface* surface,
                                  std::int32_t x, std::int32_t y, wl_data_offer* offer);
    static void onDataDeviceLeave(void* data, wl_data_device* dev);
    static void onDataDeviceMotion(void* data, wl_data_device* dev, std::uint32_t time, std::int32_t x, std::int32_t y);
    static void onDataDeviceDrop(void* data, wl_data_device* dev);
    static void onDataDeviceSelection(void* data, wl_data_device* dev, wl_data_offer* offer);
    static void onDataSourceTarget(void* data, wl_data_source* source, const char* mimeType);
    static void onDataSourceSend(void* data, wl_data_source* source, const char* mimeType, std::int32_t fd);
    static void onDataSourceCancelled(void* data, wl_data_source* source);
    static void onDataSourceDndDropPerformed(void* data, wl_data_source* source);
    static void onDataSourceDndFinished(void* data, wl_data_source* source);
    static void onDataSourceAction(void* data, wl_data_source* source, std::uint32_t dndAction);
    static void onNestedClipboardChangedHook(void* userData, std::span<const std::string> mimeTypes);
    static void onReceiveHostClipboardHook(void* userData, std::string_view mimeType, int writeFd);

    std::vector<OutputSpec> m_initialSpecs;
    std::string m_hostDisplayName;
    bool m_forceShmPresent = false;
    Compositor* m_compositor = nullptr;

    wl_display* m_hostDisplay = nullptr;
    wl_registry* m_registry = nullptr;
    wl_compositor* m_wlCompositor = nullptr;
    wl_shm* m_wlShm = nullptr;
    xdg_wm_base* m_xdgWmBase = nullptr;
    zxdg_decoration_manager_v1* m_decoManager = nullptr;
    wp_presentation* m_presentation = nullptr;
    wp_fractional_scale_manager_v1* m_fractionalScaleMgr = nullptr;
    wp_viewporter* m_viewporter = nullptr;
    zwp_linux_dmabuf_v1* m_linuxDmabuf = nullptr;
    DmabufFeedbackState m_defaultDmabufFeedback;
    std::vector<DrmFormatModifier> m_v3DmabufFormats;
    wl_seat* m_hostSeat = nullptr;
    wl_pointer* m_hostPointer = nullptr;
    wl_keyboard* m_hostKeyboard = nullptr;
    wl_touch* m_hostTouch = nullptr;
    struct HostTouchPoint
    {
        std::int32_t id = -1;
        HostOutputWindow* window = nullptr;
    };
    std::vector<HostTouchPoint> m_hostTouchPoints;
    wp_cursor_shape_manager_v1* m_hostCursorShapeMgr = nullptr;
    wp_cursor_shape_device_v1* m_hostCursorShapeDevice = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1* m_shortcutsInhibitMgr = nullptr;
    zwp_pointer_constraints_v1* m_pointerConstraintsMgr = nullptr;
    zwp_locked_pointer_v1* m_hostLockedPointer = nullptr;
    zwp_confined_pointer_v1* m_hostConfinedPointer = nullptr;
    HostOutputWindow* m_hostConstraintWindow = nullptr;
    HostPointerConstraint m_desiredHostConstraint = HostPointerConstraint::None;
    bool m_hostPointerLocked = false;
    bool m_hostPointerConfined = false;
    zwp_relative_pointer_manager_v1* m_relativePointerMgr = nullptr;
    zwp_relative_pointer_v1* m_hostRelativePointer = nullptr;
    double m_pendingRelDx = 0.0;
    double m_pendingRelDy = 0.0;
    double m_pendingRelUnaccelX = 0.0;
    double m_pendingRelUnaccelY = 0.0;
    std::uint64_t m_pendingRelTimeUsec = 0;
    bool m_hasPendingRelUnaccel = false;
    bool m_hadPointerMotionInFrame = false;
    wl_data_device_manager* m_hostDataDeviceMgr = nullptr;
    wl_data_device* m_hostDataDevice = nullptr;
    wl_data_source* m_hostDataSource = nullptr;
    std::vector<std::unique_ptr<HostDataOffer>> m_hostDataOffers;
    HostDataOffer* m_hostSelectionOffer = nullptr;
    std::vector<std::string> m_pendingNestedClipboardMimes;
    bool m_hasPendingNestedClipboard = false;
    std::uint32_t m_lastInputSerial = 0;
    HostOutputWindow* m_pointerWindow = nullptr;
    HostOutputWindow* m_keyboardWindow = nullptr;
    std::uint32_t m_pointerEnterSerial = 0;
    bool m_softwareCursorActive = false;
    bool m_hasLastHostCursor = false;
    bool m_lastHostCursorHidden = false;
    std::uint32_t m_lastHostCursorShape = 0;
    std::uint32_t m_lastHostCursorSerial = 0;
    std::vector<std::uint32_t> m_hostPressedKeys;
    std::vector<std::uint32_t> m_hostPressedButtons;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    wp_linux_drm_syncobj_manager_v1* m_syncobjManager = nullptr;
    std::uint32_t m_syncobjManagerName = 0;
#endif

    std::uint32_t m_decoManagerName = 0;
    std::uint32_t m_presentationName = 0;
    std::uint32_t m_fractionalScaleMgrName = 0;
    std::uint32_t m_viewporterName = 0;
    std::uint32_t m_linuxDmabufName = 0;
    std::uint32_t m_hostSeatName = 0;
    std::uint32_t m_hostCursorShapeMgrName = 0;
    std::uint32_t m_shortcutsInhibitMgrName = 0;
    std::uint32_t m_pointerConstraintsMgrName = 0;
    std::uint32_t m_relativePointerMgrName = 0;
    std::uint32_t m_hostDataDeviceMgrName = 0;

    std::vector<std::unique_ptr<HostOutputWindow>> m_windows;

    void (*m_quitCallback)(void*) = nullptr;
    void* m_quitUserData = nullptr;
    void (*m_frameReadyCallback)(void*, OutputId) = nullptr;
    void* m_frameReadyUserData = nullptr;

    std::uint64_t m_framesPresented = 0;
    std::uint64_t m_dmabufFramesPresented = 0;
    std::uint64_t m_shmFramesPresented = 0;
    HostBufferWaits m_hostBufferWaits;
    bool m_stopping = false;
};

} // namespace Phosphor
