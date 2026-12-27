// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <backend/IBackend.h>
#include <backend/drm/KmsOps.h>
#include <backend/drm/KmsTypes.h>
#include <core/DamageRing.h>
#include <core/FramePlan.h>
#include <core/Handle.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Phosphor {

/// Per-connector hotplug diff produced by KmsDevice::reprobeConnectors().
struct KmsHotplugResult
{
    std::vector<std::uint32_t> addedConnectors;
    std::vector<std::uint32_t> removedConnectors;
    std::vector<std::uint32_t> badLinkConnectors;
    std::vector<std::uint32_t> modeChangedConnectors;
    /// Connectors whose list of modes changed. The configured mode can be there now, or be gone.
    std::vector<std::uint32_t> newModesConnectors;
    std::vector<std::uint32_t> reassignedConnectors;
    std::vector<std::uint32_t> powerResetConnectors;
};

/// Kind of in-flight atomic flip on a KMS output.
enum class KmsPendingFlipKind : std::uint8_t {
    None = 0,
    Dmabuf = 1,
    ShmFallback = 2,
    CursorOnly = 3,
    DirectScanout = 4,
};

/// Committed and in-flight KMS state tracked for one connected output.
struct KmsOutput
{
    std::uint32_t connectorId = 0;
    std::uint32_t crtcId = 0;
    std::uint32_t pipeIndex = 0;
    std::uint32_t primaryPlaneId = 0;
    std::uint32_t cursorPlaneId = 0;
    std::vector<std::uint32_t> overlayPlaneIds;
    OutputId outputId;
    /// Names this output on its CRTC in each flip. The event of a flip can come after the CRTC has another output.
    std::uint64_t flipOwner = 0;

    bool enabled = true;
    bool powerOn = true;
    bool pendingPowerOff = false;
    bool adaptiveSync = false;
    bool desiredAdaptiveSync = false;
    bool hdrEnabled = false;
    bool desiredHdrEnabled = false;
    bool hdrUpdatePending = false;
    ColorImageDescription desiredHdrDescription{};
    bool hdrRefused = false; ///< See KmsDevice::takeHdrRefusal().
    bool fullModesetRequired = true;
    /// The screen shows no picture of this output, or another session drew over it. A commit with a picture ends it.
    bool isPictureLost = false;
    bool clearLinkStatus = false;
    KmsMode currentMode{};
    /// The mode of the last commit. A hotplug can change currentMode before the next one.
    KmsMode committedMode{};
    std::uint32_t currentScanoutFormat = DRM_FORMAT_XRGB8888;
    std::uint32_t activeModeBlobId = 0;
    std::uint32_t activeGammaBlobId = 0;
    std::uint32_t activeDamageBlobId = 0;
    std::uint32_t activeHdrBlobId = 0;

    bool hasPendingGammaOnResume = false;
    std::vector<drm_color_lut> pendingGammaOnResume;

    std::uint64_t currentFbKey = 0;
    std::uint64_t pendingFbKey = 0;
    std::uint32_t currentFbId = 0;
    KmsPendingFlipKind pendingFlipKind = KmsPendingFlipKind::None;
    bool flipPending = false;
    bool pendingWasAsyncFlip = false;

    // Active and pending primary-plane geometry (preserved across cursor-only flips during letterboxed scanout).
    bool currentHasCustomRect = false;
    std::int32_t currentCrtcX = 0;
    std::int32_t currentCrtcY = 0;
    std::int32_t currentCrtcW = 0;
    std::int32_t currentCrtcH = 0;
    std::uint32_t currentSrcX16 = 0;
    std::uint32_t currentSrcY16 = 0;
    std::uint32_t currentSrcW16 = 0;
    std::uint32_t currentSrcH16 = 0;
    bool pendingHasCustomRect = false;
    std::int32_t pendingCrtcX = 0;
    std::int32_t pendingCrtcY = 0;
    std::int32_t pendingCrtcW = 0;
    std::int32_t pendingCrtcH = 0;
    std::uint32_t pendingSrcX16 = 0;
    std::uint32_t pendingSrcY16 = 0;
    std::uint32_t pendingSrcW16 = 0;
    std::uint32_t pendingSrcH16 = 0;

    // Hardware cursor double-buffer and state.
    std::array<KmsDumbBuffer, 2> cursorBuffers{};
    std::size_t cursorSlot = 0;
    bool hwCursorActive = false;
    bool hwCursorVisible = false;
    bool cursorCommitPending = false;
    std::int32_t cursorX = 0;
    std::int32_t cursorY = 0;
    std::int32_t cursorHotspotX = 0;
    std::int32_t cursorHotspotY = 0;
    std::uint32_t cursorFbId = 0;
    std::uint64_t lastCursorContentSerial = 0;

    // Software-readback dumb-buffer fallback (used when dma-buf export is absent, for example on vkms).
    std::array<KmsDumbBuffer, 2> shmFallbackBuffers{};
    std::size_t shmFallbackSlot = 0;

    /// A black buffer for a modeset that has no frame to show. It lives until a frame replaces it on the screen.
    KmsDumbBuffer blackBuffer{};

    // Hardware overlay plane staging & active scanout tracking (Phase 13b).
    bool overlayStaged = false;
    bool overlayActive = false;
    std::uint32_t stagedOverlayPlaneId = 0;
    std::uint32_t stagedOverlayFbId = 0;
    std::uint64_t stagedOverlayFbKey = 0;
    OverlayPlaneBuffer stagedOverlay{};
    int stagedOverlayFenceFd = -1;
    std::uint32_t activeOverlayPlaneId = 0;
    std::uint32_t activeOverlayFbId = 0;
    std::uint64_t currentOverlayFbKey = 0;
    std::uint64_t pendingOverlayFbKey = 0;
};

/**
 * @brief Atomic KMS modesetting engine (workspace#6 Phase 8, workspace#32 section 2).
 *
 * Discovers connectors, CRTCs, and planes and matches them with bipartite matching.
 * Stages atomic OutputState requests with TEST_ONLY validation and blob rollback.
 * Preserves inherited previous-master MODE_ID blobs and refcounts PRIME GEM handles.
 * Supports hardware GAMMA_LUT, cursor planes with software fallback, and hotplug recovery.
 */
class KmsDevice
{
public:
    static constexpr std::uint32_t kMaxGammaLutSize = 16384;

    explicit KmsDevice(std::unique_ptr<IKmsOps> ops = nullptr);
    ~KmsDevice();

    KmsDevice(const KmsDevice&) = delete;
    KmsDevice& operator=(const KmsDevice&) = delete;

    [[nodiscard]] bool init(int drmFd);
    void shutdown();

    [[nodiscard]] bool isInitialized() const noexcept
    {
        return m_initialized;
    }

    [[nodiscard]] int drmFd() const noexcept
    {
        return m_drmFd;
    }

    [[nodiscard]] std::uint32_t cursorWidth() const noexcept
    {
        return m_cursorWidth;
    }

    [[nodiscard]] std::uint32_t cursorHeight() const noexcept
    {
        return m_cursorHeight;
    }

    [[nodiscard]] bool supportsAddFb2Modifiers() const noexcept
    {
        return m_supportsAddFb2Modifiers;
    }

    [[nodiscard]] bool hasMonotonicTimestamps() const noexcept
    {
        return m_hasMonotonicTimestamps;
    }

    [[nodiscard]] bool supportsAsyncPageFlip() const noexcept
    {
        return m_supportsAtomicAsyncPageFlip;
    }

    [[nodiscard]] std::uint64_t asyncPageFlipsSubmitted() const noexcept
    {
        return m_asyncPageFlipsSubmitted;
    }

    [[nodiscard]] bool supportsVrr(OutputId outputId) const noexcept;
    [[nodiscard]] bool setOutputAdaptiveSync(OutputId outputId, bool enabled);

    [[nodiscard]] bool supportsHdr(OutputId outputId) const noexcept;
    [[nodiscard]] bool setOutputHdr(OutputId outputId, bool enabled, const ColorImageDescription& description);
    /// Whether the hardware refused the HDR of the last frame. The next frame is then in SDR, so the caller must draw
    /// it so. A second call gives false.
    [[nodiscard]] bool takeHdrRefusal(OutputId outputId) noexcept;

    [[nodiscard]] bool supportsOverlayPlanes(OutputId outputId) const noexcept;
    [[nodiscard]] std::vector<DrmFormatModifier> overlayPlaneFormats(OutputId outputId) const;
    [[nodiscard]] bool testOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer);
    [[nodiscard]] bool stageOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer, int acquireSyncFd);
    void clearOverlayPlanes(OutputId outputId);

    [[nodiscard]] const std::vector<KmsConnectorInfo>& connectors() const noexcept
    {
        return m_connectors;
    }

    [[nodiscard]] const std::vector<KmsCrtcInfo>& crtcs() const noexcept
    {
        return m_crtcs;
    }

    [[nodiscard]] const std::vector<KmsPlaneInfo>& planes() const noexcept
    {
        return m_planes;
    }

    [[nodiscard]] const std::vector<KmsOutput>& outputs() const noexcept
    {
        return m_outputs;
    }

    [[nodiscard]] auto* findOutputByConnector(this auto& self, std::uint32_t connectorId) noexcept
    {
        const auto it = std::ranges::find(self.m_outputs, connectorId, &KmsOutput::connectorId);
        return it == self.m_outputs.end() ? nullptr : &*it;
    }

    [[nodiscard]] auto* findOutputById(this auto& self, OutputId outputId) noexcept
    {
        const auto it = std::ranges::find(self.m_outputs, outputId, &KmsOutput::outputId);
        return it == self.m_outputs.end() ? nullptr : &*it;
    }

    /// The output that @p event belongs to, or nothing when that output left the CRTC since.
    [[nodiscard]] KmsOutput* findOutputByFlip(const KmsPageFlipEvent& event) noexcept;
    [[nodiscard]] const KmsConnectorInfo* findConnector(std::uint32_t connectorId) const noexcept;
    [[nodiscard]] const KmsCrtcInfo* findCrtc(std::uint32_t crtcId) const noexcept;
    [[nodiscard]] const KmsPlaneInfo* findPlane(std::uint32_t planeId) const noexcept;

    void bindOutputId(std::uint32_t connectorId, OutputId outputId);

    /// Preferred scanout (drmFormat, modifier) pairs for @p outputId from its primary plane IN_FORMATS.
    [[nodiscard]] std::vector<DrmFormatModifier> preferredFormats(OutputId outputId) const;

    /// Hardware GAMMA_LUT support and entry count on @p outputId's assigned CRTC.
    [[nodiscard]] bool supportsHardwareGamma(OutputId outputId) const noexcept;
    [[nodiscard]] std::uint32_t hardwareGammaSize(OutputId outputId) const noexcept;

    /// Build a staged atomic request for one or more outputs, run TEST_ONLY
    /// (and commit when @p commit is true), and roll back any temporary blobs
    /// created by this request on failure without touching inherited blobs.
    [[nodiscard]] bool testOrCommitStaged(const std::vector<KmsStagedOutputState>& stagedStates, bool commit,
                                          bool nonblockingPageFlip = false, void* flipUserData = nullptr,
                                          bool nonblockingOnly = false);

    /// Atomically validate or commit a multi-output zwlr_output_manager_v1 configuration.
    /// An output that goes on has no HDR after it.
    [[nodiscard]] bool applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals, bool commit);

    /// The part of the state of an output that applyOutputConfiguration() changes.
    struct OutputConfig
    {
        OutputId output;
        bool enabled = true;
        bool adaptiveSync = false;
        KmsMode mode{};
    };
    [[nodiscard]] std::vector<OutputConfig> outputConfigs(const std::vector<OutputConfigProposal>& proposals) const;
    /// Commit a configuration that outputConfigs() returned. On failure, the state stays as it is.
    [[nodiscard]] bool restoreOutputConfigs(const std::vector<OutputConfig>& configs);

    /// Toggle CRTC ACTIVE (DPMS power mode) on @p outputId.
    [[nodiscard]] bool setOutputPowerMode(OutputId outputId, bool powerOn);

    /// Program or clear (when spans are empty) CRTC GAMMA_LUT on @p outputId.
    [[nodiscard]] bool setOutputGammaLut(OutputId outputId, std::span<const std::uint16_t> red,
                                         std::span<const std::uint16_t> green, std::span<const std::uint16_t> blue);

    /// Import or fetch cached KMS FB for (@p outputId, @p buffer.bufferKey), refcounting GEM handles.
    [[nodiscard]] std::uint32_t ensureDmabufFramebuffer(OutputId outputId, const DmabufExportInfo& buffer);

    /// Retire a swapchain buffer. Destroys its FB and closes GEM handles only when
    /// no longer scanning out and handle refcount reaches 0.
    void retireBuffer(OutputId outputId, std::uint64_t bufferKey);

    /// Whether @p bufferKey is currently scanning out or queued in a pending flip.
    [[nodiscard]] bool isBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept;

    /// Submit an atomic page flip for @p outputId using @p buffer, optional
    /// @p renderDoneSyncFd (taken and closed by this method), and framebuffer-coordinate damage.
    [[nodiscard]] bool presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                                          const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip = false);

    /// Validate whether @p buffer can scan out directly on @p outputId's primary plane.
    /// Uses DRM_MODE_ATOMIC_TEST_ONLY and caches results by configuration key.
    [[nodiscard]] bool testDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer);

    /// Submit an atomic zero-copy direct-scanout page flip on @p outputId using
    /// custom primary-plane SRC_* and CRTC_* properties. Takes ownership of @p acquireSyncFd.
    [[nodiscard]] bool presentDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer, int acquireSyncFd,
                                            const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip = false);

    /// Clear cached direct-scanout TEST_ONLY configurations (called on modeset or hotplug).
    void clearScanoutConfigCache() noexcept
    {
        m_scanoutConfigCache.clear();
    }

    [[nodiscard]] std::size_t scanoutConfigCacheSize() const noexcept
    {
        return m_scanoutConfigCache.size();
    }

    [[nodiscard]] std::uint64_t scanoutTestOnlyCalls() const noexcept
    {
        return m_scanoutTestOnlyCalls;
    }

    /// Fallback presentation for CPU-readback RGBA8888 frames (for example on vkms without Vulkan export).
    [[nodiscard]] bool presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width,
                                       std::int32_t height, std::int32_t strideBytes,
                                       const OutputDamageRing::DamageList& damagePx);

    /// Whether a DRM writeback connector is compatible with @p outputId's CRTC.
    [[nodiscard]] bool hasWritebackConnector(OutputId outputId) const noexcept;

    /// Capture one scanned-out XRGB8888 frame from @p outputId via a DRM writeback connector.
    /// Call only when no asynchronous page flip is in flight on @p outputId.
    [[nodiscard]] bool captureWritebackFrame(OutputId outputId, std::vector<std::uint8_t>& outXrgb,
                                             std::int32_t& outWidth, std::int32_t& outHeight, int timeoutMs = 2000);

    /// Attempt to display @p cursor on the CRTC cursor plane with TEST_ONLY.
    /// Stages any change in cursorCommitPending without issuing a blocking commit.
    /// Returns true if hardware cursor is active for @p outputId, or false to fall back to software cursor.
    [[nodiscard]] bool updateHardwareCursor(OutputId outputId, const RectI& outputLogicalBounds, double outputScale,
                                            std::int32_t outputTransform, const SoftwareCursorState& cursor,
                                            const std::uint8_t* rgbaPremul, std::int32_t width, std::int32_t height,
                                            std::int32_t strideBytes, std::uint64_t contentSerial);

    /// Commit any pending hardware cursor plane update on @p outputId when no
    /// primary flip ran for that output this frame.
    void flushPendingCursor(OutputId outputId);

    /// Drain pending DRM page-flip events and update scanout state.
    [[nodiscard]] bool drainPageFlips(std::vector<KmsPageFlipEvent>& outFlips);

    /// Re-probe DRM connectors after a udev hotplug event.
    /// Detects added or removed connectors and recovers connectors with link-status == BAD.
    [[nodiscard]] bool reprobeConnectors(KmsHotplugResult& outResult);

    /// Suspend commits and drop in-flight flip tracking (on VT switch away).
    void onSessionPaused();

    /// Resume after VT switch active: mark all outputs for full modeset, and turn off the ones that must be off.
    /// Another session can leave a routing that no request for one output can replace. Then all pipes go off first.
    void onSessionResumed();

    /// Whether a CRTC did not go off, so that a monitor can wait for one or be on another one than its output. After a
    /// resume, a hotplug corrects this.
    [[nodiscard]] bool isHotplugDue() const noexcept
    {
        return m_allPipesOffDue || m_assignmentDue;
    }

    [[nodiscard]] bool isSessionActive() const noexcept
    {
        return m_sessionActive;
    }

    /// Expose inherited previous-master MODE_ID blobs for verification in tests.
    [[nodiscard]] const std::unordered_set<std::uint32_t>& inheritedModeBlobs() const noexcept
    {
        return m_inheritedModeBlobs;
    }

    [[nodiscard]] std::size_t cachedFramebufferCount() const noexcept
    {
        return m_fbCache.size() + m_retiredFbs.size();
    }

    [[nodiscard]] std::uint32_t gemHandleRefCount(std::uint32_t handle) const noexcept;

private:
    struct FbCacheKey
    {
        OutputId outputId;
        std::uint64_t bufferKey = 0;

        [[nodiscard]] bool operator==(const FbCacheKey& other) const noexcept = default;
    };

    struct FbCacheKeyHash
    {
        [[nodiscard]] std::size_t operator()(const FbCacheKey& k) const noexcept
        {
            const std::size_t h1 = std::hash<std::uint64_t>{}(k.outputId.raw);
            const std::size_t h2 = std::hash<std::uint64_t>{}(k.bufferKey);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };

    struct CreatedBlobRecord
    {
        std::uint32_t connectorId = 0;
        std::uint32_t modeBlobId = 0;
        std::uint32_t gammaBlobId = 0;
        std::uint32_t damageBlobId = 0;
        std::uint32_t hdrBlobId = 0;
        bool hasGammaUpdate = false;
        bool hasHdrUpdate = false;
    };

    void destroyOutputResources(KmsOutput& out);
    void destroyFramebufferRecord(KmsFbRecord& rec);
    void releaseRetiredFramebuffers();
    void destroyCompositorBlob(std::uint32_t blobId);
    void disableHardwareCursorPlane(KmsOutput& out);
    [[nodiscard]] const KmsConnectorInfo* findWritebackConnector(const KmsOutput& out) const noexcept;
    [[nodiscard]] const KmsFbRecord* findFramebufferById(OutputId outputId, std::uint32_t fbId) const noexcept;
    /// The size of a framebuffer of @p out, or zero when it is not known.
    [[nodiscard]] std::pair<std::int32_t, std::int32_t> framebufferSize(const KmsOutput& out,
                                                                        std::uint32_t fbId) const noexcept;
    /// Match the connectors when some CRTCs did not go off. Such a CRTC and its planes serve only the connector that
    /// the kernel has on it.
    [[nodiscard]] std::vector<KmsAssignment> matchAroundLitCrtcs(std::vector<KmsConnectorInfo> connectors,
                                                                 const std::vector<KmsCrtcInfo>& crtcs,
                                                                 std::vector<KmsPlaneInfo> planes) const;
    /// Update m_goneConnectors for a card that now lists the connectors @p present.
    void updateGoneConnectors(const std::vector<KmsConnectorInfo>& present);
    /// Turn off each connector, CRTC and plane of the card, also those that no output of ours uses.
    /// @p present are the connectors that the kernel lists now.
    /// Returns the CRTCs that are off now. Their outputs need a new frame. m_allPipesOffDue stays set when a CRTC is
    /// still on.
    [[nodiscard]] std::vector<std::uint32_t> turnAllPipesOff(const std::vector<KmsConnectorInfo>& present);
    [[nodiscard]] bool ensureCursorBuffers(KmsOutput& out);
    [[nodiscard]] bool ensureShmFallbackBuffers(KmsOutput& out, std::uint32_t width, std::uint32_t height);

    /// Goes on in SDR when HDR is the only reason why the hardware refused @p refused. Otherwise the monitor would stay
    /// dark, because each frame has the same HDR change.
    void giveUpRefusedHdr(KmsOutput& out, const KmsStagedOutputState& refused);

    [[nodiscard]] bool tryAsyncAtomicFlip(KmsOutput& out, std::uint32_t fbId, int atomicInFence,
                                          const std::vector<drm_mode_rect>& damageClips);

    std::unique_ptr<IKmsOps> m_ops;
    int m_drmFd = -1;
    std::uint32_t m_cursorWidth = 64;
    std::uint32_t m_cursorHeight = 64;
    bool m_supportsAddFb2Modifiers = false;
    bool m_supportsAtomicAsyncPageFlip = false;
    bool m_hasMonotonicTimestamps = true;
    bool m_sessionActive = true;
    bool m_initialized = false;
    std::uint64_t m_asyncPageFlipsSubmitted = 0;
    std::uint64_t m_lastFlipOwner = 0;

    std::vector<KmsConnectorInfo> m_connectors;
    std::vector<KmsCrtcInfo> m_crtcs;
    std::vector<KmsPlaneInfo> m_planes;
    std::vector<KmsOutput> m_outputs;
    /// An output went away or moved, but its old CRTC can still be on. The next hotplug or resume turns all pipes off.
    bool m_allPipesOffDue = false;
    /// The last hotplug matched around CRTCs that did not go off, so a monitor can wait for one.
    bool m_assignmentDue = false;
    /// The connectors that the kernel does not list any more, but that a CRTC still has.
    std::vector<KmsConnectorInfo> m_goneConnectors;

    struct ScanoutConfigKey
    {
        OutputId outputId;
        std::uint32_t drmFormat = 0;
        std::uint64_t modifier = kDrmFormatModInvalid;
        std::int32_t fbWidth = 0;
        std::int32_t fbHeight = 0;
        std::int32_t crtcX = 0;
        std::int32_t crtcY = 0;
        std::int32_t crtcW = 0;
        std::int32_t crtcH = 0;
        std::uint32_t srcX16 = 0;
        std::uint32_t srcY16 = 0;
        std::uint32_t srcW16 = 0;
        std::uint32_t srcH16 = 0;
        bool fullModeset = false;
        bool adaptiveSync = false;
        bool cursorEnabled = false;
        bool hasPendingGamma = false;
        bool overlayBusy = false;
        bool hdrUpdatePending = false;
        YuvCoefficients yuvCoefficients = YuvCoefficients::Identity;
        ColorRange colorRange = ColorRange::Full;

        [[nodiscard]] bool operator==(const ScanoutConfigKey&) const noexcept = default;
    };

    struct ScanoutConfigKeyHash
    {
        [[nodiscard]] std::size_t operator()(const ScanoutConfigKey& k) const noexcept
        {
            std::size_t h = std::hash<std::uint64_t>{}(k.outputId.raw);
            auto mix = [&](std::uint64_t v) noexcept {
                h ^= std::hash<std::uint64_t>{}(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            };
            mix(k.drmFormat);
            mix(k.modifier);
            mix((static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.fbWidth)) << 32)
                | static_cast<std::uint32_t>(k.fbHeight));
            mix((static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.crtcX)) << 32)
                | static_cast<std::uint32_t>(k.crtcY));
            mix((static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.crtcW)) << 32)
                | static_cast<std::uint32_t>(k.crtcH));
            mix((static_cast<std::uint64_t>(k.srcX16) << 32) | k.srcY16);
            mix((static_cast<std::uint64_t>(k.srcW16) << 32) | k.srcH16);
            mix((k.fullModeset ? 1u : 0u) | (k.adaptiveSync ? 2u : 0u) | (k.cursorEnabled ? 4u : 0u)
                | (k.hasPendingGamma ? 8u : 0u) | (k.overlayBusy ? 16u : 0u) | (k.hdrUpdatePending ? 32u : 0u)
                | (static_cast<std::uint64_t>(k.yuvCoefficients) << 8)
                | (static_cast<std::uint64_t>(k.colorRange) << 16));
            return h;
        }
    };

    [[nodiscard]] bool primaryPlaneSupportsFormat(const KmsPlaneInfo& plane, std::uint32_t drmFormat,
                                                  std::uint64_t modifier) const noexcept;
    [[nodiscard]] std::uint32_t findCompatibleOverlayPlane(const KmsOutput& out, std::uint32_t drmFormat,
                                                           std::uint64_t modifier) const noexcept;
    void applyCurrentPrimaryRectToStaged(const KmsOutput& out, KmsStagedOutputState& st) const noexcept;
    void applyCurrentCursorToStaged(const KmsOutput& out, KmsStagedOutputState& st) const noexcept;
    [[nodiscard]] KmsStagedOutputState buildPowerOffStagedState(const KmsOutput& out,
                                                                bool detachConnector = false) const noexcept;

    std::unordered_set<std::uint32_t> m_inheritedModeBlobs;
    std::unordered_map<FbCacheKey, KmsFbRecord, FbCacheKeyHash> m_fbCache;
    std::vector<KmsFbRecord> m_retiredFbs;
    std::unordered_map<std::uint32_t, std::uint32_t> m_gemHandleRefCounts;
    std::unordered_map<ScanoutConfigKey, bool, ScanoutConfigKeyHash> m_scanoutConfigCache;
    std::uint64_t m_scanoutTestOnlyCalls = 0;
};

} // namespace Phosphor
