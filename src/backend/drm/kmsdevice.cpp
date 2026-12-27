// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/KmsDevice.h>
#include <backend/drm/KmsHelpers.h>

#include <drm_fourcc.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Phosphor {
namespace {

constexpr std::uint32_t kFixed16Shift = 16;

[[nodiscard]] std::uint64_t toFixed16(std::int32_t px) noexcept
{
    return static_cast<std::uint64_t>(std::max<std::int32_t>(0, px)) << kFixed16Shift;
}

/// What the kernel gives back with the event of a flip of @p out.
[[nodiscard]] void* flipUserData(const KmsOutput& out) noexcept
{
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(out.flipOwner));
}

/// Whether two lists of the modes of a connector are the same, for the modes that a configuration can name.
[[nodiscard]] bool hasSameModes(const KmsConnectorInfo& a, const KmsConnectorInfo& b)
{
    return std::ranges::equal(a.modes, b.modes, {}, &KmsMode::toOutputModeInfo, &KmsMode::toOutputModeInfo);
}

} // namespace

KmsDevice::KmsDevice(std::unique_ptr<IKmsOps> ops)
    : m_ops(ops ? std::move(ops) : createRealKmsOps())
{
}

KmsDevice::~KmsDevice()
{
    shutdown();
}

bool KmsDevice::init(int drmFd)
{
    shutdown();
    if (drmFd < 0 || !m_ops) {
        return false;
    }
    m_drmFd = drmFd;
    if (!m_ops->initCaps(m_drmFd, m_cursorWidth, m_cursorHeight, m_supportsAddFb2Modifiers, m_hasMonotonicTimestamps)) {
        m_drmFd = -1;
        return false;
    }
    m_supportsAtomicAsyncPageFlip = m_ops->supportsAtomicAsyncPageFlip(m_drmFd);
    m_asyncPageFlipsSubmitted = 0;
    if (!m_ops->probeResources(m_drmFd, m_connectors, m_crtcs, m_planes)) {
        m_drmFd = -1;
        return false;
    }

    // Record inherited previous-master MODE_ID blobs so we never destroy them.
    m_inheritedModeBlobs.clear();
    for (const KmsCrtcInfo& crtc : m_crtcs) {
        if (crtc.inheritedModeBlobId != 0) {
            m_inheritedModeBlobs.insert(crtc.inheritedModeBlobId);
        }
    }

    const std::vector<KmsAssignment> assignments = matchConnectorsToCrtcs(m_connectors, m_crtcs, m_planes);
    m_outputs.clear();
    m_allPipesOffDue = false;
    m_goneConnectors.clear();
    m_assignmentDue = false;
    m_outputs.reserve(assignments.size());

    for (const KmsAssignment& asgn : assignments) {
        const KmsConnectorInfo* const conn = findConnector(asgn.connectorId);
        if (!conn) {
            continue;
        }
        KmsOutput out;
        out.connectorId = asgn.connectorId;
        out.flipOwner = ++m_lastFlipOwner;
        out.crtcId = asgn.crtcId;
        out.pipeIndex = asgn.pipeIndex;
        out.primaryPlaneId = asgn.primaryPlaneId;
        out.cursorPlaneId = asgn.cursorPlaneId;
        out.overlayPlaneIds = asgn.overlayPlaneIds;
        out.enabled = true;
        out.powerOn = true;
        out.fullModesetRequired = true;
        out.clearLinkStatus = conn->hasLinkStatus && conn->linkStatus == DRM_MODE_LINK_STATUS_BAD;
        if (const KmsMode* const pref = selectPreferredMode(*conn)) {
            out.currentMode = *pref;
        }
        if (const KmsCrtcInfo* const crtc = findCrtc(asgn.crtcId); crtc && crtc->inheritedModeBlobId != 0) {
            out.activeModeBlobId = crtc->inheritedModeBlobId;
        }
        m_outputs.push_back(std::move(out));
    }

    m_sessionActive = true;
    m_initialized = true;
    return true;
}

void KmsDevice::shutdown()
{
    if (m_ops && m_drmFd >= 0) {
        for (KmsOutput& out : m_outputs) {
            destroyOutputResources(out);
        }
        for (auto& [key, rec] : m_fbCache) {
            destroyFramebufferRecord(rec);
        }
        for (KmsFbRecord& rec : m_retiredFbs) {
            destroyFramebufferRecord(rec);
        }
    }
    m_fbCache.clear();
    m_retiredFbs.clear();
    m_gemHandleRefCounts.clear();
    m_scanoutConfigCache.clear();
    m_scanoutTestOnlyCalls = 0;
    m_outputs.clear();
    m_allPipesOffDue = false;
    m_goneConnectors.clear();
    m_assignmentDue = false;
    m_connectors.clear();
    m_crtcs.clear();
    m_planes.clear();
    m_inheritedModeBlobs.clear();
    m_supportsAtomicAsyncPageFlip = false;
    m_asyncPageFlipsSubmitted = 0;
    m_drmFd = -1;
    m_initialized = false;
    m_sessionActive = true;
}

void KmsDevice::destroyCompositorBlob(std::uint32_t blobId)
{
    if (blobId == 0 || m_drmFd < 0 || !m_ops) {
        return;
    }
    // Never destroy a previous-master MODE_ID blob inherited at startup.
    if (m_inheritedModeBlobs.find(blobId) != m_inheritedModeBlobs.end()) {
        return;
    }
    (void)m_ops->destroyPropertyBlob(m_drmFd, blobId);
}

void KmsDevice::destroyOutputResources(KmsOutput& out)
{
    destroyCompositorBlob(out.activeModeBlobId);
    out.activeModeBlobId = 0;
    destroyCompositorBlob(out.activeGammaBlobId);
    out.activeGammaBlobId = 0;
    destroyCompositorBlob(out.activeDamageBlobId);
    out.activeDamageBlobId = 0;
    destroyCompositorBlob(out.activeHdrBlobId);
    out.activeHdrBlobId = 0;
    out.hdrEnabled = false;
    out.desiredHdrEnabled = false;
    out.hdrUpdatePending = false;
    if (out.stagedOverlayFenceFd >= 0) {
        ::close(out.stagedOverlayFenceFd);
        out.stagedOverlayFenceFd = -1;
    }
    out.overlayStaged = false;
    out.overlayActive = false;
    out.stagedOverlayPlaneId = 0;
    out.stagedOverlayFbId = 0;
    out.stagedOverlayFbKey = 0;
    out.activeOverlayPlaneId = 0;
    out.activeOverlayFbId = 0;
    out.currentOverlayFbKey = 0;
    out.pendingOverlayFbKey = 0;
    out.hasPendingGammaOnResume = false;
    out.pendingGammaOnResume.clear();
    for (KmsDumbBuffer& buf : out.cursorBuffers) {
        if (buf.handle != 0 || buf.fbId != 0) {
            m_ops->destroyDumbBuffer(m_drmFd, buf);
        }
    }
    for (KmsDumbBuffer& buf : out.shmFallbackBuffers) {
        if (buf.handle != 0 || buf.fbId != 0) {
            m_ops->destroyDumbBuffer(m_drmFd, buf);
        }
    }
    if (out.blackBuffer.handle != 0 || out.blackBuffer.fbId != 0) {
        m_ops->destroyDumbBuffer(m_drmFd, out.blackBuffer);
    }
    out.hwCursorActive = false;
    out.hwCursorVisible = false;
    out.cursorCommitPending = false;
    out.cursorFbId = 0;
    out.lastCursorContentSerial = 0;
    out.pendingPowerOff = false;
    out.flipPending = false;
    out.pendingWasAsyncFlip = false;
    out.pendingFlipKind = KmsPendingFlipKind::None;
    out.currentFbKey = 0;
    out.pendingFbKey = 0;
    out.currentFbId = 0;
    out.currentHasCustomRect = false;
    out.pendingHasCustomRect = false;

    // Destroy cached FBs owned by this removed output so hot-unplug never leaks FBs or GEM handles.
    if (out.outputId.isValid()) {
        for (auto it = m_fbCache.begin(); it != m_fbCache.end();) {
            if (it->first.outputId == out.outputId) {
                destroyFramebufferRecord(it->second);
                it = m_fbCache.erase(it);
            } else {
                ++it;
            }
        }
    }
}

KmsOutput* KmsDevice::findOutputByFlip(const KmsPageFlipEvent& event) noexcept
{
    for (KmsOutput& o : m_outputs) {
        if (o.crtcId == event.crtcId && (event.owner == 0 || event.owner == o.flipOwner)) {
            return &o;
        }
    }
    return nullptr;
}

const KmsConnectorInfo* KmsDevice::findConnector(std::uint32_t connectorId) const noexcept
{
    for (const KmsConnectorInfo& c : m_connectors) {
        if (c.connectorId == connectorId) {
            return &c;
        }
    }
    return nullptr;
}

const KmsCrtcInfo* KmsDevice::findCrtc(std::uint32_t crtcId) const noexcept
{
    for (const KmsCrtcInfo& c : m_crtcs) {
        if (c.crtcId == crtcId) {
            return &c;
        }
    }
    return nullptr;
}

const KmsPlaneInfo* KmsDevice::findPlane(std::uint32_t planeId) const noexcept
{
    for (const KmsPlaneInfo& p : m_planes) {
        if (p.planeId == planeId) {
            return &p;
        }
    }
    return nullptr;
}

const KmsFbRecord* KmsDevice::findFramebufferById(OutputId outputId, std::uint32_t fbId) const noexcept
{
    if (fbId == 0) {
        return nullptr;
    }
    for (const auto& [key, rec] : m_fbCache) {
        if (key.outputId == outputId && rec.fbId == fbId) {
            return &rec;
        }
    }
    for (const KmsFbRecord& rec : m_retiredFbs) {
        if (rec.outputId == outputId && rec.fbId == fbId) {
            return &rec;
        }
    }
    return nullptr;
}

void KmsDevice::bindOutputId(std::uint32_t connectorId, OutputId outputId)
{
    if (KmsOutput* const out = findOutputByConnector(connectorId)) {
        out->outputId = outputId;
    }
}

std::vector<DrmFormatModifier> KmsDevice::preferredFormats(OutputId outputId) const
{
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return {};
    }
    const KmsPlaneInfo* const plane = findPlane(out->primaryPlaneId);
    if (!plane) {
        return {};
    }
    return plane->formats;
}

bool KmsDevice::supportsHardwareGamma(OutputId outputId) const noexcept
{
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    const KmsCrtcInfo* const crtc = findCrtc(out->crtcId);
    return crtc && crtc->props.gammaLut != 0 && crtc->gammaLutSize > 0 && crtc->gammaLutSize <= kMaxGammaLutSize;
}

bool KmsDevice::supportsVrr(OutputId outputId) const noexcept
{
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    const KmsConnectorInfo* const conn = findConnector(out->connectorId);
    const KmsCrtcInfo* const crtc = findCrtc(out->crtcId);
    return conn && crtc && conn->vrrCapable && crtc->props.vrrEnabled != 0;
}

bool KmsDevice::setOutputAdaptiveSync(OutputId outputId, bool enabled)
{
    KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    const bool effective = enabled && supportsVrr(outputId);
    out->desiredAdaptiveSync = effective;
    return true;
}

bool KmsDevice::supportsHdr(OutputId outputId) const noexcept
{
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    const KmsConnectorInfo* const conn = findConnector(out->connectorId);
    return conn && conn->hdrCapable && conn->hdrSupportsPq && conn->props.hdrOutputMetadata != 0;
}

bool KmsDevice::setOutputHdr(OutputId outputId, bool enabled, const ColorImageDescription& description)
{
    KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    const KmsConnectorInfo* const conn = findConnector(out->connectorId);
    if (!conn || conn->props.hdrOutputMetadata == 0) {
        if (!enabled) {
            out->hdrEnabled = false;
            out->desiredHdrEnabled = false;
            out->hdrUpdatePending = false;
            m_scanoutConfigCache.clear();
            return true;
        }
        return false;
    }
    if (enabled && (!conn->hdrCapable || !conn->hdrSupportsPq)) {
        return false;
    }

    const bool prevDesiredHdrEnabled = out->desiredHdrEnabled;
    const ColorImageDescription prevDesiredHdrDesc = out->desiredHdrDescription;
    const bool prevHdrUpdatePending = out->hdrUpdatePending;
    const bool prevFullModesetRequired = out->fullModesetRequired;

    out->desiredHdrEnabled = enabled;
    out->desiredHdrDescription = description;
    out->hdrUpdatePending = true;
    out->fullModesetRequired = true;
    m_scanoutConfigCache.clear();

    // After a hotplug changed the mode, the frame on the screen does not fit. The next frame brings both changes.
    const bool frameFitsMode =
        out->currentMode.width == out->committedMode.width && out->currentMode.height == out->committedMode.height;
    if (m_sessionActive && out->enabled && out->powerOn && out->currentFbId != 0 && !out->flipPending
        && frameFitsMode) {
        KmsStagedOutputState st;
        st.connectorId = out->connectorId;
        st.crtcId = out->crtcId;
        st.primaryPlaneId = out->primaryPlaneId;
        st.cursorPlaneId = out->cursorPlaneId;
        st.enabled = out->enabled;
        st.powerOn = out->powerOn;
        st.adaptiveSync = out->desiredAdaptiveSync;
        st.primaryFbId = out->currentFbId;
        st.primaryFbWidth = out->currentMode.width;
        st.primaryFbHeight = out->currentMode.height;
        applyCurrentPrimaryRectToStaged(*out, st);
        st.fullModesetRequired = true;
        st.clearLinkStatus = out->clearLinkStatus;
        if (out->currentMode.width > 0 && out->currentMode.height > 0) {
            st.hasMode = true;
            st.mode = out->currentMode;
        }
        if (conn->hasMaxBpc) {
            st.setMaxBpc = true;
            std::uint64_t bpc = computeMaxBpcForFormat(out->currentScanoutFormat, conn->minBpc, conn->maxBpc);
            if (enabled && conn->maxBpc >= 10) {
                bpc = std::max<std::uint64_t>(bpc, 10);
            }
            st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
        }
        st.hasHdrUpdate = true;
        st.hdrEnabled = enabled;
        st.hdrDescription = description;
        if (!testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr)) {
            out->desiredHdrEnabled = prevDesiredHdrEnabled;
            out->desiredHdrDescription = prevDesiredHdrDesc;
            out->hdrUpdatePending = prevHdrUpdatePending;
            out->fullModesetRequired = prevFullModesetRequired;
            return false;
        }
    }
    return true;
}

bool KmsDevice::takeHdrRefusal(OutputId outputId) noexcept
{
    KmsOutput* const out = findOutputById(outputId);
    return out && std::exchange(out->hdrRefused, false);
}

void KmsDevice::giveUpRefusedHdr(KmsOutput& out, const KmsStagedOutputState& refused)
{
    // A modeset with no HDR change keeps the HDR that the output had.
    const bool hasHdr = refused.hasHdrUpdate ? refused.hdrEnabled : refused.fullModesetRequired && out.hdrEnabled;
    if (!hasHdr) {
        return;
    }
    KmsStagedOutputState sdr = refused;
    sdr.hasHdrUpdate = true;
    sdr.hdrEnabled = false;
    if (const KmsConnectorInfo* const conn = findConnector(out.connectorId); conn && sdr.setMaxBpc) {
        // The link can be too slow for the 10 bits of HDR.
        sdr.maxBpc = computeMaxBpcForFormat(DRM_FORMAT_XRGB8888, conn->minBpc, conn->maxBpc);
    }
    // HDR is the reason when the same frame goes without it and still does not go with it.
    if (!testOrCommitStaged({sdr}, /*commit=*/false) || testOrCommitStaged({refused}, /*commit=*/false)) {
        return;
    }
    out.desiredHdrEnabled = false;
    out.hdrUpdatePending = true;
    out.hdrRefused = true;
    m_scanoutConfigCache.clear();
}

bool KmsDevice::supportsOverlayPlanes(OutputId outputId) const noexcept
{
    const KmsOutput* const out = findOutputById(outputId);
    return out && !out->overlayPlaneIds.empty();
}

std::vector<DrmFormatModifier> KmsDevice::overlayPlaneFormats(OutputId outputId) const
{
    std::vector<DrmFormatModifier> formats;
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return formats;
    }
    for (const std::uint32_t planeId : out->overlayPlaneIds) {
        const KmsPlaneInfo* const plane = findPlane(planeId);
        if (!plane) {
            continue;
        }
        for (const DrmFormatModifier& fm : plane->formats) {
            if (std::find(formats.begin(), formats.end(), fm) == formats.end()) {
                formats.push_back(fm);
            }
        }
    }
    return formats;
}

std::uint32_t KmsDevice::findCompatibleOverlayPlane(const KmsOutput& out, std::uint32_t drmFormat,
                                                    std::uint64_t modifier) const noexcept
{
    for (const std::uint32_t planeId : out.overlayPlaneIds) {
        const KmsPlaneInfo* const plane = findPlane(planeId);
        if (plane && primaryPlaneSupportsFormat(*plane, drmFormat, modifier)) {
            return planeId;
        }
    }
    return 0;
}

bool KmsDevice::testOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer)
{
    if (!m_initialized || !m_sessionActive || buffer.dmabuf.bufferKey == 0 || buffer.dmabuf.width <= 0
        || buffer.dmabuf.height <= 0 || buffer.crtcW <= 0 || buffer.crtcH <= 0 || buffer.srcW16 == 0
        || buffer.srcH16 == 0) {
        return false;
    }
    if (buffer.bufferTransform != buffer.outputTransform) {
        return false;
    }
    const KmsOutput* const out = findOutputById(outputId);
    if (!out || !out->enabled || !out->powerOn || out->overlayPlaneIds.empty()) {
        return false;
    }
    if (buffer.crtcX < 0 || buffer.crtcY < 0
        || static_cast<std::int64_t>(buffer.crtcX) + buffer.crtcW > out->currentMode.width
        || static_cast<std::int64_t>(buffer.crtcY) + buffer.crtcH > out->currentMode.height) {
        return false;
    }
    const std::uint32_t planeId = findCompatibleOverlayPlane(*out, buffer.dmabuf.drmFormat, buffer.dmabuf.modifier);
    if (planeId == 0) {
        return false;
    }
    const FbCacheKey fbKey{outputId, buffer.dmabuf.bufferKey};
    const bool alreadyCached = m_fbCache.contains(fbKey);
    const std::uint32_t fbId = ensureDmabufFramebuffer(outputId, buffer.dmabuf);
    if (fbId == 0) {
        return false;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = out->currentFbId;
    st.primaryFbWidth = out->currentMode.width;
    st.primaryFbHeight = out->currentMode.height;
    applyCurrentPrimaryRectToStaged(*out, st);
    st.fullModesetRequired = out->fullModesetRequired;
    st.clearLinkStatus = out->clearLinkStatus;
    if (out->fullModesetRequired && out->currentMode.width > 0 && out->currentMode.height > 0) {
        st.hasMode = true;
        st.mode = out->currentMode;
    }
    if (const KmsConnectorInfo* const conn = findConnector(out->connectorId);
        conn && (out->fullModesetRequired || out->hdrUpdatePending) && conn->hasMaxBpc) {
        st.setMaxBpc = true;
        std::uint64_t bpc = computeMaxBpcForFormat(out->currentScanoutFormat, conn->minBpc, conn->maxBpc);
        if (out->desiredHdrEnabled && conn->maxBpc >= 10) {
            bpc = std::max<std::uint64_t>(bpc, 10);
        }
        st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
    }
    if (out->hdrUpdatePending) {
        st.hasHdrUpdate = true;
        st.hdrEnabled = out->desiredHdrEnabled;
        st.hdrDescription = out->desiredHdrDescription;
    }
    if (out->hasPendingGammaOnResume) {
        st.hasGammaUpdate = true;
        st.gammaLut = out->pendingGammaOnResume;
    }
    applyCurrentCursorToStaged(*out, st);
    st.updateOverlay = true;
    st.overlayPlaneId = planeId;
    st.overlayEnabled = true;
    st.overlayFbId = fbId;
    st.overlayCrtcX = buffer.crtcX;
    st.overlayCrtcY = buffer.crtcY;
    st.overlayCrtcW = buffer.crtcW;
    st.overlayCrtcH = buffer.crtcH;
    st.overlaySrcX16 = buffer.srcX16;
    st.overlaySrcY16 = buffer.srcY16;
    st.overlaySrcW16 = buffer.srcW16;
    st.overlaySrcH16 = buffer.srcH16;
    st.overlayYuvCoefficients = buffer.yuvCoefficients;
    st.overlayColorRange = buffer.colorRange;
    st.overlayZpos = buffer.zpos;
    st.disableOverlayPlaneIds = out->overlayPlaneIds;

    const bool accepted = testOrCommitStaged({st}, /*commit=*/false, /*nonblockingPageFlip=*/false, nullptr);
    if (!accepted && !alreadyCached && !isBufferBusy(outputId, buffer.dmabuf.bufferKey)) {
        retireBuffer(outputId, buffer.dmabuf.bufferKey);
    }
    return accepted;
}

bool KmsDevice::stageOverlayPlane(OutputId outputId, const OverlayPlaneBuffer& buffer, int acquireSyncFd)
{
    auto closeFence = [&]() {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
            acquireSyncFd = -1;
        }
    };
    KmsOutput* const out = findOutputById(outputId);
    if (!out || !m_initialized || !m_sessionActive || out->overlayPlaneIds.empty()) {
        closeFence();
        return false;
    }
    const std::uint32_t planeId = findCompatibleOverlayPlane(*out, buffer.dmabuf.drmFormat, buffer.dmabuf.modifier);
    if (planeId == 0) {
        closeFence();
        return false;
    }
    const std::uint32_t fbId = ensureDmabufFramebuffer(outputId, buffer.dmabuf);
    if (fbId == 0) {
        closeFence();
        return false;
    }
    if (out->stagedOverlayFenceFd >= 0) {
        ::close(out->stagedOverlayFenceFd);
        out->stagedOverlayFenceFd = -1;
    }
    out->overlayStaged = true;
    out->stagedOverlayPlaneId = planeId;
    out->stagedOverlayFbId = fbId;
    out->stagedOverlayFbKey = buffer.dmabuf.bufferKey;
    out->stagedOverlay = buffer;
    out->stagedOverlayFenceFd = acquireSyncFd;
    return true;
}

void KmsDevice::clearOverlayPlanes(OutputId outputId)
{
    KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return;
    }
    if (out->stagedOverlayFenceFd >= 0) {
        ::close(out->stagedOverlayFenceFd);
        out->stagedOverlayFenceFd = -1;
    }
    out->overlayStaged = false;
    out->stagedOverlayPlaneId = 0;
    out->stagedOverlayFbId = 0;
    out->stagedOverlayFbKey = 0;
}

bool KmsDevice::tryAsyncAtomicFlip(KmsOutput& out, std::uint32_t fbId, int atomicInFence,
                                   const std::vector<drm_mode_rect>& damageClips)
{
    if (!m_initialized || !m_ops || m_drmFd < 0 || !m_supportsAtomicAsyncPageFlip || !m_sessionActive || fbId == 0
        || out.currentFbId == 0 || out.fullModesetRequired || out.hasPendingGammaOnResume || out.cursorCommitPending
        || out.desiredAdaptiveSync != out.adaptiveSync || out.hdrUpdatePending || out.overlayStaged
        || out.overlayActive) {
        return false;
    }
    const KmsPlaneInfo* const primary = findPlane(out.primaryPlaneId);
    if (!primary || primary->props.fbId == 0) {
        return false;
    }

    // Strict workspace#32 section 8 async atomic flip contract:
    // ONLY primary-plane FB_ID, optional IN_FENCE_FD, and optional FB_DAMAGE_CLIPS
    // may appear in an asynchronous atomic page flip. Never include VRR_ENABLED,
    // OUT_FENCE_PTR, CRTC/mode properties, or cursor plane properties.
    std::vector<AtomicPropUpdate> updates;
    updates.reserve(3);
    updates.push_back(AtomicPropUpdate{primary->planeId, primary->props.fbId, fbId});
    if (atomicInFence >= 0 && primary->props.inFenceFd != 0) {
        updates.push_back(
            AtomicPropUpdate{primary->planeId, primary->props.inFenceFd, static_cast<std::uint64_t>(atomicInFence)});
    }
    std::uint32_t damageBlobId = 0;
    std::size_t damageUpdateIndex = updates.size();
    if (!damageClips.empty() && primary->props.fbDamageClips != 0) {
        if (m_ops->createPropertyBlob(m_drmFd, damageClips.data(), damageClips.size() * sizeof(drm_mode_rect),
                                      damageBlobId)) {
            damageUpdateIndex = updates.size();
            updates.push_back(AtomicPropUpdate{primary->planeId, primary->props.fbDamageClips, damageBlobId});
        }
    }

    const std::uint32_t testFlags = DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_ASYNC;
    if (m_ops->atomicCommit(m_drmFd, updates, testFlags, nullptr) != 0) {
        bool retryOk = false;
        if (damageBlobId != 0 && damageUpdateIndex < updates.size()) {
            destroyCompositorBlob(damageBlobId);
            damageBlobId = 0;
            updates.erase(updates.begin() + static_cast<std::ptrdiff_t>(damageUpdateIndex));
            retryOk = (m_ops->atomicCommit(m_drmFd, updates, testFlags, nullptr) == 0);
        }
        if (!retryOk) {
            destroyCompositorBlob(damageBlobId);
            return false;
        }
    }

    const std::uint32_t commitFlags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC;
    const int rc = m_ops->atomicCommit(m_drmFd, updates, commitFlags, flipUserData(out));
    destroyCompositorBlob(damageBlobId);
    if (rc != 0) {
        return false;
    }

    out.currentFbId = fbId;
    out.pendingWasAsyncFlip = true;
    ++m_asyncPageFlipsSubmitted;
    return true;
}

std::uint32_t KmsDevice::hardwareGammaSize(OutputId outputId) const noexcept
{
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return 0;
    }
    const KmsCrtcInfo* const crtc = findCrtc(out->crtcId);
    if (!crtc || crtc->props.gammaLut == 0 || crtc->gammaLutSize == 0 || crtc->gammaLutSize > kMaxGammaLutSize) {
        return 0;
    }
    return crtc->gammaLutSize;
}

std::uint32_t KmsDevice::gemHandleRefCount(std::uint32_t handle) const noexcept
{
    const auto it = m_gemHandleRefCounts.find(handle);
    return it != m_gemHandleRefCounts.end() ? it->second : 0;
}

bool KmsDevice::testOrCommitStaged(const std::vector<KmsStagedOutputState>& stagedStates, bool commit,
                                   bool nonblockingPageFlip, void* flipUserData, bool nonblockingOnly)
{
    if (!m_initialized || !m_ops || m_drmFd < 0 || stagedStates.empty()) {
        return false;
    }
    if (commit && !m_sessionActive) {
        return false;
    }

    std::vector<AtomicPropUpdate> updates;
    std::vector<CreatedBlobRecord> createdBlobs;
    createdBlobs.reserve(stagedStates.size());

    bool needsModeset = false;
    bool buildOk = true;

    auto addProp = [&](std::uint32_t objId, std::uint32_t propId, std::uint64_t val) {
        if (objId != 0 && propId != 0) {
            updates.push_back(AtomicPropUpdate{objId, propId, val});
        }
    };

    for (const KmsStagedOutputState& st : stagedStates) {
        const KmsConnectorInfo* const conn = findConnector(st.connectorId);
        const KmsCrtcInfo* const crtc = findCrtc(st.crtcId);
        const KmsPlaneInfo* const primary = findPlane(st.primaryPlaneId);
        if (!conn || !crtc || !primary) {
            buildOk = false;
            break;
        }

        // Push the record before creating any blobs so rollback always frees every blob created here.
        CreatedBlobRecord& blobRec = createdBlobs.emplace_back();
        blobRec.connectorId = st.connectorId;
        blobRec.hasGammaUpdate = st.hasGammaUpdate;
        blobRec.hasHdrUpdate = st.hasHdrUpdate;

        const bool wantActive = st.enabled && st.powerOn;
        if (st.fullModesetRequired || st.hasHdrUpdate) {
            needsModeset = true;
        }

        if (!wantActive) {
            needsModeset = true;
            const KmsOutput* const existingOut = findOutputByConnector(st.connectorId);
            const bool keepRouting = st.enabled && !st.detachConnectorOnPowerOff && existingOut
                && existingOut->activeModeBlobId != 0 && !existingOut->fullModesetRequired;
            addProp(conn->connectorId, conn->props.crtcId, keepRouting ? crtc->crtcId : 0);
            addProp(crtc->crtcId, crtc->props.active, 0);
            if (!keepRouting) {
                addProp(crtc->crtcId, crtc->props.modeId, 0);
            }
            addProp(primary->planeId, primary->props.fbId, 0);
            addProp(primary->planeId, primary->props.crtcId, 0);
            if (const KmsPlaneInfo* const cursorPlane = findPlane(st.cursorPlaneId)) {
                addProp(cursorPlane->planeId, cursorPlane->props.fbId, 0);
                addProp(cursorPlane->planeId, cursorPlane->props.crtcId, 0);
            }
            if (existingOut) {
                for (const std::uint32_t ovId : existingOut->overlayPlaneIds) {
                    if (const KmsPlaneInfo* const ovPlane = findPlane(ovId)) {
                        addProp(ovPlane->planeId, ovPlane->props.fbId, 0);
                        addProp(ovPlane->planeId, ovPlane->props.crtcId, 0);
                    }
                }
            }
            continue;
        }

        addProp(conn->connectorId, conn->props.crtcId, crtc->crtcId);
        addProp(crtc->crtcId, crtc->props.active, 1);

        if (st.hasMode) {
            std::uint32_t modeBlobId = 0;
            if (!m_ops->createPropertyBlob(m_drmFd, &st.mode.raw, sizeof(drmModeModeInfo), modeBlobId)) {
                buildOk = false;
                break;
            }
            blobRec.modeBlobId = modeBlobId;
            addProp(crtc->crtcId, crtc->props.modeId, modeBlobId);
            needsModeset = true;
        }

        if (st.fullModesetRequired || st.hasMode || st.hasHdrUpdate) {
            if (st.setMaxBpc && conn->hasMaxBpc && conn->props.maxBpc != 0) {
                addProp(conn->connectorId, conn->props.maxBpc, st.maxBpc);
            }
            if (st.clearLinkStatus && conn->hasLinkStatus && conn->props.linkStatus != 0) {
                addProp(conn->connectorId, conn->props.linkStatus, DRM_MODE_LINK_STATUS_GOOD);
            }
        }

        if (st.hasHdrUpdate && conn->props.hdrOutputMetadata != 0) {
            if (st.hdrEnabled) {
                const hdr_output_metadata hdrBlob = buildHdrOutputMetadataBlob(st.hdrDescription);
                std::uint32_t hdrBlobId = 0;
                if (!m_ops->createPropertyBlob(m_drmFd, &hdrBlob, sizeof(hdrBlob), hdrBlobId)) {
                    buildOk = false;
                    break;
                }
                blobRec.hdrBlobId = hdrBlobId;
                addProp(conn->connectorId, conn->props.hdrOutputMetadata, hdrBlobId);
                if (conn->props.colorspace != 0 && conn->hasBt2020RgbColorspace) {
                    addProp(conn->connectorId, conn->props.colorspace, conn->bt2020RgbColorspaceValue);
                }
            } else {
                addProp(conn->connectorId, conn->props.hdrOutputMetadata, 0);
                if (conn->props.colorspace != 0) {
                    addProp(conn->connectorId, conn->props.colorspace, conn->defaultColorspaceValue);
                }
            }
        } else if (st.fullModesetRequired && conn->props.hdrOutputMetadata != 0) {
            if (const KmsOutput* const existingOut = findOutputByConnector(st.connectorId)) {
                addProp(conn->connectorId, conn->props.hdrOutputMetadata, existingOut->activeHdrBlobId);
                if (conn->props.colorspace != 0) {
                    const std::uint64_t csVal = (existingOut->hdrEnabled && conn->hasBt2020RgbColorspace)
                        ? conn->bt2020RgbColorspaceValue
                        : conn->defaultColorspaceValue;
                    addProp(conn->connectorId, conn->props.colorspace, csVal);
                }
            }
        }

        if (crtc->props.vrrEnabled != 0) {
            addProp(crtc->crtcId, crtc->props.vrrEnabled, (st.adaptiveSync && conn->vrrCapable) ? 1 : 0);
        }

        if (st.hasGammaUpdate && crtc->props.gammaLut != 0) {
            if (st.gammaLut.empty()) {
                addProp(crtc->crtcId, crtc->props.gammaLut, 0);
            } else {
                std::uint32_t gammaBlobId = 0;
                if (!m_ops->createPropertyBlob(m_drmFd, st.gammaLut.data(), st.gammaLut.size() * sizeof(drm_color_lut),
                                               gammaBlobId)) {
                    buildOk = false;
                    break;
                }
                blobRec.gammaBlobId = gammaBlobId;
                addProp(crtc->crtcId, crtc->props.gammaLut, gammaBlobId);
            }
        } else if (st.fullModesetRequired && crtc->props.gammaLut != 0) {
            // Re-apply active hardware gamma LUT on full modeset (for example after VT resume).
            if (const KmsOutput* const existingOut = findOutputByConnector(st.connectorId)) {
                addProp(crtc->crtcId, crtc->props.gammaLut, existingOut->activeGammaBlobId);
            }
        }

        if (st.primaryFbId != 0) {
            const std::int32_t fbW = st.primaryFbWidth > 0 ? st.primaryFbWidth : st.mode.width;
            const std::int32_t fbH = st.primaryFbHeight > 0 ? st.primaryFbHeight : st.mode.height;
            addProp(primary->planeId, primary->props.fbId, st.primaryFbId);
            addProp(primary->planeId, primary->props.crtcId, crtc->crtcId);
            if (st.hasCustomPrimaryRect) {
                addProp(primary->planeId, primary->props.srcX, st.primarySrcX16);
                addProp(primary->planeId, primary->props.srcY, st.primarySrcY16);
                addProp(primary->planeId, primary->props.srcW, st.primarySrcW16);
                addProp(primary->planeId, primary->props.srcH, st.primarySrcH16);
                addProp(primary->planeId, primary->props.crtcX, static_cast<std::uint64_t>(st.primaryCrtcX));
                addProp(primary->planeId, primary->props.crtcY, static_cast<std::uint64_t>(st.primaryCrtcY));
                addProp(primary->planeId, primary->props.crtcW,
                        static_cast<std::uint64_t>(std::max(0, st.primaryCrtcW)));
                addProp(primary->planeId, primary->props.crtcH,
                        static_cast<std::uint64_t>(std::max(0, st.primaryCrtcH)));
            } else {
                addProp(primary->planeId, primary->props.srcX, 0);
                addProp(primary->planeId, primary->props.srcY, 0);
                addProp(primary->planeId, primary->props.srcW, toFixed16(fbW));
                addProp(primary->planeId, primary->props.srcH, toFixed16(fbH));
                addProp(primary->planeId, primary->props.crtcX, 0);
                addProp(primary->planeId, primary->props.crtcY, 0);
                addProp(primary->planeId, primary->props.crtcW, static_cast<std::uint64_t>(std::max(0, fbW)));
                addProp(primary->planeId, primary->props.crtcH, static_cast<std::uint64_t>(std::max(0, fbH)));
            }

            if (st.inFenceFd >= 0 && primary->props.inFenceFd != 0) {
                addProp(primary->planeId, primary->props.inFenceFd, static_cast<std::uint64_t>(st.inFenceFd));
            }
            if (isDrmFormatYuv(st.primaryDrmFormat) && st.primaryYuvCoefficients != YuvCoefficients::Identity) {
                if (primary->props.colorEncoding != 0) {
                    if (st.primaryYuvCoefficients == YuvCoefficients::Bt601 && primary->hasColorEncodingBt601) {
                        addProp(primary->planeId, primary->props.colorEncoding, primary->colorEncodingBt601);
                    } else if (st.primaryYuvCoefficients == YuvCoefficients::Bt2020
                               && primary->hasColorEncodingBt2020) {
                        addProp(primary->planeId, primary->props.colorEncoding, primary->colorEncodingBt2020);
                    } else if (primary->hasColorEncodingBt709) {
                        addProp(primary->planeId, primary->props.colorEncoding, primary->colorEncodingBt709);
                    }
                }
                if (primary->props.colorRange != 0) {
                    if (st.primaryColorRange == ColorRange::Full && primary->hasColorRangeFull) {
                        addProp(primary->planeId, primary->props.colorRange, primary->colorRangeFull);
                    } else if (primary->hasColorRangeLimited) {
                        addProp(primary->planeId, primary->props.colorRange, primary->colorRangeLimited);
                    }
                }
            }
            if (!st.damageClips.empty() && primary->props.fbDamageClips != 0) {
                std::uint32_t damageBlobId = 0;
                if (m_ops->createPropertyBlob(m_drmFd, st.damageClips.data(),
                                              st.damageClips.size() * sizeof(drm_mode_rect), damageBlobId)) {
                    blobRec.damageBlobId = damageBlobId;
                    addProp(primary->planeId, primary->props.fbDamageClips, damageBlobId);
                }
            }
        }

        if (st.updateCursor) {
            if (const KmsPlaneInfo* const cursorPlane = findPlane(st.cursorPlaneId)) {
                if (st.cursorEnabled && st.cursorFbId != 0 && st.cursorW > 0 && st.cursorH > 0) {
                    addProp(cursorPlane->planeId, cursorPlane->props.fbId, st.cursorFbId);
                    addProp(cursorPlane->planeId, cursorPlane->props.crtcId, crtc->crtcId);
                    addProp(cursorPlane->planeId, cursorPlane->props.srcX, 0);
                    addProp(cursorPlane->planeId, cursorPlane->props.srcY, 0);
                    addProp(cursorPlane->planeId, cursorPlane->props.srcW,
                            toFixed16(static_cast<std::int32_t>(st.cursorW)));
                    addProp(cursorPlane->planeId, cursorPlane->props.srcH,
                            toFixed16(static_cast<std::int32_t>(st.cursorH)));
                    addProp(cursorPlane->planeId, cursorPlane->props.crtcX, static_cast<std::uint64_t>(st.cursorX));
                    addProp(cursorPlane->planeId, cursorPlane->props.crtcY, static_cast<std::uint64_t>(st.cursorY));
                    addProp(cursorPlane->planeId, cursorPlane->props.crtcW, st.cursorW);
                    addProp(cursorPlane->planeId, cursorPlane->props.crtcH, st.cursorH);
                    if (cursorPlane->props.hotspotX != 0) {
                        addProp(cursorPlane->planeId, cursorPlane->props.hotspotX,
                                static_cast<std::uint64_t>(st.cursorHotspotX));
                    }
                    if (cursorPlane->props.hotspotY != 0) {
                        addProp(cursorPlane->planeId, cursorPlane->props.hotspotY,
                                static_cast<std::uint64_t>(st.cursorHotspotY));
                    }
                } else {
                    addProp(cursorPlane->planeId, cursorPlane->props.fbId, 0);
                    addProp(cursorPlane->planeId, cursorPlane->props.crtcId, 0);
                    if (cursorPlane->props.hotspotX != 0) {
                        addProp(cursorPlane->planeId, cursorPlane->props.hotspotX, 0);
                    }
                    if (cursorPlane->props.hotspotY != 0) {
                        addProp(cursorPlane->planeId, cursorPlane->props.hotspotY, 0);
                    }
                }
            }
        }
        if (st.updateOverlay) {
            for (const std::uint32_t disPlaneId : st.disableOverlayPlaneIds) {
                if (disPlaneId == st.overlayPlaneId && st.overlayEnabled) {
                    continue;
                }
                if (const KmsPlaneInfo* const ovPlane = findPlane(disPlaneId)) {
                    addProp(ovPlane->planeId, ovPlane->props.fbId, 0);
                    addProp(ovPlane->planeId, ovPlane->props.crtcId, 0);
                }
            }
            if (const KmsPlaneInfo* const ovPlane = findPlane(st.overlayPlaneId)) {
                if (st.overlayEnabled && st.overlayFbId != 0 && st.overlayCrtcW > 0 && st.overlayCrtcH > 0) {
                    addProp(ovPlane->planeId, ovPlane->props.fbId, st.overlayFbId);
                    addProp(ovPlane->planeId, ovPlane->props.crtcId, crtc->crtcId);
                    addProp(ovPlane->planeId, ovPlane->props.srcX, st.overlaySrcX16);
                    addProp(ovPlane->planeId, ovPlane->props.srcY, st.overlaySrcY16);
                    addProp(ovPlane->planeId, ovPlane->props.srcW, st.overlaySrcW16);
                    addProp(ovPlane->planeId, ovPlane->props.srcH, st.overlaySrcH16);
                    addProp(ovPlane->planeId, ovPlane->props.crtcX, static_cast<std::uint64_t>(st.overlayCrtcX));
                    addProp(ovPlane->planeId, ovPlane->props.crtcY, static_cast<std::uint64_t>(st.overlayCrtcY));
                    addProp(ovPlane->planeId, ovPlane->props.crtcW,
                            static_cast<std::uint64_t>(std::max(0, st.overlayCrtcW)));
                    addProp(ovPlane->planeId, ovPlane->props.crtcH,
                            static_cast<std::uint64_t>(std::max(0, st.overlayCrtcH)));
                    if (st.overlayInFenceFd >= 0 && ovPlane->props.inFenceFd != 0) {
                        addProp(ovPlane->planeId, ovPlane->props.inFenceFd,
                                static_cast<std::uint64_t>(st.overlayInFenceFd));
                    }
                    if (ovPlane->props.colorEncoding != 0 && st.overlayYuvCoefficients != YuvCoefficients::Identity) {
                        if (st.overlayYuvCoefficients == YuvCoefficients::Bt601 && ovPlane->hasColorEncodingBt601) {
                            addProp(ovPlane->planeId, ovPlane->props.colorEncoding, ovPlane->colorEncodingBt601);
                        } else if (st.overlayYuvCoefficients == YuvCoefficients::Bt2020
                                   && ovPlane->hasColorEncodingBt2020) {
                            addProp(ovPlane->planeId, ovPlane->props.colorEncoding, ovPlane->colorEncodingBt2020);
                        } else if (ovPlane->hasColorEncodingBt709) {
                            addProp(ovPlane->planeId, ovPlane->props.colorEncoding, ovPlane->colorEncodingBt709);
                        }
                    }
                    if (ovPlane->props.colorRange != 0 && st.overlayYuvCoefficients != YuvCoefficients::Identity) {
                        if (st.overlayColorRange == ColorRange::Full && ovPlane->hasColorRangeFull) {
                            addProp(ovPlane->planeId, ovPlane->props.colorRange, ovPlane->colorRangeFull);
                        } else if (ovPlane->hasColorRangeLimited) {
                            addProp(ovPlane->planeId, ovPlane->props.colorRange, ovPlane->colorRangeLimited);
                        }
                    }
                    if (ovPlane->hasZpos && !ovPlane->zposImmutable && ovPlane->props.zpos != 0) {
                        const std::uint64_t maxZ =
                            (ovPlane->zposMax >= ovPlane->zposMin) ? ovPlane->zposMax : st.overlayZpos;
                        const std::uint64_t clampedZ =
                            std::clamp<std::uint64_t>(st.overlayZpos, ovPlane->zposMin, maxZ);
                        addProp(ovPlane->planeId, ovPlane->props.zpos, clampedZ);
                    }
                } else {
                    addProp(ovPlane->planeId, ovPlane->props.fbId, 0);
                    addProp(ovPlane->planeId, ovPlane->props.crtcId, 0);
                }
            }
        }
    }

    auto rollbackCreatedBlobs = [&]() {
        for (const CreatedBlobRecord& rec : createdBlobs) {
            destroyCompositorBlob(rec.modeBlobId);
            destroyCompositorBlob(rec.gammaBlobId);
            destroyCompositorBlob(rec.damageBlobId);
            destroyCompositorBlob(rec.hdrBlobId);
        }
    };

    if (!buildOk) {
        rollbackCreatedBlobs();
        return false;
    }

    const std::uint32_t testFlags = DRM_MODE_ATOMIC_TEST_ONLY | (needsModeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0u);
    const int testRc = m_ops->atomicCommit(m_drmFd, updates, testFlags, nullptr);
    if (testRc != 0) {
        rollbackCreatedBlobs();
        return false;
    }

    if (!commit) {
        // TEST_ONLY succeeded. Always destroy temporary blobs created for the test.
        rollbackCreatedBlobs();
        return true;
    }

    std::uint32_t commitFlags = needsModeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0u;
    if (nonblockingPageFlip && !needsModeset) {
        commitFlags |= DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
    } else if (nonblockingPageFlip && needsModeset) {
        commitFlags |= DRM_MODE_PAGE_FLIP_EVENT;
    } else if (nonblockingOnly && !needsModeset) {
        commitFlags |= DRM_MODE_ATOMIC_NONBLOCK;
    }

    const int commitRc = m_ops->atomicCommit(m_drmFd, updates, commitFlags, flipUserData);
    if (commitRc != 0) {
        rollbackCreatedBlobs();
        return false;
    }

    // Commit succeeded: replace compositor-owned active blobs (never destroying inherited ones).
    bool releasedAnyInactive = false;
    for (std::size_t i = 0; i < stagedStates.size(); ++i) {
        const KmsStagedOutputState& st = stagedStates[i];
        const CreatedBlobRecord& rec = createdBlobs[i];
        KmsOutput* const out = findOutputByConnector(st.connectorId);
        if (!out) {
            destroyCompositorBlob(rec.modeBlobId);
            destroyCompositorBlob(rec.gammaBlobId);
            destroyCompositorBlob(rec.damageBlobId);
            destroyCompositorBlob(rec.hdrBlobId);
            continue;
        }
        const bool wantActive = st.enabled && st.powerOn;
        const bool keepRouting = !wantActive && st.enabled && !st.detachConnectorOnPowerOff
            && out->activeModeBlobId != 0 && !out->fullModesetRequired;
        out->enabled = st.enabled;
        out->powerOn = st.powerOn;
        out->adaptiveSync = st.adaptiveSync;
        out->desiredAdaptiveSync = st.adaptiveSync;
        if (st.hasMode) {
            out->currentMode = st.mode;
            out->committedMode = st.mode;
        }
        if (rec.modeBlobId != 0) {
            destroyCompositorBlob(out->activeModeBlobId);
            out->activeModeBlobId = rec.modeBlobId;
        } else if (!wantActive && !keepRouting) {
            destroyCompositorBlob(out->activeModeBlobId);
            out->activeModeBlobId = 0;
        }
        if (rec.hasGammaUpdate) {
            destroyCompositorBlob(out->activeGammaBlobId);
            out->activeGammaBlobId = rec.gammaBlobId;
            out->hasPendingGammaOnResume = false;
            out->pendingGammaOnResume.clear();
        }
        if (rec.hasHdrUpdate) {
            destroyCompositorBlob(out->activeHdrBlobId);
            out->activeHdrBlobId = rec.hdrBlobId;
            out->hdrEnabled = st.hdrEnabled;
            out->desiredHdrEnabled = st.hdrEnabled;
            out->hdrUpdatePending = false;
        }
        // Damage clips are consumed by the kernel during atomic commit.
        destroyCompositorBlob(out->activeDamageBlobId);
        out->activeDamageBlobId = 0;
        destroyCompositorBlob(rec.damageBlobId);

        if (!wantActive) {
            out->isPictureLost = true;
            out->pendingPowerOff = false;
            out->currentFbId = 0;
            out->currentFbKey = 0;
            out->pendingWasAsyncFlip = false;
            out->pendingFbKey = 0;
            out->pendingFlipKind = KmsPendingFlipKind::None;
            out->flipPending = false;
            out->currentHasCustomRect = false;
            out->pendingHasCustomRect = false;
            out->hwCursorActive = false;
            out->hwCursorVisible = false;
            out->cursorCommitPending = false;
            out->cursorFbId = 0;
            out->cursorHotspotX = 0;
            out->cursorHotspotY = 0;
            out->lastCursorContentSerial = 0;
            if (out->stagedOverlayFenceFd >= 0) {
                ::close(out->stagedOverlayFenceFd);
                out->stagedOverlayFenceFd = -1;
            }
            out->overlayStaged = false;
            out->stagedOverlayPlaneId = 0;
            out->stagedOverlayFbId = 0;
            out->stagedOverlayFbKey = 0;
            out->overlayActive = false;
            out->activeOverlayPlaneId = 0;
            out->activeOverlayFbId = 0;
            out->currentOverlayFbKey = 0;
            out->pendingOverlayFbKey = 0;
            out->fullModesetRequired = true;
            releasedAnyInactive = true;
        } else {
            if (st.updateCursor) {
                out->cursorCommitPending = false;
            }
            if (st.updateOverlay) {
                if (st.overlayEnabled && st.overlayFbId != 0) {
                    out->overlayActive = true;
                    out->activeOverlayPlaneId = st.overlayPlaneId;
                    out->activeOverlayFbId = st.overlayFbId;
                } else {
                    out->overlayActive = false;
                    out->activeOverlayPlaneId = 0;
                    out->activeOverlayFbId = 0;
                }
            }
            if (st.primaryFbId != 0) {
                out->currentFbId = st.primaryFbId;
                out->currentHasCustomRect = st.hasCustomPrimaryRect;
                if (st.hasCustomPrimaryRect) {
                    out->currentCrtcX = st.primaryCrtcX;
                    out->currentCrtcY = st.primaryCrtcY;
                    out->currentCrtcW = st.primaryCrtcW;
                    out->currentCrtcH = st.primaryCrtcH;
                    out->currentSrcX16 = st.primarySrcX16;
                    out->currentSrcY16 = st.primarySrcY16;
                    out->currentSrcW16 = st.primarySrcW16;
                    out->currentSrcH16 = st.primarySrcH16;
                }
                // A commit without a mode does not take the place of a modeset that is still due.
                if (st.fullModesetRequired || st.hasMode) {
                    out->fullModesetRequired = false;
                    out->isPictureLost = false;
                    out->clearLinkStatus = false;
                }
            } else if (st.hasMode) {
                // Mode changed without a matching-size FB yet: keep fullModesetRequired for the next frame.
                out->currentFbId = 0;
                out->currentFbKey = 0;
                out->currentHasCustomRect = false;
                out->pendingHasCustomRect = false;
                out->fullModesetRequired = true;
                releasedAnyInactive = true;
            }
        }
    }

    if (releasedAnyInactive) {
        releaseRetiredFramebuffers();
    }
    if (needsModeset) {
        m_scanoutConfigCache.clear();
    }

    return true;
}

bool KmsDevice::applyOutputConfiguration(const std::vector<OutputConfigProposal>& proposals, bool commit)
{
    if (!m_initialized || proposals.empty()) {
        return true;
    }

    std::vector<KmsStagedOutputState> staged;
    staged.reserve(proposals.size());
    std::vector<std::pair<std::uint32_t, KmsDumbBuffer>> blackBuffers;
    // Whatever the list holds at the end is not on a screen.
    struct BlackBufferGuard
    {
        IKmsOps& ops;
        int drmFd;
        std::vector<std::pair<std::uint32_t, KmsDumbBuffer>>& buffers;
        ~BlackBufferGuard()
        {
            for (auto& [connectorId, buffer] : buffers) {
                if (buffer.handle != 0 || buffer.fbId != 0) {
                    ops.destroyDumbBuffer(drmFd, buffer);
                }
            }
        }
    } const blackBufferGuard{*m_ops, m_drmFd, blackBuffers};
    std::vector<std::uint32_t> hdrWithNextFrame;

    for (const OutputConfigProposal& prop : proposals) {
        const KmsOutput* const out = findOutputById(prop.output);
        if (!out) {
            return false;
        }
        const KmsConnectorInfo* const conn = findConnector(out->connectorId);
        if (!conn) {
            return false;
        }

        KmsStagedOutputState st;
        st.connectorId = out->connectorId;
        st.crtcId = out->crtcId;
        st.primaryPlaneId = out->primaryPlaneId;
        st.cursorPlaneId = out->cursorPlaneId;
        st.enabled = prop.enabled;
        // Keep powerOn independent of enabled so disable-then-enable restores ACTIVE=1.
        st.powerOn = out->powerOn;
        st.adaptiveSync = prop.hasAdaptiveSync ? prop.adaptiveSync : out->desiredAdaptiveSync;
        st.fullModesetRequired = true;
        st.clearLinkStatus = out->clearLinkStatus;
        // A refusal of HDR must not keep an output dark. The compositor sends HDR after the output is on.
        const bool wantsHdr = out->desiredHdrEnabled && (out->enabled || !prop.enabled);
        // An HDR change that waits for a frame goes on waiting. A refusal of it must not refuse the modes of all
        // outputs, and only a frame has the way back to SDR.
        const bool isHdrLater = wantsHdr && prop.enabled && out->hdrUpdatePending;
        // The same goes for the HDR that a waking output had before. Its next frame brings it back.
        const bool isDark = wantsHdr && prop.enabled && out->hdrEnabled && out->isPictureLost;
        if (conn->hasMaxBpc) {
            st.setMaxBpc = true;
            // The last HDR frame had 10 bits, and a slow link can refuse them too.
            const bool isWithoutPicture = !out->enabled || out->isPictureLost;
            std::uint64_t bpc = computeMaxBpcForFormat(
                isWithoutPicture ? DRM_FORMAT_XRGB8888 : out->currentScanoutFormat, conn->minBpc, conn->maxBpc);
            if (wantsHdr && !isWithoutPicture && (!isHdrLater || out->hdrEnabled) && conn->maxBpc >= 10) {
                bpc = std::max<std::uint64_t>(bpc, 10);
            }
            st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
        }
        if (isDark) {
            st.hasHdrUpdate = true;
            st.hdrEnabled = false;
            hdrWithNextFrame.push_back(st.connectorId);
        } else if (!isHdrLater && (out->hdrUpdatePending || wantsHdr != out->desiredHdrEnabled)) {
            st.hasHdrUpdate = true;
            st.hdrEnabled = wantsHdr;
            st.hdrDescription = out->desiredHdrDescription;
        }
        if (out->overlayActive || out->overlayStaged) {
            st.updateOverlay = true;
            st.overlayEnabled = false;
            st.overlayPlaneId = out->activeOverlayPlaneId;
            st.disableOverlayPlaneIds = out->overlayPlaneIds;
        }

        if (prop.enabled) {
            if (prop.hasMode) {
                const KmsMode* const matched = findMatchingMode(*conn, prop.width, prop.height, prop.refreshMilliHz);
                if (!matched) {
                    return false;
                }
                st.mode = *matched;
                st.hasMode = true;
            } else if (out->currentMode.width > 0 && out->currentMode.height > 0) {
                st.mode = out->currentMode;
                st.hasMode = true;
            }

            const std::int32_t targetW = st.hasMode ? st.mode.width : out->currentMode.width;
            const std::int32_t targetH = st.hasMode ? st.mode.height : out->currentMode.height;
            if (out->currentFbId != 0 && out->currentFbId != out->blackBuffer.fbId) {
                if (out->currentHasCustomRect && targetW == out->committedMode.width
                    && targetH == out->committedMode.height) {
                    // The frame of a client can have another size than the mode. It stays, because nothing repaints an
                    // output that does not change.
                    st.primaryFbId = out->currentFbId;
                    applyCurrentPrimaryRectToStaged(*out, st);
                } else if (const auto [fbW, fbH] = framebufferSize(*out, out->currentFbId);
                           fbW == targetW && fbH == targetH) {
                    st.primaryFbId = out->currentFbId;
                    st.primaryFbWidth = fbW;
                    st.primaryFbHeight = fbH;
                }
            }
            if (st.primaryFbId == 0 && st.hasMode && out->powerOn) {
                // Drivers reject ACTIVE=1 without an FB that covers the mode, so an output with no such frame is black.
                KmsDumbBuffer& black = blackBuffers.emplace_back(st.connectorId, KmsDumbBuffer{}).second;
                if (!m_ops->createDumbBuffer(m_drmFd, static_cast<std::uint32_t>(st.mode.width),
                                             static_cast<std::uint32_t>(st.mode.height), DRM_FORMAT_XRGB8888, black)) {
                    return false;
                }
                st.primaryFbId = black.fbId;
                st.primaryFbWidth = st.mode.width;
                st.primaryFbHeight = st.mode.height;
            }
        }
        staged.push_back(std::move(st));
    }

    // Validate and commit all proposed connectors together in one atomic request.
    if (!testOrCommitStaged(staged, commit, /*nonblockingPageFlip=*/false, nullptr)) {
        return false;
    }
    if (commit) {
        // The old buffer goes after the commit, because the screen shows it until then.
        for (auto& [connectorId, buffer] : blackBuffers) {
            if (KmsOutput* const out = findOutputByConnector(connectorId)) {
                std::swap(out->blackBuffer, buffer);
                out->currentFbKey = 0;
                out->currentOverlayFbKey = 0;
                // The flip of an older frame can still complete, but that frame is not on the screen any more.
                out->pendingFbKey = 0;
                out->pendingOverlayFbKey = 0;
                if (out->pendingFlipKind != KmsPendingFlipKind::CursorOnly) {
                    out->pendingFlipKind = KmsPendingFlipKind::None;
                }
            }
        }
        releaseRetiredFramebuffers();
        for (const std::uint32_t connectorId : hdrWithNextFrame) {
            if (KmsOutput* const out = findOutputByConnector(connectorId)) {
                out->desiredHdrEnabled = true;
                out->hdrUpdatePending = true;
            }
        }
        for (const OutputConfigProposal& prop : proposals) {
            // A flip that completes later must not bring back the rectangle from before the commit.
            if (KmsOutput* const out = findOutputById(prop.output)) {
                out->pendingHasCustomRect = out->currentHasCustomRect;
            }
            clearOverlayPlanes(prop.output);
        }
    }
    return true;
}

std::vector<KmsDevice::OutputConfig> KmsDevice::outputConfigs(const std::vector<OutputConfigProposal>& proposals) const
{
    std::vector<OutputConfig> configs;
    configs.reserve(proposals.size());
    for (const OutputConfigProposal& prop : proposals) {
        if (const KmsOutput* const out = findOutputById(prop.output)) {
            configs.push_back(OutputConfig{prop.output, out->enabled, out->desiredAdaptiveSync, out->currentMode});
        }
    }
    return configs;
}

bool KmsDevice::restoreOutputConfigs(const std::vector<OutputConfig>& configs)
{
    std::vector<OutputConfigProposal> proposals;
    std::vector<std::pair<OutputId, KmsMode>> failedModes;
    proposals.reserve(configs.size());
    failedModes.reserve(configs.size());
    for (const OutputConfig& config : configs) {
        KmsOutput* const out = findOutputById(config.output);
        if (!out) {
            continue;
        }
        // A proposal with no mode takes the current one, which can be a mode that the connector does not list.
        failedModes.emplace_back(config.output, std::exchange(out->currentMode, config.mode));
        OutputConfigProposal prop;
        prop.output = config.output;
        prop.enabled = config.enabled;
        prop.hasAdaptiveSync = true;
        prop.adaptiveSync = config.adaptiveSync;
        proposals.push_back(prop);
    }
    if (applyOutputConfiguration(proposals, /*commit=*/true)) {
        return true;
    }
    for (const auto& [id, mode] : failedModes) {
        if (KmsOutput* const out = findOutputById(id)) {
            out->currentMode = mode;
        }
    }
    return false;
}

std::pair<std::int32_t, std::int32_t> KmsDevice::framebufferSize(const KmsOutput& out,
                                                                 std::uint32_t fbId) const noexcept
{
    if (const KmsFbRecord* const record = findFramebufferById(out.outputId, fbId)) {
        return {record->width, record->height};
    }
    for (const KmsDumbBuffer& buffer : out.shmFallbackBuffers) {
        if (buffer.fbId == fbId) {
            return {static_cast<std::int32_t>(buffer.width), static_cast<std::int32_t>(buffer.height)};
        }
    }
    return {0, 0};
}

KmsStagedOutputState KmsDevice::buildPowerOffStagedState(const KmsOutput& out, bool detachConnector) const noexcept
{
    KmsStagedOutputState st;
    st.connectorId = out.connectorId;
    st.crtcId = out.crtcId;
    st.primaryPlaneId = out.primaryPlaneId;
    st.cursorPlaneId = out.cursorPlaneId;
    st.enabled = out.enabled;
    st.powerOn = false;
    st.adaptiveSync = out.desiredAdaptiveSync;
    st.fullModesetRequired = true;
    st.detachConnectorOnPowerOff = detachConnector;
    return st;
}

bool KmsDevice::setOutputPowerMode(OutputId outputId, bool powerOn)
{
    KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }

    if (!powerOn) {
        if (!out->powerOn) {
            return true;
        }
        if (!m_sessionActive || !out->enabled) {
            out->powerOn = false;
            out->pendingPowerOff = false;
            out->fullModesetRequired = true;
            out->isPictureLost = true;
            clearOverlayPlanes(outputId);
            disableHardwareCursorPlane(*out);
            out->currentFbId = 0;
            out->currentFbKey = 0;
            out->currentHasCustomRect = false;
            m_scanoutConfigCache.clear();
            releaseRetiredFramebuffers();
            return true;
        }
        const bool canKeepRouting = (out->activeModeBlobId != 0 && !out->fullModesetRequired);
        const KmsStagedOutputState st = buildPowerOffStagedState(*out, /*detachConnector=*/false);
        if (out->flipPending) {
            // Validate with TEST_ONLY without colliding (-EBUSY) with the in-flight page flip.
            // Commit ACTIVE=0 as soon as drainPageFlips() completes the pending flip.
            bool testOk = testOrCommitStaged({st}, /*commit=*/false, /*nonblockingPageFlip=*/false, nullptr);
            if (!testOk && canKeepRouting) {
                const KmsStagedOutputState detachSt = buildPowerOffStagedState(*out, /*detachConnector=*/true);
                testOk = testOrCommitStaged({detachSt}, /*commit=*/false, /*nonblockingPageFlip=*/false, nullptr);
            }
            if (!testOk) {
                return false;
            }
            out->powerOn = false;
            out->pendingPowerOff = true;
            clearOverlayPlanes(outputId);
            disableHardwareCursorPlane(*out);
            m_scanoutConfigCache.clear();
            return true;
        }
        bool commitOk = testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
        if (!commitOk && canKeepRouting) {
            const KmsStagedOutputState detachSt = buildPowerOffStagedState(*out, /*detachConnector=*/true);
            commitOk = testOrCommitStaged({detachSt}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
        }
        if (!commitOk) {
            return false;
        }
        clearOverlayPlanes(outputId);
        return true;
    }

    if (out->pendingPowerOff) {
        out->pendingPowerOff = false;
        out->powerOn = true;
        m_scanoutConfigCache.clear();
        return true;
    }
    if (out->powerOn) {
        return true;
    }
    if (!m_sessionActive || !out->enabled) {
        out->powerOn = true;
        out->pendingPowerOff = false;
        out->fullModesetRequired = true;
        m_scanoutConfigCache.clear();
        return true;
    }

    const KmsConnectorInfo* const conn = findConnector(out->connectorId);
    const KmsCrtcInfo* const crtc = findCrtc(out->crtcId);
    const KmsPlaneInfo* const primary = findPlane(out->primaryPlaneId);
    if (!conn || !conn->connected || !crtc || !primary) {
        return false;
    }
    if (out->currentMode.width <= 0 || out->currentMode.height <= 0) {
        if (const KmsMode* const pref = selectPreferredMode(*conn)) {
            out->currentMode = *pref;
        } else {
            return false;
        }
    }
    if (conn->hasLinkStatus && conn->linkStatus == DRM_MODE_LINK_STATUS_BAD) {
        out->clearLinkStatus = true;
    }

    // Defer the wake modeset until the next rendered frame supplies a primary FB.
    // Real KMS drivers reject ACTIVE=1 when primary FB_ID is 0.
    out->powerOn = true;
    out->pendingPowerOff = false;
    out->fullModesetRequired = true;
    m_scanoutConfigCache.clear();
    return true;
}

bool KmsDevice::setOutputGammaLut(OutputId outputId, std::span<const std::uint16_t> red,
                                  std::span<const std::uint16_t> green, std::span<const std::uint16_t> blue)
{
    if (!supportsHardwareGamma(outputId)) {
        return true;
    }
    KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    const std::uint32_t expectedSize = hardwareGammaSize(outputId);
    if (!red.empty() && (red.size() != expectedSize || green.size() != expectedSize || blue.size() != expectedSize)) {
        return false;
    }

    std::vector<drm_color_lut> lut;
    if (!red.empty()) {
        lut.resize(red.size());
        for (std::size_t i = 0; i < red.size(); ++i) {
            lut[i].red = red[i];
            lut[i].green = green[i];
            lut[i].blue = blue[i];
            lut[i].reserved = 0;
        }
    }

    // Queue the LUT update when inactive, sleeping, flipping, or awaiting a modeset.
    // The next active modeset applies the LUT atomically.
    if (!m_sessionActive || !out->enabled || !out->powerOn || out->currentFbId == 0 || out->fullModesetRequired
        || out->flipPending) {
        out->hasPendingGammaOnResume = true;
        out->pendingGammaOnResume = std::move(lut);
        return true;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = out->currentFbId;
    st.primaryFbWidth = out->currentMode.width;
    st.primaryFbHeight = out->currentMode.height;
    applyCurrentPrimaryRectToStaged(*out, st);
    st.hasGammaUpdate = true;
    st.gammaLut = std::move(lut);
    return testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
}

std::uint32_t KmsDevice::ensureDmabufFramebuffer(OutputId outputId, const DmabufExportInfo& buffer)
{
    if (!m_initialized || !m_ops || m_drmFd < 0 || !outputId.isValid() || buffer.bufferKey == 0
        || buffer.planeCount == 0 || buffer.planeCount > 4 || buffer.width <= 0 || buffer.height <= 0) {
        return 0;
    }
    const FbCacheKey cacheKey{outputId, buffer.bufferKey};
    if (const auto it = m_fbCache.find(cacheKey); it != m_fbCache.end()) {
        return it->second.fbId;
    }

    std::array<std::uint32_t, 4> handles{0, 0, 0, 0};
    std::array<std::uint32_t, 4> pitches{0, 0, 0, 0};
    std::array<std::uint32_t, 4> offsets{0, 0, 0, 0};
    std::array<std::uint64_t, 4> modifiers{0, 0, 0, 0};

    std::vector<std::uint32_t> importedHandles;
    importedHandles.reserve(buffer.planeCount);

    for (std::uint32_t i = 0; i < buffer.planeCount; ++i) {
        std::uint32_t handle = 0;
        if (!m_ops->primeFdToHandle(m_drmFd, buffer.planes[i].fd, handle)) {
            for (const std::uint32_t h : importedHandles) {
                if (const auto rit = m_gemHandleRefCounts.find(h); rit != m_gemHandleRefCounts.end()) {
                    if (--rit->second == 0) {
                        m_gemHandleRefCounts.erase(rit);
                        (void)m_ops->closeBufferHandle(m_drmFd, h);
                    }
                }
            }
            return 0;
        }
        handles[i] = handle;
        pitches[i] = buffer.planes[i].stride;
        offsets[i] = buffer.planes[i].offset;
        modifiers[i] = buffer.modifier;
        ++m_gemHandleRefCounts[handle];
        importedHandles.push_back(handle);
    }

    const bool useModifiers = m_supportsAddFb2Modifiers && buffer.modifier != kDrmFormatModInvalid;
    std::uint32_t fbId = 0;
    if (!m_ops->addFb2(m_drmFd, static_cast<std::uint32_t>(buffer.width), static_cast<std::uint32_t>(buffer.height),
                       buffer.drmFormat, handles, pitches, offsets, modifiers, useModifiers, fbId)) {
        for (const std::uint32_t h : importedHandles) {
            if (const auto rit = m_gemHandleRefCounts.find(h); rit != m_gemHandleRefCounts.end()) {
                if (--rit->second == 0) {
                    m_gemHandleRefCounts.erase(rit);
                    (void)m_ops->closeBufferHandle(m_drmFd, h);
                }
            }
        }
        return 0;
    }

    KmsFbRecord rec;
    rec.outputId = outputId;
    rec.fbId = fbId;
    rec.bufferKey = buffer.bufferKey;
    rec.width = buffer.width;
    rec.height = buffer.height;
    rec.drmFormat = buffer.drmFormat;
    rec.modifier = buffer.modifier;
    rec.gemHandles = handles;
    rec.handleCount = buffer.planeCount;
    m_fbCache.emplace(cacheKey, rec);
    return fbId;
}

void KmsDevice::destroyFramebufferRecord(KmsFbRecord& rec)
{
    if (rec.fbId != 0 && m_ops && m_drmFd >= 0) {
        (void)m_ops->removeFb(m_drmFd, rec.fbId);
        rec.fbId = 0;
    }
    for (std::uint32_t i = 0; i < rec.handleCount && i < 4; ++i) {
        const std::uint32_t h = rec.gemHandles[i];
        if (h == 0) {
            continue;
        }
        if (const auto it = m_gemHandleRefCounts.find(h); it != m_gemHandleRefCounts.end()) {
            if (--it->second == 0) {
                m_gemHandleRefCounts.erase(it);
                if (m_ops && m_drmFd >= 0) {
                    (void)m_ops->closeBufferHandle(m_drmFd, h);
                }
            }
        }
        rec.gemHandles[i] = 0;
    }
    rec.handleCount = 0;
}

void KmsDevice::releaseRetiredFramebuffers()
{
    for (auto it = m_retiredFbs.begin(); it != m_retiredFbs.end();) {
        bool stillInUse = false;
        for (const KmsOutput& out : m_outputs) {
            if (out.outputId == it->outputId
                && (out.currentFbKey == it->bufferKey || out.pendingFbKey == it->bufferKey
                    || out.currentOverlayFbKey == it->bufferKey || out.pendingOverlayFbKey == it->bufferKey
                    || out.stagedOverlayFbKey == it->bufferKey
                    || (it->fbId != 0
                        && (out.currentFbId == it->fbId || out.activeOverlayFbId == it->fbId
                            || out.stagedOverlayFbId == it->fbId)))) {
                stillInUse = true;
                break;
            }
        }
        if (!stillInUse) {
            destroyFramebufferRecord(*it);
            it = m_retiredFbs.erase(it);
        } else {
            ++it;
        }
    }
    for (KmsOutput& out : m_outputs) {
        // With no current FB on an output that is on, the plane can still show the black buffer.
        const bool replaced = out.currentFbId != 0 && out.currentFbId != out.blackBuffer.fbId;
        if (out.blackBuffer.fbId != 0 && !out.flipPending && (replaced || !out.enabled || !out.powerOn)) {
            m_ops->destroyDumbBuffer(m_drmFd, out.blackBuffer);
        }
    }
}

void KmsDevice::retireBuffer(OutputId outputId, std::uint64_t bufferKey)
{
    const FbCacheKey cacheKey{outputId, bufferKey};
    const auto it = m_fbCache.find(cacheKey);
    if (it == m_fbCache.end()) {
        return;
    }
    // Move to the retired list so a future bufferKey reuse never resurrects a stale FB.
    m_retiredFbs.push_back(it->second);
    m_fbCache.erase(it);
    releaseRetiredFramebuffers();
}

bool KmsDevice::isBufferBusy(OutputId outputId, std::uint64_t bufferKey) const noexcept
{
    if (bufferKey == 0) {
        return false;
    }
    const KmsOutput* const out = findOutputById(outputId);
    if (!out) {
        return false;
    }
    return out->currentFbKey == bufferKey || out->pendingFbKey == bufferKey || out->currentOverlayFbKey == bufferKey
        || out->pendingOverlayFbKey == bufferKey || out->stagedOverlayFbKey == bufferKey;
}

bool KmsDevice::presentDmabufFrame(OutputId outputId, const DmabufExportInfo& buffer, int renderDoneSyncFd,
                                   const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip)
{
    auto closeFence = [&]() {
        if (renderDoneSyncFd >= 0) {
            ::close(renderDoneSyncFd);
            renderDoneSyncFd = -1;
        }
    };

    if (!m_initialized || !m_sessionActive) {
        clearOverlayPlanes(outputId);
        closeFence();
        return false;
    }
    KmsOutput* const out = findOutputById(outputId);
    if (!out || !out->enabled || !out->powerOn || out->flipPending) {
        if (out && !out->flipPending) {
            clearOverlayPlanes(outputId);
        }
        closeFence();
        return false;
    }
    const KmsConnectorInfo* const conn = findConnector(out->connectorId);
    const KmsPlaneInfo* const primary = findPlane(out->primaryPlaneId);
    if (!conn || !primary) {
        clearOverlayPlanes(outputId);
        closeFence();
        return false;
    }

    const std::uint32_t fbId = ensureDmabufFramebuffer(outputId, buffer);
    if (fbId == 0) {
        clearOverlayPlanes(outputId);
        closeFence();
        return false;
    }

    // When the primary plane lacks IN_FENCE_FD, wait for the render-done fence on CPU before flipping.
    int atomicInFence = -1;
    if (renderDoneSyncFd >= 0) {
        if (primary->props.inFenceFd != 0) {
            atomicInFence = renderDoneSyncFd;
        } else {
            (void)waitSyncFile(renderDoneSyncFd, 1000);
            closeFence();
        }
    }

    std::vector<drm_mode_rect> damageClips;
    if (primary->props.fbDamageClips != 0 && !damagePx.isEmpty()) {
        damageClips.reserve(damagePx.size());
        for (std::size_t i = 0; i < damagePx.size(); ++i) {
            const RectI& r = damagePx[i];
            if (r.isEmpty()) {
                continue;
            }
            drm_mode_rect clip{};
            clip.x1 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.x, 0, buffer.width));
            clip.y1 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.y, 0, buffer.height));
            clip.x2 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.right64(), 0, buffer.width));
            clip.y2 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.bottom64(), 0, buffer.height));
            if (clip.x2 > clip.x1 && clip.y2 > clip.y1) {
                damageClips.push_back(clip);
            }
        }
    }

    // Fast path: asynchronous tearing page flip when requested and safe under workspace#32 section 8.
    const bool asyncSafe = allowAsyncFlip && !out->currentHasCustomRect && buffer.drmFormat == out->currentScanoutFormat
        && buffer.width == out->currentMode.width && buffer.height == out->currentMode.height;
    if (asyncSafe && tryAsyncAtomicFlip(*out, fbId, atomicInFence, damageClips)) {
        closeFence();
        out->pendingFbKey = buffer.bufferKey;
        out->pendingHasCustomRect = false;
        out->pendingFlipKind = KmsPendingFlipKind::Dmabuf;
        out->flipPending = true;
        return true;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = fbId;
    st.primaryFbWidth = buffer.width;
    st.primaryFbHeight = buffer.height;
    st.primaryDrmFormat = buffer.drmFormat;
    st.inFenceFd = atomicInFence;
    st.fullModesetRequired = out->fullModesetRequired;
    st.clearLinkStatus = out->clearLinkStatus;
    if (out->fullModesetRequired && out->currentMode.width > 0 && out->currentMode.height > 0) {
        st.hasMode = true;
        st.mode = out->currentMode;
    }
    if ((out->fullModesetRequired || out->hdrUpdatePending) && conn->hasMaxBpc) {
        st.setMaxBpc = true;
        std::uint64_t bpc = computeMaxBpcForFormat(buffer.drmFormat, conn->minBpc, conn->maxBpc);
        if (out->desiredHdrEnabled && conn->maxBpc >= 10) {
            bpc = std::max<std::uint64_t>(bpc, 10);
        }
        st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
    }
    if (out->hdrUpdatePending) {
        st.hasHdrUpdate = true;
        st.hdrEnabled = out->desiredHdrEnabled;
        st.hdrDescription = out->desiredHdrDescription;
    }
    if (out->hasPendingGammaOnResume) {
        st.hasGammaUpdate = true;
        st.gammaLut = out->pendingGammaOnResume;
    }

    int overlayInFence = -1;
    std::uint64_t stagedOvFbKey = 0;
    if (out->overlayStaged && out->stagedOverlayPlaneId != 0 && out->stagedOverlayFbId != 0) {
        if (out->stagedOverlayFenceFd >= 0) {
            const KmsPlaneInfo* const ovPlane = findPlane(out->stagedOverlayPlaneId);
            if (ovPlane && ovPlane->props.inFenceFd != 0) {
                overlayInFence = out->stagedOverlayFenceFd;
            } else {
                (void)waitSyncFile(out->stagedOverlayFenceFd, 1000);
                ::close(out->stagedOverlayFenceFd);
            }
            out->stagedOverlayFenceFd = -1;
        }
        st.updateOverlay = true;
        st.overlayPlaneId = out->stagedOverlayPlaneId;
        st.overlayEnabled = true;
        st.overlayFbId = out->stagedOverlayFbId;
        st.overlayCrtcX = out->stagedOverlay.crtcX;
        st.overlayCrtcY = out->stagedOverlay.crtcY;
        st.overlayCrtcW = out->stagedOverlay.crtcW;
        st.overlayCrtcH = out->stagedOverlay.crtcH;
        st.overlaySrcX16 = out->stagedOverlay.srcX16;
        st.overlaySrcY16 = out->stagedOverlay.srcY16;
        st.overlaySrcW16 = out->stagedOverlay.srcW16;
        st.overlaySrcH16 = out->stagedOverlay.srcH16;
        st.overlayInFenceFd = overlayInFence;
        st.overlayYuvCoefficients = out->stagedOverlay.yuvCoefficients;
        st.overlayColorRange = out->stagedOverlay.colorRange;
        st.overlayZpos = out->stagedOverlay.zpos;
        st.disableOverlayPlaneIds = out->overlayPlaneIds;
        stagedOvFbKey = out->stagedOverlayFbKey;
        out->overlayStaged = false;
        out->stagedOverlayPlaneId = 0;
        out->stagedOverlayFbId = 0;
        out->stagedOverlayFbKey = 0;
    } else if (out->overlayActive) {
        st.updateOverlay = true;
        st.overlayEnabled = false;
        st.overlayPlaneId = out->activeOverlayPlaneId;
        st.disableOverlayPlaneIds = out->overlayPlaneIds;
    }

    applyCurrentCursorToStaged(*out, st);
    st.damageClips = std::move(damageClips);

    const bool ok = testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/true, flipUserData(*out));
    if (!ok) {
        giveUpRefusedHdr(*out, st);
    }
    closeFence();
    if (overlayInFence >= 0) {
        ::close(overlayInFence);
    }
    if (!ok) {
        return false;
    }

    out->currentScanoutFormat = buffer.drmFormat;
    out->pendingFbKey = buffer.bufferKey;
    out->pendingOverlayFbKey = stagedOvFbKey;
    out->pendingHasCustomRect = false;
    out->pendingFlipKind = KmsPendingFlipKind::Dmabuf;
    out->pendingWasAsyncFlip = false;
    out->flipPending = true;
    out->cursorCommitPending = false;
    return true;
}

bool KmsDevice::primaryPlaneSupportsFormat(const KmsPlaneInfo& plane, std::uint32_t drmFormat,
                                           std::uint64_t modifier) const noexcept
{
    if (plane.formats.empty()) {
        return true;
    }
    for (const DrmFormatModifier& fm : plane.formats) {
        if (fm.drmFormat != drmFormat) {
            continue;
        }
        if (modifier == kDrmFormatModInvalid || fm.modifier == kDrmFormatModInvalid || fm.modifier == modifier) {
            return true;
        }
    }
    return false;
}

void KmsDevice::applyCurrentPrimaryRectToStaged(const KmsOutput& out, KmsStagedOutputState& st) const noexcept
{
    if (!out.currentHasCustomRect) {
        return;
    }
    st.hasCustomPrimaryRect = true;
    st.primaryCrtcX = out.currentCrtcX;
    st.primaryCrtcY = out.currentCrtcY;
    st.primaryCrtcW = out.currentCrtcW;
    st.primaryCrtcH = out.currentCrtcH;
    st.primarySrcX16 = out.currentSrcX16;
    st.primarySrcY16 = out.currentSrcY16;
    st.primarySrcW16 = out.currentSrcW16;
    st.primarySrcH16 = out.currentSrcH16;
}

void KmsDevice::applyCurrentCursorToStaged(const KmsOutput& out, KmsStagedOutputState& st) const noexcept
{
    st.updateCursor = true;
    if (out.hwCursorActive && out.hwCursorVisible && out.cursorFbId != 0) {
        st.cursorEnabled = true;
        st.cursorFbId = out.cursorFbId;
        st.cursorX = out.cursorX;
        st.cursorY = out.cursorY;
        st.cursorW = m_cursorWidth;
        st.cursorH = m_cursorHeight;
        st.cursorHotspotX = out.cursorHotspotX;
        st.cursorHotspotY = out.cursorHotspotY;
    } else {
        st.cursorEnabled = false;
        st.cursorHotspotX = 0;
        st.cursorHotspotY = 0;
    }
}

bool KmsDevice::testDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer)
{
    if (!m_initialized || !m_sessionActive || buffer.dmabuf.bufferKey == 0 || buffer.dmabuf.width <= 0
        || buffer.dmabuf.height <= 0 || buffer.crtcW <= 0 || buffer.crtcH <= 0 || buffer.srcW16 == 0
        || buffer.srcH16 == 0) {
        return false;
    }
    if (buffer.bufferTransform != buffer.outputTransform) {
        return false;
    }
    const KmsOutput* const out = findOutputById(outputId);
    if (!out || !out->enabled || !out->powerOn || out->flipPending) {
        return false;
    }
    if (buffer.crtcX < 0 || buffer.crtcY < 0
        || static_cast<std::int64_t>(buffer.crtcX) + buffer.crtcW > out->currentMode.width
        || static_cast<std::int64_t>(buffer.crtcY) + buffer.crtcH > out->currentMode.height) {
        return false;
    }
    const KmsConnectorInfo* const conn = findConnector(out->connectorId);
    const KmsPlaneInfo* const primary = findPlane(out->primaryPlaneId);
    if (!conn || !primary || !primaryPlaneSupportsFormat(*primary, buffer.dmabuf.drmFormat, buffer.dmabuf.modifier)) {
        return false;
    }

    const bool cursorActive = (out->hwCursorActive && out->hwCursorVisible && out->cursorFbId != 0);
    const ScanoutConfigKey cacheKey{
        outputId,
        buffer.dmabuf.drmFormat,
        buffer.dmabuf.modifier,
        buffer.dmabuf.width,
        buffer.dmabuf.height,
        buffer.crtcX,
        buffer.crtcY,
        buffer.crtcW,
        buffer.crtcH,
        buffer.srcX16,
        buffer.srcY16,
        buffer.srcW16,
        buffer.srcH16,
        out->fullModesetRequired,
        out->desiredAdaptiveSync,
        cursorActive,
        out->hasPendingGammaOnResume,
        out->overlayActive || out->overlayStaged,
        out->hdrUpdatePending,
        buffer.yuvCoefficients,
        buffer.colorRange,
    };
    if (const auto it = m_scanoutConfigCache.find(cacheKey); it != m_scanoutConfigCache.end()) {
        if (!it->second) {
            return false;
        }
        return ensureDmabufFramebuffer(outputId, buffer.dmabuf) != 0;
    }

    const FbCacheKey fbKey{outputId, buffer.dmabuf.bufferKey};
    const bool alreadyCached = m_fbCache.contains(fbKey);
    const std::uint32_t fbId = ensureDmabufFramebuffer(outputId, buffer.dmabuf);
    if (fbId == 0) {
        return false;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = fbId;
    st.primaryFbWidth = buffer.dmabuf.width;
    st.primaryFbHeight = buffer.dmabuf.height;
    st.primaryDrmFormat = buffer.dmabuf.drmFormat;
    st.hasCustomPrimaryRect = true;
    st.primaryCrtcX = buffer.crtcX;
    st.primaryCrtcY = buffer.crtcY;
    st.primaryCrtcW = buffer.crtcW;
    st.primaryCrtcH = buffer.crtcH;
    st.primarySrcX16 = buffer.srcX16;
    st.primarySrcY16 = buffer.srcY16;
    st.primarySrcW16 = buffer.srcW16;
    st.primarySrcH16 = buffer.srcH16;
    st.primaryYuvCoefficients = buffer.yuvCoefficients;
    st.primaryColorRange = buffer.colorRange;
    st.fullModesetRequired = out->fullModesetRequired;
    st.clearLinkStatus = out->clearLinkStatus;
    if (out->fullModesetRequired && out->currentMode.width > 0 && out->currentMode.height > 0) {
        st.hasMode = true;
        st.mode = out->currentMode;
    }
    if ((out->fullModesetRequired || out->hdrUpdatePending) && conn->hasMaxBpc) {
        st.setMaxBpc = true;
        std::uint64_t bpc = computeMaxBpcForFormat(buffer.dmabuf.drmFormat, conn->minBpc, conn->maxBpc);
        if (out->desiredHdrEnabled && conn->maxBpc >= 10) {
            bpc = std::max<std::uint64_t>(bpc, 10);
        }
        st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
    }
    if (out->hdrUpdatePending) {
        st.hasHdrUpdate = true;
        st.hdrEnabled = out->desiredHdrEnabled;
        st.hdrDescription = out->desiredHdrDescription;
    }
    if (out->overlayActive || out->overlayStaged) {
        st.updateOverlay = true;
        st.overlayEnabled = false;
        st.overlayPlaneId = out->activeOverlayPlaneId;
        st.disableOverlayPlaneIds = out->overlayPlaneIds;
    }
    if (out->hasPendingGammaOnResume) {
        st.hasGammaUpdate = true;
        st.gammaLut = out->pendingGammaOnResume;
    }
    applyCurrentCursorToStaged(*out, st);

    ++m_scanoutTestOnlyCalls;
    const bool accepted = testOrCommitStaged({st}, /*commit=*/false, /*nonblockingPageFlip=*/false, nullptr);
    if (!accepted && !alreadyCached && !isBufferBusy(outputId, buffer.dmabuf.bufferKey)) {
        retireBuffer(outputId, buffer.dmabuf.bufferKey);
    }
    if (m_scanoutConfigCache.size() >= 256) {
        m_scanoutConfigCache.clear();
    }
    m_scanoutConfigCache[cacheKey] = accepted;
    return accepted;
}

bool KmsDevice::presentDirectScanout(OutputId outputId, const DirectScanoutBuffer& buffer, int acquireSyncFd,
                                     const OutputDamageRing::DamageList& damagePx, bool allowAsyncFlip)
{
    auto closeFence = [&]() {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
            acquireSyncFd = -1;
        }
    };

    if (!testDirectScanout(outputId, buffer)) {
        closeFence();
        return false;
    }

    KmsOutput* const out = findOutputById(outputId);
    const KmsConnectorInfo* const conn = out ? findConnector(out->connectorId) : nullptr;
    const KmsPlaneInfo* const primary = out ? findPlane(out->primaryPlaneId) : nullptr;
    if (!out || !conn || !primary) {
        closeFence();
        return false;
    }

    const std::uint32_t fbId = ensureDmabufFramebuffer(outputId, buffer.dmabuf);
    if (fbId == 0) {
        closeFence();
        return false;
    }

    int atomicInFence = -1;
    if (acquireSyncFd >= 0) {
        if (primary->props.inFenceFd != 0) {
            atomicInFence = acquireSyncFd;
        } else {
            (void)waitSyncFile(acquireSyncFd, 1000);
            closeFence();
        }
    }

    std::vector<drm_mode_rect> damageClips;
    if (primary->props.fbDamageClips != 0 && !damagePx.isEmpty()) {
        damageClips.reserve(damagePx.size());
        for (std::size_t i = 0; i < damagePx.size(); ++i) {
            const RectI& r = damagePx[i];
            if (r.isEmpty()) {
                continue;
            }
            drm_mode_rect clip{};
            clip.x1 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.x, 0, buffer.dmabuf.width));
            clip.y1 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.y, 0, buffer.dmabuf.height));
            clip.x2 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.right64(), 0, buffer.dmabuf.width));
            clip.y2 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.bottom64(), 0, buffer.dmabuf.height));
            if (clip.x2 > clip.x1 && clip.y2 > clip.y1) {
                damageClips.push_back(clip);
            }
        }
    }

    // Async direct scanout requires identical primary-plane geometry and pixel format as active scanout.
    const bool samePrimaryGeometry = out->currentHasCustomRect && out->currentCrtcX == buffer.crtcX
        && out->currentCrtcY == buffer.crtcY && out->currentCrtcW == buffer.crtcW && out->currentCrtcH == buffer.crtcH
        && out->currentSrcX16 == buffer.srcX16 && out->currentSrcY16 == buffer.srcY16
        && out->currentSrcW16 == buffer.srcW16 && out->currentSrcH16 == buffer.srcH16
        && buffer.dmabuf.drmFormat == out->currentScanoutFormat;
    if (allowAsyncFlip && samePrimaryGeometry && tryAsyncAtomicFlip(*out, fbId, atomicInFence, damageClips)) {
        closeFence();
        out->pendingFbKey = buffer.dmabuf.bufferKey;
        out->pendingHasCustomRect = true;
        out->pendingCrtcX = buffer.crtcX;
        out->pendingCrtcY = buffer.crtcY;
        out->pendingCrtcW = buffer.crtcW;
        out->pendingCrtcH = buffer.crtcH;
        out->pendingSrcX16 = buffer.srcX16;
        out->pendingSrcY16 = buffer.srcY16;
        out->pendingSrcW16 = buffer.srcW16;
        out->pendingSrcH16 = buffer.srcH16;
        out->pendingFlipKind = KmsPendingFlipKind::DirectScanout;
        out->flipPending = true;
        return true;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = fbId;
    st.primaryFbWidth = buffer.dmabuf.width;
    st.primaryFbHeight = buffer.dmabuf.height;
    st.primaryDrmFormat = buffer.dmabuf.drmFormat;
    st.hasCustomPrimaryRect = true;
    st.primaryCrtcX = buffer.crtcX;
    st.primaryCrtcY = buffer.crtcY;
    st.primaryCrtcW = buffer.crtcW;
    st.primaryCrtcH = buffer.crtcH;
    st.primarySrcX16 = buffer.srcX16;
    st.primarySrcY16 = buffer.srcY16;
    st.primarySrcW16 = buffer.srcW16;
    st.primarySrcH16 = buffer.srcH16;
    st.primaryYuvCoefficients = buffer.yuvCoefficients;
    st.primaryColorRange = buffer.colorRange;
    st.inFenceFd = atomicInFence;
    st.fullModesetRequired = out->fullModesetRequired;
    st.clearLinkStatus = out->clearLinkStatus;
    if (out->fullModesetRequired && out->currentMode.width > 0 && out->currentMode.height > 0) {
        st.hasMode = true;
        st.mode = out->currentMode;
    }
    if ((out->fullModesetRequired || out->hdrUpdatePending) && conn->hasMaxBpc) {
        st.setMaxBpc = true;
        std::uint64_t bpc = computeMaxBpcForFormat(buffer.dmabuf.drmFormat, conn->minBpc, conn->maxBpc);
        if (out->desiredHdrEnabled && conn->maxBpc >= 10) {
            bpc = std::max<std::uint64_t>(bpc, 10);
        }
        st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
    }
    if (out->hdrUpdatePending) {
        st.hasHdrUpdate = true;
        st.hdrEnabled = out->desiredHdrEnabled;
        st.hdrDescription = out->desiredHdrDescription;
    }
    if (out->overlayActive || out->overlayStaged) {
        st.updateOverlay = true;
        st.overlayEnabled = false;
        st.overlayPlaneId = out->activeOverlayPlaneId;
        st.disableOverlayPlaneIds = out->overlayPlaneIds;
    }
    if (out->hasPendingGammaOnResume) {
        st.hasGammaUpdate = true;
        st.gammaLut = out->pendingGammaOnResume;
    }
    applyCurrentCursorToStaged(*out, st);
    st.damageClips = std::move(damageClips);

    const bool cursorActive = (out->hwCursorActive && out->hwCursorVisible && out->cursorFbId != 0);
    const ScanoutConfigKey cacheKey{
        outputId,
        buffer.dmabuf.drmFormat,
        buffer.dmabuf.modifier,
        buffer.dmabuf.width,
        buffer.dmabuf.height,
        buffer.crtcX,
        buffer.crtcY,
        buffer.crtcW,
        buffer.crtcH,
        buffer.srcX16,
        buffer.srcY16,
        buffer.srcW16,
        buffer.srcH16,
        out->fullModesetRequired,
        out->desiredAdaptiveSync,
        cursorActive,
        out->hasPendingGammaOnResume,
        out->overlayActive || out->overlayStaged,
        out->hdrUpdatePending,
        buffer.yuvCoefficients,
        buffer.colorRange,
    };

    const bool ok = testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/true, flipUserData(*out));
    closeFence();
    if (!ok) {
        m_scanoutConfigCache.erase(cacheKey);
        return false;
    }
    if (out->overlayStaged) {
        clearOverlayPlanes(outputId);
    }

    out->currentScanoutFormat = buffer.dmabuf.drmFormat;
    out->pendingFbKey = buffer.dmabuf.bufferKey;
    out->pendingHasCustomRect = true;
    out->pendingCrtcX = buffer.crtcX;
    out->pendingCrtcY = buffer.crtcY;
    out->pendingCrtcW = buffer.crtcW;
    out->pendingCrtcH = buffer.crtcH;
    out->pendingSrcX16 = buffer.srcX16;
    out->pendingSrcY16 = buffer.srcY16;
    out->pendingSrcW16 = buffer.srcW16;
    out->pendingSrcH16 = buffer.srcH16;
    out->pendingFlipKind = KmsPendingFlipKind::DirectScanout;
    out->pendingWasAsyncFlip = false;
    out->flipPending = true;
    out->cursorCommitPending = false;
    return true;
}

bool KmsDevice::ensureShmFallbackBuffers(KmsOutput& out, std::uint32_t width, std::uint32_t height)
{
    for (KmsDumbBuffer& buf : out.shmFallbackBuffers) {
        if (buf.fbId != 0 && buf.width == width && buf.height == height && buf.mapped) {
            continue;
        }
        if (buf.handle != 0 || buf.fbId != 0) {
            m_ops->destroyDumbBuffer(m_drmFd, buf);
        }
        if (!m_ops->createDumbBuffer(m_drmFd, width, height, DRM_FORMAT_XRGB8888, buf)) {
            return false;
        }
    }
    return true;
}

bool KmsDevice::presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width,
                                std::int32_t height, std::int32_t strideBytes,
                                const OutputDamageRing::DamageList& damagePx)
{
    if (!m_initialized || !m_sessionActive || !rgbaPremul || width <= 0 || height <= 0
        || static_cast<std::int64_t>(strideBytes) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    KmsOutput* const out = findOutputById(outputId);
    if (!out || !out->enabled || !out->powerOn || out->flipPending) {
        return false;
    }
    if (!ensureShmFallbackBuffers(*out, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height))) {
        return false;
    }

    KmsDumbBuffer& dst = out->shmFallbackBuffers[out->shmFallbackSlot];
    out->shmFallbackSlot = (out->shmFallbackSlot + 1) % out->shmFallbackBuffers.size();

    // Convert RGBA8888 premultiplied to XRGB8888 (little-endian BGRA bytes).
    for (std::int32_t y = 0; y < height; ++y) {
        const std::uint8_t* const srow = rgbaPremul + static_cast<std::ptrdiff_t>(y) * strideBytes;
        std::uint8_t* const drow = dst.mapped + static_cast<std::ptrdiff_t>(y) * dst.pitch;
        for (std::int32_t x = 0; x < width; ++x) {
            drow[x * 4 + 0] = srow[x * 4 + 2];
            drow[x * 4 + 1] = srow[x * 4 + 1];
            drow[x * 4 + 2] = srow[x * 4 + 0];
            drow[x * 4 + 3] = 0xFFu;
        }
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = dst.fbId;
    st.primaryFbWidth = width;
    st.primaryFbHeight = height;
    st.primaryDrmFormat = DRM_FORMAT_XRGB8888;
    st.fullModesetRequired = out->fullModesetRequired;
    st.clearLinkStatus = out->clearLinkStatus;
    if (out->fullModesetRequired && out->currentMode.width > 0 && out->currentMode.height > 0) {
        st.hasMode = true;
        st.mode = out->currentMode;
    }
    if (const KmsConnectorInfo* const conn = findConnector(out->connectorId);
        (out->fullModesetRequired || out->hdrUpdatePending) && conn && conn->hasMaxBpc) {
        st.setMaxBpc = true;
        std::uint64_t bpc = computeMaxBpcForFormat(DRM_FORMAT_XRGB8888, conn->minBpc, conn->maxBpc);
        if (out->desiredHdrEnabled && conn->maxBpc >= 10) {
            bpc = std::max<std::uint64_t>(bpc, 10);
        }
        st.maxBpc = std::clamp(bpc, conn->minBpc > 0 ? conn->minBpc : 8, conn->maxBpc > 0 ? conn->maxBpc : bpc);
    }
    if (out->hdrUpdatePending) {
        st.hasHdrUpdate = true;
        st.hdrEnabled = out->desiredHdrEnabled;
        st.hdrDescription = out->desiredHdrDescription;
    }
    if (out->overlayActive || out->overlayStaged) {
        st.updateOverlay = true;
        st.overlayEnabled = false;
        st.overlayPlaneId = out->activeOverlayPlaneId;
        st.disableOverlayPlaneIds = out->overlayPlaneIds;
    }
    if (out->hasPendingGammaOnResume) {
        st.hasGammaUpdate = true;
        st.gammaLut = out->pendingGammaOnResume;
    }

    applyCurrentCursorToStaged(*out, st);

    if (const KmsPlaneInfo* const primary = findPlane(out->primaryPlaneId);
        primary && primary->props.fbDamageClips != 0 && !damagePx.isEmpty()) {
        for (std::size_t i = 0; i < damagePx.size(); ++i) {
            const RectI& r = damagePx[i];
            if (!r.isEmpty()) {
                drm_mode_rect clip{};
                clip.x1 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.x, 0, width));
                clip.y1 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.y, 0, height));
                clip.x2 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.right64(), 0, width));
                clip.y2 = static_cast<std::int32_t>(std::clamp<std::int64_t>(r.bottom64(), 0, height));
                if (clip.x2 > clip.x1 && clip.y2 > clip.y1) {
                    st.damageClips.push_back(clip);
                }
            }
        }
    }

    if (!testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/true, flipUserData(*out))) {
        giveUpRefusedHdr(*out, st);
        return false;
    }
    if (out->overlayStaged) {
        clearOverlayPlanes(outputId);
    }
    out->currentScanoutFormat = DRM_FORMAT_XRGB8888;
    out->pendingWasAsyncFlip = false;
    out->pendingFbKey = 0;
    out->pendingHasCustomRect = false;
    out->pendingFlipKind = KmsPendingFlipKind::ShmFallback;
    out->flipPending = true;
    out->cursorCommitPending = false;
    return true;
}

const KmsConnectorInfo* KmsDevice::findWritebackConnector(const KmsOutput& out) const noexcept
{
    if (out.pipeIndex >= 32) {
        return nullptr;
    }
    const std::uint32_t pipeBit = 1u << out.pipeIndex;
    for (const KmsConnectorInfo& conn : m_connectors) {
        if ((conn.isWriteback || conn.connectorType == DRM_MODE_CONNECTOR_WRITEBACK)
            && (conn.possibleCrtcsMask & pipeBit) != 0 && conn.props.crtcId != 0 && conn.props.writebackFbId != 0
            && conn.props.writebackOutFencePtr != 0) {
            return &conn;
        }
    }
    return nullptr;
}

bool KmsDevice::hasWritebackConnector(OutputId outputId) const noexcept
{
    if (!m_initialized) {
        return false;
    }
    const KmsOutput* const out = findOutputById(outputId);
    return out && findWritebackConnector(*out) != nullptr;
}

bool KmsDevice::captureWritebackFrame(OutputId outputId, std::vector<std::uint8_t>& outXrgb, std::int32_t& outWidth,
                                      std::int32_t& outHeight, int timeoutMs)
{
    outXrgb.clear();
    outWidth = 0;
    outHeight = 0;
    if (!m_initialized || !m_sessionActive || !m_ops || m_drmFd < 0) {
        return false;
    }
    const KmsOutput* const out = findOutputById(outputId);
    if (!out || !out->enabled || !out->powerOn || out->flipPending || out->currentFbId == 0 || out->fullModesetRequired
        || out->pipeIndex >= 32 || out->currentMode.width <= 0 || out->currentMode.height <= 0) {
        return false;
    }
    const KmsConnectorInfo* const wbConn = findWritebackConnector(*out);
    if (!wbConn) {
        return false;
    }

    const std::uint32_t w = static_cast<std::uint32_t>(out->currentMode.width);
    const std::uint32_t h = static_cast<std::uint32_t>(out->currentMode.height);
    KmsDumbBuffer wbBuf{};
    if (!m_ops->createDumbBuffer(m_drmFd, w, h, DRM_FORMAT_XRGB8888, wbBuf)) {
        return false;
    }
    const std::uint64_t rowBytes = static_cast<std::uint64_t>(w) * 4u;
    if (!wbBuf.mapped || wbBuf.fbId == 0 || wbBuf.pitch < rowBytes
        || wbBuf.size < static_cast<std::uint64_t>(wbBuf.pitch) * h) {
        m_ops->destroyDumbBuffer(m_drmFd, wbBuf);
        return false;
    }

    std::int32_t outFenceFd = -1;
    const std::uint64_t outFencePtr = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&outFenceFd));
    const std::array<AtomicPropUpdate, 3> captureUpdates{{
        {wbConn->connectorId, wbConn->props.crtcId, out->crtcId},
        {wbConn->connectorId, wbConn->props.writebackFbId, wbBuf.fbId},
        {wbConn->connectorId, wbConn->props.writebackOutFencePtr, outFencePtr},
    }};
    const int commitRc = m_ops->atomicCommit(m_drmFd, captureUpdates, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
    if (commitRc != 0) {
        if (outFenceFd >= 0) {
            ::close(outFenceFd);
        }
        m_ops->destroyDumbBuffer(m_drmFd, wbBuf);
        return false;
    }

    bool fenceOk = false;
    if (outFenceFd >= 0) {
        auto monotonicNowMs = []() noexcept -> std::int64_t {
            struct timespec ts{};
            if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
                return 0;
            }
            return static_cast<std::int64_t>(ts.tv_sec) * 1000LL + static_cast<std::int64_t>(ts.tv_nsec / 1'000'000L);
        };
        const std::int64_t deadlineMs = monotonicNowMs() + std::max(0, timeoutMs);
        while (true) {
            const std::int64_t remaining = deadlineMs - monotonicNowMs();
            const int waitMs = remaining > 0 ? static_cast<int>(std::min<std::int64_t>(remaining, 1000LL)) : 0;
            struct pollfd pfd{};
            pfd.fd = outFenceFd;
            pfd.events = POLLIN;
            const int prc = ::poll(&pfd, 1, waitMs);
            if (prc > 0) {
                fenceOk = (pfd.revents & POLLIN) != 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0;
                break;
            }
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (remaining <= 0) {
                break;
            }
        }
        ::close(outFenceFd);
        outFenceFd = -1;
    }

    const std::array<AtomicPropUpdate, 2> detachUpdates{{
        {wbConn->connectorId, wbConn->props.crtcId, 0},
        {wbConn->connectorId, wbConn->props.writebackFbId, 0},
    }};
    const int detachRc = m_ops->atomicCommit(m_drmFd, detachUpdates, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);

    const bool ok = fenceOk && (detachRc == 0);
    if (ok) {
        outXrgb.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
        for (std::uint32_t y = 0; y < h; ++y) {
            std::memcpy(outXrgb.data() + static_cast<std::size_t>(y) * rowBytes,
                        wbBuf.mapped + static_cast<std::size_t>(y) * wbBuf.pitch, static_cast<std::size_t>(rowBytes));
        }
        outWidth = out->currentMode.width;
        outHeight = out->currentMode.height;
    }

    m_ops->destroyDumbBuffer(m_drmFd, wbBuf);
    return ok;
}

bool KmsDevice::ensureCursorBuffers(KmsOutput& out)
{
    for (KmsDumbBuffer& buf : out.cursorBuffers) {
        if (buf.fbId != 0 && buf.width == m_cursorWidth && buf.height == m_cursorHeight && buf.mapped) {
            continue;
        }
        if (buf.handle != 0 || buf.fbId != 0) {
            m_ops->destroyDumbBuffer(m_drmFd, buf);
        }
        if (!m_ops->createDumbBuffer(m_drmFd, m_cursorWidth, m_cursorHeight, DRM_FORMAT_ARGB8888, buf)) {
            return false;
        }
    }
    return true;
}

void KmsDevice::disableHardwareCursorPlane(KmsOutput& out)
{
    const bool wasActive = out.hwCursorActive || out.hwCursorVisible || out.cursorFbId != 0;
    out.hwCursorActive = false;
    out.hwCursorVisible = false;
    out.cursorFbId = 0;
    out.cursorHotspotX = 0;
    out.cursorHotspotY = 0;
    out.lastCursorContentSerial = 0;
    if (wasActive) {
        out.cursorCommitPending = true;
    }
}

bool KmsDevice::updateHardwareCursor(OutputId outputId, const RectI& outputLogicalBounds, double outputScale,
                                     std::int32_t outputTransform, const SoftwareCursorState& cursor,
                                     const std::uint8_t* rgbaPremul, std::int32_t width, std::int32_t height,
                                     std::int32_t strideBytes, std::uint64_t contentSerial)
{
    KmsOutput* const out = findOutputById(outputId);
    if (!out || !m_initialized || !m_sessionActive || out->cursorPlaneId == 0 || !out->enabled || !out->powerOn) {
        if (out) {
            disableHardwareCursorPlane(*out);
        }
        return false;
    }

    // Non-identity output transform or fractional/scaled output falls back to software cursor.
    if (outputTransform != 0 || std::abs(outputScale - 1.0) > 1e-3) {
        disableHardwareCursorPlane(*out);
        return false;
    }

    if (!cursor.visible) {
        if (out->hwCursorActive && !out->hwCursorVisible && !out->cursorCommitPending) {
            return true;
        }
        if (out->hwCursorVisible || out->cursorFbId != 0) {
            out->hwCursorVisible = false;
            out->cursorFbId = 0;
            out->cursorCommitPending = true;
        }
        return out->hwCursorActive;
    }

    if (!rgbaPremul || width <= 0 || height <= 0 || static_cast<std::uint32_t>(width) > m_cursorWidth
        || static_cast<std::uint32_t>(height) > m_cursorHeight
        || static_cast<std::int64_t>(strideBytes) < static_cast<std::int64_t>(width) * 4) {
        disableHardwareCursorPlane(*out);
        return false;
    }

    // Check cursor plane supports ARGB8888.
    const KmsPlaneInfo* const cursorPlane = findPlane(out->cursorPlaneId);
    bool supportsArgb = false;
    if (cursorPlane) {
        for (const DrmFormatModifier& fm : cursorPlane->formats) {
            if (fm.drmFormat == DRM_FORMAT_ARGB8888) {
                supportsArgb = true;
                break;
            }
        }
    }
    if (!supportsArgb || !ensureCursorBuffers(*out)) {
        disableHardwareCursorPlane(*out);
        return false;
    }

    const RectI cursorRect{cursor.logicalX - cursor.hotspotX, cursor.logicalY - cursor.hotspotY, width, height};
    const bool onThisOutput = cursorRect.intersects(outputLogicalBounds);
    const std::int32_t relX = cursorRect.x - outputLogicalBounds.x;
    const std::int32_t relY = cursorRect.y - outputLogicalBounds.y;
    const std::int32_t maxHotX = std::max<std::int32_t>(0, static_cast<std::int32_t>(m_cursorWidth) - 1);
    const std::int32_t maxHotY = std::max<std::int32_t>(0, static_cast<std::int32_t>(m_cursorHeight) - 1);
    const std::int32_t hotX = std::clamp<std::int32_t>(cursor.hotspotX, 0, maxHotX);
    const std::int32_t hotY = std::clamp<std::int32_t>(cursor.hotspotY, 0, maxHotY);

    // Skip redundant validation when cursor state is unchanged and already committed.
    if (out->hwCursorActive && !out->cursorCommitPending && out->hwCursorVisible == onThisOutput
        && (!onThisOutput
            || (out->cursorX == relX && out->cursorY == relY && out->cursorHotspotX == hotX
                && out->cursorHotspotY == hotY && out->lastCursorContentSerial == contentSerial
                && out->cursorFbId != 0))) {
        return true;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = out->currentFbId;
    st.primaryFbWidth = out->currentMode.width;
    st.primaryFbHeight = out->currentMode.height;
    applyCurrentPrimaryRectToStaged(*out, st);
    st.fullModesetRequired = out->fullModesetRequired;
    if (out->fullModesetRequired && out->currentMode.width > 0 && out->currentMode.height > 0) {
        st.hasMode = true;
        st.mode = out->currentMode;
    }
    st.updateCursor = true;

    std::uint32_t chosenFbId = out->cursorFbId;
    if (onThisOutput) {
        const bool needUpload = (out->lastCursorContentSerial != contentSerial || out->cursorFbId == 0);
        if (needUpload) {
            KmsDumbBuffer& dst = out->cursorBuffers[out->cursorSlot];
            out->cursorSlot = (out->cursorSlot + 1) % out->cursorBuffers.size();
            std::memset(dst.mapped, 0, static_cast<std::size_t>(dst.size));
            for (std::int32_t y = 0; y < height; ++y) {
                const std::uint8_t* const srow = rgbaPremul + static_cast<std::ptrdiff_t>(y) * strideBytes;
                std::uint8_t* const drow = dst.mapped + static_cast<std::ptrdiff_t>(y) * dst.pitch;
                for (std::int32_t x = 0; x < width; ++x) {
                    // RGBA premul to ARGB8888 (little-endian BGRA bytes).
                    drow[x * 4 + 0] = srow[x * 4 + 2];
                    drow[x * 4 + 1] = srow[x * 4 + 1];
                    drow[x * 4 + 2] = srow[x * 4 + 0];
                    drow[x * 4 + 3] = srow[x * 4 + 3];
                }
            }
            chosenFbId = dst.fbId;
        }

        st.cursorEnabled = true;
        st.cursorFbId = chosenFbId;
        st.cursorX = relX;
        st.cursorY = relY;
        st.cursorW = m_cursorWidth;
        st.cursorH = m_cursorHeight;
        st.cursorHotspotX = hotX;
        st.cursorHotspotY = hotY;
    } else {
        st.cursorEnabled = false;
        st.cursorHotspotX = 0;
        st.cursorHotspotY = 0;
    }

    // Validate cursor plane with DRM_MODE_ATOMIC_TEST_ONLY. Fall back to software cursor on rejection.
    // The actual commit is coalesced into presentDmabufFrame() or flushPendingCursor().
    const bool accepted = testOrCommitStaged({st}, /*commit=*/false, /*nonblockingPageFlip=*/false, nullptr);
    if (!accepted) {
        disableHardwareCursorPlane(*out);
        return false;
    }

    const bool stateChanged = !out->hwCursorActive || out->hwCursorVisible != onThisOutput
        || out->cursorFbId != (st.cursorEnabled ? st.cursorFbId : 0) || out->cursorX != relX || out->cursorY != relY
        || (onThisOutput && (out->cursorHotspotX != hotX || out->cursorHotspotY != hotY));
    out->hwCursorActive = true;
    out->hwCursorVisible = onThisOutput;
    out->cursorFbId = st.cursorEnabled ? st.cursorFbId : 0;
    out->cursorX = relX;
    out->cursorY = relY;
    out->cursorHotspotX = onThisOutput ? hotX : 0;
    out->cursorHotspotY = onThisOutput ? hotY : 0;
    if (onThisOutput) {
        out->lastCursorContentSerial = contentSerial;
    }
    if (stateChanged) {
        out->cursorCommitPending = true;
    }
    return true;
}

void KmsDevice::flushPendingCursor(OutputId outputId)
{
    KmsOutput* const out = findOutputById(outputId);
    if (!out || !out->cursorCommitPending || !m_initialized || !m_sessionActive || out->cursorPlaneId == 0
        || !out->enabled || !out->powerOn || out->flipPending || out->currentFbId == 0) {
        return;
    }
    // This commit has no mode. The next frame does the modeset and brings the cursor too.
    if (out->fullModesetRequired) {
        return;
    }

    KmsStagedOutputState st;
    st.connectorId = out->connectorId;
    st.crtcId = out->crtcId;
    st.primaryPlaneId = out->primaryPlaneId;
    st.cursorPlaneId = out->cursorPlaneId;
    st.enabled = out->enabled;
    st.powerOn = out->powerOn;
    st.adaptiveSync = out->desiredAdaptiveSync;
    st.primaryFbId = out->currentFbId;
    st.primaryFbWidth = out->currentMode.width;
    st.primaryFbHeight = out->currentMode.height;
    applyCurrentPrimaryRectToStaged(*out, st);
    applyCurrentCursorToStaged(*out, st);

    if (testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/true, flipUserData(*out))) {
        out->cursorCommitPending = false;
        out->pendingWasAsyncFlip = false;
        out->pendingFbKey = 0;
        out->pendingFlipKind = KmsPendingFlipKind::CursorOnly;
        out->flipPending = true;
    }
}

bool KmsDevice::drainPageFlips(std::vector<KmsPageFlipEvent>& outFlips)
{
    outFlips.clear();
    if (!m_initialized || !m_ops || m_drmFd < 0) {
        return false;
    }
    if (!m_ops->handleDrmEvents(m_drmFd, outFlips)) {
        return false;
    }
    struct DeferredPowerOff
    {
        std::size_t flipIndex = 0;
        std::uint32_t connectorId = 0;
    };
    std::vector<DeferredPowerOff> deferredPowerOffs;
    for (std::size_t i = 0; i < outFlips.size(); ++i) {
        KmsPageFlipEvent& ev = outFlips[i];
        if (KmsOutput* const out = findOutputByFlip(ev)) {
            if (out->pendingFlipKind == KmsPendingFlipKind::DirectScanout) {
                ev.wasDirectScanout = true;
                out->currentFbKey = out->pendingFbKey;
                out->currentOverlayFbKey = 0;
                out->currentHasCustomRect = out->pendingHasCustomRect;
                out->currentCrtcX = out->pendingCrtcX;
                out->currentCrtcY = out->pendingCrtcY;
                out->currentCrtcW = out->pendingCrtcW;
                out->currentCrtcH = out->pendingCrtcH;
                out->currentSrcX16 = out->pendingSrcX16;
                out->currentSrcY16 = out->pendingSrcY16;
                out->currentSrcW16 = out->pendingSrcW16;
                out->currentSrcH16 = out->pendingSrcH16;
            } else if (out->pendingFlipKind == KmsPendingFlipKind::Dmabuf) {
                out->currentFbKey = out->pendingFbKey;
                out->currentOverlayFbKey = out->pendingOverlayFbKey;
                out->currentHasCustomRect = false;
            } else if (out->pendingFlipKind == KmsPendingFlipKind::ShmFallback) {
                out->currentFbKey = 0;
                out->currentOverlayFbKey = 0;
                out->currentHasCustomRect = false;
            } else if (out->pendingFlipKind == KmsPendingFlipKind::CursorOnly) {
                ev.wasCursorOnly = true;
            }
            ev.wasAsyncFlip = out->pendingWasAsyncFlip;
            out->pendingWasAsyncFlip = false;
            out->pendingFbKey = 0;
            out->pendingOverlayFbKey = 0;
            out->pendingHasCustomRect = false;
            out->pendingFlipKind = KmsPendingFlipKind::None;
            out->flipPending = false;
            if (out->pendingPowerOff) {
                out->pendingPowerOff = false;
                if (m_sessionActive && !out->powerOn) {
                    deferredPowerOffs.push_back(DeferredPowerOff{i, out->connectorId});
                }
            }
        }
    }
    for (const DeferredPowerOff& item : deferredPowerOffs) {
        if (KmsOutput* const out = findOutputByConnector(item.connectorId); out && m_sessionActive && !out->powerOn) {
            const KmsStagedOutputState st = buildPowerOffStagedState(*out, /*detachConnector=*/false);
            bool ok = testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
            if (!ok) {
                const KmsStagedOutputState detachSt = buildPowerOffStagedState(*out, /*detachConnector=*/true);
                ok = testOrCommitStaged({detachSt}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
            }
            if (ok) {
                outFlips[item.flipIndex].poweredOff = true;
            } else {
                out->powerOn = true;
                out->fullModesetRequired = true;
                m_scanoutConfigCache.clear();
                outFlips[item.flipIndex].powerOffFailed = true;
            }
        }
    }
    releaseRetiredFramebuffers();
    return true;
}

std::vector<KmsAssignment> KmsDevice::matchAroundLitCrtcs(std::vector<KmsConnectorInfo> connectors,
                                                          const std::vector<KmsCrtcInfo>& crtcs,
                                                          std::vector<KmsPlaneInfo> planes) const
{
    const auto maskOf = [&crtcs](std::uint32_t crtcId) {
        const auto it = std::ranges::find(crtcs, crtcId, &KmsCrtcInfo::crtcId);
        return it == crtcs.end() || it->pipeIndex >= 32 ? 0u : std::uint32_t{1} << it->pipeIndex;
    };
    std::uint32_t litMask = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> crtcOfConnector;
    for (const std::vector<KmsConnectorInfo>* const list : {&std::as_const(connectors), &m_goneConnectors}) {
        for (const KmsConnectorInfo& conn : *list) {
            const std::uint32_t crtcId = m_ops->connectorCrtc(m_drmFd, conn);
            if (const std::uint32_t mask = maskOf(crtcId); mask != 0) {
                litMask |= mask;
                crtcOfConnector.emplace(conn.connectorId, crtcId);
            }
        }
    }
    for (KmsConnectorInfo& conn : connectors) {
        if (const auto it = crtcOfConnector.find(conn.connectorId); it != crtcOfConnector.end()) {
            conn.currentCrtcId = it->second;
            conn.possibleCrtcsMask = maskOf(it->second);
        } else {
            conn.possibleCrtcsMask &= ~litMask;
        }
    }
    for (KmsPlaneInfo& plane : planes) {
        const std::uint32_t planeCrtcId = m_ops->planeCrtc(m_drmFd, plane.planeId);
        std::uint32_t mask = maskOf(planeCrtcId);
        for (KmsConnectorInfo& conn : connectors) {
            // The record of an output that moved during another session names other planes.
            const auto it = crtcOfConnector.find(conn.connectorId);
            if (it != crtcOfConnector.end() && it->second == planeCrtcId) {
                if (plane.type == KmsPlaneType::Primary) {
                    conn.currentPrimaryPlaneId = plane.planeId;
                } else if (plane.type == KmsPlaneType::Cursor) {
                    conn.currentCursorPlaneId = plane.planeId;
                }
            }
        }
        for (const KmsOutput& out : m_outputs) {
            const auto it = crtcOfConnector.find(out.connectorId);
            if (it != crtcOfConnector.end() && it->second == out.crtcId
                && (plane.planeId == out.primaryPlaneId || plane.planeId == out.cursorPlaneId)) {
                mask = maskOf(out.crtcId); // The cursor plane can be off now.
            }
        }
        if (mask != 0) {
            plane.possibleCrtcsMask = mask;
        }
    }
    return matchConnectorsToCrtcs(connectors, crtcs, planes);
}

bool KmsDevice::reprobeConnectors(KmsHotplugResult& outResult)
{
    outResult = KmsHotplugResult{};
    if (!m_initialized || !m_ops || m_drmFd < 0) {
        return false;
    }

    std::vector<KmsConnectorInfo> newConnectors;
    std::vector<KmsCrtcInfo> newCrtcs;
    std::vector<KmsPlaneInfo> newPlanes;
    if (!m_ops->probeResources(m_drmFd, newConnectors, newCrtcs, newPlanes)) {
        return false;
    }

    // Preserve current CRTC assignments on newConnectors so bipartite matching keeps them stable.
    for (KmsConnectorInfo& nc : newConnectors) {
        if (const KmsOutput* const oldOut = findOutputByConnector(nc.connectorId)) {
            nc.currentCrtcId = oldOut->crtcId;
            nc.currentPrimaryPlaneId = oldOut->primaryPlaneId;
            nc.currentCursorPlaneId = oldOut->cursorPlaneId;
            // One failed read of the EDID gives no identity. That is not another monitor.
            const KmsConnectorInfo* const before = findConnector(nc.connectorId);
            if (before && nc.make.empty() && nc.model.empty() && nc.serial.empty()) {
                nc.make = before->make;
                nc.model = before->model;
                nc.serial = before->serial;
            }
        }
        if (nc.connected && nc.hasLinkStatus && nc.linkStatus == DRM_MODE_LINK_STATUS_BAD) {
            outResult.badLinkConnectors.push_back(nc.connectorId);
        }
    }

    std::vector<KmsAssignment> newAssignments = matchConnectorsToCrtcs(newConnectors, newCrtcs, newPlanes);
    // The records of the outputs that stay, by what happens to them.
    std::unordered_set<std::uint32_t> keptConnIds;
    std::unordered_set<std::uint32_t> movedConnIds;
    std::unordered_set<std::uint32_t> newModesConnIds;
    const auto compareWithOutputs = [&] {
        keptConnIds.clear();
        movedConnIds.clear();
        newModesConnIds.clear();
        for (const KmsAssignment& asgn : newAssignments) {
            const KmsOutput* const out = findOutputByConnector(asgn.connectorId);
            const KmsConnectorInfo* const before = findConnector(asgn.connectorId);
            const auto now = std::ranges::find(newConnectors, asgn.connectorId, &KmsConnectorInfo::connectorId);
            if (!out || !before || now == newConnectors.end()) {
                continue;
            }
            if (before->make != now->make || before->model != now->model || before->serial != now->serial) {
                // Another monitor on the same connector is another output. The old one goes, and the new one comes.
                continue;
            }
            keptConnIds.insert(asgn.connectorId);
            if (asgn.crtcId != out->crtcId || asgn.primaryPlaneId != out->primaryPlaneId
                || (out->cursorPlaneId != 0 && asgn.cursorPlaneId != out->cursorPlaneId)) {
                movedConnIds.insert(asgn.connectorId);
            }
            if (!hasSameModes(*before, *now)) {
                newModesConnIds.insert(asgn.connectorId);
            }
        }
    };
    compareWithOutputs();

    // An output that goes, or that moves to another CRTC or plane, first goes off where it is now. Drivers refuse
    // two connectors on one CRTC, and a plane that goes from one CRTC to another while it is on. The moved output goes
    // on again with its next frame.
    const auto isOnCrtc = [this](const KmsOutput& out) {
        const KmsConnectorInfo* const conn = findConnector(out.connectorId);
        return conn && m_ops->connectorCrtc(m_drmFd, *conn) != 0;
    };
    std::vector<KmsStagedOutputState> leaving;
    std::unordered_map<std::uint32_t, bool> powerOfMoved;
    for (const KmsOutput& out : m_outputs) {
        if (!isOnCrtc(out)) {
            continue; // It is off. The kernel can also have forgotten a connector that a dock took away.
        }
        const bool stays = keptConnIds.contains(out.connectorId);
        if (stays && (!out.enabled || !movedConnIds.contains(out.connectorId))) {
            continue;
        }
        KmsStagedOutputState off = buildPowerOffStagedState(out, /*detachConnector=*/true);
        off.enabled = stays;
        leaving.push_back(off);
        if (stays) {
            powerOfMoved.emplace(out.connectorId, out.powerOn);
        }
    }
    const auto turnOff = [this](const std::vector<KmsStagedOutputState>& states) {
        return testOrCommitStaged(states, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
    };
    if (!m_sessionActive) {
        m_allPipesOffDue = m_allPipesOffDue || !leaving.empty();
    } else if (!leaving.empty() && !turnOff(leaving)) {
        for (const KmsStagedOutputState& off : leaving) {
            if (!turnOff({off})) {
                m_allPipesOffDue = true;
            }
        }
    }
    updateGoneConnectors(newConnectors);
    // Nothing can use a CRTC while its old routing stays, so each output starts again.
    std::vector<std::uint32_t> offCrtcs;
    if (m_sessionActive && m_allPipesOffDue) {
        offCrtcs = turnAllPipesOff(newConnectors);
    }
    // What did not go off stays where it is, with its frames and its pending flip. No other output shares its CRTC or
    // planes, so a monitor can stay without a CRTC until the next hotplug or resume.
    m_assignmentDue = m_sessionActive && m_allPipesOffDue;
    if (m_assignmentDue) {
        newAssignments = matchAroundLitCrtcs(newConnectors, newCrtcs, newPlanes);
        compareWithOutputs();
    }
    for (const auto& [connectorId, poweredOn] : powerOfMoved) {
        if (KmsOutput* const out = findOutputByConnector(connectorId)) {
            out->powerOn = poweredOn;
        }
    }

    // Remove the connectors that go and clean up their KMS resources.
    for (auto it = m_outputs.begin(); it != m_outputs.end();) {
        if (!keptConnIds.contains(it->connectorId)) {
            outResult.removedConnectors.push_back(it->connectorId);
            destroyOutputResources(*it);
            it = m_outputs.erase(it);
        } else {
            ++it;
        }
    }

    m_connectors = std::move(newConnectors);
    m_crtcs = std::move(newCrtcs);
    m_planes = std::move(newPlanes);

    for (const KmsAssignment& asgn : newAssignments) {
        const KmsConnectorInfo* const conn = findConnector(asgn.connectorId);
        if (!conn) {
            continue;
        }
        const bool isBadLink = conn->hasLinkStatus && conn->linkStatus == DRM_MODE_LINK_STATUS_BAD;
        if (KmsOutput* const existing = findOutputByConnector(asgn.connectorId)) {
            if (movedConnIds.contains(asgn.connectorId)) {
                if (existing->crtcId != asgn.crtcId) {
                    destroyCompositorBlob(existing->activeModeBlobId);
                    existing->activeModeBlobId = 0;
                }
                existing->flipOwner = ++m_lastFlipOwner;
                existing->crtcId = asgn.crtcId;
                existing->pipeIndex = asgn.pipeIndex;
                existing->primaryPlaneId = asgn.primaryPlaneId;
                existing->cursorPlaneId = asgn.cursorPlaneId;
                existing->overlayPlaneIds = asgn.overlayPlaneIds;
                existing->fullModesetRequired = true;
                existing->flipPending = false;
                existing->pendingWasAsyncFlip = false;
                existing->pendingFbKey = 0;
                existing->currentOverlayFbKey = 0;
                existing->pendingOverlayFbKey = 0;
                existing->overlayActive = false;
                existing->activeOverlayPlaneId = 0;
                existing->activeOverlayFbId = 0;
                if (existing->stagedOverlayFenceFd >= 0) {
                    ::close(existing->stagedOverlayFenceFd);
                    existing->stagedOverlayFenceFd = -1;
                }
                existing->overlayStaged = false;
                existing->stagedOverlayPlaneId = 0;
                existing->stagedOverlayFbId = 0;
                existing->stagedOverlayFbKey = 0;
                existing->pendingFlipKind = KmsPendingFlipKind::None;
                if (existing->pendingPowerOff) {
                    existing->pendingPowerOff = false;
                    if (m_sessionActive && !existing->powerOn) {
                        const KmsStagedOutputState powerOffSt =
                            buildPowerOffStagedState(*existing, /*detachConnector=*/false);
                        bool offOk =
                            testOrCommitStaged({powerOffSt}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
                        if (!offOk) {
                            const KmsStagedOutputState detachSt =
                                buildPowerOffStagedState(*existing, /*detachConnector=*/true);
                            offOk =
                                testOrCommitStaged({detachSt}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
                        }
                        if (!offOk) {
                            existing->powerOn = true;
                            existing->fullModesetRequired = true;
                            outResult.powerResetConnectors.push_back(asgn.connectorId);
                        }
                    }
                }
                outResult.reassignedConnectors.push_back(asgn.connectorId);
            } else {
                const auto planeInNew = [&](std::uint32_t pid) {
                    return pid != 0
                        && std::find(asgn.overlayPlaneIds.begin(), asgn.overlayPlaneIds.end(), pid)
                        != asgn.overlayPlaneIds.end();
                };
                if ((existing->activeOverlayPlaneId != 0 && !planeInNew(existing->activeOverlayPlaneId))
                    || (existing->stagedOverlayPlaneId != 0 && !planeInNew(existing->stagedOverlayPlaneId))) {
                    if (existing->stagedOverlayFenceFd >= 0) {
                        ::close(existing->stagedOverlayFenceFd);
                        existing->stagedOverlayFenceFd = -1;
                    }
                    existing->overlayStaged = false;
                    existing->stagedOverlayPlaneId = 0;
                    existing->stagedOverlayFbId = 0;
                    existing->stagedOverlayFbKey = 0;

                    bool disabledSync = false;
                    if (m_sessionActive && !existing->flipPending && existing->overlayActive
                        && existing->activeOverlayPlaneId != 0 && existing->currentFbId != 0) {
                        KmsStagedOutputState disableSt;
                        disableSt.connectorId = existing->connectorId;
                        disableSt.crtcId = existing->crtcId;
                        disableSt.primaryPlaneId = existing->primaryPlaneId;
                        disableSt.cursorPlaneId = existing->cursorPlaneId;
                        disableSt.enabled = existing->enabled;
                        disableSt.powerOn = existing->powerOn;
                        disableSt.adaptiveSync = existing->desiredAdaptiveSync;
                        disableSt.primaryFbId = existing->currentFbId;
                        disableSt.primaryFbWidth = existing->currentMode.width;
                        disableSt.primaryFbHeight = existing->currentMode.height;
                        applyCurrentPrimaryRectToStaged(*existing, disableSt);
                        disableSt.updateOverlay = true;
                        disableSt.overlayEnabled = false;
                        disableSt.overlayPlaneId = existing->activeOverlayPlaneId;
                        disableSt.disableOverlayPlaneIds = existing->overlayPlaneIds;
                        disabledSync =
                            testOrCommitStaged({disableSt}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
                    }
                    if (!existing->overlayActive || disabledSync) {
                        existing->overlayActive = false;
                        existing->activeOverlayPlaneId = 0;
                        existing->activeOverlayFbId = 0;
                        existing->currentOverlayFbKey = 0;
                        existing->pendingOverlayFbKey = 0;
                    } else {
                        // A page flip is in flight or the synchronous disable failed: force a full modeset
                        // and keep current/pending overlay FB keys pinned until the flip/modeset completes.
                        existing->fullModesetRequired = true;
                        outResult.reassignedConnectors.push_back(asgn.connectorId);
                    }
                }
                existing->overlayPlaneIds = asgn.overlayPlaneIds;
                if (existing->cursorPlaneId == 0) {
                    existing->cursorPlaneId = asgn.cursorPlaneId; // Another output gave it free.
                }
                if (std::ranges::contains(offCrtcs, existing->crtcId)) {
                    if (!existing->flipPending) {
                        existing->flipOwner = ++m_lastFlipOwner; // The event of an older flip can still come.
                    }
                    outResult.reassignedConnectors.push_back(asgn.connectorId);
                }
            }
            // The kernel drops the modes that a bad link cannot carry, so a mode that is still there can stay.
            const KmsMode* const same = findMatchingMode(
                *conn, existing->currentMode.width, existing->currentMode.height, existing->currentMode.refreshMilliHz);
            const bool keepsMode = same && isNearRefresh(same->refreshMilliHz, existing->currentMode.refreshMilliHz);
            const KmsMode* const newMode = keepsMode ? nullptr : selectPreferredMode(*conn);
            if (newMode) {
                existing->currentMode = *newMode;
                existing->fullModesetRequired = true;
            }
            if (isBadLink) {
                existing->clearLinkStatus = true;
                existing->fullModesetRequired = true;
                existing->isPictureLost = true;
            }
            const bool hasNewModes = newModesConnIds.contains(asgn.connectorId);
            if (newMode || isBadLink || hasNewModes) {
                outResult.modeChangedConnectors.push_back(asgn.connectorId);
            }
            if (hasNewModes) {
                outResult.newModesConnectors.push_back(asgn.connectorId);
            }
        } else {
            KmsOutput added;
            added.connectorId = asgn.connectorId;
            added.flipOwner = ++m_lastFlipOwner;
            added.crtcId = asgn.crtcId;
            added.pipeIndex = asgn.pipeIndex;
            added.primaryPlaneId = asgn.primaryPlaneId;
            added.cursorPlaneId = asgn.cursorPlaneId;
            added.overlayPlaneIds = asgn.overlayPlaneIds;
            added.enabled = true;
            added.powerOn = true;
            added.pendingPowerOff = false;
            added.fullModesetRequired = true;
            added.clearLinkStatus = isBadLink;
            if (const KmsMode* const pref = selectPreferredMode(*conn)) {
                added.currentMode = *pref;
            }
            m_outputs.push_back(std::move(added));
            outResult.addedConnectors.push_back(asgn.connectorId);
        }
    }

    m_scanoutConfigCache.clear();
    releaseRetiredFramebuffers();
    return true;
}

void KmsDevice::onSessionPaused()
{
    m_sessionActive = false;
    m_scanoutConfigCache.clear();
    // Stop commits and drop pending flips while keeping cached imports alive.
    for (KmsOutput& out : m_outputs) {
        out.flipPending = false;
        out.pendingPowerOff = false;
        out.pendingWasAsyncFlip = false;
        out.pendingFbKey = 0;
        out.pendingOverlayFbKey = 0;
        out.currentOverlayFbKey = 0;
        out.overlayActive = false;
        out.activeOverlayPlaneId = 0;
        out.activeOverlayFbId = 0;
        if (out.stagedOverlayFenceFd >= 0) {
            ::close(out.stagedOverlayFenceFd);
            out.stagedOverlayFenceFd = -1;
        }
        out.overlayStaged = false;
        out.stagedOverlayPlaneId = 0;
        out.stagedOverlayFbId = 0;
        out.stagedOverlayFbKey = 0;
        out.pendingHasCustomRect = false;
        out.pendingFlipKind = KmsPendingFlipKind::None;
    }
    releaseRetiredFramebuffers();
}

void KmsDevice::updateGoneConnectors(const std::vector<KmsConnectorInfo>& present)
{
    m_goneConnectors.insert(m_goneConnectors.end(), m_connectors.begin(), m_connectors.end());
    std::erase_if(m_goneConnectors, [&](const KmsConnectorInfo& conn) {
        return std::ranges::contains(present, conn.connectorId, &KmsConnectorInfo::connectorId)
            || m_ops->connectorCrtc(m_drmFd, conn) == 0;
    });
    m_allPipesOffDue = m_allPipesOffDue || !m_goneConnectors.empty();
}

std::vector<std::uint32_t> KmsDevice::turnAllPipesOff(const std::vector<KmsConnectorInfo>& present)
{
    struct Pipe
    {
        std::uint32_t crtcId = 0;
        std::vector<AtomicPropUpdate> updates;
    };
    std::vector<Pipe> pipes;
    for (const KmsCrtcInfo& crtc : m_crtcs) {
        pipes.push_back(Pipe{crtc.crtcId,
                             {AtomicPropUpdate{crtc.crtcId, crtc.props.active, 0},
                              AtomicPropUpdate{crtc.crtcId, crtc.props.modeId, 0}}});
    }
    const auto clearOnPipe = [&pipes](std::uint32_t crtcId, std::uint32_t objectId, std::uint32_t propId) {
        if (const auto pipe = std::ranges::find(pipes, crtcId, &Pipe::crtcId); pipe != pipes.end()) {
            pipe->updates.push_back(AtomicPropUpdate{objectId, propId, 0});
        }
    };
    for (const KmsPlaneInfo& plane : m_planes) {
        const std::uint32_t crtcId = m_ops->planeCrtc(m_drmFd, plane.planeId);
        clearOnPipe(crtcId, plane.planeId, plane.props.fbId);
        clearOnPipe(crtcId, plane.planeId, plane.props.crtcId);
    }
    // The request must name each connector that a CRTC has, and none that the kernel does not know any more.
    std::unordered_map<std::uint32_t, std::uint32_t> crtcOfConnector;
    for (const std::vector<KmsConnectorInfo>* const connectors : {&present, &std::as_const(m_goneConnectors)}) {
        for (const KmsConnectorInfo& conn : *connectors) {
            const std::uint32_t crtcId = m_ops->connectorCrtc(m_drmFd, conn);
            clearOnPipe(crtcId, conn.connectorId, conn.props.crtcId);
            if (crtcId != 0) {
                crtcOfConnector.emplace(conn.connectorId, crtcId);
            }
        }
    }
    const auto turnOff = [this](std::vector<AtomicPropUpdate> updates) {
        std::erase_if(updates, [](const AtomicPropUpdate& update) {
            return update.propId == 0;
        });
        return m_ops->atomicCommit(m_drmFd, updates, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr) == 0;
    };
    std::vector<AtomicPropUpdate> all;
    for (const Pipe& pipe : pipes) {
        all.insert(all.end(), pipe.updates.begin(), pipe.updates.end());
    }
    // Some hardware refuses several CRTCs in one request.
    const bool allOff = turnOff(std::move(all));
    std::vector<std::uint32_t> offCrtcs;
    for (const Pipe& pipe : pipes) {
        if (allOff || turnOff(pipe.updates)) {
            offCrtcs.push_back(pipe.crtcId);
        }
    }
    for (KmsOutput& out : m_outputs) {
        // An output that moved can still be on its old CRTC.
        const auto route = crtcOfConnector.find(out.connectorId);
        if (route != crtcOfConnector.end() && !std::ranges::contains(offCrtcs, route->second)) {
            continue; // Its picture and its buffers are still on the screen.
        }
        out.currentFbId = 0;
        out.currentFbKey = 0;
        out.currentHasCustomRect = false;
        out.fullModesetRequired = true;
        out.isPictureLost = true;
        out.hwCursorActive = false;
        out.hwCursorVisible = false;
        out.cursorCommitPending = false;
        out.cursorFbId = 0;
        destroyCompositorBlob(out.activeModeBlobId);
        out.activeModeBlobId = 0;
    }
    m_allPipesOffDue = offCrtcs.size() != pipes.size();
    m_scanoutConfigCache.clear();
    releaseRetiredFramebuffers();
    return offCrtcs;
}

void KmsDevice::onSessionResumed()
{
    m_sessionActive = true;
    std::vector<KmsStagedOutputState> powerOffStates;
    // Force a full modeset on active outputs after VT resume (workspace#32 section 2).
    // Commit ACTIVE=0 on disabled or DPMS-off outputs in case another VT enabled them.
    for (KmsOutput& out : m_outputs) {
        out.fullModesetRequired = true;
        out.isPictureLost = true;
        out.flipPending = false;
        out.pendingPowerOff = false;
        out.pendingWasAsyncFlip = false;
        out.pendingFbKey = 0;
        out.pendingFlipKind = KmsPendingFlipKind::None;
        out.lastCursorContentSerial = 0;
        if (!out.enabled || !out.powerOn) {
            powerOffStates.push_back(buildPowerOffStagedState(out, /*detachConnector=*/true));
        }
    }
    // Each output gets its own modeset with its next frame, so each one must work on its own. It does not when the
    // other session used a CRTC of ours for another connector, or a CRTC that we do not use.
    // When a monitor went away or moved in the meantime, the caller runs a hotplug after this (isHotplugDue()).
    bool routingWorks = powerOffStates.empty()
        || testOrCommitStaged(powerOffStates, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
    for (std::size_t i = 0; routingWorks && i < m_outputs.size(); ++i) {
        const KmsOutput& out = m_outputs[i];
        if (out.enabled && out.powerOn && out.outputId.isValid()) {
            OutputConfigProposal prop;
            prop.output = out.outputId;
            routingWorks = applyOutputConfiguration({prop}, /*commit=*/false);
        }
    }
    if (!routingWorks && turnAllPipesOff(m_connectors).empty()) {
        for (const KmsStagedOutputState& st : powerOffStates) {
            (void)testOrCommitStaged({st}, /*commit=*/true, /*nonblockingPageFlip=*/false, nullptr);
        }
    }
}

} // namespace Phosphor
