// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/KmsHelpers.h>

#include <drm_fourcc.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace Phosphor {
namespace {

[[nodiscard]] std::string trimEdidString(const std::uint8_t* data, std::size_t len)
{
    std::string out;
    out.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char c = data[i];
        if (c == 0x0A || c == 0x00) {
            break;
        }
        if (c >= 0x20 && c <= 0x7E) {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())) != 0) {
        out.pop_back();
    }
    return out;
}

bool kuhnAugment(std::size_t connIdx, const std::vector<std::vector<std::size_t>>& adj, std::vector<bool>& visitedCrtc,
                 std::vector<int>& crtcToConn)
{
    // A free CRTC goes first, so that a new connector takes one from a connector that is in use only when it must.
    // The planes of a CRTC match in the same way.
    for (const std::size_t crtcIdx : adj[connIdx]) {
        if (!visitedCrtc[crtcIdx] && crtcToConn[crtcIdx] < 0) {
            visitedCrtc[crtcIdx] = true;
            crtcToConn[crtcIdx] = static_cast<int>(connIdx);
            return true;
        }
    }
    for (const std::size_t crtcIdx : adj[connIdx]) {
        if (visitedCrtc[crtcIdx]) {
            continue;
        }
        visitedCrtc[crtcIdx] = true;
        if (kuhnAugment(static_cast<std::size_t>(crtcToConn[crtcIdx]), adj, visitedCrtc, crtcToConn)) {
            crtcToConn[crtcIdx] = static_cast<int>(connIdx);
            return true;
        }
    }
    return false;
}

} // namespace

std::string formatConnectorName(std::uint32_t connectorType, std::uint32_t connectorTypeId)
{
    const char* prefix = "Unknown";
    switch (connectorType) {
    case DRM_MODE_CONNECTOR_VGA:
        prefix = "VGA";
        break;
    case DRM_MODE_CONNECTOR_DVII:
        prefix = "DVI-I";
        break;
    case DRM_MODE_CONNECTOR_DVID:
        prefix = "DVI-D";
        break;
    case DRM_MODE_CONNECTOR_DVIA:
        prefix = "DVI-A";
        break;
    case DRM_MODE_CONNECTOR_Composite:
        prefix = "Composite";
        break;
    case DRM_MODE_CONNECTOR_SVIDEO:
        prefix = "SVIDEO";
        break;
    case DRM_MODE_CONNECTOR_LVDS:
        prefix = "LVDS";
        break;
    case DRM_MODE_CONNECTOR_Component:
        prefix = "Component";
        break;
    case DRM_MODE_CONNECTOR_9PinDIN:
        prefix = "DIN";
        break;
    case DRM_MODE_CONNECTOR_DisplayPort:
        prefix = "DP";
        break;
    case DRM_MODE_CONNECTOR_HDMIA:
        prefix = "HDMI-A";
        break;
    case DRM_MODE_CONNECTOR_HDMIB:
        prefix = "HDMI-B";
        break;
    case DRM_MODE_CONNECTOR_TV:
        prefix = "TV";
        break;
    case DRM_MODE_CONNECTOR_eDP:
        prefix = "eDP";
        break;
    case DRM_MODE_CONNECTOR_VIRTUAL:
        prefix = "Virtual";
        break;
    case DRM_MODE_CONNECTOR_DSI:
        prefix = "DSI";
        break;
    case DRM_MODE_CONNECTOR_DPI:
        prefix = "DPI";
        break;
    case DRM_MODE_CONNECTOR_WRITEBACK:
        prefix = "Writeback";
        break;
    case DRM_MODE_CONNECTOR_SPI:
        prefix = "SPI";
        break;
    case DRM_MODE_CONNECTOR_USB:
        prefix = "USB";
        break;
    default:
        break;
    }
    return std::string(prefix) + "-" + std::to_string(connectorTypeId);
}

std::int32_t computeModeRefreshMilliHz(const drmModeModeInfo& raw) noexcept
{
    const auto fallbackRefresh = [&]() noexcept -> std::int32_t {
        return (raw.vrefresh > 0 && raw.vrefresh <= 2000) ? static_cast<std::int32_t>(raw.vrefresh) * 1000 : 60000;
    };
    if (raw.htotal == 0 || raw.vtotal == 0 || raw.clock == 0) {
        return fallbackRefresh();
    }
    std::uint64_t denom = static_cast<std::uint64_t>(raw.htotal) * static_cast<std::uint64_t>(raw.vtotal);
    if (raw.vscan > 1) {
        denom *= static_cast<std::uint64_t>(raw.vscan);
    }
    if ((raw.flags & DRM_MODE_FLAG_DBLSCAN) != 0) {
        denom *= 2;
    }
    std::uint64_t num = static_cast<std::uint64_t>(raw.clock) * 1'000'000ULL;
    if ((raw.flags & DRM_MODE_FLAG_INTERLACE) != 0) {
        num *= 2;
    }
    const std::uint64_t mhz = (num + denom / 2) / denom;
    if (mhz == 0 || mhz > 2'000'000ULL) {
        return fallbackRefresh();
    }
    return static_cast<std::int32_t>(mhz);
}

KmsMode kmsModeFromRaw(const drmModeModeInfo& raw)
{
    KmsMode mode;
    mode.width = static_cast<std::int32_t>(raw.hdisplay);
    mode.height = static_cast<std::int32_t>(raw.vdisplay);
    mode.refreshMilliHz = computeModeRefreshMilliHz(raw);
    mode.preferred = (raw.type & DRM_MODE_TYPE_PREFERRED) != 0;
    mode.name = std::string(raw.name, strnlen(raw.name, DRM_DISPLAY_MODE_LEN));
    mode.raw = raw;
    return mode;
}

std::vector<DrmFormatModifier> parseInFormatsBlob(std::span<const std::uint8_t> blobData)
{
    std::vector<DrmFormatModifier> out;
    if (blobData.size() < sizeof(drm_format_modifier_blob)) {
        return out;
    }

    drm_format_modifier_blob hdr{};
    std::memcpy(&hdr, blobData.data(), sizeof(hdr));
    if (hdr.version != FORMAT_BLOB_CURRENT) {
        return out;
    }

    const std::size_t fmtBytes = static_cast<std::size_t>(hdr.count_formats) * sizeof(std::uint32_t);
    const std::size_t modBytes = static_cast<std::size_t>(hdr.count_modifiers) * sizeof(drm_format_modifier);
    if (hdr.formats_offset > blobData.size() || fmtBytes > blobData.size() - hdr.formats_offset) {
        return out;
    }
    if (hdr.modifiers_offset > blobData.size() || modBytes > blobData.size() - hdr.modifiers_offset) {
        return out;
    }

    std::vector<std::uint32_t> formats(hdr.count_formats);
    if (fmtBytes > 0) {
        std::memcpy(formats.data(), blobData.data() + hdr.formats_offset, fmtBytes);
    }

    std::vector<drm_format_modifier> modifiers(hdr.count_modifiers);
    if (modBytes > 0) {
        std::memcpy(modifiers.data(), blobData.data() + hdr.modifiers_offset, modBytes);
    }

    if (modifiers.empty()) {
        out.reserve(formats.size());
        for (const std::uint32_t fmt : formats) {
            out.push_back(DrmFormatModifier{fmt, DRM_FORMAT_MOD_LINEAR});
        }
        return out;
    }

    for (const drm_format_modifier& mod : modifiers) {
        for (std::uint32_t bit = 0; bit < 64; ++bit) {
            if ((mod.formats & (std::uint64_t{1} << bit)) == 0) {
                continue;
            }
            const std::size_t fmtIdx = static_cast<std::size_t>(mod.offset) + bit;
            if (fmtIdx >= formats.size()) {
                continue;
            }
            out.push_back(DrmFormatModifier{formats[fmtIdx], mod.modifier});
        }
    }
    return out;
}

EdidMetadata parseEdidMetadata(std::span<const std::uint8_t> edidBytes)
{
    EdidMetadata meta;
    if (edidBytes.size() < 128) {
        return meta;
    }
    static constexpr std::uint8_t kHeader[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (std::memcmp(edidBytes.data(), kHeader, sizeof(kHeader)) != 0) {
        return meta;
    }

    // Decode 3-letter PNP manufacturer ID (big-endian 16-bit word at bytes 8..9).
    const std::uint16_t mfgWord = static_cast<std::uint16_t>((static_cast<std::uint16_t>(edidBytes[8]) << 8)
                                                             | static_cast<std::uint16_t>(edidBytes[9]));
    const auto letter = [](std::uint16_t code) -> char {
        return (code >= 1 && code <= 26) ? static_cast<char>('A' + (code - 1)) : '?';
    };
    meta.make.push_back(letter((mfgWord >> 10) & 0x1Fu));
    meta.make.push_back(letter((mfgWord >> 5) & 0x1Fu));
    meta.make.push_back(letter(mfgWord & 0x1Fu));

    // Basic physical size in cm (bytes 21..22).
    if (edidBytes[21] > 0 && edidBytes[22] > 0) {
        meta.physicalWidthMm = static_cast<std::int32_t>(edidBytes[21]) * 10;
        meta.physicalHeightMm = static_cast<std::int32_t>(edidBytes[22]) * 10;
    }

    // Numeric serial number at bytes 12..15 (little-endian).
    const std::uint32_t numericSerial = static_cast<std::uint32_t>(edidBytes[12])
        | (static_cast<std::uint32_t>(edidBytes[13]) << 8) | (static_cast<std::uint32_t>(edidBytes[14]) << 16)
        | (static_cast<std::uint32_t>(edidBytes[15]) << 24);
    const std::uint16_t productCode =
        static_cast<std::uint16_t>(edidBytes[10] | (static_cast<std::uint16_t>(edidBytes[11]) << 8));

    // Parse the four 18-byte descriptor blocks (bytes 54..125).
    for (std::size_t i = 0; i < 4; ++i) {
        const std::uint8_t* const blk = edidBytes.data() + 54 + i * 18;
        const bool isDisplayDesc = (blk[0] == 0 && blk[1] == 0 && blk[2] == 0);
        if (isDisplayDesc) {
            const std::uint8_t tag = blk[3];
            if (tag == 0xFC && meta.model.empty()) {
                meta.model = trimEdidString(blk + 5, 13);
            } else if (tag == 0xFF && meta.serial.empty()) {
                meta.serial = trimEdidString(blk + 5, 13);
            }
        } else if (i == 0) {
            // First detailed timing descriptor holds mm dimensions with 12-bit precision.
            const std::int32_t wMm =
                static_cast<std::int32_t>(blk[12]) | (static_cast<std::int32_t>((blk[14] >> 4) & 0x0Fu) << 8);
            const std::int32_t hMm =
                static_cast<std::int32_t>(blk[13]) | (static_cast<std::int32_t>(blk[14] & 0x0Fu) << 8);
            if (wMm > 0 && hMm > 0) {
                meta.physicalWidthMm = wMm;
                meta.physicalHeightMm = hMm;
            }
        }
    }

    if (meta.model.empty() && productCode != 0) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%04X", static_cast<unsigned>(productCode));
        meta.model = buf;
    }
    if (meta.serial.empty() && numericSerial != 0) {
        meta.serial = std::to_string(numericSerial);
    }

    // Parse CTA-861.3 extension blocks for HDR Static Metadata Data Block (Extended Tag 0x06).
    const std::size_t extCount = edidBytes[126];
    for (std::size_t ext = 1; ext <= extCount && (ext + 1) * 128 <= edidBytes.size(); ++ext) {
        const std::uint8_t* const eblk = edidBytes.data() + ext * 128;
        if (eblk[0] != 0x02u || eblk[1] < 0x03u) {
            continue;
        }
        const std::size_t dtdOffset = eblk[2];
        if (dtdOffset < 4 || dtdOffset > 127) {
            continue;
        }
        std::size_t pos = 4;
        while (pos < dtdOffset) {
            const std::uint8_t hdr = eblk[pos];
            const std::uint8_t tag = static_cast<std::uint8_t>((hdr >> 5) & 0x07u);
            const std::size_t len = static_cast<std::size_t>(hdr & 0x1Fu);
            if (pos + 1 + len > dtdOffset) {
                break;
            }
            if (tag == 0x07u && len >= 3 && eblk[pos + 1] == 0x06u) {
                const std::uint8_t eotfMask = eblk[pos + 2];
                const std::uint8_t smMask = eblk[pos + 3];
                meta.hdrSupportsPq = (eotfMask & (1u << 2)) != 0;
                meta.hdrSupportsHlg = (eotfMask & (1u << 3)) != 0;
                meta.hdrCapable = (meta.hdrSupportsPq || meta.hdrSupportsHlg) && ((smMask & 0x01u) != 0);
                if (len >= 4 && eblk[pos + 4] > 0) {
                    meta.hdrMaxLuminanceNits = 50.0f * std::pow(2.0f, static_cast<float>(eblk[pos + 4]) / 32.0f);
                }
                if (len >= 5 && eblk[pos + 5] > 0) {
                    meta.hdrMaxFallNits = 50.0f * std::pow(2.0f, static_cast<float>(eblk[pos + 5]) / 32.0f);
                }
                if (len >= 6 && eblk[pos + 6] > 0 && meta.hdrMaxLuminanceNits > 0.0f) {
                    const float ratio = static_cast<float>(eblk[pos + 6]) / 255.0f;
                    meta.hdrMinLuminanceNits = meta.hdrMaxLuminanceNits * (ratio * ratio) / 100.0f;
                }
            }
            pos += 1 + len;
        }
    }

    meta.valid = true;
    return meta;
}

hdr_output_metadata buildHdrOutputMetadataBlob(const ColorImageDescription& description) noexcept
{
    hdr_output_metadata meta{};
    meta.metadata_type = 0; // HDMI_STATIC_METADATA_TYPE1
    auto& t1 = meta.hdmi_metadata_type1;
    t1.eotf = (description.transfer == TransferFunction::Hlg) ? 3u : 2u; // ST.2084 PQ = 2, HLG = 3
    t1.metadata_type = 0; // Static Metadata Type 1

    const auto toChroma = [](float v) noexcept -> std::uint16_t {
        const double scaled = std::clamp(static_cast<double>(v) * 50000.0, 0.0, 50000.0);
        return static_cast<std::uint16_t>(std::lround(scaled));
    };
    const ColorPrimariesCoords& p =
        description.hasMasteringDisplay ? description.masteringPrimaries : description.primariesCoords;
    t1.display_primaries[0].x = toChroma(p.r.x);
    t1.display_primaries[0].y = toChroma(p.r.y);
    t1.display_primaries[1].x = toChroma(p.g.x);
    t1.display_primaries[1].y = toChroma(p.g.y);
    t1.display_primaries[2].x = toChroma(p.b.x);
    t1.display_primaries[2].y = toChroma(p.b.y);
    t1.white_point.x = toChroma(p.w.x);
    t1.white_point.y = toChroma(p.w.y);

    const float maxMaster =
        description.hasMasteringDisplay ? description.masteringMaxLuminanceNits : description.maxLuminanceNits;
    const float minMaster =
        description.hasMasteringDisplay ? description.masteringMinLuminanceNits : description.minLuminanceNits;
    t1.max_display_mastering_luminance =
        static_cast<std::uint16_t>(std::clamp(std::lround(static_cast<double>(maxMaster)), 1l, 65535l));
    t1.min_display_mastering_luminance =
        static_cast<std::uint16_t>(std::clamp(std::lround(static_cast<double>(minMaster) * 10000.0), 0l, 65535l));
    t1.max_cll = static_cast<std::uint16_t>(std::min<std::uint32_t>(description.maxCll, 65535u));
    t1.max_fall = static_cast<std::uint16_t>(std::min<std::uint32_t>(description.maxFall, 65535u));
    return meta;
}

std::uint64_t computeMaxBpcForFormat(std::uint32_t drmFormat, std::uint64_t minBpc, std::uint64_t maxBpc) noexcept
{
    std::uint64_t desired = 8;
    switch (drmFormat) {
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_RGBA1010102:
    case DRM_FORMAT_RGBX1010102:
    case DRM_FORMAT_BGRA1010102:
    case DRM_FORMAT_BGRX1010102:
        desired = 10;
        break;
    case DRM_FORMAT_ARGB16161616F:
    case DRM_FORMAT_XRGB16161616F:
    case DRM_FORMAT_ABGR16161616F:
    case DRM_FORMAT_XBGR16161616F:
        desired = 16;
        break;
    default:
        desired = 8;
        break;
    }
    if (maxBpc > 0 && desired > maxBpc) {
        desired = maxBpc;
    }
    if (minBpc > 0 && desired < minBpc) {
        desired = minBpc;
    }
    return desired;
}

std::vector<KmsAssignment> matchConnectorsToCrtcs(const std::vector<KmsConnectorInfo>& connectors,
                                                  const std::vector<KmsCrtcInfo>& crtcs,
                                                  const std::vector<KmsPlaneInfo>& planes)
{
    std::vector<std::size_t> activeConnIndices;
    activeConnIndices.reserve(connectors.size());
    for (std::size_t i = 0; i < connectors.size(); ++i) {
        if (connectors[i].connected && connectors[i].possibleCrtcsMask != 0 && !connectors[i].isWriteback
            && connectors[i].connectorType != DRM_MODE_CONNECTOR_WRITEBACK) {
            activeConnIndices.push_back(i);
        }
    }
    if (activeConnIndices.empty() || crtcs.empty()) {
        return {};
    }

    // Build adjacency list for each active connector -> compatible CRTC indices.
    // Place the connector's existing CRTC first so augmenting paths prefer keeping it.
    std::vector<std::vector<std::size_t>> adj(activeConnIndices.size());
    std::vector<int> crtcToConn(crtcs.size(), -1);
    std::vector<bool> connMatched(activeConnIndices.size(), false);

    for (std::size_t a = 0; a < activeConnIndices.size(); ++a) {
        const KmsConnectorInfo& conn = connectors[activeConnIndices[a]];
        std::size_t preferredCrtc = crtcs.size();
        for (std::size_t c = 0; c < crtcs.size(); ++c) {
            if (crtcs[c].pipeIndex >= 32) {
                continue;
            }
            if ((conn.possibleCrtcsMask & (std::uint32_t{1} << crtcs[c].pipeIndex)) == 0) {
                continue;
            }
            if (conn.currentCrtcId != 0 && crtcs[c].crtcId == conn.currentCrtcId) {
                preferredCrtc = c;
            } else {
                adj[a].push_back(c);
            }
        }
        if (preferredCrtc < crtcs.size()) {
            adj[a].insert(adj[a].begin(), preferredCrtc);
            if (crtcToConn[preferredCrtc] < 0) {
                crtcToConn[preferredCrtc] = static_cast<int>(a);
                connMatched[a] = true;
            }
        }
    }

    // Run Kuhn's augmenting path bipartite matching for any remaining unmatched connectors.
    for (std::size_t a = 0; a < activeConnIndices.size(); ++a) {
        if (connMatched[a]) {
            continue;
        }
        std::vector<bool> visited(crtcs.size(), false);
        if (kuhnAugment(a, adj, visited, crtcToConn)) {
            connMatched[a] = true;
        }
    }

    // Collect connector -> CRTC matches in deterministic connector order.
    std::vector<int> connToCrtc(activeConnIndices.size(), -1);
    for (std::size_t c = 0; c < crtcs.size(); ++c) {
        if (crtcToConn[c] >= 0) {
            connToCrtc[static_cast<std::size_t>(crtcToConn[c])] = static_cast<int>(c);
        }
    }

    // Assign primary and optional cursor planes to each matched CRTC without sharing a plane. A plane can serve several
    // CRTCs. An output that keeps its CRTC keeps its planes, because the kernel refuses to move a plane that is on.
    const auto assignPlanes = [&](KmsPlaneType type, std::uint32_t KmsConnectorInfo::* currentPlane) {
        std::vector<std::vector<std::size_t>> usable(activeConnIndices.size());
        std::vector<int> planeToConn(planes.size(), -1);
        std::vector<bool> hasPlane(activeConnIndices.size(), false);
        for (std::size_t a = 0; a < activeConnIndices.size(); ++a) {
            if (connToCrtc[a] < 0) {
                continue;
            }
            const KmsConnectorInfo& conn = connectors[activeConnIndices[a]];
            const KmsCrtcInfo& crtc = crtcs[static_cast<std::size_t>(connToCrtc[a])];
            for (std::size_t p = 0; p < planes.size(); ++p) {
                if (planes[p].type != type
                    || (planes[p].possibleCrtcsMask & (std::uint32_t{1} << crtc.pipeIndex)) == 0) {
                    continue;
                }
                usable[a].push_back(p);
                if (crtc.crtcId == conn.currentCrtcId && planes[p].planeId == conn.*currentPlane
                    && planeToConn[p] < 0) {
                    planeToConn[p] = static_cast<int>(a);
                    hasPlane[a] = true;
                }
            }
        }
        for (std::size_t a = 0; a < activeConnIndices.size(); ++a) {
            if (!hasPlane[a]) {
                std::vector<bool> visited(planes.size(), false);
                (void)kuhnAugment(a, usable, visited, planeToConn);
            }
        }
        return planeToConn;
    };
    const std::vector<int> primaryToConn =
        assignPlanes(KmsPlaneType::Primary, &KmsConnectorInfo::currentPrimaryPlaneId);
    const std::vector<int> cursorToConn = assignPlanes(KmsPlaneType::Cursor, &KmsConnectorInfo::currentCursorPlaneId);
    const auto planeOf = [&planes](const std::vector<int>& planeToConn, std::size_t a) {
        const auto it = std::ranges::find(planeToConn, static_cast<int>(a));
        return it == planeToConn.end() ? 0u : planes[static_cast<std::size_t>(it - planeToConn.begin())].planeId;
    };

    std::vector<bool> planeUsed(planes.size(), false);
    std::vector<KmsAssignment> assignments;
    assignments.reserve(activeConnIndices.size());
    for (std::size_t a = 0; a < activeConnIndices.size(); ++a) {
        if (connToCrtc[a] < 0) {
            continue;
        }
        const KmsConnectorInfo& conn = connectors[activeConnIndices[a]];
        const KmsCrtcInfo& crtc = crtcs[static_cast<std::size_t>(connToCrtc[a])];
        const std::uint32_t primaryPlaneId = planeOf(primaryToConn, a);
        if (primaryPlaneId == 0) {
            continue;
        }
        const std::uint32_t cursorPlaneId = planeOf(cursorToConn, a);

        assignments.push_back(KmsAssignment{
            conn.connectorId,
            crtc.crtcId,
            crtc.pipeIndex,
            primaryPlaneId,
            cursorPlaneId,
            {},
        });
    }

    // Distribute unused overlay planes round-robin so every matched CRTC gets at least one when available.
    bool assignedAny = true;
    while (assignedAny) {
        assignedAny = false;
        for (KmsAssignment& asgn : assignments) {
            const std::uint32_t pipeBit = std::uint32_t{1} << asgn.pipeIndex;
            for (std::size_t p = 0; p < planes.size(); ++p) {
                if (!planeUsed[p] && planes[p].type == KmsPlaneType::Overlay
                    && (planes[p].possibleCrtcsMask & pipeBit) != 0) {
                    asgn.overlayPlaneIds.push_back(planes[p].planeId);
                    planeUsed[p] = true;
                    assignedAny = true;
                    break;
                }
            }
        }
    }

    return assignments;
}

const KmsMode* selectPreferredMode(const KmsConnectorInfo& connector) noexcept
{
    if (connector.modes.empty()) {
        return nullptr;
    }
    for (const KmsMode& m : connector.modes) {
        if (m.preferred) {
            return &m;
        }
    }
    return &connector.modes.front();
}

const KmsMode* findMatchingMode(const KmsConnectorInfo& connector, std::int32_t width, std::int32_t height,
                                std::int32_t refreshMilliHz) noexcept
{
    const KmsMode* best = nullptr;
    std::int64_t bestDiff = INT64_MAX;
    for (const KmsMode& m : connector.modes) {
        if (m.width != width || m.height != height) {
            continue;
        }
        if (refreshMilliHz <= 0) {
            return &m;
        }
        const std::int64_t diff = std::abs(static_cast<std::int64_t>(m.refreshMilliHz) - refreshMilliHz);
        if (diff == 0) {
            return &m;
        }
        if (diff < bestDiff) {
            bestDiff = diff;
            best = &m;
        }
    }
    return best;
}

} // namespace Phosphor
