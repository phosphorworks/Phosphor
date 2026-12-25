// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <backend/IBackend.h>
#include <core/Handle.h>
#include <core/RectRegion.h>

#include <drm_mode.h>
#include <xf86drmMode.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/// KMS plane type from the DRM `type` property.
enum class KmsPlaneType : std::uint8_t {
    Overlay = 0,
    Primary = 1,
    Cursor = 2,
};

/// One display mode on a KMS connector.
struct KmsMode
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t refreshMilliHz = 60000;
    bool preferred = false;
    std::string name;
    drmModeModeInfo raw{};

    [[nodiscard]] OutputModeInfo toOutputModeInfo() const noexcept
    {
        return OutputModeInfo{width, height, refreshMilliHz, preferred};
    }
};

/// Parsed EDID monitor metadata.
struct EdidMetadata
{
    std::string make;
    std::string model;
    std::string serial;
    std::int32_t physicalWidthMm = 0;
    std::int32_t physicalHeightMm = 0;
    bool hdrCapable = false;
    bool hdrSupportsPq = false;
    bool hdrSupportsHlg = false;
    float hdrMaxLuminanceNits = 0.0f;
    float hdrMaxFallNits = 0.0f;
    float hdrMinLuminanceNits = 0.0f;
    bool valid = false;
};

/// Cached property IDs for a DRM connector.
struct ConnectorPropIds
{
    std::uint32_t crtcId = 0;
    std::uint32_t dpms = 0;
    std::uint32_t edid = 0;
    std::uint32_t linkStatus = 0;
    std::uint32_t maxBpc = 0;
    std::uint32_t hdrOutputMetadata = 0;
    std::uint32_t colorspace = 0;
    std::uint32_t vrrCapable = 0;
    std::uint32_t writebackFbId = 0;
    std::uint32_t writebackOutFencePtr = 0;
};

/// Cached property IDs for a DRM CRTC.
struct CrtcPropIds
{
    std::uint32_t active = 0;
    std::uint32_t modeId = 0;
    std::uint32_t gammaLut = 0;
    std::uint32_t gammaLutSize = 0;
    std::uint32_t vrrEnabled = 0;
    std::uint32_t outFencePtr = 0;
};

/// Cached property IDs for a DRM plane.
struct PlanePropIds
{
    std::uint32_t type = 0;
    std::uint32_t fbId = 0;
    std::uint32_t crtcId = 0;
    std::uint32_t crtcX = 0;
    std::uint32_t crtcY = 0;
    std::uint32_t crtcW = 0;
    std::uint32_t crtcH = 0;
    std::uint32_t srcX = 0;
    std::uint32_t srcY = 0;
    std::uint32_t srcW = 0;
    std::uint32_t srcH = 0;
    std::uint32_t inFormats = 0;
    std::uint32_t inFenceFd = 0;
    std::uint32_t fbDamageClips = 0;
    std::uint32_t rotation = 0;
    std::uint32_t colorEncoding = 0;
    std::uint32_t colorRange = 0;
    std::uint32_t zpos = 0;
    std::uint32_t hotspotX = 0;
    std::uint32_t hotspotY = 0;
};

/// Snapshot of a KMS connector discovered from the kernel.
struct KmsConnectorInfo
{
    std::uint32_t connectorId = 0;
    std::uint32_t connectorType = 0;
    std::uint32_t connectorTypeId = 0;
    std::string name;
    bool connected = false;
    bool isWriteback = false;
    std::uint32_t currentEncoderId = 0;
    std::uint32_t currentCrtcId = 0;
    /// The planes that an output of ours uses for this connector on currentCrtcId.
    std::uint32_t currentPrimaryPlaneId = 0;
    std::uint32_t currentCursorPlaneId = 0;
    std::uint32_t possibleCrtcsMask = 0;
    std::int32_t physicalWidthMm = 0;
    std::int32_t physicalHeightMm = 0;
    std::string make;
    std::string model;
    std::string serial;
    std::vector<KmsMode> modes;
    ConnectorPropIds props{};
    std::uint64_t linkStatus = DRM_MODE_LINK_STATUS_GOOD;
    bool hasLinkStatus = false;
    std::uint64_t minBpc = 0;
    std::uint64_t maxBpc = 0;
    bool hasMaxBpc = false;
    bool vrrCapable = false;
    bool hdrCapable = false;
    bool hdrSupportsPq = false;
    bool hdrSupportsHlg = false;
    float hdrMaxLuminanceNits = 0.0f;
    float hdrMaxFallNits = 0.0f;
    float hdrMinLuminanceNits = 0.0f;
    std::uint64_t defaultColorspaceValue = 0;
    std::uint64_t bt2020RgbColorspaceValue = 0;
    bool hasBt2020RgbColorspace = false;
};

/// Snapshot of a KMS CRTC discovered from the kernel.
struct KmsCrtcInfo
{
    std::uint32_t crtcId = 0;
    std::uint32_t pipeIndex = 0;
    bool active = false;
    std::uint32_t inheritedModeBlobId = 0;
    std::uint32_t gammaLutSize = 0;
    CrtcPropIds props{};
};

/// Snapshot of a KMS plane discovered from the kernel.
struct KmsPlaneInfo
{
    std::uint32_t planeId = 0;
    std::uint32_t possibleCrtcsMask = 0;
    KmsPlaneType type = KmsPlaneType::Overlay;
    std::vector<DrmFormatModifier> formats;
    PlanePropIds props{};
    std::uint64_t colorEncodingBt601 = 0;
    std::uint64_t colorEncodingBt709 = 0;
    std::uint64_t colorEncodingBt2020 = 0;
    bool hasColorEncodingBt601 = false;
    bool hasColorEncodingBt709 = false;
    bool hasColorEncodingBt2020 = false;
    std::uint64_t colorRangeLimited = 0;
    std::uint64_t colorRangeFull = 0;
    bool hasColorRangeLimited = false;
    bool hasColorRangeFull = false;
    std::uint64_t zposMin = 0;
    std::uint64_t zposMax = 0;
    bool hasZpos = false;
    bool zposImmutable = true;
};

/// One property update inside an atomic request.
struct AtomicPropUpdate
{
    std::uint32_t objectId = 0;
    std::uint32_t propId = 0;
    std::uint64_t value = 0;
};

/// Staged KMS state for one output (used for prepare, TEST_ONLY, and commit).
struct KmsStagedOutputState
{
    std::uint32_t connectorId = 0;
    std::uint32_t crtcId = 0;
    std::uint32_t primaryPlaneId = 0;
    std::uint32_t cursorPlaneId = 0;

    bool enabled = true;
    bool powerOn = true;
    bool hasMode = false;
    KmsMode mode{};
    bool adaptiveSync = false;
    std::uint32_t primaryFbId = 0;
    std::int32_t primaryFbWidth = 0;
    std::int32_t primaryFbHeight = 0;
    std::uint32_t primaryDrmFormat = DRM_FORMAT_XRGB8888;
    bool hasCustomPrimaryRect = false;
    std::int32_t primaryCrtcX = 0;
    std::int32_t primaryCrtcY = 0;
    std::int32_t primaryCrtcW = 0;
    std::int32_t primaryCrtcH = 0;
    std::uint32_t primarySrcX16 = 0;
    std::uint32_t primarySrcY16 = 0;
    std::uint32_t primarySrcW16 = 0;
    std::uint32_t primarySrcH16 = 0;
    int inFenceFd = -1;
    std::vector<drm_mode_rect> damageClips;

    bool hasGammaUpdate = false;
    std::vector<drm_color_lut> gammaLut;

    bool updateCursor = false;
    bool cursorEnabled = false;
    std::uint32_t cursorFbId = 0;
    std::int32_t cursorX = 0;
    std::int32_t cursorY = 0;
    std::uint32_t cursorW = 0;
    std::uint32_t cursorH = 0;
    std::int32_t cursorHotspotX = 0;
    std::int32_t cursorHotspotY = 0;

    bool fullModesetRequired = false;
    bool clearLinkStatus = false;
    bool detachConnectorOnPowerOff = false;
    std::uint64_t maxBpc = 0;
    bool setMaxBpc = false;

    YuvCoefficients primaryYuvCoefficients = YuvCoefficients::Identity;
    ColorRange primaryColorRange = ColorRange::Full;

    bool hasHdrUpdate = false;
    bool hdrEnabled = false;
    ColorImageDescription hdrDescription{};

    bool updateOverlay = false;
    std::uint32_t overlayPlaneId = 0;
    bool overlayEnabled = false;
    std::uint32_t overlayFbId = 0;
    std::int32_t overlayCrtcX = 0;
    std::int32_t overlayCrtcY = 0;
    std::int32_t overlayCrtcW = 0;
    std::int32_t overlayCrtcH = 0;
    std::uint32_t overlaySrcX16 = 0;
    std::uint32_t overlaySrcY16 = 0;
    std::uint32_t overlaySrcW16 = 0;
    std::uint32_t overlaySrcH16 = 0;
    int overlayInFenceFd = -1;
    YuvCoefficients overlayYuvCoefficients = YuvCoefficients::Identity;
    ColorRange overlayColorRange = ColorRange::Full;
    std::uint32_t overlayZpos = 1;
    std::vector<std::uint32_t> disableOverlayPlaneIds;
};

/// Cached KMS framebuffer created from an exported dma-buf or dumb buffer.
struct KmsFbRecord
{
    OutputId outputId;
    std::uint32_t fbId = 0;
    std::uint64_t bufferKey = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t modifier = kDrmFormatModInvalid;
    std::array<std::uint32_t, 4> gemHandles{0, 0, 0, 0};
    std::uint32_t handleCount = 0;
};

/// Dumb buffer backing a hardware cursor image or vkms software fallback.
struct KmsDumbBuffer
{
    std::uint32_t handle = 0;
    std::uint32_t fbId = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pitch = 0;
    std::uint64_t size = 0;
    std::uint8_t* mapped = nullptr;
};

/// Connector-to-CRTC and plane assignment output from bipartite matching.
struct KmsAssignment
{
    std::uint32_t connectorId = 0;
    std::uint32_t crtcId = 0;
    std::uint32_t pipeIndex = 0;
    std::uint32_t primaryPlaneId = 0;
    std::uint32_t cursorPlaneId = 0;
    std::vector<std::uint32_t> overlayPlaneIds;
};

} // namespace Phosphor
