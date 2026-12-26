// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <core/Handle.h>
#include <core/RectRegion.h>

#include <wayland-server-core.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of ext_image_capture_source_v1,
 *        ext_output_image_capture_source_manager_v1,
 *        ext_foreign_toplevel_image_capture_source_manager_v1, and
 *        ext_image_copy_capture_v1 (version 1, privileged).
 *
 * Allows trusted capture clients (portals, grim, OBS) to capture live outputs,
 * foreign toplevel windows, and pointer cursor streams into wl_shm or
 * zwp_linux_dmabuf_v1 buffers through Compositor::imageCaptureHooks(). Denied
 * to sandboxed clients via Compositor::filterGlobal().
 */
class ExtImageCopyCaptureGlobal
{
public:
    ExtImageCopyCaptureGlobal() = default;
    ~ExtImageCopyCaptureGlobal();

    ExtImageCopyCaptureGlobal(const ExtImageCopyCaptureGlobal&) = delete;
    ExtImageCopyCaptureGlobal& operator=(const ExtImageCopyCaptureGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return global != nullptr
            && (global == m_outputSourceGlobal || global == m_toplevelSourceGlobal || global == m_captureMgrGlobal);
    }

    void onOutputUpdated(OutputId outputId);
    void onOutputDisabled(OutputId outputId);
    void onOutputRemoved(OutputId outputId);
    void onOutputDamaged(OutputId outputId, const RectI& logicalRect);
    void onOutputPresented(OutputId outputId);
    void onViewUpdated(ViewId viewId);
    void onViewClosed(ViewId viewId);
    void onCursorUpdated();
    void onSessionLockChanged(bool locked);
    void onScreencastPolicyChanged();

    void setDmabufConfig(dev_t deviceId, std::vector<DrmFormatModifier> formats);
    void onCaptureHooksChanged();

    [[nodiscard]] dev_t dmabufDevice() const noexcept
    {
        return m_dmabufDevice;
    }

    [[nodiscard]] const std::vector<DrmFormatModifier>& dmabufFormats() const noexcept
    {
        return m_dmabufFormats;
    }

    [[nodiscard]] bool hasPendingCaptures() const noexcept;
    void fulfillPendingFrames(std::uint64_t presentTimeNs);

    /// An open session that can copy the image of an output or a window.
    struct Capture
    {
        std::uint64_t id = 0;
        bool isWindow = false;
        OutputId output; ///< The output of the session, or the one that the window is on.
        ViewId view; ///< Only for a window.
        pid_t pid = 0;
    };
    /// The oldest first. A session that copies only the pointer is no capture.
    [[nodiscard]] std::vector<Capture> captures() const;
    [[nodiscard]] std::size_t captureCount() const noexcept;

    /// @p onChanged comes after a capture started or ended. It must not end a session or a client, because it can
    /// run in a loop over the sessions. One observer. Null removes it.
    void setObserver(void* userData, void (*onChanged)(void*)) noexcept;

    static constexpr std::uint32_t Version = 1;

private:
    enum class SourceKind : std::uint8_t {
        Output = 0,
        Toplevel = 1,
        Cursor = 2,
    };

    struct CaptureSource
    {
        ExtImageCopyCaptureGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        SourceKind kind = SourceKind::Output;
        OutputId output;
        ViewId view;
        bool stopped = false;
    };

    struct CaptureSession
    {
        ExtImageCopyCaptureGlobal* owner = nullptr;
        std::uint64_t id = 0; ///< Not 0 for a session of captures().
        wl_resource* resource = nullptr;
        SourceKind kind = SourceKind::Output;
        /// Underlying source kind (Output or Toplevel) even when kind == SourceKind::Cursor.
        SourceKind originSourceKind = SourceKind::Output;
        OutputId output;
        ViewId view;
        bool paintCursors = false;
        bool stopped = false;
        bool firstFramePending = true;
        bool dirty = true;
        bool advertisedDmabuf = false;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::int32_t lastTransform = 0;
        wl_resource* activeFrameRes = nullptr;
        wl_resource* cursorSessionRes = nullptr;
        RectRegion pendingDamage;
    };

    struct CursorSession
    {
        ExtImageCopyCaptureGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        SourceKind sourceKind = SourceKind::Output;
        OutputId output;
        ViewId view;
        bool stopped = false;
        bool entered = false;
        bool captureSessionCreated = false;
        std::int32_t lastX = 0;
        std::int32_t lastY = 0;
        std::int32_t lastHotX = 0;
        std::int32_t lastHotY = 0;
        wl_resource* childSessionRes = nullptr;
    };

    struct CaptureFrame;

    struct BufferDestroyNode
    {
        wl_listener listener{};
        CaptureFrame* frame = nullptr;
    };

    struct CaptureFrame
    {
        ExtImageCopyCaptureGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        std::shared_ptr<CaptureSession> session;
        wl_resource* bufferRes = nullptr;
        BufferDestroyNode bufferDestroy{};
        bool bufferListenerLinked = false;
        bool captured = false;
        bool finished = false;
        RectRegion clientBufferDamage;
    };

    [[nodiscard]] bool isDmabufSupportedForSession(SourceKind kind) const noexcept;
    [[nodiscard]] bool isDmabufFormatAdvertised(std::uint32_t drmFormat, std::uint64_t modifier) const noexcept;
    [[nodiscard]] bool validateDmabufCaptureBuffer(const CaptureSession& session, wl_resource* bufferRes,
                                                   BufferId& outBufId, const ClientDmabufDesc*& outDesc) const noexcept;
    void failInvalidPendingDmabufFrames(bool deviceChanged);
    bool resolveSourceSize(SourceKind kind, OutputId output, ViewId view, std::int32_t& outW,
                           std::int32_t& outH) const noexcept;
    void sendSessionConstraints(CaptureSession& session);
    [[nodiscard]] static bool isCapture(const CaptureSession& session) noexcept;
    void notifyObserver();
    void stopSession(CaptureSession& session);
    void stopSessionsForOutput(OutputId outputId);
    void stopCursorSession(CursorSession& cursorSession);
    void updateCursorSessionState(CursorSession& cursorSession, bool forceNotify);
    void detachFrameBuffer(CaptureFrame& frame) noexcept;
    static void handleBufferDestroy(wl_listener* listener, void* data);

    static void bindOutputSourceMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindToplevelSourceMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void bindCaptureMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);

    static void outputSourceMgrCreateSource(wl_client* client, wl_resource* resource, std::uint32_t sourceId,
                                            wl_resource* outputRes);
    static void toplevelSourceMgrCreateSource(wl_client* client, wl_resource* resource, std::uint32_t sourceId,
                                              wl_resource* toplevelHandleRes);
    static void genericDestroy(wl_client* client, wl_resource* resource);

    static void captureMgrCreateSession(wl_client* client, wl_resource* resource, std::uint32_t sessionId,
                                        wl_resource* sourceRes, std::uint32_t options);
    static void captureMgrCreatePointerCursorSession(wl_client* client, wl_resource* resource, std::uint32_t sessionId,
                                                     wl_resource* sourceRes, wl_resource* pointerRes);

    static void sessionCreateFrame(wl_client* client, wl_resource* resource, std::uint32_t frameId);
    static void cursorSessionGetCaptureSession(wl_client* client, wl_resource* resource, std::uint32_t sessionId);

    static void frameAttachBuffer(wl_client* client, wl_resource* resource, wl_resource* bufferRes);
    static void frameDamageBuffer(wl_client* client, wl_resource* resource, std::int32_t x, std::int32_t y,
                                  std::int32_t width, std::int32_t height);
    static void frameCapture(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_global* m_outputSourceGlobal = nullptr;
    wl_global* m_toplevelSourceGlobal = nullptr;
    wl_global* m_captureMgrGlobal = nullptr;

    std::unordered_map<wl_resource*, std::unique_ptr<CaptureSource>> m_sources;
    std::unordered_map<wl_resource*, std::shared_ptr<CaptureSession>> m_sessions;
    std::unordered_map<wl_resource*, std::unique_ptr<CursorSession>> m_cursorSessions;
    std::unordered_map<wl_resource*, std::unique_ptr<CaptureFrame>> m_frames;
    dev_t m_dmabufDevice = 0;
    std::vector<DrmFormatModifier> m_dmabufFormats;
    std::vector<std::uint8_t> m_pixelStaging;
    std::vector<std::uint8_t> m_blurScratch;
    std::vector<RectI> m_redactionRectsScratch;
    std::uint64_t m_nextCaptureId = 1;
    void* m_observerData = nullptr;
    void (*m_onChanged)(void*) = nullptr;
};

} // namespace Phosphor
