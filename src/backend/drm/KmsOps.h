// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/drm/KmsTypes.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Phosphor {

/// Callback invoked for each completed KMS page flip (page_flip_handler2).
struct KmsPageFlipEvent
{
    std::uint32_t crtcId = 0;
    std::uint64_t presentTimeNs = 0;
    std::uint64_t sequence = 0;
    bool wasDirectScanout = false;
    bool wasCursorOnly = false;
    bool wasAsyncFlip = false;
    bool poweredOff = false;
    bool powerOffFailed = false;
    /// KmsOutput::flipOwner of the output that asked for the flip, or 0 when it is not known.
    std::uint64_t owner = 0;
};

/// Abstract kernel KMS/DRM operations seam.
/// The production implementation uses libdrm, and unit tests inject a mock.
class IKmsOps
{
public:
    IKmsOps() = default;
    virtual ~IKmsOps() = default;

    IKmsOps(const IKmsOps&) = delete;
    IKmsOps& operator=(const IKmsOps&) = delete;

    /// Enable DRM client caps (UNIVERSAL_PLANES, ATOMIC) and query cursor dimensions
    /// and timestamp clock capabilities.
    [[nodiscard]] virtual bool initCaps(int drmFd, std::uint32_t& outCursorW, std::uint32_t& outCursorH,
                                        bool& outAddFb2Modifiers, bool& outTimestampMonotonic) = 0;

    /// Query whether the DRM driver supports atomic asynchronous page flips
    /// (DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, workspace#32 section 8).
    [[nodiscard]] virtual bool supportsAtomicAsyncPageFlip(int /*drmFd*/)
    {
        return false;
    }

    /// Snapshot all connectors, CRTCs, and planes (including properties, EDID, IN_FORMATS).
    [[nodiscard]] virtual bool probeResources(int drmFd, std::vector<KmsConnectorInfo>& outConnectors,
                                              std::vector<KmsCrtcInfo>& outCrtcs,
                                              std::vector<KmsPlaneInfo>& outPlanes) = 0;

    /// The CRTC that the kernel has for @p connector now, or 0 when it has none or does not know the connector any
    /// more. The kernel can keep a connector that a dock took away while a CRTC has it.
    [[nodiscard]] virtual std::uint32_t connectorCrtc(int drmFd, const KmsConnectorInfo& connector) = 0;

    /// The CRTC that the kernel has for a plane now, or 0 when it has none.
    [[nodiscard]] virtual std::uint32_t planeCrtc(int drmFd, std::uint32_t planeId) = 0;

    /// Create a DRM property blob (MODE_ID, GAMMA_LUT, FB_DAMAGE_CLIPS).
    [[nodiscard]] virtual bool createPropertyBlob(int drmFd, const void* data, std::size_t length,
                                                  std::uint32_t& outBlobId) = 0;

    /// Destroy a compositor-owned DRM property blob.
    virtual bool destroyPropertyBlob(int drmFd, std::uint32_t blobId) = 0;

    /// Commit (or TEST_ONLY validate) an atomic property batch.
    [[nodiscard]] virtual int atomicCommit(int drmFd, std::span<const AtomicPropUpdate> updates, std::uint32_t flags,
                                           void* userData) = 0;

    /// Import a dma-buf fd into a GEM buffer handle (drmPrimeFDToHandle).
    [[nodiscard]] virtual bool primeFdToHandle(int drmFd, int primeFd, std::uint32_t& outHandle) = 0;

    /// Close a GEM buffer handle once its last reference is released (drmCloseBufferHandle).
    virtual bool closeBufferHandle(int drmFd, std::uint32_t handle) = 0;

    /// Register a KMS framebuffer (drmModeAddFB2WithModifiers / drmModeAddFB2).
    [[nodiscard]] virtual bool addFb2(int drmFd, std::uint32_t width, std::uint32_t height, std::uint32_t drmFormat,
                                      const std::array<std::uint32_t, 4>& handles,
                                      const std::array<std::uint32_t, 4>& pitches,
                                      const std::array<std::uint32_t, 4>& offsets,
                                      const std::array<std::uint64_t, 4>& modifiers, bool useModifiers,
                                      std::uint32_t& outFbId) = 0;

    /// Unregister a KMS framebuffer (drmModeRmFB).
    virtual bool removeFb(int drmFd, std::uint32_t fbId) = 0;

    /// Allocate and map an ARGB8888 dumb buffer (for hardware cursor planes or vkms fallback).
    [[nodiscard]] virtual bool createDumbBuffer(int drmFd, std::uint32_t width, std::uint32_t height,
                                                std::uint32_t drmFormat, KmsDumbBuffer& outBuffer) = 0;

    /// Unmap and destroy a dumb buffer and its framebuffer.
    virtual void destroyDumbBuffer(int drmFd, KmsDumbBuffer& buffer) = 0;

    /// Drain pending DRM events (page_flip_handler2) without blocking.
    [[nodiscard]] virtual bool handleDrmEvents(int drmFd, std::vector<KmsPageFlipEvent>& outFlips) = 0;
};

/// Create the production libdrm-backed IKmsOps implementation.
[[nodiscard]] std::unique_ptr<IKmsOps> createRealKmsOps();

} // namespace Phosphor
