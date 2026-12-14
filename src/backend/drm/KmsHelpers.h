// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/drm/KmsTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/// Format a standard KMS connector name (for example DP-1, HDMI-A-1, eDP-1).
[[nodiscard]] std::string formatConnectorName(std::uint32_t connectorType, std::uint32_t connectorTypeId);

/// Convert a kernel drmModeModeInfo into a KmsMode with computed refreshMilliHz.
[[nodiscard]] KmsMode kmsModeFromRaw(const drmModeModeInfo& raw);

/// Compute refresh rate in millihertz from drmModeModeInfo timings.
[[nodiscard]] std::int32_t computeModeRefreshMilliHz(const drmModeModeInfo& raw) noexcept;

/// Parse a DRM plane IN_FORMATS property blob into (drmFormat, modifier) pairs.
[[nodiscard]] std::vector<DrmFormatModifier> parseInFormatsBlob(std::span<const std::uint8_t> blobData);

/// Parse raw EDID bytes (128+ bytes) into make, model, serial, physical size, and CTA-861.3 HDR metadata.
[[nodiscard]] EdidMetadata parseEdidMetadata(std::span<const std::uint8_t> edidBytes);

/// Build a Linux DRM `hdr_output_metadata` (Static Metadata Type 1) payload from @p description.
[[nodiscard]] hdr_output_metadata buildHdrOutputMetadataBlob(const ColorImageDescription& description) noexcept;

/// Compute connector `max bpc` from a scanout DRM fourcc, clamped to [minBpc, maxBpc].
[[nodiscard]] std::uint64_t computeMaxBpcForFormat(std::uint32_t drmFormat, std::uint64_t minBpc,
                                                   std::uint64_t maxBpc) noexcept;

/// Match active connectors to available CRTCs via bipartite matching while
/// keeping existing valid CRTC assignments where possible. Also assigns one
/// primary plane and an optional cursor plane per matched CRTC.
[[nodiscard]] std::vector<KmsAssignment> matchConnectorsToCrtcs(const std::vector<KmsConnectorInfo>& connectors,
                                                                const std::vector<KmsCrtcInfo>& crtcs,
                                                                const std::vector<KmsPlaneInfo>& planes);

/// Select the preferred mode on @p connector, or the first mode if none is marked preferred.
[[nodiscard]] const KmsMode* selectPreferredMode(const KmsConnectorInfo& connector) noexcept;

/// Find a mode on @p connector matching (width, height, refreshMilliHz).
/// Falls back to closest refresh at (width, height) when exact refresh is absent.
[[nodiscard]] const KmsMode* findMatchingMode(const KmsConnectorInfo& connector, std::int32_t width,
                                              std::int32_t height, std::int32_t refreshMilliHz) noexcept;

} // namespace Phosphor
