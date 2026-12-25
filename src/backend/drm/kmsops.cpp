// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/drm/KmsHelpers.h>
#include <backend/drm/KmsOps.h>

#include <drm_fourcc.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstring>

namespace Phosphor {
namespace {

class RealKmsOps final : public IKmsOps
{
public:
    bool initCaps(int drmFd, std::uint32_t& outCursorW, std::uint32_t& outCursorH, bool& outAddFb2Modifiers,
                  bool& outTimestampMonotonic) override
    {
        if (drmFd < 0) {
            return false;
        }
        if (drmSetClientCap(drmFd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0) {
            return false;
        }
        if (drmSetClientCap(drmFd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
            return false;
        }
#ifdef DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT
        // Request hotspot support for paravirtualized drivers (virtio-gpu, vmwgfx).
        // Physical drivers return EOPNOTSUPP, which is expected and non-fatal.
        (void)drmSetClientCap(drmFd, DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT, 1);
#endif
#ifdef DRM_CLIENT_CAP_WRITEBACK_CONNECTORS
        // Expose writeback connectors for DRM scanout capture (for example vkms).
        // Drivers without writeback support return EOPNOTSUPP, which is non-fatal.
        (void)drmSetClientCap(drmFd, DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1);
#endif

        std::uint64_t val = 0;
        outCursorW = (drmGetCap(drmFd, DRM_CAP_CURSOR_WIDTH, &val) == 0 && val > 0 && val <= 4096)
            ? static_cast<std::uint32_t>(val)
            : 64u;
        val = 0;
        outCursorH = (drmGetCap(drmFd, DRM_CAP_CURSOR_HEIGHT, &val) == 0 && val > 0 && val <= 4096)
            ? static_cast<std::uint32_t>(val)
            : 64u;
        val = 0;
        outAddFb2Modifiers = (drmGetCap(drmFd, DRM_CAP_ADDFB2_MODIFIERS, &val) == 0 && val != 0);
        val = 0;
        outTimestampMonotonic = (drmGetCap(drmFd, DRM_CAP_TIMESTAMP_MONOTONIC, &val) == 0 && val != 0);
        return true;
    }

    bool supportsAtomicAsyncPageFlip(int drmFd) override
    {
        if (drmFd < 0) {
            return false;
        }
#ifdef DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP
        std::uint64_t val = 0;
        return drmGetCap(drmFd, DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, &val) == 0 && val != 0;
#else
        return false;
#endif
    }

    bool probeResources(int drmFd, std::vector<KmsConnectorInfo>& outConnectors, std::vector<KmsCrtcInfo>& outCrtcs,
                        std::vector<KmsPlaneInfo>& outPlanes) override
    {
        outConnectors.clear();
        outCrtcs.clear();
        outPlanes.clear();
        if (drmFd < 0) {
            return false;
        }

        drmModeRes* const res = drmModeGetResources(drmFd);
        if (!res) {
            return false;
        }

        // Probe CRTCs first so pipe indices are known.
        for (int i = 0; i < res->count_crtcs; ++i) {
            const std::uint32_t crtcId = res->crtcs[i];
            KmsCrtcInfo info;
            info.crtcId = crtcId;
            info.pipeIndex = static_cast<std::uint32_t>(i);

            if (drmModeObjectProperties* const objProps =
                    drmModeObjectGetProperties(drmFd, crtcId, DRM_MODE_OBJECT_CRTC)) {
                for (std::uint32_t p = 0; p < objProps->count_props; ++p) {
                    drmModePropertyRes* const prop = drmModeGetProperty(drmFd, objProps->props[p]);
                    if (!prop) {
                        continue;
                    }
                    const std::uint64_t val = objProps->prop_values[p];
                    if (std::strcmp(prop->name, "ACTIVE") == 0) {
                        info.props.active = prop->prop_id;
                        info.active = (val != 0);
                    } else if (std::strcmp(prop->name, "MODE_ID") == 0) {
                        info.props.modeId = prop->prop_id;
                        info.inheritedModeBlobId = static_cast<std::uint32_t>(val);
                    } else if (std::strcmp(prop->name, "GAMMA_LUT") == 0) {
                        info.props.gammaLut = prop->prop_id;
                    } else if (std::strcmp(prop->name, "GAMMA_LUT_SIZE") == 0) {
                        info.props.gammaLutSize = prop->prop_id;
                        info.gammaLutSize = static_cast<std::uint32_t>(val);
                    } else if (std::strcmp(prop->name, "VRR_ENABLED") == 0) {
                        info.props.vrrEnabled = prop->prop_id;
                    } else if (std::strcmp(prop->name, "OUT_FENCE_PTR") == 0) {
                        info.props.outFencePtr = prop->prop_id;
                    }
                    drmModeFreeProperty(prop);
                }
                drmModeFreeObjectProperties(objProps);
            }
            outCrtcs.push_back(std::move(info));
        }

        // Probe connectors.
        for (int i = 0; i < res->count_connectors; ++i) {
            drmModeConnector* const conn = drmModeGetConnector(drmFd, res->connectors[i]);
            if (!conn) {
                continue;
            }
            KmsConnectorInfo info;
            info.connectorId = conn->connector_id;
            info.connectorType = conn->connector_type;
            info.connectorTypeId = conn->connector_type_id;
            info.name = formatConnectorName(conn->connector_type, conn->connector_type_id);
            info.connected = (conn->connection == DRM_MODE_CONNECTED);
            info.isWriteback = (conn->connector_type == DRM_MODE_CONNECTOR_WRITEBACK);
            info.currentEncoderId = conn->encoder_id;
            info.physicalWidthMm = static_cast<std::int32_t>(conn->mmWidth);
            info.physicalHeightMm = static_cast<std::int32_t>(conn->mmHeight);

            if (conn->encoder_id != 0) {
                if (drmModeEncoder* const enc = drmModeGetEncoder(drmFd, conn->encoder_id)) {
                    info.currentCrtcId = enc->crtc_id;
                    info.possibleCrtcsMask |= enc->possible_crtcs;
                    drmModeFreeEncoder(enc);
                }
            }
            for (int e = 0; e < conn->count_encoders; ++e) {
                if (drmModeEncoder* const enc = drmModeGetEncoder(drmFd, conn->encoders[e])) {
                    info.possibleCrtcsMask |= enc->possible_crtcs;
                    drmModeFreeEncoder(enc);
                }
            }
            info.modes.reserve(static_cast<std::size_t>(conn->count_modes));
            for (int m = 0; m < conn->count_modes; ++m) {
                info.modes.push_back(kmsModeFromRaw(conn->modes[m]));
            }

            if (drmModeObjectProperties* const objProps =
                    drmModeObjectGetProperties(drmFd, conn->connector_id, DRM_MODE_OBJECT_CONNECTOR)) {
                for (std::uint32_t p = 0; p < objProps->count_props; ++p) {
                    drmModePropertyRes* const prop = drmModeGetProperty(drmFd, objProps->props[p]);
                    if (!prop) {
                        continue;
                    }
                    const std::uint64_t val = objProps->prop_values[p];
                    if (std::strcmp(prop->name, "CRTC_ID") == 0) {
                        info.props.crtcId = prop->prop_id;
                        if (val != 0) {
                            info.currentCrtcId = static_cast<std::uint32_t>(val);
                        }
                    } else if (std::strcmp(prop->name, "DPMS") == 0) {
                        info.props.dpms = prop->prop_id;
                    } else if (std::strcmp(prop->name, "EDID") == 0) {
                        info.props.edid = prop->prop_id;
                        if (val != 0) {
                            if (drmModePropertyBlobRes* const blob =
                                    drmModeGetPropertyBlob(drmFd, static_cast<std::uint32_t>(val))) {
                                const auto* bytes = static_cast<const std::uint8_t*>(blob->data);
                                const EdidMetadata edid = parseEdidMetadata(std::span(bytes, blob->length));
                                if (edid.valid) {
                                    info.make = edid.make;
                                    info.model = edid.model;
                                    info.serial = edid.serial;
                                    if (edid.physicalWidthMm > 0 && edid.physicalHeightMm > 0) {
                                        info.physicalWidthMm = edid.physicalWidthMm;
                                        info.physicalHeightMm = edid.physicalHeightMm;
                                    }
                                    info.hdrCapable = edid.hdrCapable;
                                    info.hdrSupportsPq = edid.hdrSupportsPq;
                                    info.hdrSupportsHlg = edid.hdrSupportsHlg;
                                    info.hdrMaxLuminanceNits = edid.hdrMaxLuminanceNits;
                                    info.hdrMaxFallNits = edid.hdrMaxFallNits;
                                    info.hdrMinLuminanceNits = edid.hdrMinLuminanceNits;
                                }
                                drmModeFreePropertyBlob(blob);
                            }
                        }
                    } else if (std::strcmp(prop->name, "link-status") == 0) {
                        info.props.linkStatus = prop->prop_id;
                        info.linkStatus = val;
                        info.hasLinkStatus = true;
                    } else if (std::strcmp(prop->name, "max bpc") == 0) {
                        info.props.maxBpc = prop->prop_id;
                        if (prop->count_values >= 2) {
                            info.minBpc = prop->values[0];
                            info.maxBpc = prop->values[1];
                            info.hasMaxBpc = true;
                        }
                    } else if (std::strcmp(prop->name, "HDR_OUTPUT_METADATA") == 0) {
                        info.props.hdrOutputMetadata = prop->prop_id;
                    } else if (std::strcmp(prop->name, "Colorspace") == 0) {
                        info.props.colorspace = prop->prop_id;
                        for (int e = 0; e < prop->count_enums; ++e) {
                            const char* const ename = prop->enums[e].name;
                            if (std::strcmp(ename, "Default") == 0) {
                                info.defaultColorspaceValue = prop->enums[e].value;
                            } else if (std::strcmp(ename, "BT2020_RGB") == 0) {
                                info.bt2020RgbColorspaceValue = prop->enums[e].value;
                                info.hasBt2020RgbColorspace = true;
                            } else if (!info.hasBt2020RgbColorspace && std::strcmp(ename, "RGB_Wide_Fixed") == 0) {
                                info.bt2020RgbColorspaceValue = prop->enums[e].value;
                                info.hasBt2020RgbColorspace = true;
                            }
                        }
                    } else if (std::strcmp(prop->name, "vrr_capable") == 0) {
                        info.props.vrrCapable = prop->prop_id;
                        info.vrrCapable = (val != 0);
                    } else if (std::strcmp(prop->name, "WRITEBACK_FB_ID") == 0) {
                        info.props.writebackFbId = prop->prop_id;
                    } else if (std::strcmp(prop->name, "WRITEBACK_OUT_FENCE_PTR") == 0) {
                        info.props.writebackOutFencePtr = prop->prop_id;
                    }
                    drmModeFreeProperty(prop);
                }
                drmModeFreeObjectProperties(objProps);
            }

            drmModeFreeConnector(conn);
            outConnectors.push_back(std::move(info));
        }

        drmModeFreeResources(res);

        // Probe planes.
        if (drmModePlaneRes* const planeRes = drmModeGetPlaneResources(drmFd)) {
            for (std::uint32_t i = 0; i < planeRes->count_planes; ++i) {
                drmModePlane* const plane = drmModeGetPlane(drmFd, planeRes->planes[i]);
                if (!plane) {
                    continue;
                }
                KmsPlaneInfo info;
                info.planeId = plane->plane_id;
                info.possibleCrtcsMask = plane->possible_crtcs;

                bool hasInFormatsBlob = false;
                if (drmModeObjectProperties* const objProps =
                        drmModeObjectGetProperties(drmFd, plane->plane_id, DRM_MODE_OBJECT_PLANE)) {
                    for (std::uint32_t p = 0; p < objProps->count_props; ++p) {
                        drmModePropertyRes* const prop = drmModeGetProperty(drmFd, objProps->props[p]);
                        if (!prop) {
                            continue;
                        }
                        const std::uint64_t val = objProps->prop_values[p];
                        if (std::strcmp(prop->name, "type") == 0) {
                            info.props.type = prop->prop_id;
                            if (val == DRM_PLANE_TYPE_PRIMARY) {
                                info.type = KmsPlaneType::Primary;
                            } else if (val == DRM_PLANE_TYPE_CURSOR) {
                                info.type = KmsPlaneType::Cursor;
                            } else {
                                info.type = KmsPlaneType::Overlay;
                            }
                        } else if (std::strcmp(prop->name, "FB_ID") == 0) {
                            info.props.fbId = prop->prop_id;
                        } else if (std::strcmp(prop->name, "CRTC_ID") == 0) {
                            info.props.crtcId = prop->prop_id;
                        } else if (std::strcmp(prop->name, "CRTC_X") == 0) {
                            info.props.crtcX = prop->prop_id;
                        } else if (std::strcmp(prop->name, "CRTC_Y") == 0) {
                            info.props.crtcY = prop->prop_id;
                        } else if (std::strcmp(prop->name, "CRTC_W") == 0) {
                            info.props.crtcW = prop->prop_id;
                        } else if (std::strcmp(prop->name, "CRTC_H") == 0) {
                            info.props.crtcH = prop->prop_id;
                        } else if (std::strcmp(prop->name, "SRC_X") == 0) {
                            info.props.srcX = prop->prop_id;
                        } else if (std::strcmp(prop->name, "SRC_Y") == 0) {
                            info.props.srcY = prop->prop_id;
                        } else if (std::strcmp(prop->name, "SRC_W") == 0) {
                            info.props.srcW = prop->prop_id;
                        } else if (std::strcmp(prop->name, "SRC_H") == 0) {
                            info.props.srcH = prop->prop_id;
                        } else if (std::strcmp(prop->name, "IN_FORMATS") == 0) {
                            info.props.inFormats = prop->prop_id;
                            if (val != 0) {
                                if (drmModePropertyBlobRes* const blob =
                                        drmModeGetPropertyBlob(drmFd, static_cast<std::uint32_t>(val))) {
                                    const auto* bytes = static_cast<const std::uint8_t*>(blob->data);
                                    info.formats = parseInFormatsBlob(std::span(bytes, blob->length));
                                    hasInFormatsBlob = !info.formats.empty();
                                    drmModeFreePropertyBlob(blob);
                                }
                            }
                        } else if (std::strcmp(prop->name, "IN_FENCE_FD") == 0) {
                            info.props.inFenceFd = prop->prop_id;
                        } else if (std::strcmp(prop->name, "FB_DAMAGE_CLIPS") == 0) {
                            info.props.fbDamageClips = prop->prop_id;
                        } else if (std::strcmp(prop->name, "rotation") == 0) {
                            info.props.rotation = prop->prop_id;
                        } else if (std::strcmp(prop->name, "COLOR_ENCODING") == 0) {
                            info.props.colorEncoding = prop->prop_id;
                            for (int e = 0; e < prop->count_enums; ++e) {
                                const char* const ename = prop->enums[e].name;
                                if (std::strstr(ename, "BT.601") != nullptr) {
                                    info.colorEncodingBt601 = prop->enums[e].value;
                                    info.hasColorEncodingBt601 = true;
                                } else if (std::strstr(ename, "BT.709") != nullptr) {
                                    info.colorEncodingBt709 = prop->enums[e].value;
                                    info.hasColorEncodingBt709 = true;
                                } else if (std::strstr(ename, "BT.2020") != nullptr) {
                                    info.colorEncodingBt2020 = prop->enums[e].value;
                                    info.hasColorEncodingBt2020 = true;
                                }
                            }
                        } else if (std::strcmp(prop->name, "HOTSPOT_X") == 0) {
                            info.props.hotspotX = prop->prop_id;
                        } else if (std::strcmp(prop->name, "HOTSPOT_Y") == 0) {
                            info.props.hotspotY = prop->prop_id;
                        } else if (std::strcmp(prop->name, "COLOR_RANGE") == 0) {
                            info.props.colorRange = prop->prop_id;
                            for (int e = 0; e < prop->count_enums; ++e) {
                                const char* const ename = prop->enums[e].name;
                                if (std::strstr(ename, "limited") != nullptr
                                    || std::strstr(ename, "Limited") != nullptr) {
                                    info.colorRangeLimited = prop->enums[e].value;
                                    info.hasColorRangeLimited = true;
                                } else if (std::strstr(ename, "full") != nullptr
                                           || std::strstr(ename, "Full") != nullptr) {
                                    info.colorRangeFull = prop->enums[e].value;
                                    info.hasColorRangeFull = true;
                                }
                            }
                        } else if (std::strcmp(prop->name, "zpos") == 0) {
                            info.props.zpos = prop->prop_id;
                            info.hasZpos = true;
                            info.zposImmutable = (prop->flags & DRM_MODE_PROP_IMMUTABLE) != 0;
                            if (prop->count_values >= 2) {
                                info.zposMin = prop->values[0];
                                info.zposMax = prop->values[1];
                            }
                        }
                        drmModeFreeProperty(prop);
                    }
                    drmModeFreeObjectProperties(objProps);
                }

                if (!hasInFormatsBlob) {
                    info.formats.reserve(plane->count_formats);
                    for (std::uint32_t f = 0; f < plane->count_formats; ++f) {
                        info.formats.push_back(DrmFormatModifier{plane->formats[f], DRM_FORMAT_MOD_LINEAR});
                    }
                }

                drmModeFreePlane(plane);
                outPlanes.push_back(std::move(info));
            }
            drmModeFreePlaneResources(planeRes);
        }

        return true;
    }

    std::uint32_t connectorCrtc(int drmFd, const KmsConnectorInfo& connector) override
    {
        drmModeObjectProperties* const props =
            drmModeObjectGetProperties(drmFd, connector.connectorId, DRM_MODE_OBJECT_CONNECTOR);
        if (!props) {
            return 0;
        }
        std::uint32_t crtcId = 0;
        for (std::uint32_t p = 0; p < props->count_props; ++p) {
            if (props->props[p] == connector.props.crtcId) {
                crtcId = static_cast<std::uint32_t>(props->prop_values[p]);
            }
        }
        drmModeFreeObjectProperties(props);
        return crtcId;
    }

    std::uint32_t planeCrtc(int drmFd, std::uint32_t planeId) override
    {
        drmModePlane* const plane = drmModeGetPlane(drmFd, planeId);
        const std::uint32_t crtcId = plane ? plane->crtc_id : 0;
        drmModeFreePlane(plane);
        return crtcId;
    }

    bool createPropertyBlob(int drmFd, const void* data, std::size_t length, std::uint32_t& outBlobId) override
    {
        outBlobId = 0;
        if (drmFd < 0 || !data || length == 0) {
            return false;
        }
        return drmModeCreatePropertyBlob(drmFd, data, length, &outBlobId) == 0 && outBlobId != 0;
    }

    bool destroyPropertyBlob(int drmFd, std::uint32_t blobId) override
    {
        if (drmFd < 0 || blobId == 0) {
            return false;
        }
        return drmModeDestroyPropertyBlob(drmFd, blobId) == 0;
    }

    int atomicCommit(int drmFd, std::span<const AtomicPropUpdate> updates, std::uint32_t flags, void* userData) override
    {
        if (drmFd < 0) {
            return -EBADF;
        }
        drmModeAtomicReq* const req = drmModeAtomicAlloc();
        if (!req) {
            return -ENOMEM;
        }
        for (const AtomicPropUpdate& u : updates) {
            if (u.objectId == 0 || u.propId == 0) {
                continue;
            }
            if (drmModeAtomicAddProperty(req, u.objectId, u.propId, u.value) < 0) {
                drmModeAtomicFree(req);
                return -EINVAL;
            }
        }
        errno = 0;
        const int rc = drmModeAtomicCommit(drmFd, req, flags, userData);
        const int err = (rc < 0) ? ((rc == -1 && errno != 0) ? -errno : (rc < -1 ? rc : -EIO)) : 0;
        drmModeAtomicFree(req);
        return err;
    }

    bool primeFdToHandle(int drmFd, int primeFd, std::uint32_t& outHandle) override
    {
        outHandle = 0;
        if (drmFd < 0 || primeFd < 0) {
            return false;
        }
        return drmPrimeFDToHandle(drmFd, primeFd, &outHandle) == 0 && outHandle != 0;
    }

    bool closeBufferHandle(int drmFd, std::uint32_t handle) override
    {
        if (drmFd < 0 || handle == 0) {
            return false;
        }
        return drmCloseBufferHandle(drmFd, handle) == 0;
    }

    bool addFb2(int drmFd, std::uint32_t width, std::uint32_t height, std::uint32_t drmFormat,
                const std::array<std::uint32_t, 4>& handles, const std::array<std::uint32_t, 4>& pitches,
                const std::array<std::uint32_t, 4>& offsets, const std::array<std::uint64_t, 4>& modifiers,
                bool useModifiers, std::uint32_t& outFbId) override
    {
        outFbId = 0;
        if (drmFd < 0 || width == 0 || height == 0) {
            return false;
        }
        if (useModifiers) {
            return drmModeAddFB2WithModifiers(drmFd, width, height, drmFormat, handles.data(), pitches.data(),
                                              offsets.data(), modifiers.data(), &outFbId, DRM_MODE_FB_MODIFIERS)
                == 0
                && outFbId != 0;
        }
        return drmModeAddFB2(drmFd, width, height, drmFormat, handles.data(), pitches.data(), offsets.data(), &outFbId,
                             0)
            == 0
            && outFbId != 0;
    }

    bool removeFb(int drmFd, std::uint32_t fbId) override
    {
        if (drmFd < 0 || fbId == 0) {
            return false;
        }
        return drmModeRmFB(drmFd, fbId) == 0;
    }

    bool createDumbBuffer(int drmFd, std::uint32_t width, std::uint32_t height, std::uint32_t drmFormat,
                          KmsDumbBuffer& outBuffer) override
    {
        outBuffer = KmsDumbBuffer{};
        if (drmFd < 0 || width == 0 || height == 0) {
            return false;
        }
        std::uint32_t handle = 0;
        std::uint32_t pitch = 0;
        std::uint64_t size = 0;
        if (drmModeCreateDumbBuffer(drmFd, width, height, 32, 0, &handle, &pitch, &size) != 0) {
            return false;
        }

        std::uint64_t mapOffset = 0;
        if (drmModeMapDumbBuffer(drmFd, handle, &mapOffset) != 0) {
            (void)drmModeDestroyDumbBuffer(drmFd, handle);
            return false;
        }

        void* const ptr = ::mmap(nullptr, static_cast<std::size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED, drmFd,
                                 static_cast<off_t>(mapOffset));
        if (ptr == MAP_FAILED) {
            (void)drmModeDestroyDumbBuffer(drmFd, handle);
            return false;
        }
        std::memset(ptr, 0, static_cast<std::size_t>(size));

        std::array<std::uint32_t, 4> handles{handle, 0, 0, 0};
        std::array<std::uint32_t, 4> pitches{pitch, 0, 0, 0};
        std::array<std::uint32_t, 4> offsets{0, 0, 0, 0};
        std::uint32_t fbId = 0;
        if (drmModeAddFB2(drmFd, width, height, drmFormat, handles.data(), pitches.data(), offsets.data(), &fbId, 0)
            != 0) {
            ::munmap(ptr, static_cast<std::size_t>(size));
            (void)drmModeDestroyDumbBuffer(drmFd, handle);
            return false;
        }

        outBuffer.handle = handle;
        outBuffer.fbId = fbId;
        outBuffer.width = width;
        outBuffer.height = height;
        outBuffer.pitch = pitch;
        outBuffer.size = size;
        outBuffer.mapped = static_cast<std::uint8_t*>(ptr);
        return true;
    }

    void destroyDumbBuffer(int drmFd, KmsDumbBuffer& buffer) override
    {
        if (buffer.fbId != 0 && drmFd >= 0) {
            (void)drmModeRmFB(drmFd, buffer.fbId);
        }
        if (buffer.mapped && buffer.size > 0) {
            ::munmap(buffer.mapped, static_cast<std::size_t>(buffer.size));
        }
        if (buffer.handle != 0 && drmFd >= 0) {
            (void)drmModeDestroyDumbBuffer(drmFd, buffer.handle);
        }
        buffer = KmsDumbBuffer{};
    }

    bool handleDrmEvents(int drmFd, std::vector<KmsPageFlipEvent>& outFlips) override
    {
        outFlips.clear();
        if (drmFd < 0) {
            return false;
        }
        struct ActiveFlipScope
        {
            std::vector<KmsPageFlipEvent>* prev = nullptr;
            explicit ActiveFlipScope(std::vector<KmsPageFlipEvent>* cur) noexcept
                : prev(s_activeFlipList)
            {
                s_activeFlipList = cur;
            }
            ~ActiveFlipScope()
            {
                s_activeFlipList = prev;
            }
        };
        ActiveFlipScope scope(&outFlips);

        drmEventContext ctx{};
        ctx.version = 3;
        ctx.page_flip_handler2 = [](int /*fd*/, unsigned int sequence, unsigned int tvSec, unsigned int tvUsec,
                                    unsigned int crtcId, void* userData) {
            if (!s_activeFlipList) {
                return;
            }
            const std::uint64_t timeNs =
                static_cast<std::uint64_t>(tvSec) * 1'000'000'000ULL + static_cast<std::uint64_t>(tvUsec) * 1'000ULL;
            KmsPageFlipEvent event{crtcId, timeNs, sequence};
            event.owner = reinterpret_cast<std::uintptr_t>(userData);
            s_activeFlipList->push_back(event);
        };

        constexpr int kMaxEventsPerDrain = 256;
        for (int iter = 0; iter < kMaxEventsPerDrain; ++iter) {
            struct pollfd pfd{};
            pfd.fd = drmFd;
            pfd.events = POLLIN;
            const int prc = ::poll(&pfd, 1, 0);
            if (prc == 0) {
                break;
            }
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return false;
            }
            if (drmHandleEvent(drmFd, &ctx) != 0) {
                if (errno == EAGAIN || errno == EINTR) {
                    break;
                }
                return false;
            }
        }
        return true;
    }

private:
    static inline thread_local std::vector<KmsPageFlipEvent>* s_activeFlipList = nullptr;
};

} // namespace

std::unique_ptr<IKmsOps> createRealKmsOps()
{
    return std::make_unique<RealKmsOps>();
}

} // namespace Phosphor
