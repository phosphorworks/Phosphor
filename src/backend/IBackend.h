// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <core/ColorState.h>
#include <core/DamageRing.h>
#include <core/FrameScheduler.h>
#include <core/Handle.h>
#include <core/Input.h>
#include <core/RectRegion.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace Phosphor {

struct PointerCursorState;
struct SoftwareCursorState;

/// Global and per-output Variable Refresh Rate policy (Phase 13a / Tier 2D).
enum class VrrMode : std::uint8_t {
    Off = 0,
    Fullscreen = 1,
    On = 2,
    OnDemand = 3,
};

/// Pointer constraint state mirrored onto a nested parent Wayland seat.
enum class HostPointerConstraint : std::uint8_t {
    None = 0,
    Locked = 1,
    Confined = 2,
};

[[nodiscard]] constexpr const char* vrrModeName(VrrMode mode) noexcept
{
    switch (mode) {
    case VrrMode::Off:
        return "off";
    case VrrMode::Fullscreen:
        return "fullscreen";
    case VrrMode::On:
        return "on";
    case VrrMode::OnDemand:
        return "on-demand";
    }
    return "off";
}

[[nodiscard]] inline bool parseVrrMode(std::string_view text, VrrMode& outMode) noexcept
{
    while (!text.empty()
           && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    auto eqLower = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            if (ca != b[i]) {
                return false;
            }
        }
        return true;
    };
    if (eqLower(text, "off")) {
        outMode = VrrMode::Off;
        return true;
    }
    if (eqLower(text, "fullscreen")) {
        outMode = VrrMode::Fullscreen;
        return true;
    }
    if (eqLower(text, "on")) {
        outMode = VrrMode::On;
        return true;
    }
    if (eqLower(text, "on-demand") || eqLower(text, "on_demand") || eqLower(text, "ondemand")) {
        outMode = VrrMode::OnDemand;
        return true;
    }
    return false;
}

/// Client dma-buf + primary-plane geometry submitted for direct scanout.
struct DirectScanoutBuffer
{
    DmabufExportInfo dmabuf;
    std::int32_t crtcX = 0;
    std::int32_t crtcY = 0;
    std::int32_t crtcW = 0;
    std::int32_t crtcH = 0;
    std::uint32_t srcX16 = 0; ///< 16.16 fixed-point buffer source X
    std::uint32_t srcY16 = 0; ///< 16.16 fixed-point buffer source Y
    std::uint32_t srcW16 = 0; ///< 16.16 fixed-point buffer source width
    std::uint32_t srcH16 = 0; ///< 16.16 fixed-point buffer source height
    std::int32_t bufferTransform = 0;
    std::int32_t outputTransform = 0;
    YuvCoefficients yuvCoefficients = YuvCoefficients::Identity;
    ColorRange colorRange = ColorRange::Full;
};

/// Client dma-buf + overlay-plane geometry submitted for KMS hardware overlay promotion (Phase 13b).
struct OverlayPlaneBuffer
{
    DmabufExportInfo dmabuf;
    std::int32_t crtcX = 0;
    std::int32_t crtcY = 0;
    std::int32_t crtcW = 0;
    std::int32_t crtcH = 0;
    std::uint32_t srcX16 = 0; ///< 16.16 fixed-point buffer source X
    std::uint32_t srcY16 = 0; ///< 16.16 fixed-point buffer source Y
    std::uint32_t srcW16 = 0; ///< 16.16 fixed-point buffer source width
    std::uint32_t srcH16 = 0; ///< 16.16 fixed-point buffer source height
    std::int32_t bufferTransform = 0;
    std::int32_t outputTransform = 0;
    YuvCoefficients yuvCoefficients = YuvCoefficients::Identity;
    ColorRange colorRange = ColorRange::Full;
    std::uint32_t zpos = 1;
};

/// One advertised display mode for an output.
struct OutputModeInfo
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t refreshMilliHz = 60000;
    bool preferred = false;

    [[nodiscard]] constexpr bool operator==(const OutputModeInfo&) const noexcept = default;
};

/// Whether two refresh rates mean the same mode: 60 Hz also means 59.94 Hz, and 240 Hz also means 239.76 Hz.
[[nodiscard]] constexpr bool isNearRefresh(std::int32_t aMilliHz, std::int32_t bMilliHz) noexcept
{
    const std::int64_t difference = std::int64_t{aMilliHz} - bMilliHz;
    return difference <= 500 && difference >= -500;
}

/// Specification for one output (parsed from `--output WxH@scale[+x,y]`).
struct OutputSpec
{
    std::string name{};
    std::int32_t width = 1920;
    std::int32_t height = 1080;
    std::int32_t refreshMilliHz = 60000;
    std::int32_t x = 0;
    std::int32_t y = 0;
    double scale = 1.0;
    bool hasExplicitPosition = false;
    bool hasExplicitScale = false;
    std::string make{};
    std::string model{};
    std::string serial{};
    std::int32_t physicalWidthMm = 0;
    std::int32_t physicalHeightMm = 0;
    bool hdrCapable = false;
    float hdrMaxLuminanceNits = 0.0f;
    float hdrMaxFallNits = 0.0f;
    float hdrMinLuminanceNits = 0.0f;
    std::vector<OutputModeInfo> modes{};
};

/**
 * @brief Parse a CLI output specification of the form `WxH[@scale][+x,y]`.
 *
 * Examples:
 * - `1920x1080` -> 1920x1080 @ 1.0 at (0, 0)
 * - `2560x1440@2` -> 2560x1440 @ 2.0 at (0, 0)
 * - `1920x1080@1.5+1920,0` -> 1920x1080 @ 1.5 at (1920, 0)
 * - `1920x1080+-1920,0` -> 1920x1080 @ 1.0 at (-1920, 0)
 *
 * Rejects non-positive width, height, or scale, and malformed trailing text.
 */
[[nodiscard]] std::optional<OutputSpec> parseOutputSpec(std::string_view spec);

/// Per-edge exclusive insets reserved by mapped wlr-layer-shell panels on an output.
struct ExclusiveInsets
{
    std::int32_t top = 0;
    std::int32_t bottom = 0;
    std::int32_t left = 0;
    std::int32_t right = 0;

    [[nodiscard]] constexpr bool operator==(const ExclusiveInsets&) const noexcept = default;
};

/// Hot per-output state stored in the compositor's output SlotMap.
struct OutputHot
{
    RectI logicalGeometry;
    RectI usableArea;
    ExclusiveInsets exclusiveInsets;
    std::int32_t pixelWidth = 1920;
    std::int32_t pixelHeight = 1080;
    std::int32_t refreshMilliHz = 60000;
    std::int32_t physicalWidthMm = 0;
    std::int32_t physicalHeightMm = 0;
    std::int32_t wlScale = 1;
    double fractionalScale = 1.0;
    std::int32_t transform = 0;
    std::uint32_t bitIndex = 0;
    std::uint64_t gammaGeneration = 0;
    NodeId sceneNode;
    WorkspaceId activeWorkspace;
    std::uint64_t activeTagMask = 0; ///< Non-zero when multi-tag view overrides workspace filter on this output
    bool enabled = true;
    bool powerOn = true;
    bool primary = false;
    OutputId mirrorOf;
    std::optional<VrrMode> vrrOverride;
    std::optional<bool> directScanoutOverride;
    std::optional<bool> vfrIdleOverride;
    bool nightLightEnabled = true;
    bool adaptiveSync = false;
    bool hdrCapable = false;
    bool hdrEnabled = false;
    float hdrMaxLuminanceNits = 0.0f;
    float hdrMaxFallNits = 0.0f;
    float hdrMinLuminanceNits = 0.0f;
    float sdrBrightnessNits = kDefaultSdrBrightnessNits;
    ColorImageDescription colorDescription = makeDefaultSdrImageDescription(kDefaultSdrBrightnessNits, 1);

    /// The usable area, or the whole logical area when no panel reserves space.
    [[nodiscard]] constexpr RectI workArea() const noexcept
    {
        return !usableArea.isEmpty() ? usableArea : logicalGeometry;
    }
};

/// Cold per-output metadata (strings, EDID identifiers, modes, gamma LUT).
struct OutputCold
{
    std::string name;
    std::string description;
    std::string make;
    std::string model;
    std::string serial;
    float edidHdrMaxLuminanceNits = 0.0f;
    float edidHdrMinLuminanceNits = 0.0f;
    std::vector<OutputModeInfo> modes;
    std::vector<std::uint16_t> gammaRed;
    std::vector<std::uint16_t> gammaGreen;
    std::vector<std::uint16_t> gammaBlue;
};

/// Proposed per-output configuration submitted atomically by zwlr_output_manager_v1.
struct OutputConfigProposal
{
    OutputId output;
    bool enabled = true;
    bool hasMode = false;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t refreshMilliHz = 60000;
    bool hasPosition = false;
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool hasTransform = false;
    std::int32_t transform = 0;
    bool hasScale = false;
    double scale = 1.0;
    bool hasAdaptiveSync = false;
    bool adaptiveSync = false;
};

class Compositor;

/**
 * @brief Abstract backend interface (Headless, Nested, DRM) owned by Compositor
 *        via std::unique_ptr (workspace#32 rule 9).
 */
class IBackend
{
public:
    IBackend() = default;
    virtual ~IBackend() = default;

    IBackend(const IBackend&) = delete;
    IBackend& operator=(const IBackend&) = delete;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual bool start(Compositor& compositor) = 0;
    virtual void stop(Compositor& compositor) = 0;

    /// Optional backend event-loop file descriptor (e.g. host wl_display fd for
    /// nested Wayland backend). Returns -1 when the backend has no fd to watch.
    [[nodiscard]] virtual int eventFd() const noexcept
    {
        return -1;
    }

    /// Dispatch any pending backend events without blocking. Returns false if
    /// the backend connection closed or encountered a fatal error.
    virtual bool dispatchEvents()
    {
        return true;
    }

    /// Whether @p outputId is ready to accept a new presented frame (for example
    /// not waiting for a host frame callback or initial configure).
    [[nodiscard]] virtual bool canPresentOutput(OutputId /*outputId*/) const noexcept
    {
        return true;
    }

    /// Whether the backend supports zero-copy dma-buf presentation (Phase 3b
    /// nested Wayland `zwp_linux_dmabuf_v1` or DRM/KMS).
    [[nodiscard]] virtual bool supportsDmabufPresent() const noexcept
    {
        return false;
    }

    /// Preferred host DRM (fourcc, modifier) pairs for @p outputId, in host
    /// preference order (from `zwp_linux_dmabuf_feedback_v1` or v3 events).
    [[nodiscard]] virtual std::vector<DrmFormatModifier> preferredDmabufFormats(OutputId /*outputId*/) const
    {
        return {};
    }

    /// Whether the host currently holds @p bufferKey (not yet released via
    /// `wl_buffer.release` or explicit release timeline).
    [[nodiscard]] virtual bool isDmabufBufferBusy(OutputId /*outputId*/, std::uint64_t /*bufferKey*/) const noexcept
    {
        return false;
    }

    /// Wait for any explicit release fence associated with @p bufferKey before
    /// the renderer writes into the buffer again.
    virtual void waitForDmabufRelease(OutputId /*outputId*/, std::uint64_t /*bufferKey*/)
    {
    }

    /// Destroy any host-side cached handle (`wl_buffer`) associated with
    /// @p bufferKey when a swapchain slot is recreated or destroyed.
    virtual void retireDmabufBuffer(OutputId /*outputId*/, std::uint64_t /*bufferKey*/)
    {
    }

    /// Present a GPU-rendered dma-buf swapchain image to @p outputId.
    /// Takes ownership of @p renderDoneSyncFd (closes it even on failure) when
    /// @p renderDoneSyncFd >= 0.
    virtual bool presentDmabufFrame(OutputId /*outputId*/, const DmabufExportInfo& /*buffer*/, int renderDoneSyncFd,
                                    const OutputDamageRing::DamageList& /*damagePx*/, bool /*allowAsyncFlip*/ = false)
    {
        if (renderDoneSyncFd >= 0) {
            ::close(renderDoneSyncFd);
        }
        return false;
    }

    /// Whether the renderer should read back each presented output texture and
    /// hand the premultiplied RGBA8888 pixels to presentShmFrame() (Phase 3a
    /// readback path; Phase 3b dma-buf returns false when dma-buf is active).
    [[nodiscard]] virtual bool needsReadbackPresent() const noexcept
    {
        return false;
    }

    /// Present a CPU-readback premultiplied RGBA8888 frame to @p outputId.
    virtual bool presentShmFrame(OutputId /*outputId*/, const std::uint8_t* /*rgbaPremul*/, std::int32_t /*width*/,
                                 std::int32_t /*height*/, std::int32_t /*strideBytes*/,
                                 const OutputDamageRing::DamageList& /*damagePx*/)
    {
        return true;
    }

    /// Optional callback invoked when the backend requests compositor shutdown
    /// (for example closing the last nested host window).
    virtual void setQuitCallback(void (* /*fn*/)(void*), void* /*userData*/)
    {
    }

    /// Optional callback invoked when the host signals that an output is ready
    /// for its next frame (host wl_surface.frame callback or configure).
    virtual void setFrameReadyCallback(void (* /*fn*/)(void*, OutputId), void* /*userData*/)
    {
    }

    /// Optional hook to mirror the active wp_cursor_shape_v1 shape onto a
    /// nested host compositor seat.
    virtual void setHostCursorShape(std::uint32_t /*shape*/)
    {
    }

    /// Optional hook to mirror active nested pointer lock/confine state onto a
    /// nested host compositor seat via zwp_pointer_constraints_v1.
    virtual void setHostPointerConstraint(HostPointerConstraint /*constraint*/)
    {
    }

    /// Optional hook invoked whenever the effective cursor state changes
    /// (client cursor surface, client cursor shape, compositor hover/grab shape, or hidden).
    virtual void onCursorChanged(const PointerCursorState& /*cursor*/)
    {
    }

    /// Optional DRM primary/render device ID (st_rdev) owned by the backend so
    /// Vulkan matches the KMS GPU via VkPhysicalDeviceDrmPropertiesEXT.
    /// Returns 0 when the backend does not bind to a specific KMS device.
    [[nodiscard]] virtual dev_t drmDeviceId() const noexcept
    {
        return 0;
    }

    /// DRM device ID (st_rdev) owning @p outputId. Defaults to drmDeviceId().
    [[nodiscard]] virtual dev_t outputDrmDeviceId(OutputId /*outputId*/) const noexcept
    {
        return drmDeviceId();
    }

    /// Whether @p outputId is driven by a secondary GPU different from the primary
    /// rendering GPU (rendered on the primary GPU and blitted via LINEAR dma-buf).
    [[nodiscard]] virtual bool isSecondaryGpuOutput(OutputId outputId) const noexcept
    {
        const dev_t primary = drmDeviceId();
        const dev_t outDev = outputDrmDeviceId(outputId);
        return primary != 0 && outDev != 0 && outDev != primary;
    }

    /// Whether the backend delivers wp_presentation.presented asynchronously
    /// upon hardware page-flip completion (for example KMS page_flip_handler2).
    [[nodiscard]] virtual bool deliversAsyncPresentation() const noexcept
    {
        return false;
    }

    /// What paces the frames of the outputs of this backend. The compositor owns the refresh clock
    /// (a virtual vblank) unless the backend reports page flips or a host compositor paces it.
    [[nodiscard]] virtual FramePacing framePacing() const noexcept
    {
        return deliversAsyncPresentation() ? FramePacing::PageFlip : FramePacing::VirtualVblank;
    }

    /// Whether an asynchronous page flip is currently in flight for @p outputId.
    [[nodiscard]] virtual bool hasPendingPageFlip(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// The mode that @p outputId shows for a request of this size and refresh rate, or nothing when it has no mode of
    /// this size. The refresh rate can differ from the request: see isNearRefresh(). A backend with no hardware modes
    /// shows each mode.
    [[nodiscard]] virtual std::optional<OutputModeInfo>
    findOutputMode(OutputId /*outputId*/, std::int32_t width, std::int32_t height, std::int32_t refreshMilliHz) const
    {
        return OutputModeInfo{width, height, refreshMilliHz, false};
    }

    /// Whether the hardware takes a configuration now. It does not while another virtual terminal is active.
    [[nodiscard]] virtual bool canConfigureOutputs() const noexcept
    {
        return true;
    }

    /// Atomically validate (commit == false) or commit (commit == true) a
    /// multi-output configuration across connectors.
    [[nodiscard]] virtual bool applyOutputConfiguration(const std::vector<OutputConfigProposal>& /*proposals*/,
                                                        bool /*commit*/)
    {
        return true;
    }

    /// Whether the backend powers down @p outputId in hardware (for example KMS CRTC ACTIVE=0)
    /// instead of relying on software black-frame blanking.
    [[nodiscard]] virtual bool supportsHardwareOutputPower(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// Apply output DPMS power mode on the backend (for example CRTC ACTIVE).
    virtual bool setOutputPowerMode(OutputId /*outputId*/, bool /*powerOn*/)
    {
        return true;
    }

    /// Whether the backend programs a hardware CRTC GAMMA_LUT for @p outputId.
    /// When true, the renderer skips the software gamma shader pass.
    [[nodiscard]] virtual bool supportsHardwareGamma(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// Hardware gamma LUT entry count for @p outputId, or 0 for software gamma.
    [[nodiscard]] virtual std::uint32_t hardwareGammaSize(OutputId /*outputId*/) const noexcept
    {
        return 0;
    }

    /// Program or clear (when spans are empty) the hardware gamma LUT for @p outputId.
    virtual bool setOutputGammaLut(OutputId /*outputId*/, std::span<const std::uint16_t> /*red*/,
                                   std::span<const std::uint16_t> /*green*/, std::span<const std::uint16_t> /*blue*/)
    {
        return true;
    }

    /// Whether the backend can display cursors on hardware cursor planes.
    [[nodiscard]] virtual bool supportsHardwareCursor() const noexcept
    {
        return false;
    }

    /// Query maximum hardware cursor image dimensions in pixels.
    virtual void hardwareCursorLimits(std::uint32_t& outMaxWidth, std::uint32_t& outMaxHeight) const noexcept
    {
        outMaxWidth = 0;
        outMaxHeight = 0;
    }

    /// Whether @p outputId currently displays the cursor via a hardware cursor plane.
    /// When true, FramePlan omits the software cursor quad on that output.
    [[nodiscard]] virtual bool usesHardwareCursor(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// Attempt to display @p cursor on the hardware cursor plane for @p outputId.
    /// Stages and validates with TEST_ONLY without submitting a blocking commit.
    /// Returns true if accepted, or false to fall back to the software cursor.
    virtual bool updateHardwareCursor(OutputId /*outputId*/, const SoftwareCursorState& /*cursor*/,
                                      const std::uint8_t* /*rgbaPremul*/, std::int32_t /*width*/,
                                      std::int32_t /*height*/, std::int32_t /*strideBytes*/,
                                      std::uint64_t /*contentSerial*/)
    {
        return false;
    }

    /// Commit any staged hardware cursor plane change on @p outputId when no
    /// primary frame flip ran for that output this tick.
    virtual void flushHardwareCursor(OutputId /*outputId*/)
    {
    }

    /// Whether the backend supports zero-copy primary-plane direct scanout on @p outputId.
    [[nodiscard]] virtual bool supportsDirectScanout(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// All (fourcc, modifier) pairs supported by @p outputId's primary scanout plane
    /// (may include plane-only formats such as NV12 that QRhi cannot sample).
    [[nodiscard]] virtual std::vector<DrmFormatModifier> scanoutDmabufFormats(OutputId outputId) const
    {
        return preferredDmabufFormats(outputId);
    }

    /// Validate whether @p buffer can scan out directly on @p outputId (via TEST_ONLY + cache).
    [[nodiscard]] virtual bool testDirectScanout(OutputId /*outputId*/, const DirectScanoutBuffer& /*buffer*/)
    {
        return false;
    }

    /// Submit a zero-copy direct-scanout page flip for @p outputId.
    /// Takes ownership of @p acquireSyncFd (closes it even on failure) when >= 0.
    virtual bool presentDirectScanout(OutputId /*outputId*/, const DirectScanoutBuffer& /*buffer*/, int acquireSyncFd,
                                      const OutputDamageRing::DamageList& /*damagePx*/, bool /*allowAsyncFlip*/ = false)
    {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        return false;
    }

    /// Whether the backend supports asynchronous tearing atomic page flips.
    [[nodiscard]] virtual bool supportsAsyncPageFlip() const noexcept
    {
        return false;
    }

    /// Whether @p outputId is VRR-capable (connector vrr_capable + CRTC VRR_ENABLED).
    [[nodiscard]] virtual bool supportsVrr(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// Update desired adaptive-sync (VRR_ENABLED) state on @p outputId.
    virtual bool setOutputAdaptiveSync(OutputId /*outputId*/, bool /*enabled*/)
    {
        return true;
    }

    /// Whether @p outputId supports HDR10 output metadata (EDID HDR static metadata + DRM connector props).
    [[nodiscard]] virtual bool supportsHdr(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// Enable or disable HDR10 signaling (HDR_OUTPUT_METADATA + BT2020_RGB + 10 bpc) on @p outputId.
    virtual bool setOutputHdr(OutputId /*outputId*/, bool enabled, const ColorImageDescription& /*description*/)
    {
        return !enabled;
    }

    /// Whether @p outputId has at least one hardware KMS overlay plane available.
    [[nodiscard]] virtual bool supportsOverlayPlanes(OutputId /*outputId*/) const noexcept
    {
        return false;
    }

    /// All (fourcc, modifier) pairs supported by @p outputId's hardware overlay planes.
    [[nodiscard]] virtual std::vector<DrmFormatModifier> overlayPlaneFormats(OutputId /*outputId*/) const
    {
        return {};
    }

    /// Validate whether @p buffer can be presented on an overlay plane of @p outputId (via TEST_ONLY).
    [[nodiscard]] virtual bool testOverlayPlane(OutputId /*outputId*/, const OverlayPlaneBuffer& /*buffer*/)
    {
        return false;
    }

    /// Stage @p buffer onto an overlay plane of @p outputId for the next atomic commit.
    /// Takes ownership of @p acquireSyncFd (closes it even on failure) when >= 0.
    virtual bool stageOverlayPlane(OutputId /*outputId*/, const OverlayPlaneBuffer& /*buffer*/, int acquireSyncFd)
    {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        return false;
    }

    /// Clear any staged overlay plane assignment for @p outputId so the next commit disables it.
    virtual void clearOverlayPlanes(OutputId /*outputId*/)
    {
    }

    /// Apply updated touchpad and drawing-tablet device configurations to active input devices.
    virtual void applyInputDeviceConfig(const TouchpadConfig& /*touchpad*/, const TabletConfig& /*tablet*/)
    {
    }

    /// Apply full input device configurations (mouse, touchpad, trackpoint, tablet, touch, overrides).
    virtual void applyInputDeviceConfig(const InputDeviceConfigs& configs)
    {
        applyInputDeviceConfig(configs.touchpad, configs.tablet);
    }

    /// Enumerate currently connected input devices reported by the backend.
    [[nodiscard]] virtual std::vector<InputDeviceInfo> listInputDevices() const
    {
        return {};
    }
};

} // namespace Phosphor
