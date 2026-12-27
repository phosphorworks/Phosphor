// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/drm/DrmBackend.h>
#include <backend/drm/KmsDevice.h>
#include <backend/drm/KmsHelpers.h>
#include <backend/drm/LibinputManager.h>
#include <config/ConfigKeys.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/OutputsIpcTarget.h>

#include "ext-session-lock-v1-client-protocol.h"
#ifdef PHOSPHOR_HAVE_FIFO_V1
#include "fifo-v1-client-protocol.h"
#endif
#include "presentation-time-client-protocol.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-output-power-management-unstable-v1-client-protocol.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace Phosphor;

// A lookup in a const device gives no write access to the output.
static_assert(std::is_same_v<decltype(std::declval<KmsDevice&>().findOutputById({})), KmsOutput*>);
static_assert(std::is_same_v<decltype(std::declval<const KmsDevice&>().findOutputById({})), const KmsOutput*>);
static_assert(std::is_same_v<decltype(std::declval<KmsDevice&>().findOutputByConnector(0)), KmsOutput*>);
static_assert(std::is_same_v<decltype(std::declval<const KmsDevice&>().findOutputByConnector(0)), const KmsOutput*>);

namespace {

/// Isolate XDG_RUNTIME_DIR, HOME, config, and seat env vars for the test process.
class ScopedTestEnv
{
public:
    ScopedTestEnv()
    {
        if (!m_dir.isValid()) {
            return;
        }
        const QString root = m_dir.path();
        QDir().mkpath(root + QStringLiteral("/home"));
        QDir().mkpath(root + QStringLiteral("/config"));
        QDir().mkpath(root + QStringLiteral("/runtime"));
        setVar("HOME", root + QStringLiteral("/home"));
        setVar("XDG_CONFIG_HOME", root + QStringLiteral("/config"));
        setVar("XDG_RUNTIME_DIR", root + QStringLiteral("/runtime"));
        unsetVar("XDG_VTNR");
        unsetVar("SEATD_SOCK");
        unsetVar("LIBSEAT_BACKEND");
    }

    ~ScopedTestEnv()
    {
        for (auto it = m_saved.rbegin(); it != m_saved.rend(); ++it) {
            if (it->hadValue) {
                qputenv(it->key.c_str(), it->oldValue);
            } else {
                qunsetenv(it->key.c_str());
            }
        }
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_dir.isValid();
    }

private:
    struct SavedVar
    {
        std::string key;
        QByteArray oldValue;
        bool hadValue = false;
    };

    void save(const char* key)
    {
        SavedVar sv;
        sv.key = key;
        sv.hadValue = qEnvironmentVariableIsSet(key);
        if (sv.hadValue) {
            sv.oldValue = qgetenv(key);
        }
        m_saved.push_back(std::move(sv));
    }

    void setVar(const char* key, const QString& val)
    {
        save(key);
        qputenv(key, val.toUtf8());
    }

    void unsetVar(const char* key)
    {
        save(key);
        qunsetenv(key);
    }

    QTemporaryDir m_dir;
    std::vector<SavedVar> m_saved;
};

void pumpWayland(Compositor& comp, wl_display* cDisp, int rounds = 8)
{
    const int cFd = wl_display_get_fd(cDisp);
    for (int i = 0; i < rounds; ++i) {
        (void)wl_display_flush(cDisp);
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        (void)wl_display_dispatch_pending(cDisp);
        if (wl_display_prepare_read(cDisp) == 0) {
            struct pollfd pfd{};
            pfd.fd = cFd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 5) > 0 && (pfd.revents & POLLIN) != 0) {
                (void)wl_display_read_events(cDisp);
            } else {
                wl_display_cancel_read(cDisp);
            }
            (void)wl_display_dispatch_pending(cDisp);
        }
    }
}

drmModeModeInfo makeRawMode(std::uint16_t w, std::uint16_t h, std::uint32_t clockKhz, std::uint16_t htotal,
                            std::uint16_t vtotal, bool preferred = false)
{
    drmModeModeInfo m{};
    m.clock = clockKhz;
    m.hdisplay = w;
    m.hsync_start = static_cast<std::uint16_t>(w + 48);
    m.hsync_end = static_cast<std::uint16_t>(w + 80);
    m.htotal = htotal;
    m.vdisplay = h;
    m.vsync_start = static_cast<std::uint16_t>(h + 3);
    m.vsync_end = static_cast<std::uint16_t>(h + 8);
    m.vtotal = vtotal;
    m.vrefresh = 60;
    m.type = preferred ? DRM_MODE_TYPE_PREFERRED : 0;
    std::snprintf(m.name, sizeof(m.name), "%ux%u", static_cast<unsigned>(w), static_cast<unsigned>(h));
    return m;
}

KmsConnectorInfo makeConnector(std::uint32_t id, std::uint32_t type, std::uint32_t typeId, bool connected,
                               std::uint32_t possibleCrtcsMask, std::uint32_t currentCrtcId = 0)
{
    KmsConnectorInfo c;
    c.connectorId = id;
    c.connectorType = type;
    c.connectorTypeId = typeId;
    c.name = formatConnectorName(type, typeId);
    c.connected = connected;
    c.possibleCrtcsMask = possibleCrtcsMask;
    c.currentCrtcId = currentCrtcId;
    c.physicalWidthMm = 597;
    c.physicalHeightMm = 336;
    c.make = "DEL";
    c.model = "U2723QE";
    c.serial = "SN-" + std::to_string(id);
    c.modes.push_back(kmsModeFromRaw(makeRawMode(1920, 1080, 148500, 2200, 1125, true)));
    c.modes.push_back(kmsModeFromRaw(makeRawMode(1280, 720, 74250, 1650, 750, false)));
    c.props.crtcId = 1001;
    c.props.linkStatus = 1002;
    c.props.maxBpc = 1003;
    c.props.vrrCapable = 1004;
    c.hasLinkStatus = true;
    c.linkStatus = DRM_MODE_LINK_STATUS_GOOD;
    c.hasMaxBpc = true;
    c.minBpc = 8;
    c.maxBpc = 12;
    c.vrrCapable = true;
    return c;
}

KmsCrtcInfo makeCrtc(std::uint32_t id, std::uint32_t pipeIndex, std::uint32_t inheritedModeBlob = 0,
                     std::uint32_t gammaLutSize = 256)
{
    KmsCrtcInfo c;
    c.crtcId = id;
    c.pipeIndex = pipeIndex;
    c.active = (inheritedModeBlob != 0);
    c.inheritedModeBlobId = inheritedModeBlob;
    c.gammaLutSize = gammaLutSize;
    c.props.active = 2001;
    c.props.modeId = 2002;
    c.props.gammaLut = gammaLutSize > 0 ? 2003 : 0;
    c.props.gammaLutSize = gammaLutSize > 0 ? 2004 : 0;
    c.props.vrrEnabled = 2005;
    return c;
}

KmsPlaneInfo makePlane(std::uint32_t id, std::uint32_t possibleCrtcsMask, KmsPlaneType type)
{
    KmsPlaneInfo p;
    p.planeId = id;
    p.possibleCrtcsMask = possibleCrtcsMask;
    p.type = type;
    p.formats = {
        DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_XRGB2101010, DRM_FORMAT_MOD_LINEAR},
    };
    p.props.type = 3001;
    p.props.fbId = 3002;
    p.props.crtcId = 3003;
    p.props.crtcX = 3004;
    p.props.crtcY = 3005;
    p.props.crtcW = 3006;
    p.props.crtcH = 3007;
    p.props.srcX = 3008;
    p.props.srcY = 3009;
    p.props.srcW = 3010;
    p.props.srcH = 3011;
    p.props.inFenceFd = 3012;
    p.props.fbDamageClips = 3013;
    if (type == KmsPlaneType::Cursor) {
        p.props.hotspotX = 3014;
        p.props.hotspotY = 3015;
    }
    return p;
}

struct RecordedAtomicCall
{
    std::vector<AtomicPropUpdate> updates;
    std::uint32_t flags = 0;
};

/// The value that @p call gives a property, or none when the call leaves it alone.
std::optional<std::uint64_t> valueInCall(const RecordedAtomicCall& call, std::uint32_t objectId, std::uint32_t propId)
{
    for (const AtomicPropUpdate& u : call.updates) {
        if (u.objectId == objectId && u.propId == propId) {
            return u.value;
        }
    }
    return std::nullopt;
}

/// What the kernel keeps between two requests. A value of 0 means none.
struct KernelKmsState
{
    struct Crtc
    {
        std::uint64_t active = 0;
        std::uint64_t mode = 0;
    };
    struct Plane
    {
        std::uint64_t crtc = 0;
        std::uint64_t fb = 0;
    };
    std::unordered_map<std::uint32_t, std::uint64_t> crtcOfConnector;
    std::unordered_map<std::uint32_t, Crtc> crtcs;
    std::unordered_map<std::uint32_t, Plane> planes;
};

struct MockKmsState
{
    std::vector<KmsConnectorInfo> connectors;
    std::vector<KmsCrtcInfo> crtcs;
    std::vector<KmsPlaneInfo> planes;

    std::uint32_t nextBlobId = 100;
    std::uint32_t nextFbId = 500;
    std::uint32_t nextDumbHandle = 900;
    std::unordered_map<int, std::uint32_t> primeFdHandles;
    std::uint32_t nextAutoHandle = 700;

    std::unordered_set<std::uint32_t> liveBlobs;
    std::vector<std::uint32_t> destroyedBlobs;
    std::unordered_set<std::uint32_t> liveFbs;
    std::vector<std::uint32_t> closedHandles;
    std::vector<RecordedAtomicCall> atomicCalls;
    std::vector<KmsPageFlipEvent> pendingFlips;

    bool timestampMonotonic = true;
    bool rejectAllTestOnly = false;
    /// Reject a CRTC that goes on with no primary FB, as real drivers do.
    bool rejectActiveWithoutFb = false;
    bool failDumbBuffer = false;
    /// Refuse each mode of this width, as a monitor behind a weak link does.
    int refusedModeWidth = 0;
    /// Refuse the metadata of HDR.
    bool refusesHdr = false;
    /// Refuse 10 bits for each channel, as a slow link does.
    bool refusesTenBits = false;
    /// Refuse each request after which more than this number of CRTCs is on, as the bandwidth of a card does.
    std::ptrdiff_t maxActiveCrtcs = std::numeric_limits<std::ptrdiff_t>::max();
    /// A CRTC that another session left on, for a connector that we use with another CRTC. The kernel rejects each
    /// request that leaves this CRTC on with no connector.
    std::uint32_t foreignCrtc = 0;
    /// Reject what drm_atomic_check_only() and drm_atomic_helper_check_modeset() of the kernel reject, and what drivers
    /// reject with it: two connectors on one CRTC, and a plane on a CRTC with no mode.
    bool checkAsKernel = true;
    KernelKmsState kernel;
    /// Reject each request that turns more than one CRTC off.
    bool rejectSeveralCrtcsOff = false;
    /// Reject each request that takes this connector from its CRTC, but not the one that turns all CRTCs off.
    std::uint32_t stuckConnector = 0;
    /// Reject each request that turns this CRTC off.
    std::uint32_t stuckCrtc = 0;
    /// KmsPageFlipEvent::owner of the last flip.
    std::uint64_t lastFlipOwner = 0;
    bool rejectCursorPlane = false;
    bool failCommit = false;
    int failBlobAfterCount = -1;
    int blobsCreatedCount = 0;
    std::unordered_map<std::uint32_t, std::uint8_t*> dumbBuffersByFb;
    std::unordered_map<std::uint32_t, std::size_t> dumbBufferSizesByFb;
    std::uint32_t activePrimaryFbId = 0;
};

class MockKmsOps final : public IKmsOps
{
public:
    explicit MockKmsOps(std::shared_ptr<MockKmsState> state)
        : m_state(std::move(state))
    {
    }

    bool initCaps(int /*drmFd*/, std::uint32_t& outCursorW, std::uint32_t& outCursorH, bool& outAddFb2Modifiers,
                  bool& outTimestampMonotonic) override
    {
        outCursorW = 64;
        outCursorH = 64;
        outAddFb2Modifiers = true;
        outTimestampMonotonic = m_state->timestampMonotonic;
        return true;
    }

    bool probeResources(int /*drmFd*/, std::vector<KmsConnectorInfo>& outConnectors, std::vector<KmsCrtcInfo>& outCrtcs,
                        std::vector<KmsPlaneInfo>& outPlanes) override
    {
        outConnectors = m_state->connectors;
        outCrtcs = m_state->crtcs;
        outPlanes = m_state->planes;
        return true;
    }

    std::uint32_t connectorCrtc(int /*drmFd*/, const KmsConnectorInfo& connector) override
    {
        const auto it = m_state->kernel.crtcOfConnector.find(connector.connectorId);
        return it == m_state->kernel.crtcOfConnector.end() ? 0 : static_cast<std::uint32_t>(it->second);
    }

    std::uint32_t planeCrtc(int /*drmFd*/, std::uint32_t planeId) override
    {
        const auto it = m_state->kernel.planes.find(planeId);
        return it == m_state->kernel.planes.end() ? 0 : static_cast<std::uint32_t>(it->second.crtc);
    }

    bool createPropertyBlob(int /*drmFd*/, const void* data, std::size_t length, std::uint32_t& outBlobId) override
    {
        if (m_state->refusesHdr && length == sizeof(hdr_output_metadata)) {
            return false;
        }
        if (m_state->refusedModeWidth != 0 && length == sizeof(drm_mode_modeinfo)
            && static_cast<const drm_mode_modeinfo*>(data)->hdisplay == m_state->refusedModeWidth) {
            return false;
        }
        if (m_state->failBlobAfterCount >= 0 && m_state->blobsCreatedCount >= m_state->failBlobAfterCount) {
            return false;
        }
        ++m_state->blobsCreatedCount;
        outBlobId = m_state->nextBlobId++;
        m_state->liveBlobs.insert(outBlobId);
        return true;
    }

    bool destroyPropertyBlob(int /*drmFd*/, std::uint32_t blobId) override
    {
        m_state->destroyedBlobs.push_back(blobId);
        m_state->liveBlobs.erase(blobId);
        return true;
    }

    int atomicCommit(int /*drmFd*/, std::span<const AtomicPropUpdate> updates, std::uint32_t flags,
                     void* userData) override
    {
        RecordedAtomicCall rec;
        rec.updates.assign(updates.begin(), updates.end());
        rec.flags = flags;
        m_state->atomicCalls.push_back(rec);

        const bool isTest = (flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
        if (isTest && m_state->rejectAllTestOnly) {
            return -EINVAL;
        }
        if (m_state->refusesTenBits && std::ranges::any_of(updates, [](const AtomicPropUpdate& u) {
                return u.propId == 1003 && u.value >= 10;
            })) {
            return -EINVAL;
        }
        if (m_state->rejectSeveralCrtcsOff
            && std::count_if(updates.begin(), updates.end(),
                             [](const AtomicPropUpdate& u) {
                                 return u.propId == 2001 && u.value == 0;
                             })
                > 1) {
            return -EINVAL;
        }
        const auto crtcsOff = std::ranges::count_if(updates, [](const AtomicPropUpdate& u) {
            return u.propId == 2001 && u.value == 0;
        });
        if (m_state->stuckConnector != 0 && crtcsOff != std::ssize(m_state->crtcs)
            && std::ranges::any_of(updates, [this](const AtomicPropUpdate& u) {
                   return u.objectId == m_state->stuckConnector && u.propId == 1001 && u.value == 0;
               })) {
            return -EINVAL;
        }
        if (m_state->stuckCrtc != 0 && std::ranges::any_of(updates, [this](const AtomicPropUpdate& u) {
                return u.objectId == m_state->stuckCrtc && u.propId == 2001 && u.value == 0;
            })) {
            return -EINVAL;
        }
        if (m_state->foreignCrtc != 0) {
            const bool turnsOff = std::any_of(updates.begin(), updates.end(), [this](const AtomicPropUpdate& u) {
                return u.objectId == m_state->foreignCrtc && u.propId == 2001 && u.value == 0;
            });
            if (!turnsOff) {
                return -EINVAL;
            }
            if (!isTest) {
                m_state->foreignCrtc = 0;
            }
        }
        KernelKmsState kernel = m_state->kernel;
        if (!applyAsKernel(kernel, updates, flags) && m_state->checkAsKernel) {
            return -EINVAL;
        }
        if (std::ranges::count_if(kernel.crtcs,
                                  [](const auto& entry) {
                                      return entry.second.active != 0;
                                  })
            > m_state->maxActiveCrtcs) {
            return -EINVAL;
        }
        if (m_state->rejectActiveWithoutFb) {
            const bool goesOn = std::any_of(updates.begin(), updates.end(), [this](const AtomicPropUpdate& u) {
                return u.value == 1
                    && std::any_of(m_state->crtcs.begin(), m_state->crtcs.end(), [&u](const KmsCrtcInfo& c) {
                           return u.objectId == c.crtcId && u.propId == c.props.active;
                       });
            });
            const bool hasFb = std::any_of(updates.begin(), updates.end(), [this](const AtomicPropUpdate& u) {
                return u.value != 0
                    && std::any_of(m_state->planes.begin(), m_state->planes.end(), [&u](const KmsPlaneInfo& p) {
                           return p.type == KmsPlaneType::Primary && u.objectId == p.planeId
                               && u.propId == p.props.fbId;
                       });
            });
            if (goesOn && !hasFb) {
                return -EINVAL;
            }
        }
        if (m_state->rejectCursorPlane) {
            for (const AtomicPropUpdate& u : updates) {
                for (const KmsPlaneInfo& p : m_state->planes) {
                    if (p.type == KmsPlaneType::Cursor && u.objectId == p.planeId && u.propId == p.props.fbId
                        && u.value != 0) {
                        return -EINVAL;
                    }
                }
            }
        }
        if (!isTest && m_state->failCommit) {
            return -EIO;
        }
        if (!isTest) {
            m_state->kernel = std::move(kernel);
            if ((flags & DRM_MODE_PAGE_FLIP_EVENT) != 0) {
                m_state->lastFlipOwner = reinterpret_cast<std::uintptr_t>(userData);
            }
            std::uint32_t wbFbId = 0;
            std::uint64_t wbFencePtr = 0;
            for (const AtomicPropUpdate& u : updates) {
                for (const KmsPlaneInfo& p : m_state->planes) {
                    if (p.type == KmsPlaneType::Primary && u.objectId == p.planeId && u.propId == p.props.fbId
                        && u.value != 0) {
                        m_state->activePrimaryFbId = static_cast<std::uint32_t>(u.value);
                    }
                }
                for (const KmsConnectorInfo& c : m_state->connectors) {
                    if (c.isWriteback && u.objectId == c.connectorId) {
                        if (u.propId == c.props.writebackFbId) {
                            wbFbId = static_cast<std::uint32_t>(u.value);
                        } else if (u.propId == c.props.writebackOutFencePtr) {
                            wbFencePtr = u.value;
                        }
                    }
                }
            }
            if (wbFbId != 0) {
                const auto dstIt = m_state->dumbBuffersByFb.find(wbFbId);
                const auto dstSzIt = m_state->dumbBufferSizesByFb.find(wbFbId);
                const auto srcIt = m_state->dumbBuffersByFb.find(m_state->activePrimaryFbId);
                const auto srcSzIt = m_state->dumbBufferSizesByFb.find(m_state->activePrimaryFbId);
                if (dstIt != m_state->dumbBuffersByFb.end() && dstSzIt != m_state->dumbBufferSizesByFb.end()
                    && srcIt != m_state->dumbBuffersByFb.end() && srcSzIt != m_state->dumbBufferSizesByFb.end()) {
                    const std::size_t copyBytes = std::min(dstSzIt->second, srcSzIt->second);
                    std::memcpy(dstIt->second, srcIt->second, copyBytes);
                }
                if (wbFencePtr != 0) {
                    const int fenceFd = ::eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
                    if (fenceFd >= 0) {
                        auto* const fdOut = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(wbFencePtr));
                        *fdOut = fenceFd;
                    }
                }
            }
        }
        return 0;
    }

    bool primeFdToHandle(int /*drmFd*/, int primeFd, std::uint32_t& outHandle) override
    {
        if (const auto it = m_state->primeFdHandles.find(primeFd); it != m_state->primeFdHandles.end()) {
            outHandle = it->second;
            return true;
        }
        outHandle = m_state->nextAutoHandle++;
        return true;
    }

    bool closeBufferHandle(int /*drmFd*/, std::uint32_t handle) override
    {
        m_state->closedHandles.push_back(handle);
        return true;
    }

    bool addFb2(int /*drmFd*/, std::uint32_t /*width*/, std::uint32_t /*height*/, std::uint32_t /*drmFormat*/,
                const std::array<std::uint32_t, 4>& /*handles*/, const std::array<std::uint32_t, 4>& /*pitches*/,
                const std::array<std::uint32_t, 4>& /*offsets*/, const std::array<std::uint64_t, 4>& /*modifiers*/,
                bool /*useModifiers*/, std::uint32_t& outFbId) override
    {
        outFbId = m_state->nextFbId++;
        m_state->liveFbs.insert(outFbId);
        return true;
    }

    bool removeFb(int /*drmFd*/, std::uint32_t fbId) override
    {
        m_state->liveFbs.erase(fbId);
        return true;
    }

    bool createDumbBuffer(int /*drmFd*/, std::uint32_t width, std::uint32_t height, std::uint32_t /*drmFormat*/,
                          KmsDumbBuffer& outBuffer) override
    {
        if (m_state->failDumbBuffer) {
            return false;
        }
        outBuffer.handle = m_state->nextDumbHandle++;
        outBuffer.fbId = m_state->nextFbId++;
        outBuffer.width = width;
        outBuffer.height = height;
        outBuffer.pitch = width * 4;
        outBuffer.size = static_cast<std::uint64_t>(outBuffer.pitch) * height;
        auto* storage = new std::uint8_t[outBuffer.size]();
        outBuffer.mapped = storage;
        m_state->liveFbs.insert(outBuffer.fbId);
        m_state->dumbBuffersByFb[outBuffer.fbId] = storage;
        m_state->dumbBufferSizesByFb[outBuffer.fbId] = static_cast<std::size_t>(outBuffer.size);
        return true;
    }

    void destroyDumbBuffer(int /*drmFd*/, KmsDumbBuffer& buffer) override
    {
        m_state->liveFbs.erase(buffer.fbId);
        m_state->dumbBuffersByFb.erase(buffer.fbId);
        m_state->dumbBufferSizesByFb.erase(buffer.fbId);
        delete[] buffer.mapped;
        buffer = KmsDumbBuffer{};
    }

    bool handleDrmEvents(int /*drmFd*/, std::vector<KmsPageFlipEvent>& outFlips) override
    {
        outFlips = m_state->pendingFlips;
        m_state->pendingFlips.clear();
        return true;
    }

private:
    /// Put @p updates into @p next, the state of before. Returns whether the kernel takes the request.
    [[nodiscard]] bool applyAsKernel(KernelKmsState& next, std::span<const AtomicPropUpdate> updates,
                                     std::uint32_t flags) const
    {
        const KernelKmsState before = next;
        std::unordered_set<std::uint64_t> touchedCrtcs;
        for (const AtomicPropUpdate& u : updates) {
            switch (u.propId) {
            case 1001:
                // A connector that a dock took away is gone, unless a CRTC still has it.
                if (next.crtcOfConnector[u.objectId] == 0
                    && !std::ranges::contains(m_state->connectors, u.objectId, &KmsConnectorInfo::connectorId)) {
                    return false;
                }
                touchedCrtcs.insert(next.crtcOfConnector[u.objectId]);
                touchedCrtcs.insert(u.value);
                next.crtcOfConnector[u.objectId] = u.value;
                break;
            case 2001:
                touchedCrtcs.insert(u.objectId);
                next.crtcs[u.objectId].active = u.value;
                break;
            case 2002:
                touchedCrtcs.insert(u.objectId);
                next.crtcs[u.objectId].mode = u.value;
                break;
            case 3002:
                next.planes[u.objectId].fb = u.value;
                break;
            case 3003:
                next.planes[u.objectId].crtc = u.value;
                break;
            default:
                break;
            }
        }
        const auto valueOf = [](const auto& map, std::uint64_t id) {
            const auto it = map.find(static_cast<std::uint32_t>(id));
            return it == map.end() ? typename std::remove_cvref_t<decltype(map)>::mapped_type{} : it->second;
        };
        const auto pipeBit = [this](std::uint64_t crtcId) {
            const auto it = std::ranges::find(m_state->crtcs, crtcId, &KmsCrtcInfo::crtcId);
            return it == m_state->crtcs.end() ? 0u : std::uint32_t{1} << it->pipeIndex;
        };

        std::unordered_set<std::uint64_t> crtcsWithConnector;
        for (const auto& [connectorId, crtcId] : next.crtcOfConnector) {
            const auto connector = std::ranges::find(m_state->connectors, connectorId, &KmsConnectorInfo::connectorId);
            if (crtcId == 0 || (connector != m_state->connectors.end() && connector->isWriteback)) {
                continue;
            }
            // No encoder of the connector can use the CRTC, or two connectors that cannot be clones share it.
            if ((connector != m_state->connectors.end() && (connector->possibleCrtcsMask & pipeBit(crtcId)) == 0)
                || !crtcsWithConnector.insert(crtcId).second) {
                return false;
            }
        }
        bool modeset = false;
        for (const std::uint64_t crtcId : touchedCrtcs) {
            if (crtcId == 0) {
                continue;
            }
            const KernelKmsState::Crtc crtc = valueOf(next.crtcs, crtcId);
            const KernelKmsState::Crtc old = valueOf(before.crtcs, crtcId);
            // "enabled/connectors mismatch" and "active without enabled": a CRTC is enabled when it has a mode.
            if ((crtc.mode != 0) != crtcsWithConnector.contains(crtcId) || (crtc.active != 0 && crtc.mode == 0)) {
                return false;
            }
            // "requesting event but off"
            if ((flags & DRM_MODE_PAGE_FLIP_EVENT) != 0 && crtc.active == 0 && old.active == 0) {
                return false;
            }
            modeset = modeset || crtc.active != old.active || crtc.mode != old.mode;
        }
        for (const auto& [connectorId, crtcId] : next.crtcOfConnector) {
            modeset = modeset || valueOf(before.crtcOfConnector, connectorId) != crtcId;
        }
        if (modeset && (flags & DRM_MODE_ATOMIC_ALLOW_MODESET) == 0) {
            return false;
        }
        return std::ranges::all_of(next.planes, [&](const auto& entry) {
            const auto& [planeId, plane] = entry;
            if (plane.crtc == 0 && plane.fb == 0) {
                return true;
            }
            const std::uint64_t oldCrtc = valueOf(before.planes, planeId).crtc;
            const auto info = std::ranges::find(m_state->planes, planeId, &KmsPlaneInfo::planeId);
            // A plane has both or none, does not go directly from one CRTC to another, and needs an enabled CRTC.
            return plane.crtc != 0 && plane.fb != 0 && (oldCrtc == 0 || oldCrtc == plane.crtc)
                && (info == m_state->planes.end() || (info->possibleCrtcsMask & pipeBit(plane.crtc)) != 0)
                && valueOf(next.crtcs, plane.crtc).mode != 0;
        });
    }

    std::shared_ptr<MockKmsState> m_state;
};

struct MockSeatState
{
    SeatSessionCallbacks callbacks{};
    int seatEventFd = -1;
    int nextDevId = 1;
    int disableAckCount = 0;
    int lastSwitchedVt = 0;
    std::unordered_set<int> openDevices;

    void triggerDisable()
    {
        if (callbacks.onDisableSeat) {
            callbacks.onDisableSeat(callbacks.userData);
        }
    }

    void triggerEnable()
    {
        if (callbacks.onEnableSeat) {
            callbacks.onEnableSeat(callbacks.userData);
        }
    }
};

class MockSeatOps final : public ISeatOps
{
public:
    explicit MockSeatOps(std::shared_ptr<MockSeatState> state)
        : m_state(std::move(state))
    {
    }

    ~MockSeatOps() override
    {
        close();
    }

    bool open(const SeatSessionCallbacks& callbacks) override
    {
        m_state->callbacks = callbacks;
        m_state->seatEventFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        m_state->triggerEnable();
        return m_state->seatEventFd >= 0;
    }

    void close() override
    {
        if (m_state->seatEventFd >= 0) {
            ::close(m_state->seatEventFd);
            m_state->seatEventFd = -1;
        }
        m_state->callbacks = SeatSessionCallbacks{};
    }

    int fd() const noexcept override
    {
        return m_state->seatEventFd;
    }

    std::string seatName() const override
    {
        return "seat0";
    }

    bool dispatch(int /*timeoutMs*/) override
    {
        if (m_state->seatEventFd >= 0) {
            std::uint64_t val = 0;
            (void)::read(m_state->seatEventFd, &val, sizeof(val));
        }
        return true;
    }

    int openDevice(const char* /*path*/, int& outFd) override
    {
        outFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (outFd < 0) {
            return -1;
        }
        const int id = m_state->nextDevId++;
        m_state->openDevices.insert(id);
        return id;
    }

    bool closeDevice(int deviceId) override
    {
        m_state->openDevices.erase(deviceId);
        return true;
    }

    bool acknowledgeDisable() override
    {
        ++m_state->disableAckCount;
        return true;
    }

    bool switchSession(int vtNumber) override
    {
        m_state->lastSwitchedVt = vtNumber;
        return true;
    }

private:
    std::shared_ptr<MockSeatState> m_state;
};

} // namespace

namespace Phase8Drm {

/// A compositor on the mock of the kernel, with a host that applies the configuration file as the program does.
struct HotplugRig
{
    std::shared_ptr<MockKmsState> kms = std::make_shared<MockKmsState>();
    std::shared_ptr<MockSeatState> seat = std::make_shared<MockSeatState>();
    QTemporaryDir dir;
    std::unique_ptr<PhosphorConfigManager> config;
    std::filesystem::path statePath; ///< The file of the stored configurations, for start()
    Compositor comp;
    DrmBackend* drm = nullptr;
    std::vector<OutputId> framesDue;
    std::vector<std::pair<std::string, StoredOutputProblem>> problems;
    int calls = 0;

    ~HotplugRig()
    {
        if (drm) {
            comp.shutdown();
        }
    }

    /// DP-1 is on CRTC 20. The connectors, CRTCs and planes can change before this.
    [[nodiscard]] bool start(const QByteArray& outputs, const QByteArray& display = "{}")
    {
        if (kms->connectors.empty()) {
            kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11)};
        }
        if (kms->crtcs.empty()) {
            kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
            kms->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary),
                           makePlane(31, 1u << 1, KmsPlaneType::Primary)};
        }
        kms->rejectActiveWithoutFb = true;
        QFile file(dir.filePath(QStringLiteral("config.json")));
        if (!file.open(QIODevice::WriteOnly)) {
            return false;
        }
        file.write(R"({"outputs": [)" + outputs + R"(], "display": )" + display + "}");
        file.close();
        config = std::make_unique<PhosphorConfigManager>(file.fileName());
        DrmBackendOptions opts;
        opts.enableUdev = false;
        opts.enableLibinput = false;
        opts.seatOps = std::make_unique<MockSeatOps>(seat);
        opts.kmsOps = std::make_unique<MockKmsOps>(kms);
        comp.setOutputConfigurationObserver(OutputConfigurationObserver{
            .userData = this,
            .onConfigurationDue =
                [](void* d, OutputId id) {
                    static_cast<HotplugRig*>(d)->configure(id);
                },
            .onStoredEntry =
                [](void* d, OutputId id, StoredOutputEntry& entry) {
                    auto* const self = static_cast<HotplugRig*>(d);
                    self->config->applyToStoredOutput(self->comp, id, entry);
                },
            .onStoredProblem =
                [](void* d, std::string_view name, StoredOutputProblem problem) {
                    static_cast<HotplugRig*>(d)->problems.emplace_back(name, problem);
                },
        });
        if (!config->reload() || (!statePath.empty() && !comp.setOutputConfigPath(statePath))
            || !comp.init(std::make_unique<DrmBackend>(std::move(opts)))) {
            return false;
        }
        drm = static_cast<DrmBackend*>(comp.backend());
        comp.setPlacementObserver(PlacementObserver{
            .userData = this,
            .onOutputAdded =
                [](void* d, OutputId id, const OutputHot&, const OutputCold&) {
                    static_cast<HotplugRig*>(d)->configure(id);
                },
        });
        drm->setFrameReadyCallback(
            [](void* d, OutputId id) {
                static_cast<HotplugRig*>(d)->framesDue.push_back(id);
            },
            this);
        return true;
    }

    void configure(OutputId id)
    {
        ++calls;
        (void)config->applyOutputConfig(comp, id);
    }

    [[nodiscard]] OutputId output(const char* name) const
    {
        return comp.outputByName(name);
    }

    [[nodiscard]] const KmsOutput* onConnector(std::uint32_t connectorId) const
    {
        return drm->kms().findOutputByConnector(connectorId);
    }

    /// Show a frame of the size that the output has.
    [[nodiscard]] bool present(OutputId id, std::uint64_t key, std::uint32_t format = DRM_FORMAT_XRGB8888)
    {
        const OutputHot* const hot = comp.outputs().hot(id);
        if (!hot) {
            return false;
        }
        DmabufExportInfo frame;
        frame.bufferKey = key;
        frame.width = hot->pixelWidth;
        frame.height = hot->pixelHeight;
        frame.drmFormat = format;
        frame.modifier = DRM_FORMAT_MOD_LINEAR;
        frame.planeCount = 1;
        frame.planes[0] = DmabufPlane{static_cast<int>(key), 0, static_cast<std::uint32_t>(hot->pixelWidth) * 4};
        return drm->presentDmabufFrame(id, frame, -1, {});
    }

    [[nodiscard]] bool completeFlip(std::uint32_t crtcId, std::uint64_t owner)
    {
        KmsPageFlipEvent event{crtcId, 100'000'000ULL, 1};
        event.owner = owner;
        kms->pendingFlips.push_back(event);
        return drm->dispatchPageFlips();
    }

    /// Whether the kernel shows a picture of @p connectorId on @p crtcId.
    [[nodiscard]] bool isLit(std::uint32_t connectorId, std::uint32_t crtcId) const
    {
        const KernelKmsState& kernel = kms->kernel;
        const auto route = kernel.crtcOfConnector.find(connectorId);
        const auto crtc = kernel.crtcs.find(crtcId);
        return route != kernel.crtcOfConnector.end() && route->second == crtcId && crtc != kernel.crtcs.end()
            && crtc->second.active != 0 && std::ranges::any_of(kernel.planes, [crtcId](const auto& entry) {
                   return entry.second.crtc == crtcId;
               });
    }

    /// Whether compositor and hardware have this configuration.
    [[nodiscard]] bool isConfigured(const char* name, std::int32_t width, double scale) const
    {
        const OutputId id = output(name);
        const OutputHot* const hot = comp.outputs().hot(id);
        const KmsOutput* const out = drm->kms().findOutputById(id);
        return hot && out && hot->pixelWidth == width && std::abs(hot->fractionalScale - scale) < 1e-3
            && out->currentMode.width == width;
    }

    /// Store a configuration for DP-1 and HDMI-A-1 together.
    void store(std::vector<StoredOutputEntry> entries)
    {
        StoredOutputProfile profile;
        profile.monitorSetKey = OutputConfigStore::makeMonitorSetKey(
            {OutputIdentity{"DP-1", "DEL", "U2723QE", "SN-10"}, OutputIdentity{"HDMI-A-1", "DEL", "U2723QE", "SN-11"}});
        profile.outputs = std::move(entries);
        comp.outputConfigStore().setProfile(std::move(profile));
    }

    [[nodiscard]] static StoredOutputEntry storedEntry(const char* name, std::int32_t width, std::int32_t height,
                                                       double scale)
    {
        StoredOutputEntry entry;
        entry.name = name;
        entry.width = width;
        entry.height = height;
        entry.scale = scale;
        return entry;
    }
};

} // namespace Phase8Drm

using Phase8Drm::HotplugRig;

class Phase8DrmTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testBipartiteCrtcMatching();
    void testInFormatsEdidAndMaxBpc();
    void testStagedCommitAndBlobRollback();
    void testPrimeFramebufferAndHandleRefcount();
    void testHardwareCursorTestOnlyFallbackAndShmRelease();
    void testMultiOutputAtomicConfigPowerAndGammaProtocols();
    void testPageFlipPresentationAndDamageClips();
    void testVtSwitchKeyReleaseAndLinkStatusBadHotplug();
    void testSessionHotkeys();
    void testWritebackConnectorExcludedAndCapturesScanout();
    void testOnlyModesOfTheMonitor();
    void testAHotpluggedOutputGetsItsConfiguration();
    void testTheConfigurationOfAHotplugThatCannotApplyAtOnce_data();
    void testTheConfigurationOfAHotplugThatCannotApplyAtOnce();
    void testAnOutputThatMovesWithAFlipInFlight();
    void testAnOutputThatMovesWhileItIsPoweredDown();
    void testAHotplugWhenTheHardwareRefusesToTurnOff_data();
    void testAHotplugWhenTheHardwareRefusesToTurnOff();
    void testADockThatEnumeratesAgain();
    void testAnOutputThatWentButStaysOn_data();
    void testAnOutputThatWentButStaysOn();
    void testAConnectorThatGoesAfterItsOutputChanged_data();
    void testAConnectorThatGoesAfterItsOutputChanged();
    void testADockThatGoesWhenOneCrtcStaysOn();
    void testAnOutputThatStaysOnKeepsItsFrame();
    void testAnOutputThatCannotMove_data();
    void testAnOutputThatCannotMove();
    void testAResumeWithARefusedMove();
    void testAnOutputThatGoesOffAndStays();
    void testAFlipThatIsPendingWhenTheCardGoesOff();
    void testThePlanesOfACrtcThatStaysOn();
    void testAResumeBeforeTheHotplug();
    void testAResumeWhenTheHardwareRefusesToTurnOff();
    void testAConnectorThatTheKernelForgotDuringAnotherSession();
    void testAMonitorThatGetsItsModesLater();
    void testAChoiceOfTheUserAfterARefusal_data();
    void testAChoiceOfTheUserAfterARefusal();
    void testAnEdidThatCannotBeRead();
    void testPlanesThatServeSeveralCrtcs();
    void testAnotherMonitorOnTheSameConnector_data();
    void testAnotherMonitorOnTheSameConnector();
    void testTheConfiguredModeAfterABadLink();
    void testTheConfigurationOfAnOutputThatStaysOff();
    void testASizeThatTheMonitorDoesNotHave();
    void testAMonitorChangeComesBackAfterARestart();
    void testAConfirmedChangeComesBackAfterARestart();
    void testNobodyConfirmsOnAnotherTerminal();
    void testTheOldStateComesBackAfterARefusal();
    void testAConfirmationAfterTheMonitorsChanged();
    void testKeptValuesOfAnotherSetEnd();
    void testAFaultyKeptValueIsLeftOut();
    void testKeptHdr();
    void testHdrOfAnEntryComesAfterTheOutputGoesOn();
    void testARefusalOfHdrKeepsNoOutputDark_data();
    void testARefusalOfHdrKeepsNoOutputDark();
    void testARefusalOfHdrKeepsTheProfile();
    void testARefusedFirstFrameWithHdrGoesOnInSdr_data();
    void testARefusedFirstFrameWithHdrGoesOnInSdr();
    void testARefusalOfHdrKeepsTheStoredMode();
    void testHdrAfterARefusalStays();
    void testARevertBringsTheRefusedHdrBack();
    void testAWakingMonitorTakesTheStoredModeWithoutHdr();
    void testAResumeWithARefusedHdrKeepsTheMonitorOn();
    void testAMonitorWithoutPictureAsksForEightBits_data();
    void testAMonitorWithoutPictureAsksForEightBits();
    void testTheRuleAppliesWhenTheStoredModeIsRefused();
    void testEachSetOfMonitorsHasItsOwnValues();
    void testAnEntryOfTheUserWinsOverAStoredValue();
    void testOneMonitorStaysOn();
    void testTheFileCannotTurnAllMonitorsOff();
    void testAMirrorFollowsItsSource();
    void testAMirrorLinkComesBack();
    void testAChainOfMirrorsInARequest();
    void testTheVrrModeWinsOverAStoredValue();
    void testAReloadKeepsTheStoredScale();
    void testTheOtherModesWhenAllMonitorsAreOff();
    void testAStoredFileWithBadValues();
    void testTwoProcessesKeepTheirSets();
    void testAChangeThatCannotBeSaved();
    void testKmsDpmsPowerOffWakeAndDeferredPageFlip();
    void testResumeWithTheRoutingOfAnotherSession_data();
    void testResumeWithTheRoutingOfAnotherSession();
    void testModeChangeWithAFrameOfAnotherSize_data();
    void testModeChangeWithAFrameOfAnotherSize();
    void testKmsDpmsVtSwitchHotplugAndHeadlessFallback();
    void testKmsDpmsWaylandProtocolsAndFailureRollback_data();
    void testKmsDpmsWaylandProtocolsAndFailureRollback();
    void testLiveVkmsAtomicScanoutAndWriteback();
};

void Phase8DrmTest::testBipartiteCrtcMatching()
{
    // Conn 10 supports CRTCs {0, 1}, Conn 11 supports only CRTC {0}, and Conn 12 supports {1, 2}.
    // Naive greedy picks CRTC 0 for Conn 10 and fails Conn 11. Bipartite matching matches all 3.
    const std::vector<KmsConnectorInfo> connectors = {
        makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, (1u << 0) | (1u << 1)),
        makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, (1u << 0)),
        makeConnector(12, DRM_MODE_CONNECTOR_eDP, 1, true, (1u << 1) | (1u << 2)),
        makeConnector(13, DRM_MODE_CONNECTOR_DisplayPort, 2, false, (1u << 0) | (1u << 1) | (1u << 2)),
    };
    const std::vector<KmsCrtcInfo> crtcs = {
        makeCrtc(20, 0),
        makeCrtc(21, 1),
        makeCrtc(22, 2),
    };
    const std::vector<KmsPlaneInfo> planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(31, 1u << 1, KmsPlaneType::Primary),
        makePlane(32, 1u << 2, KmsPlaneType::Primary), makePlane(40, 1u << 0, KmsPlaneType::Cursor),
        makePlane(41, 1u << 1, KmsPlaneType::Cursor),
    };

    const std::vector<KmsAssignment> res = matchConnectorsToCrtcs(connectors, crtcs, planes);
    QCOMPARE(res.size(), std::size_t{3});

    std::unordered_map<std::uint32_t, KmsAssignment> byConn;
    std::unordered_set<std::uint32_t> usedCrtcs;
    std::unordered_set<std::uint32_t> usedPrimary;
    for (const KmsAssignment& a : res) {
        byConn[a.connectorId] = a;
        QVERIFY(usedCrtcs.insert(a.crtcId).second);
        QVERIFY(usedPrimary.insert(a.primaryPlaneId).second);
    }
    QCOMPARE(byConn[11].crtcId, 20u);
    QCOMPARE(byConn[10].crtcId, 21u);
    QCOMPARE(byConn[12].crtcId, 22u);
    QCOMPARE(byConn[11].cursorPlaneId, 40u);
    QCOMPARE(byConn[10].cursorPlaneId, 41u);
    QCOMPARE(byConn[12].cursorPlaneId, 0u);

    // Verify existing CRTC assignments are preserved when valid.
    std::vector<KmsConnectorInfo> stable = {
        makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, (1u << 0) | (1u << 1), /*currentCrtcId=*/21),
        makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, (1u << 0) | (1u << 1), /*currentCrtcId=*/20),
    };
    const std::vector<KmsAssignment> preserved = matchConnectorsToCrtcs(stable, crtcs, planes);
    QCOMPARE(preserved.size(), std::size_t{2});
    QCOMPARE(preserved[0].connectorId, 10u);
    QCOMPARE(preserved[0].crtcId, 21u);
    QCOMPARE(preserved[1].connectorId, 11u);
    QCOMPARE(preserved[1].crtcId, 20u);
}

void Phase8DrmTest::testInFormatsEdidAndMaxBpc()
{
    // 1. Construct a valid drm_format_modifier_blob with 3 formats and 2 modifiers.
    const std::uint32_t fmts[3] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB2101010};
    drm_format_modifier mods[2]{};
    mods[0].formats = 0b111ULL;
    mods[0].offset = 0;
    mods[0].modifier = DRM_FORMAT_MOD_LINEAR;
    mods[1].formats = 0b101ULL;
    mods[1].offset = 0;
    mods[1].modifier = fourcc_mod_code(INTEL, 1);

    drm_format_modifier_blob hdr{};
    hdr.version = FORMAT_BLOB_CURRENT;
    hdr.count_formats = 3;
    hdr.formats_offset = sizeof(drm_format_modifier_blob);
    hdr.count_modifiers = 2;
    hdr.modifiers_offset = sizeof(drm_format_modifier_blob) + sizeof(fmts);

    std::vector<std::uint8_t> blob(hdr.modifiers_offset + sizeof(mods), 0);
    std::memcpy(blob.data(), &hdr, sizeof(hdr));
    std::memcpy(blob.data() + hdr.formats_offset, fmts, sizeof(fmts));
    std::memcpy(blob.data() + hdr.modifiers_offset, mods, sizeof(mods));

    const std::vector<DrmFormatModifier> parsed = parseInFormatsBlob(blob);
    QCOMPARE(parsed.size(), std::size_t{5});
    QCOMPARE(parsed[0], (DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}));
    QCOMPARE(parsed[2], (DrmFormatModifier{DRM_FORMAT_XRGB2101010, DRM_FORMAT_MOD_LINEAR}));
    QCOMPARE(parsed[3], (DrmFormatModifier{DRM_FORMAT_XRGB8888, fourcc_mod_code(INTEL, 1)}));
    QCOMPARE(parsed[4], (DrmFormatModifier{DRM_FORMAT_XRGB2101010, fourcc_mod_code(INTEL, 1)}));

    // Truncated blob returns empty without reading out of bounds.
    QVERIFY(parseInFormatsBlob(std::span(blob.data(), 8)).empty());

    // 2. Construct a valid 128-byte EDID with PNP "DEL", DTD 597x336mm, model "U2723QE", serial "ABC987".
    std::array<std::uint8_t, 128> edid{};
    const std::uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    std::memcpy(edid.data(), header, 8);
    edid[8] = 0x10;
    edid[9] = 0xAC;
    edid[21] = 60;
    edid[22] = 34;
    edid[54] = 0x02;
    edid[55] = 0x3A;
    edid[54 + 12] = static_cast<std::uint8_t>(597 & 0xFF);
    edid[54 + 13] = static_cast<std::uint8_t>(336 & 0xFF);
    edid[54 + 14] = static_cast<std::uint8_t>(((597 >> 8) << 4) | ((336 >> 8) & 0x0F));
    edid[72 + 3] = 0xFC;
    std::memcpy(edid.data() + 72 + 5, "U2723QE\n     ", 13);
    edid[90 + 3] = 0xFF;
    std::memcpy(edid.data() + 90 + 5, "ABC987\n      ", 13);

    const EdidMetadata meta = parseEdidMetadata(edid);
    QVERIFY(meta.valid);
    QCOMPARE(meta.make, std::string("DEL"));
    QCOMPARE(meta.model, std::string("U2723QE"));
    QCOMPARE(meta.serial, std::string("ABC987"));
    QCOMPARE(meta.physicalWidthMm, 597);
    QCOMPARE(meta.physicalHeightMm, 336);

    edid[0] = 0x42;
    QVERIFY(!parseEdidMetadata(edid).valid);

    // 3. Verify max bpc computation and clamping.
    QCOMPARE(computeMaxBpcForFormat(DRM_FORMAT_XRGB8888, 6, 12), std::uint64_t{8});
    QCOMPARE(computeMaxBpcForFormat(DRM_FORMAT_XRGB2101010, 6, 12), std::uint64_t{10});
    QCOMPARE(computeMaxBpcForFormat(DRM_FORMAT_XRGB2101010, 6, 8), std::uint64_t{8});
    QCOMPARE(computeMaxBpcForFormat(DRM_FORMAT_XBGR16161616F, 8, 12), std::uint64_t{12});
}

void Phase8DrmTest::testStagedCommitAndBlobRollback()
{
    auto state = std::make_shared<MockKmsState>();
    constexpr std::uint32_t kInheritedBlob = 77;
    state->liveBlobs.insert(kInheritedBlob);
    state->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0, 20)};
    state->connectors[0].linkStatus = DRM_MODE_LINK_STATUS_BAD;
    state->crtcs = {makeCrtc(20, 0, kInheritedBlob, 256)};
    state->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary)};

    KmsDevice kms(std::make_unique<MockKmsOps>(state));
    QVERIFY(kms.init(42));
    QVERIFY(kms.inheritedModeBlobs().count(kInheritedBlob) == 1);

    KmsStagedOutputState st;
    st.connectorId = 10;
    st.crtcId = 20;
    st.primaryPlaneId = 30;
    st.enabled = true;
    st.powerOn = true;
    st.hasMode = true;
    st.mode = state->connectors[0].modes[0];
    st.fullModesetRequired = true;
    st.clearLinkStatus = true;
    st.setMaxBpc = true;
    st.maxBpc = 10;
    st.hasGammaUpdate = true;
    st.gammaLut.resize(256);

    // 1. Mid-iteration blob creation failure rolls back the already-created MODE_ID blob.
    state->failBlobAfterCount = 1;
    state->blobsCreatedCount = 0;
    QVERIFY(!kms.testOrCommitStaged({st}, /*commit=*/true));
    QCOMPARE(state->liveBlobs.size(), std::size_t{1});
    QVERIFY(state->liveBlobs.count(kInheritedBlob) == 1);
    state->failBlobAfterCount = -1;

    // 2. Failing TEST_ONLY destroys temporary blobs and preserves inherited blob 77.
    state->rejectAllTestOnly = true;
    QVERIFY(!kms.testOrCommitStaged({st}, /*commit=*/true));
    QVERIFY(state->liveBlobs.count(kInheritedBlob) == 1);
    QCOMPARE(state->liveBlobs.size(), std::size_t{1});
    QVERIFY(std::find(state->destroyedBlobs.begin(), state->destroyedBlobs.end(), kInheritedBlob)
            == state->destroyedBlobs.end());

    // 3. Passing TEST_ONLY cleans up temporary blobs too.
    state->rejectAllTestOnly = false;
    QVERIFY(kms.testOrCommitStaged({st}, /*commit=*/false));
    QCOMPARE(state->liveBlobs.size(), std::size_t{1});
    QVERIFY(state->liveBlobs.count(kInheritedBlob) == 1);

    // 4. Failing real commit rolls back newly created blobs and leaves inherited blob untouched.
    state->failCommit = true;
    QVERIFY(!kms.testOrCommitStaged({st}, /*commit=*/true));
    QCOMPARE(state->liveBlobs.size(), std::size_t{1});
    QVERIFY(state->liveBlobs.count(kInheritedBlob) == 1);

    // 5. Succeeding commit sets max bpc and link-status=GOOD while keeping inherited blob untouched.
    state->failCommit = false;
    state->atomicCalls.clear();
    QVERIFY(kms.testOrCommitStaged({st}, /*commit=*/true));
    QVERIFY(state->liveBlobs.count(kInheritedBlob) == 1);
    KmsOutput* const out10 = kms.findOutputByConnector(10);
    QVERIFY(out10 != nullptr);
    const std::uint32_t firstModeBlob = out10->activeModeBlobId;
    QVERIFY(firstModeBlob != 0 && firstModeBlob != kInheritedBlob);
    QVERIFY(state->liveBlobs.count(firstModeBlob) == 1);

    bool sawMaxBpc = false;
    bool sawLinkGood = false;
    for (const AtomicPropUpdate& u : state->atomicCalls.back().updates) {
        if (u.objectId == 10 && u.propId == 1003 && u.value == 10) {
            sawMaxBpc = true;
        }
        if (u.objectId == 10 && u.propId == 1002 && u.value == DRM_MODE_LINK_STATUS_GOOD) {
            sawLinkGood = true;
        }
    }
    QVERIFY(sawMaxBpc);
    QVERIFY(sawLinkGood);

    // 6. Second modeset destroys our first compositor-owned mode blob and never touches inherited blob 77.
    st.mode = state->connectors[0].modes[1];
    QVERIFY(kms.testOrCommitStaged({st}, /*commit=*/true));
    QVERIFY(std::find(state->destroyedBlobs.begin(), state->destroyedBlobs.end(), firstModeBlob)
            != state->destroyedBlobs.end());
    QVERIFY(std::find(state->destroyedBlobs.begin(), state->destroyedBlobs.end(), kInheritedBlob)
            == state->destroyedBlobs.end());

    kms.shutdown();
    QVERIFY(std::find(state->destroyedBlobs.begin(), state->destroyedBlobs.end(), kInheritedBlob)
            == state->destroyedBlobs.end());
}

void Phase8DrmTest::testPrimeFramebufferAndHandleRefcount()
{
    auto state = std::make_shared<MockKmsState>();
    state->connectors = {
        makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0),
        makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1),
    };
    state->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
    state->planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary),
        makePlane(31, 1u << 1, KmsPlaneType::Primary),
    };
    // Two planes share GEM handle 777. A second buffer also references handle 777.
    state->primeFdHandles[101] = 777;
    state->primeFdHandles[102] = 777;
    state->primeFdHandles[201] = 888;

    KmsDevice kms(std::make_unique<MockKmsOps>(state));
    QVERIFY(kms.init(42));
    const OutputId oid0 = OutputId::pack(0, 1);
    const OutputId oid1 = OutputId::pack(1, 1);
    kms.bindOutputId(10, oid0);
    kms.bindOutputId(11, oid1);

    DmabufExportInfo buf1;
    buf1.bufferKey = 1;
    buf1.width = 1920;
    buf1.height = 1080;
    buf1.drmFormat = DRM_FORMAT_XRGB8888;
    buf1.modifier = DRM_FORMAT_MOD_LINEAR;
    buf1.planeCount = 2;
    buf1.planes[0] = DmabufPlane{101, 0, 1920 * 4};
    buf1.planes[1] = DmabufPlane{102, 1920 * 1080 * 4, 1920 * 4};

    DmabufExportInfo buf2 = buf1;
    buf2.bufferKey = 2;
    buf2.planeCount = 1;

    // Output 1 with the same bufferKey = 1 must get its own distinct FB (per-output keying).
    DmabufExportInfo out1Buf = buf1;
    out1Buf.planeCount = 1;
    out1Buf.planes[0] = DmabufPlane{201, 0, 1920 * 4};

    const std::uint32_t fb1 = kms.ensureDmabufFramebuffer(oid0, buf1);
    const std::uint32_t fb2 = kms.ensureDmabufFramebuffer(oid0, buf2);
    const std::uint32_t fbOut1 = kms.ensureDmabufFramebuffer(oid1, out1Buf);
    QVERIFY(fb1 != 0 && fb2 != 0 && fbOut1 != 0);
    QVERIFY(fb1 != fb2 && fb1 != fbOut1 && fb2 != fbOut1);
    QCOMPARE(kms.gemHandleRefCount(777), 3u);
    QCOMPARE(kms.gemHandleRefCount(888), 1u);

    // Present buf1 so it is pending/scanning out. Retiring it defers rmFB until superseded.
    OutputDamageRing::DamageList dmg;
    dmg.add(RectI{0, 0, 1920, 1080});
    QVERIFY(kms.presentDmabufFrame(oid0, buf1, -1, dmg));
    QVERIFY(kms.isBufferBusy(oid0, 1));
    kms.retireBuffer(oid0, 1);
    QVERIFY(state->liveFbs.count(fb1) == 1);
    QVERIFY(state->closedHandles.empty());

    // Importing a new buffer with key 1 after retiring must NOT resurrect retired fb1.
    const std::uint32_t fb1Replacement = kms.ensureDmabufFramebuffer(oid0, buf1);
    QVERIFY(fb1Replacement != 0 && fb1Replacement != fb1);
    kms.retireBuffer(oid0, 1);

    // Complete flip 1 so buf1 is scanning out and still busy.
    state->pendingFlips.push_back(KmsPageFlipEvent{20, 1'000'000'000ULL, 1});
    std::vector<KmsPageFlipEvent> flips;
    QVERIFY(kms.drainPageFlips(flips));
    QVERIFY(kms.isBufferBusy(oid0, 1));
    QVERIFY(state->liveFbs.count(fb1) == 1);

    // Present buf2 and complete flip 2. Retired fb1 is freed while handle 777 refcount drops to 1.
    QVERIFY(kms.presentDmabufFrame(oid0, buf2, -1, dmg));
    state->pendingFlips.push_back(KmsPageFlipEvent{20, 2'000'000'000ULL, 2});
    QVERIFY(kms.drainPageFlips(flips));
    QVERIFY(state->liveFbs.count(fb1) == 0);
    QCOMPARE(kms.gemHandleRefCount(777), 1u);
    QVERIFY(state->closedHandles.empty());

    // Shutdown releases remaining buffers and closes GEM handles 777 and 888 once each.
    kms.shutdown();
    QCOMPARE(std::count(state->closedHandles.begin(), state->closedHandles.end(), 777u), 1);
    QCOMPARE(std::count(state->closedHandles.begin(), state->closedHandles.end(), 888u), 1);
}

void Phase8DrmTest::testHardwareCursorTestOnlyFallbackAndShmRelease()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0)};
    kmsState->crtcs = {makeCrtc(20, 0)};
    kmsState->planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary),
        makePlane(40, 1u << 0, KmsPlaneType::Cursor),
    };
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    QCOMPARE(comp.outputs().size(), std::size_t{1});
    const OutputId oid = comp.outputs().ids().front();

    // Enable VRR on output 0 so we verify hardware cursor updates never clear adaptiveSync.
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    KmsOutput* const kmsOut = drm->kms().findOutputById(oid);
    QVERIFY(kmsOut != nullptr);
    kmsOut->adaptiveSync = true;

    SoftwareCursorState cursor;
    cursor.visible = true;
    cursor.logicalX = 100;
    cursor.logicalY = 120;
    cursor.hotspotX = 4;
    cursor.hotspotY = 7;
    cursor.width = 16;
    cursor.height = 16;
    comp.setSoftwareCursor(cursor);

    // 1. Hardware cursor plane accepts TEST_ONLY and stages cursorCommitPending. VRR stays enabled.
    comp.syncBackendHardwareCursor();
    QVERIFY(comp.backend()->usesHardwareCursor(oid));
    QVERIFY(kmsOut->adaptiveSync);
    QVERIFY(kmsOut->cursorCommitPending);
    QCOMPARE(kmsOut->cursorHotspotX, 4);
    QCOMPARE(kmsOut->cursorHotspotY, 7);

    // Verify HOTSPOT_X (3014) and HOTSPOT_Y (3015) were programmed in the cursor TEST_ONLY request.
    auto findPropInLastCall = [&](std::uint32_t objId, std::uint32_t propId, std::uint64_t& outVal) -> bool {
        if (kmsState->atomicCalls.empty()) {
            return false;
        }
        for (const AtomicPropUpdate& u : kmsState->atomicCalls.back().updates) {
            if (u.objectId == objId && u.propId == propId) {
                outVal = u.value;
                return true;
            }
        }
        return false;
    };
    std::uint64_t propHotX = 0;
    std::uint64_t propHotY = 0;
    QVERIFY(findPropInLastCall(40, 3014, propHotX));
    QVERIFY(findPropInLastCall(40, 3015, propHotY));
    QCOMPARE(propHotX, 4ULL);
    QCOMPARE(propHotY, 7ULL);

    // Flushing standalone cursor commit on an active scanout FB clears cursorCommitPending cleanly.
    kmsOut->currentFbId = 500;
    kmsOut->fullModesetRequired = false;
    kmsState->kernel.crtcOfConnector[10] = 20;
    kmsState->kernel.crtcs[20] = {.active = 1, .mode = 1};
    kmsState->kernel.planes[30] = {.crtc = 20, .fb = 500};
    comp.backend()->flushHardwareCursor(oid);
    QVERIFY(!kmsOut->cursorCommitPending);
    QVERIFY(drm->hasPendingPageFlip(oid));
    QVERIFY(findPropInLastCall(40, 3014, propHotX));
    QVERIFY(findPropInLastCall(40, 3015, propHotY));
    QCOMPARE(propHotX, 4ULL);
    QCOMPARE(propHotY, 7ULL);
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 500'000'000ULL, 1});
    QVERIFY(drm->dispatchPageFlips());
    QVERIFY(!drm->hasPendingPageFlip(oid));

    comp.damageAllOutputs();
    OutputFramePlan plan(comp.frameArena().resource());
    comp.buildOutputPlan(oid, 1, plan);
    QVERIFY(plan.draws.empty());

    // 2. Repeated sync with unchanged committed cursor issues zero redundant atomic commits.
    const std::size_t callsBeforeNoOp = kmsState->atomicCalls.size();
    comp.syncBackendHardwareCursor();
    QCOMPARE(kmsState->atomicCalls.size(), callsBeforeNoOp);

    // 2b. Changing hotspot alone triggers a new cursor plane update with updated HOTSPOT_X/Y.
    cursor.logicalX = 105;
    cursor.logicalY = 123;
    cursor.hotspotX = 9;
    cursor.hotspotY = 10;
    comp.setSoftwareCursor(cursor);
    comp.syncBackendHardwareCursor();
    QVERIFY(kmsState->atomicCalls.size() > callsBeforeNoOp);
    QVERIFY(kmsOut->cursorCommitPending);
    QCOMPARE(kmsOut->cursorHotspotX, 9);
    QCOMPARE(kmsOut->cursorHotspotY, 10);
    QVERIFY(findPropInLastCall(40, 3014, propHotX));
    QVERIFY(findPropInLastCall(40, 3015, propHotY));
    QCOMPARE(propHotX, 9ULL);
    QCOMPARE(propHotY, 10ULL);
    comp.backend()->flushHardwareCursor(oid);
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 510'000'000ULL, 2});
    QVERIFY(drm->dispatchPageFlips());

    // 2c. Compositor shape cursor with no on-disk XCursor theme uploads built-in crisp arrow fallback (not a white
    // square).
    {
        CursorConfig curCfg;
        curCfg.size = 24;
        curCfg.sizeExplicit = true;
        comp.setCursorConfig(curCfg);
        comp.cursorThemeCache().setSearchPathsOverride({});
        comp.input().setPointerPosition(105.0, 123.0);
        comp.input().cursorState().hasSurface = false;
        comp.input().cursorState().surface = SurfaceId{};
        comp.input().cursorState().shape = 1u; // default arrow
        comp.notifyCursorChanged(/*ensureVisible=*/true);
        comp.syncBackendHardwareCursor();
        QVERIFY(comp.backend()->usesHardwareCursor(oid));
        QVERIFY(kmsOut->cursorFbId != 0);
        const CursorBitmap& expectedArrow = comp.resolveCursorSprite(1u, 1.0);
        QCOMPARE(kmsOut->cursorHotspotX, expectedArrow.hotspotX);
        QCOMPARE(kmsOut->cursorHotspotY, expectedArrow.hotspotY);

        const KmsDumbBuffer* activeBuf = nullptr;
        for (const KmsDumbBuffer& b : kmsOut->cursorBuffers) {
            if (b.fbId == kmsOut->cursorFbId && b.mapped) {
                activeBuf = &b;
                break;
            }
        }
        QVERIFY(activeBuf != nullptr);
        // Top-left corner (0, 0) in ARGB8888 (little-endian BGRA) must be transparent.
        QCOMPARE(activeBuf->mapped[3], std::uint8_t{0});
        int hwWhitePx = 0;
        int hwOutlinePx = 0;
        for (int y = 0; y < expectedArrow.height; ++y) {
            const std::uint8_t* row = activeBuf->mapped + static_cast<std::ptrdiff_t>(y) * activeBuf->pitch;
            for (int x = 0; x < expectedArrow.width; ++x) {
                const std::uint8_t b = row[x * 4 + 0];
                const std::uint8_t g = row[x * 4 + 1];
                const std::uint8_t r = row[x * 4 + 2];
                const std::uint8_t a = row[x * 4 + 3];
                if (a == 255u && r >= 245u && g >= 245u && b >= 245u) {
                    ++hwWhitePx;
                } else if (a >= 200u && r <= 60u && g <= 60u && b <= 60u) {
                    ++hwOutlinePx;
                }
            }
        }
        QVERIFY(hwWhitePx >= 40);
        QVERIFY(hwOutlinePx >= 30);

        comp.backend()->flushHardwareCursor(oid);
        kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 515'000'000ULL, 3});
        QVERIFY(drm->dispatchPageFlips());
    }

    // 3. Client SHM cursor surface releases its wl_buffer once hardware cursor copies pixels.
    wl_display* const cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    struct CursorClient
    {
        wl_compositor* compositor = nullptr;
        wl_shm* shm = nullptr;
        bool bufferReleased = false;
    } cc;
    wl_registry* const reg = wl_display_get_registry(cDisp);
    wl_surface* curSurf = nullptr;
    wl_shm_pool* pool = nullptr;
    wl_buffer* shmBuf = nullptr;
    int shmFd = -1;
    auto clientGuard = qScopeGuard([&]() {
        if (shmBuf) {
            wl_buffer_destroy(shmBuf);
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
        }
        if (shmFd >= 0) {
            ::close(shmFd);
        }
        if (curSurf) {
            wl_surface_destroy(curSurf);
        }
        if (cc.shm) {
            wl_shm_destroy(cc.shm);
        }
        if (cc.compositor) {
            wl_compositor_destroy(cc.compositor);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        wl_display_disconnect(cDisp);
    });

    static const wl_registry_listener kRegL = {
        .global =
            [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                auto* s = static_cast<CursorClient*>(data);
                if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                    s->compositor = static_cast<wl_compositor*>(
                        wl_registry_bind(r, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
                } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                    s->shm = static_cast<wl_shm*>(wl_registry_bind(r, name, &wl_shm_interface, 1));
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &cc);
    pumpWayland(comp, cDisp);
    QVERIFY(cc.compositor && cc.shm);

    curSurf = wl_compositor_create_surface(cc.compositor);
    pumpWayland(comp, cDisp);
    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId curSid = comp.surfaces().ids().front();
    SurfaceHot* const curSh = comp.surfaces().hot(curSid);
    QVERIFY(curSh != nullptr);
    curSh->role = SurfaceRole::Cursor;

    shmFd = ::memfd_create("phosphor-hwcursor", MFD_CLOEXEC);
    QVERIFY(shmFd >= 0);
    QVERIFY(::ftruncate(shmFd, 16 * 16 * 4) == 0);
    pool = wl_shm_create_pool(cc.shm, shmFd, 16 * 16 * 4);
    shmBuf = wl_shm_pool_create_buffer(pool, 0, 16, 16, 16 * 4, WL_SHM_FORMAT_ARGB8888);
    static const wl_buffer_listener kBufL = {
        .release =
            [](void* data, wl_buffer*) {
                static_cast<CursorClient*>(data)->bufferReleased = true;
            },
    };
    wl_buffer_add_listener(shmBuf, &kBufL, &cc);
    wl_surface_attach(curSurf, shmBuf, 0, 0);
    wl_surface_commit(curSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();

    cursor.surface = curSid;
    comp.setSoftwareCursor(cursor);
    comp.syncBackendHardwareCursor();
    QVERIFY(comp.backend()->usesHardwareCursor(oid));
    pumpWayland(comp, cDisp);
    QVERIFY(cc.bufferReleased);

    // 4. Cursor surface with bufferScale == 2 falls back to software cursor cleanly.
    curSh->committed.bufferScale = 2;
    comp.syncBackendHardwareCursor();
    QVERIFY(!comp.backend()->usesHardwareCursor(oid));
    curSh->committed.bufferScale = 1;

    // 5. Cursor plane rejecting TEST_ONLY falls back to software cursor quad.
    kmsState->rejectCursorPlane = true;
    comp.syncBackendHardwareCursor();
    QVERIFY(!comp.backend()->usesHardwareCursor(oid));

    comp.damageAllOutputs();
    OutputFramePlan fallbackPlan(comp.frameArena().resource());
    comp.buildOutputPlan(oid, 2, fallbackPlan);
    QCOMPARE(fallbackPlan.draws.size(), std::size_t{1});
    QCOMPARE(fallbackPlan.draws[0].op, DrawOpKind::TexturedSurface);

    // 6. Rotating output 90 degrees falls back to software cursor.
    kmsState->rejectCursorPlane = false;
    cursor.surface = {};
    comp.setSoftwareCursor(cursor);
    comp.syncBackendHardwareCursor();
    QVERIFY(comp.backend()->usesHardwareCursor(oid));

    QVERIFY(comp.setOutputTransform(oid, WL_OUTPUT_TRANSFORM_90));
    comp.syncBackendHardwareCursor();
    QVERIFY(!comp.backend()->usesHardwareCursor(oid));
}

void Phase8DrmTest::testMultiOutputAtomicConfigPowerAndGammaProtocols()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {
        makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0),
        makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1),
    };
    // CRTC 20 has 256-entry hardware GAMMA_LUT. CRTC 21 uses software gamma fallback.
    kmsState->crtcs = {
        makeCrtc(20, 0, 0, /*gammaLutSize=*/256),
        makeCrtc(21, 1, 0, /*gammaLutSize=*/0),
    };
    kmsState->planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary),
        makePlane(31, 1u << 1, KmsPlaneType::Primary),
    };
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    QCOMPARE(comp.outputs().size(), std::size_t{2});

    const OutputId out0 = comp.outputByName("DP-1");
    const OutputId out1 = comp.outputByName("HDMI-A-1");
    QVERIFY(out0.isValid() && out1.isValid());
    QVERIFY(comp.backend()->supportsHardwareGamma(out0));
    QCOMPARE(comp.backend()->hardwareGammaSize(out0), 256u);
    QVERIFY(!comp.backend()->supportsHardwareGamma(out1));
    QCOMPARE(comp.backend()->hardwareGammaSize(out1), 0u);

    // Connect a privileged client exercising zwlr_output_manager_v1, zwlr_output_power_v1,
    // and zwlr_gamma_control_v1 over the real Wayland socket.
    wl_display* const cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);

    struct HeadRec
    {
        zwlr_output_head_v1* head = nullptr;
        std::string name;
        bool enabled = false;
        std::vector<zwlr_output_mode_v1*> modes;
        int finishedModes = 0;
    };
    struct Client
    {
        zwlr_output_manager_v1* outMgr = nullptr;
        zwlr_output_power_manager_v1* powerMgr = nullptr;
        zwlr_gamma_control_manager_v1* gammaMgr = nullptr;
        std::vector<wl_output*> wlOutputs;
        std::vector<std::unique_ptr<HeadRec>> heads;
        std::uint32_t serial = 0;
        int cfgSucceeded = 0;
        int cfgFailed = 0;
        int powerFailed = 0;
        std::uint32_t gammaSize = 0;
        int gammaFailed = 0;
    } c;

    wl_registry* const reg = wl_display_get_registry(cDisp);
    zwlr_output_power_v1* powerObj = nullptr;
    zwlr_gamma_control_v1* gammaObj = nullptr;
    auto clientGuard = qScopeGuard([&]() {
        if (gammaObj) {
            zwlr_gamma_control_v1_destroy(gammaObj);
        }
        if (powerObj) {
            zwlr_output_power_v1_destroy(powerObj);
        }
        for (auto& h : c.heads) {
            for (zwlr_output_mode_v1* m : h->modes) {
                zwlr_output_mode_v1_release(m);
            }
            if (h->head) {
                zwlr_output_head_v1_release(h->head);
            }
        }
        for (wl_output* o : c.wlOutputs) {
            wl_output_destroy(o);
        }
        if (c.gammaMgr) {
            zwlr_gamma_control_manager_v1_destroy(c.gammaMgr);
        }
        if (c.powerMgr) {
            zwlr_output_power_manager_v1_destroy(c.powerMgr);
        }
        if (c.outMgr) {
            zwlr_output_manager_v1_stop(c.outMgr);
            zwlr_output_manager_v1_destroy(c.outMgr);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        wl_display_disconnect(cDisp);
    });

    static const zwlr_output_mode_v1_listener kModeL = {
        .size = [](void*, zwlr_output_mode_v1*, std::int32_t, std::int32_t) { },
        .refresh = [](void*, zwlr_output_mode_v1*, std::int32_t) { },
        .preferred = [](void*, zwlr_output_mode_v1*) { },
        .finished =
            [](void* data, zwlr_output_mode_v1*) {
                ++static_cast<HeadRec*>(data)->finishedModes;
            },
    };
    static const zwlr_output_head_v1_listener kHeadL = {
        .name =
            [](void* data, zwlr_output_head_v1*, const char* name) {
                static_cast<HeadRec*>(data)->name = name ? name : "";
            },
        .description = [](void*, zwlr_output_head_v1*, const char*) { },
        .physical_size = [](void*, zwlr_output_head_v1*, std::int32_t, std::int32_t) { },
        .mode =
            [](void* data, zwlr_output_head_v1*, zwlr_output_mode_v1* mode) {
                auto* h = static_cast<HeadRec*>(data);
                h->modes.push_back(mode);
                zwlr_output_mode_v1_add_listener(mode, &kModeL, h);
            },
        .enabled =
            [](void* data, zwlr_output_head_v1*, std::int32_t en) {
                static_cast<HeadRec*>(data)->enabled = (en != 0);
            },
        .current_mode = [](void*, zwlr_output_head_v1*, zwlr_output_mode_v1*) { },
        .position = [](void*, zwlr_output_head_v1*, std::int32_t, std::int32_t) { },
        .transform = [](void*, zwlr_output_head_v1*, std::int32_t) { },
        .scale = [](void*, zwlr_output_head_v1*, wl_fixed_t) { },
        .finished = [](void*, zwlr_output_head_v1*) { },
        .make = [](void*, zwlr_output_head_v1*, const char*) { },
        .model = [](void*, zwlr_output_head_v1*, const char*) { },
        .serial_number = [](void*, zwlr_output_head_v1*, const char*) { },
        .adaptive_sync = [](void*, zwlr_output_head_v1*, std::uint32_t) { },
    };
    static const zwlr_output_manager_v1_listener kMgrL = {
        .head =
            [](void* data, zwlr_output_manager_v1*, zwlr_output_head_v1* head) {
                auto* cli = static_cast<Client*>(data);
                auto rec = std::make_unique<HeadRec>();
                rec->head = head;
                HeadRec* raw = rec.get();
                cli->heads.push_back(std::move(rec));
                zwlr_output_head_v1_add_listener(head, &kHeadL, raw);
            },
        .done =
            [](void* data, zwlr_output_manager_v1*, std::uint32_t serial) {
                static_cast<Client*>(data)->serial = serial;
            },
        .finished = [](void*, zwlr_output_manager_v1*) { },
    };
    static const wl_registry_listener kRegL = {
        .global =
            [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                auto* cli = static_cast<Client*>(data);
                if (std::strcmp(iface, zwlr_output_manager_v1_interface.name) == 0) {
                    cli->outMgr = static_cast<zwlr_output_manager_v1*>(
                        wl_registry_bind(r, name, &zwlr_output_manager_v1_interface, std::min<std::uint32_t>(ver, 4)));
                    zwlr_output_manager_v1_add_listener(cli->outMgr, &kMgrL, cli);
                } else if (std::strcmp(iface, zwlr_output_power_manager_v1_interface.name) == 0) {
                    cli->powerMgr = static_cast<zwlr_output_power_manager_v1*>(
                        wl_registry_bind(r, name, &zwlr_output_power_manager_v1_interface, 1));
                } else if (std::strcmp(iface, zwlr_gamma_control_manager_v1_interface.name) == 0) {
                    cli->gammaMgr = static_cast<zwlr_gamma_control_manager_v1*>(
                        wl_registry_bind(r, name, &zwlr_gamma_control_manager_v1_interface, 1));
                } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
                    cli->wlOutputs.push_back(static_cast<wl_output*>(
                        wl_registry_bind(r, name, &wl_output_interface, std::min<std::uint32_t>(ver, 4))));
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &c);
    pumpWayland(comp, cDisp);
    QVERIFY(c.outMgr && c.powerMgr && c.gammaMgr);
    QCOMPARE(c.heads.size(), std::size_t{2});
    QCOMPARE(c.wlOutputs.size(), std::size_t{2});

    // 1. Disable HDMI-A-1 then re-enable it via zwlr_output_manager_v1 and verify it is NOT wedged off.
    std::unordered_map<std::string, std::pair<std::int32_t, std::int32_t>> positions;
    auto applyEnableMask = [&](bool enable0, bool enable1, std::int32_t refresh0 = 0) {
        pumpWayland(comp, cDisp); // A change since the last request gives a new serial.
        zwlr_output_configuration_v1* cfg = zwlr_output_manager_v1_create_configuration(c.outMgr, c.serial);
        static const zwlr_output_configuration_v1_listener kCfgL = {
            .succeeded =
                [](void* d, zwlr_output_configuration_v1*) {
                    ++static_cast<Client*>(d)->cfgSucceeded;
                },
            .failed =
                [](void* d, zwlr_output_configuration_v1*) {
                    ++static_cast<Client*>(d)->cfgFailed;
                },
            .cancelled = [](void*, zwlr_output_configuration_v1*) { },
        };
        zwlr_output_configuration_v1_add_listener(cfg, &kCfgL, &c);
        std::vector<zwlr_output_configuration_head_v1*> cfgHeads;
        for (const auto& h : c.heads) {
            const bool en = (h->name == "DP-1") ? enable0 : enable1;
            if (en) {
                cfgHeads.push_back(zwlr_output_configuration_v1_enable_head(cfg, h->head));
                if (refresh0 != 0 && h->name == "DP-1") {
                    zwlr_output_configuration_head_v1_set_custom_mode(cfgHeads.back(), 1920, 1080, refresh0);
                }
                if (const auto position = positions.find(h->name); position != positions.end()) {
                    zwlr_output_configuration_head_v1_set_position(cfgHeads.back(), position->second.first,
                                                                   position->second.second);
                }
            } else {
                zwlr_output_configuration_v1_disable_head(cfg, h->head);
            }
        }
        zwlr_output_configuration_v1_apply(cfg);
        pumpWayland(comp, cDisp);
        for (zwlr_output_configuration_head_v1* ch : cfgHeads) {
            zwlr_output_configuration_head_v1_destroy(ch);
        }
        zwlr_output_configuration_v1_destroy(cfg);
        pumpWayland(comp, cDisp);
    };

    kmsState->atomicCalls.clear();
    applyEnableMask(true, false);
    QCOMPARE(c.cfgSucceeded, 1);
    QVERIFY(!comp.backend()->canPresentOutput(out1));

    // Re-enabling HDMI-A-1 must restore ACTIVE=1 and canPresentOutput(out1) == true.
    applyEnableMask(true, true);
    QCOMPARE(c.cfgSucceeded, 2);
    QVERIFY(comp.backend()->canPresentOutput(out1));

    // A request keeps the state in the file. An output that goes on without a mode gets the one that the user gave it.
    QTemporaryDir stateDir;
    const std::filesystem::path statePath = stateDir.filePath(QStringLiteral("outputs.json")).toStdString();
    QVERIFY(comp.setOutputConfigPath(statePath));
    const auto turnOnWithStoredWidth = [&](std::int32_t width, std::int32_t height) {
        applyEnableMask(true, false);
        OutputConfigStore file;
        file.setPath(statePath);
        const std::string key = "DP-1|DEL|U2723QE|SN-10,HDMI-A-1|DEL|U2723QE|SN-11";
        if (!file.load() || !file.findProfile(key)) {
            return false;
        }
        StoredOutputProfile profile = *file.findProfile(key);
        const auto hdmi = std::ranges::find(profile.outputs, "HDMI-A-1", &StoredOutputEntry::name);
        if (hdmi == profile.outputs.end() || hdmi->enabled) {
            return false;
        }
        hdmi->width = width;
        hdmi->height = height;
        comp.outputConfigStore().setProfile(std::move(profile));
        applyEnableMask(true, true);
        return comp.outputs().hot(out1)->enabled && comp.backend()->canPresentOutput(out1);
    };
    // The mode that was in use replaces the stored one when the request turns the output off.
    StoredOutputProfile offProfile;
    offProfile.monitorSetKey = "DP-1|DEL|U2723QE|SN-10,HDMI-A-1|DEL|U2723QE|SN-11";
    offProfile.outputs = {HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.0)};
    offProfile.outputs[0].enabled = false;
    comp.outputConfigStore().setProfile(offProfile);
    applyEnableMask(true, false);
    const auto& savedOutputs = comp.outputConfigStore().findProfile(offProfile.monitorSetKey)->outputs;
    const auto savedHdmi = std::ranges::find(savedOutputs, "HDMI-A-1", &StoredOutputEntry::name);
    QVERIFY(savedHdmi != savedOutputs.end());
    QVERIFY(!savedHdmi->enabled);
    QCOMPARE(savedHdmi->width, 1920);
    applyEnableMask(true, true);
    // The tool did not ask for the stored mode, so a refusal of that mode does not make its request fail.
    kmsState->refusedModeWidth = 1280;
    QVERIFY(turnOnWithStoredWidth(1280, 720));
    QCOMPARE(comp.outputs().hot(out1)->pixelWidth, 1920);
    kmsState->refusedModeWidth = 0;
    QVERIFY(turnOnWithStoredWidth(1280, 720));
    QCOMPARE(comp.outputs().hot(out1)->pixelWidth, 1280);
    QVERIFY(turnOnWithStoredWidth(1920, 1080));
    QCOMPARE(comp.outputs().hot(out1)->pixelWidth, 1920);

    // A mirror that the request moves gets its own position. One that it does not move follows its source.
    const std::int32_t sourceX = comp.outputs().hot(out0)->logicalGeometry.x;
    QVERIFY(comp.setOutputMirror(out1, out0));
    positions = {{"DP-1", {sourceX + 300, 0}}, {"HDMI-A-1", {sourceX, 0}}};
    applyEnableMask(true, true);
    QCOMPARE(comp.outputs().hot(out0)->logicalGeometry.x, sourceX + 300);
    QCOMPARE(comp.outputs().hot(out1)->logicalGeometry.x, sourceX + 300);
    QCOMPARE(comp.outputs().hot(out1)->mirrorOf, out0);
    positions = {{"DP-1", {sourceX, 0}}, {"HDMI-A-1", {sourceX + 2220, 0}}};
    applyEnableMask(true, true);
    QCOMPARE(comp.outputs().hot(out0)->logicalGeometry.x, sourceX);
    QCOMPARE(comp.outputs().hot(out1)->logicalGeometry.x, sourceX + 2220);
    QVERIFY(!comp.outputs().hot(out1)->mirrorOf.isValid());
    // Both move together, and the mirror stays one.
    QVERIFY(comp.setOutputMirror(out1, out0));
    positions = {{"DP-1", {sourceX + 300, 0}}, {"HDMI-A-1", {sourceX + 300, 0}}};
    applyEnableMask(true, true);
    QCOMPARE(comp.outputs().hot(out1)->logicalGeometry.x, sourceX + 300);
    QCOMPARE(comp.outputs().hot(out1)->mirrorOf, out0);
    // A linked output that is away from its source keeps the position of the request when the source moves.
    QVERIFY(comp.setOutputPosition(out1, sourceX + 700, 0));
    positions = {{"DP-1", {sourceX, 0}}, {"HDMI-A-1", {sourceX + 700, 0}}};
    applyEnableMask(true, true);
    QCOMPARE(comp.outputs().hot(out0)->logicalGeometry.x, sourceX);
    QCOMPARE(comp.outputs().hot(out1)->logicalGeometry.x, sourceX + 700);
    positions = {{"DP-1", {sourceX, 0}}, {"HDMI-A-1", {sourceX + 2220, 0}}};
    applyEnableMask(true, true);
    positions.clear();
    QCOMPARE(c.cfgFailed, 0);
    QCOMPARE(c.cfgSucceeded, 15);
    c.cfgSucceeded = 2;
    comp.outputConfigStore().clear();
    QVERIFY(comp.setOutputConfigPath({}));

    // The monitor has 60 Hz only. The compositor keeps the rate that the hardware uses, not the one of the request.
    // The choice of the client also ends the configuration of the host that the hardware refused before.
    int hostConfigurations = 0;
    comp.setOutputConfigurationObserver(OutputConfigurationObserver{
        .userData = &hostConfigurations,
        .onConfigurationDue =
            [](void* d, OutputId) {
                ++*static_cast<int*>(d);
            },
    });
    comp.setOutputConfigurationDue(out1, true);
    applyEnableMask(true, true, 144000);
    comp.applyDueOutputConfigurations();
    QCOMPARE(hostConfigurations, 0);
    comp.setOutputConfigurationObserver(OutputConfigurationObserver{});
    QCOMPARE(c.cfgSucceeded, 3);
    QCOMPARE(comp.outputs().hot(out0)->refreshMilliHz, 60000);

    // The heads of a request keep their values when nobody confirms the change before it.
    {
        OutputsIpcTarget outputs(&comp, nullptr, nullptr);
        const double scale = comp.outputs().hot(out0)->fractionalScale;
        QVERIFY(!outputs
                     .configure({QVariantMap{{QStringLiteral("output"), QStringLiteral("DP-1")},
                                             {QStringLiteral("scale"), 1.5}}})
                     .isEmpty());
        applyEnableMask(true, true);
        QCOMPARE(c.cfgSucceeded, 4);
        c.cfgSucceeded = 3;
        comp.revertOutputChanges();
        QCOMPARE(comp.outputs().hot(out0)->fractionalScale, 1.5);
        QVERIFY(comp.setOutputScale(out0, scale));
    }

    // 2. zwlr_output_power_v1 sends failed event when KMS rejects the power-mode commit.
    powerObj = zwlr_output_power_manager_v1_get_output_power(c.powerMgr, c.wlOutputs[0]);
    static const zwlr_output_power_v1_listener kPowL = {
        .mode = [](void*, zwlr_output_power_v1*, std::uint32_t) { },
        .failed =
            [](void* d, zwlr_output_power_v1*) {
                ++static_cast<Client*>(d)->powerFailed;
            },
    };
    zwlr_output_power_v1_add_listener(powerObj, &kPowL, &c);
    pumpWayland(comp, cDisp);
    kmsState->rejectAllTestOnly = true;
    zwlr_output_power_v1_set_mode(powerObj, ZWLR_OUTPUT_POWER_V1_MODE_OFF);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.powerFailed, 1);
    kmsState->rejectAllTestOnly = false;

    // 3. zwlr_gamma_control_v1 advertises hardware GAMMA_LUT_SIZE=256 and clears LUT on failure.
    // Present one initial frame on out0 so the CRTC is active and live gamma commits run immediately.
    auto* drmForGamma = static_cast<DrmBackend*>(comp.backend());
    {
        DmabufExportInfo initBuf;
        initBuf.bufferKey = 9901;
        initBuf.width = 1920;
        initBuf.height = 1080;
        initBuf.drmFormat = DRM_FORMAT_XRGB8888;
        initBuf.modifier = DRM_FORMAT_MOD_LINEAR;
        initBuf.planeCount = 1;
        initBuf.planes[0] = DmabufPlane{901, 0, 1920 * 4};
        OutputDamageRing::DamageList initDmg;
        initDmg.add(RectI{0, 0, 1920, 1080});
        QVERIFY(drmForGamma->presentDmabufFrame(out0, initBuf, -1, initDmg));
        kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 50'000'000ULL, 1});
        QVERIFY(drmForGamma->dispatchPageFlips());
    }
    gammaObj = zwlr_gamma_control_manager_v1_get_gamma_control(c.gammaMgr, c.wlOutputs[0]);
    static const zwlr_gamma_control_v1_listener kGammaL = {
        .gamma_size =
            [](void* d, zwlr_gamma_control_v1*, std::uint32_t sz) {
                static_cast<Client*>(d)->gammaSize = sz;
            },
        .failed =
            [](void* d, zwlr_gamma_control_v1*) {
                ++static_cast<Client*>(d)->gammaFailed;
            },
    };
    zwlr_gamma_control_v1_add_listener(gammaObj, &kGammaL, &c);
    pumpWayland(comp, cDisp);
    QCOMPARE(c.gammaSize, 256u);

    std::vector<std::uint16_t> lutData(256 * 3, 32768u);
    auto sendGammaFd = [&]() -> bool {
        const int gFd = ::memfd_create("phosphor-gamma", MFD_CLOEXEC);
        if (gFd < 0) {
            return false;
        }
        auto fdGuard = qScopeGuard([&]() {
            ::close(gFd);
        });
        const std::size_t bytes = lutData.size() * sizeof(std::uint16_t);
        if (::write(gFd, lutData.data(), bytes) != static_cast<ssize_t>(bytes)) {
            return false;
        }
        zwlr_gamma_control_v1_set_gamma(gammaObj, gFd);
        pumpWayland(comp, cDisp);
        return true;
    };
    QVERIFY(sendGammaFd());
    QCOMPARE(c.gammaFailed, 0);
    const OutputCold* const oc0 = comp.outputs().cold(out0);
    QVERIFY(oc0 != nullptr);
    QCOMPARE(oc0->gammaRed.size(), std::size_t{256});

    // When a second set_gamma fails in KMS, the old LUT must be cleared and failed sent.
    kmsState->failCommit = true;
    QVERIFY(sendGammaFd());
    QCOMPARE(c.gammaFailed, 1);
    kmsState->failCommit = false;
    QVERIFY(oc0->gammaRed.empty());

    // 4. Hotplug removing one mode from DP-1 sends zwlr_output_mode_v1.finished to clients.
    kmsState->connectors[0].modes.resize(1);
    kmsState->connectors[0].linkStatus = DRM_MODE_LINK_STATUS_BAD;
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    QVERIFY(drm->handleHotplug());
    pumpWayland(comp, cDisp);
    int finishedTotal = 0;
    for (const auto& h : c.heads) {
        if (h->name == "DP-1") {
            finishedTotal = h->finishedModes;
        }
    }
    QVERIFY(finishedTotal >= 1);
}

void Phase8DrmTest::testPageFlipPresentationAndDamageClips()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0)};
    kmsState->crtcs = {makeCrtc(20, 0)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary)};
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId oid = comp.outputs().ids().front();

    OutputId wokenOutput;
    drm->setFrameReadyCallback(
        [](void* ud, OutputId id) {
            *static_cast<OutputId*>(ud) = id;
        },
        &wokenOutput);

    wl_display* const cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);

    struct ClientState
    {
        wl_compositor* compositor = nullptr;
        wl_shm* shm = nullptr;
        wp_presentation* presentation = nullptr;
        bool presented = false;
        int discardedCount = 0;
        std::uint64_t presentedTimeNs = 0;
        std::uint64_t presentedSeq = 0;
        std::uint32_t presentedFlags = 0;
        std::vector<std::uint32_t> frameCallbackTimes;
    } cs;

    wl_registry* const reg = wl_display_get_registry(cDisp);
    wl_surface* cSurf = nullptr;
    wl_shm_pool* shmPool = nullptr;
    wl_buffer* shmBuf = nullptr;
    struct wp_presentation_feedback* fb1 = nullptr;
    struct wp_presentation_feedback* fb2 = nullptr;
    int shmFd = -1;
    auto clientGuard = qScopeGuard([&]() {
        if (fb2) {
            wp_presentation_feedback_destroy(fb2);
        }
        if (fb1) {
            wp_presentation_feedback_destroy(fb1);
        }
        if (shmBuf) {
            wl_buffer_destroy(shmBuf);
        }
        if (shmPool) {
            wl_shm_pool_destroy(shmPool);
        }
        if (shmFd >= 0) {
            ::close(shmFd);
        }
        if (cSurf) {
            wl_surface_destroy(cSurf);
        }
        if (cs.presentation) {
            wp_presentation_destroy(cs.presentation);
        }
        if (cs.shm) {
            wl_shm_destroy(cs.shm);
        }
        if (cs.compositor) {
            wl_compositor_destroy(cs.compositor);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        wl_display_disconnect(cDisp);
    });

    static const wl_registry_listener kRegL = {
        .global =
            [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                auto* s = static_cast<ClientState*>(data);
                if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                    s->compositor = static_cast<wl_compositor*>(
                        wl_registry_bind(r, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
                } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                    s->shm = static_cast<wl_shm*>(wl_registry_bind(r, name, &wl_shm_interface, 1));
                } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
                    s->presentation = static_cast<wp_presentation*>(
                        wl_registry_bind(r, name, &wp_presentation_interface, std::min<std::uint32_t>(ver, 1)));
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &cs);
    pumpWayland(comp, cDisp);
    QVERIFY(cs.compositor && cs.shm && cs.presentation);

    cSurf = wl_compositor_create_surface(cs.compositor);
    pumpWayland(comp, cDisp);
    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId sid = comp.surfaces().ids().front();
    SurfaceHot* const sh = comp.surfaces().hot(sid);
    QVERIFY(sh != nullptr);
    sh->role = SurfaceRole::XdgToplevel;

    shmFd = ::memfd_create("phosphor-pres", MFD_CLOEXEC);
    QVERIFY(shmFd >= 0);
    QVERIFY(::ftruncate(shmFd, 16 * 16 * 4) == 0);
    shmPool = wl_shm_create_pool(cs.shm, shmFd, 16 * 16 * 4);
    shmBuf = wl_shm_pool_create_buffer(shmPool, 0, 16, 16, 16 * 4, WL_SHM_FORMAT_XRGB8888);

    static const wp_presentation_feedback_listener kFbL = {
        .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
        .presented =
            [](void* data, struct wp_presentation_feedback*, std::uint32_t tvSecHi, std::uint32_t tvSecLo,
               std::uint32_t tvNsec, std::uint32_t, std::uint32_t seqHi, std::uint32_t seqLo, std::uint32_t flags) {
                auto* s = static_cast<ClientState*>(data);
                s->presented = true;
                const std::uint64_t sec = (static_cast<std::uint64_t>(tvSecHi) << 32) | tvSecLo;
                s->presentedTimeNs = sec * 1'000'000'000ULL + tvNsec;
                s->presentedSeq = (static_cast<std::uint64_t>(seqHi) << 32) | seqLo;
                s->presentedFlags = flags;
            },
        .discarded =
            [](void* data, struct wp_presentation_feedback*) {
                ++static_cast<ClientState*>(data)->discardedCount;
            },
    };
    static const wl_callback_listener kFrameL = {
        .done =
            [](void* data, wl_callback* cb, std::uint32_t ts) {
                static_cast<ClientState*>(data)->frameCallbackTimes.push_back(ts);
                wl_callback_destroy(cb);
            },
    };

    // Initial commit maps the surface before we test idle vs pending-flip frame callbacks.
    wl_surface_attach(cSurf, shmBuf, 0, 0);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();

    sh->committed.primaryOutput = oid;
    sh->committed.visible = true;

    // 1. With no KMS page flip pending, finishFrame delivers wl_surface.frame immediately (no deadlock).
    wl_callback* const idleFrameCb = wl_surface_frame(cSurf);
    wl_callback_add_listener(idleFrameCb, &kFrameL, &cs);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();
    comp.finishFrame(static_cast<std::uint32_t>(comp.currentMonotonicNs() / 1'000'000ULL));
    pumpWayland(comp, cDisp);
    QCOMPARE(cs.frameCallbackTimes.size(), std::size_t{1});
    cs.frameCallbackTimes.clear();

    // 2. While a KMS page flip IS pending, finishFrame defers wl_surface.frame until page_flip_handler2.
    fb1 = wp_presentation_feedback(cs.presentation, cSurf);
    wp_presentation_feedback_add_listener(fb1, &kFbL, &cs);
    wl_callback* const frameCb = wl_surface_frame(cSurf);
    wl_callback_add_listener(frameCb, &kFrameL, &cs);
    wl_surface_attach(cSurf, shmBuf, 0, 0);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();

    const int fenceFd = ::eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    QVERIFY(fenceFd >= 0);

    DmabufExportInfo buf;
    buf.bufferKey = 55;
    buf.width = 1920;
    buf.height = 1080;
    buf.drmFormat = DRM_FORMAT_XRGB8888;
    buf.modifier = DRM_FORMAT_MOD_LINEAR;
    buf.planeCount = 1;
    buf.planes[0] = DmabufPlane{201, 0, 1920 * 4};

    OutputDamageRing::DamageList dmg;
    dmg.add(RectI{10, 20, 300, 200});

    kmsState->atomicCalls.clear();
    comp.commitOutputFrame(oid, 55, 0);
    QVERIFY(drm->presentDmabufFrame(oid, buf, fenceFd, dmg));
    QVERIFY(drm->hasPendingPageFlip(oid));
    QVERIFY(!drm->canPresentOutput(oid));
    QVERIFY(drm->isDmabufBufferBusy(oid, 55));

    comp.finishFrame(static_cast<std::uint32_t>(comp.currentMonotonicNs() / 1'000'000ULL));
    pumpWayland(comp, cDisp);
    // Async presentation waits for hardware page_flip_handler2 before sending presented or frame done.
    QVERIFY(!cs.presented);
    QVERIFY(cs.frameCallbackTimes.empty());

    bool sawInFence = false;
    bool sawDamageClips = false;
    for (const AtomicPropUpdate& u : kmsState->atomicCalls.back().updates) {
        if (u.objectId == 30 && u.propId == 3012) {
            sawInFence = true;
        }
        if (u.objectId == 30 && u.propId == 3013 && u.value != 0) {
            sawDamageClips = true;
        }
    }
    QVERIFY(sawInFence);
    QVERIFY(sawDamageClips);

    // Deliver hardware page_flip_handler2 event.
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 12'345'678'000ULL, 99});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);

    QVERIFY(drm->canPresentOutput(oid));
    QCOMPARE(wokenOutput, oid);
    QCOMPARE(drm->pageFlipsCompleted(), std::uint64_t{1});
    QVERIFY(cs.presented);
    QCOMPARE(cs.presentedTimeNs, std::uint64_t{12'345'678'000ULL});
    QCOMPARE(cs.presentedSeq, std::uint64_t{99});
    QVERIFY((cs.presentedFlags & WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK) != 0);
    QVERIFY((cs.presentedFlags & WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION) != 0);
    QCOMPARE(cs.frameCallbackTimes.size(), std::size_t{1});
    QCOMPARE(cs.frameCallbackTimes[0], 12345u);

    // Verify failed presentation discards queued wp_presentation_feedback cleanly.
    fb2 = wp_presentation_feedback(cs.presentation, cSurf);
    wp_presentation_feedback_add_listener(fb2, &kFbL, &cs);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();
    comp.commitOutputFrame(oid, 56, 0);
    comp.onBackendPageFlipDiscarded(oid);
    pumpWayland(comp, cDisp);
    QCOMPARE(cs.discardedCount, 1);
}

void Phase8DrmTest::testVtSwitchKeyReleaseAndLinkStatusBadHotplug()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0)};
    kmsState->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
    kmsState->planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary),
        makePlane(31, 1u << 1, KmsPlaneType::Primary),
    };
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId oid = comp.outputs().ids().front();

    // Hold Ctrl+Alt before VT switch away to verify onSeatDisabled releases held keys.
    comp.injectKey(10, KEY_LEFTCTRL, true);
    comp.injectKey(11, KEY_LEFTALT, true);
    QCOMPARE(comp.input().pressedKeys().size(), std::size_t{2});

    // Present one frame to populate FB cache and clear fullModesetRequired.
    DmabufExportInfo buf;
    buf.bufferKey = 10;
    buf.width = 1920;
    buf.height = 1080;
    buf.drmFormat = DRM_FORMAT_XRGB8888;
    buf.modifier = DRM_FORMAT_MOD_LINEAR;
    buf.planeCount = 1;
    buf.planes[0] = DmabufPlane{301, 0, 1920 * 4};
    OutputDamageRing::DamageList dmg;
    dmg.add(RectI{0, 0, 1920, 1080});

    QVERIFY(drm->presentDmabufFrame(oid, buf, -1, dmg));
    comp.commitOutputFrame(oid, 10, 1000);
    KmsOutput* const out0 = drm->kms().findOutputById(oid);
    QVERIFY(out0 != nullptr);
    QVERIFY(!out0->fullModesetRequired);
    QCOMPARE(drm->kms().cachedFramebufferCount(), std::size_t{1});

    // 1. VT switch away stops commits, releases held keys, drops pending flips, and keeps FB cache.
    seatState->triggerDisable();
    QVERIFY(!drm->isSessionActive());
    QVERIFY(!drm->canPresentOutput(oid));
    QVERIFY(comp.input().pressedKeys().empty());
    QCOMPARE(seatState->disableAckCount, 1);
    QCOMPARE(drm->kms().cachedFramebufferCount(), std::size_t{1});
    QVERIFY(!drm->presentDmabufFrame(oid, buf, -1, dmg));

    // 2. VT switch back forces full modeset and invalidates all output buffer ages.
    int wakeCount = 0;
    drm->setFrameReadyCallback(
        [](void* ud, OutputId) {
            ++(*static_cast<int*>(ud));
        },
        &wakeCount);
    seatState->triggerEnable();
    QVERIFY(drm->isSessionActive());
    QVERIFY(drm->canPresentOutput(oid));
    QVERIFY(out0->fullModesetRequired);
    QCOMPARE(wakeCount, 1);

    OutputDamageRing* const ring = comp.outputDamageRing(oid);
    QVERIFY(ring != nullptr);
    OutputDamageRing::DamageList afterResumeDmg;
    ring->acquireBufferDamage(10, afterResumeDmg, false);
    QVERIFY(!afterResumeDmg.isEmpty());
    QCOMPARE(afterResumeDmg[0], RectI(0, 0, 1920, 1080));

    // XWayland hears of each hotplug once, after every output of it changed.
    int xwaylandReports = 0;
    XwaylandHooks hooks{};
    hooks.userData = &xwaylandReports;
    hooks.onOutputsChanged = [](void* d) {
        ++*static_cast<int*>(d);
    };
    comp.setXwaylandHooks(hooks);
    auto clearHooks = qScopeGuard([&]() {
        comp.setXwaylandHooks(XwaylandHooks{});
    });

    // 3. Hotplug with link-status == BAD and a newly attached connector HDMI-A-1.
    kmsState->connectors[0].linkStatus = DRM_MODE_LINK_STATUS_BAD;
    kmsState->connectors[0].modes = {kmsModeFromRaw(makeRawMode(1280, 720, 74250, 1650, 750, true))};
    kmsState->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1));

    QVERIFY(drm->handleHotplug());
    QCOMPARE(xwaylandReports, 1);
    QCOMPARE(comp.outputs().size(), std::size_t{2});
    const OutputHot* const oh = comp.outputs().hot(oid);
    QVERIFY(oh != nullptr);
    QCOMPARE(oh->pixelWidth, 1280);
    QCOMPARE(oh->pixelHeight, 720);
    const KmsOutput* const out0AfterHotplug = drm->kms().findOutputById(oid);
    QVERIFY(out0AfterHotplug != nullptr);
    QVERIFY(out0AfterHotplug->clearLinkStatus);
    QVERIFY(out0AfterHotplug->fullModesetRequired);
    QVERIFY(comp.outputByName("HDMI-A-1").isValid());

    // 4. Hotplug removing HDMI-A-1 disables its CRTC in KMS and unpublishes it from Compositor.
    buf.bufferKey = 11;
    QVERIFY(drm->presentDmabufFrame(comp.outputByName("HDMI-A-1"), buf, -1, dmg));
    QCOMPARE(kmsState->kernel.crtcs[21].active, 1u);
    kmsState->atomicCalls.clear();
    kmsState->connectors.back().connected = false;
    xwaylandReports = 0;
    QVERIFY(drm->handleHotplug());
    QCOMPARE(xwaylandReports, 1);
    QCOMPARE(comp.outputs().size(), std::size_t{1});
    QVERIFY(!comp.outputByName("HDMI-A-1").isValid());
    bool disabledRemovedCrtc = false;
    for (const RecordedAtomicCall& call : kmsState->atomicCalls) {
        if ((call.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            continue;
        }
        for (const AtomicPropUpdate& u : call.updates) {
            if (u.objectId == 21 && u.propId == 2001 && u.value == 0) {
                disabledRemovedCrtc = true;
            }
        }
    }
    QVERIFY(disabledRemovedCrtc);
    QCOMPARE(kmsState->kernel.crtcs[21].active, 0u);
    kmsState->connectors.pop_back();

    // 5. A dock that enumerates again: one hotplug removes an output and adds one in its place.
    kmsState->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1));
    QVERIFY(drm->handleHotplug());
    QVERIFY(comp.outputByName("HDMI-A-1").isValid());
    kmsState->connectors.back() = makeConnector(12, DRM_MODE_CONNECTOR_HDMIA, 2, true, 1u << 1);
    xwaylandReports = 0;
    QVERIFY(drm->handleHotplug());
    QCOMPARE(xwaylandReports, 1);
    QVERIFY(!comp.outputByName("HDMI-A-1").isValid());
    QVERIFY(comp.outputByName("HDMI-A-2").isValid());
}

void Phase8DrmTest::testSessionHotkeys()
{
    SessionHotkeyTracker tracker;

    QCOMPARE(tracker.onKey(KEY_F1, true).kind, SessionHotkeyKind::None);
    QCOMPARE(tracker.onKey(KEY_F1, false).kind, SessionHotkeyKind::None);

    QCOMPARE(tracker.onKey(KEY_LEFTCTRL, true).kind, SessionHotkeyKind::None);
    QCOMPARE(tracker.onKey(KEY_F1, true).kind, SessionHotkeyKind::None);

    QCOMPARE(tracker.onKey(KEY_LEFTALT, true).kind, SessionHotkeyKind::None);
    const SessionHotkeyAction vt1 = tracker.onKey(KEY_F1, true);
    QCOMPARE(vt1.kind, SessionHotkeyKind::SwitchVt);
    QCOMPARE(vt1.vtNumber, 1);

    const SessionHotkeyAction vt7 = tracker.onKey(KEY_F7, true);
    QCOMPARE(vt7.kind, SessionHotkeyKind::SwitchVt);
    QCOMPARE(vt7.vtNumber, 7);

    const SessionHotkeyAction vt12 = tracker.onKey(KEY_F12, true);
    QCOMPARE(vt12.kind, SessionHotkeyKind::SwitchVt);
    QCOMPARE(vt12.vtNumber, 12);

    QCOMPARE(tracker.onKey(KEY_F12, false).kind, SessionHotkeyKind::None);

    const SessionHotkeyAction quit = tracker.onKey(KEY_BACKSPACE, true);
    QCOMPARE(quit.kind, SessionHotkeyKind::EmergencyQuit);

    tracker.reset();
    QVERIFY(!tracker.ctrlHeld());
    QVERIFY(!tracker.altHeld());
    QCOMPARE(tracker.onKey(KEY_BACKSPACE, true).kind, SessionHotkeyKind::None);
}

void Phase8DrmTest::testWritebackConnectorExcludedAndCapturesScanout()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    KmsConnectorInfo dispConn = makeConnector(10, DRM_MODE_CONNECTOR_VIRTUAL, 1, true, 1u << 0);
    dispConn.modes = {kmsModeFromRaw(makeRawMode(64, 48, 60000, 80, 60, true))};

    KmsConnectorInfo wbConn;
    wbConn.connectorId = 19;
    wbConn.connectorType = DRM_MODE_CONNECTOR_WRITEBACK;
    wbConn.connectorTypeId = 1;
    wbConn.name = "Writeback-1";
    wbConn.connected = true;
    wbConn.isWriteback = true;
    wbConn.possibleCrtcsMask = 1u << 0;
    wbConn.props.crtcId = 1901;
    wbConn.props.writebackFbId = 1902;
    wbConn.props.writebackOutFencePtr = 1903;

    kmsState->connectors = {dispConn, wbConn};
    kmsState->crtcs = {makeCrtc(20, 0)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary)};

    KmsDevice kms(std::make_unique<MockKmsOps>(kmsState));
    QVERIFY(kms.init(100));
    auto kmsGuard = qScopeGuard([&]() {
        kms.shutdown();
    });

    // Writeback connector must not appear as a display output.
    QCOMPARE(kms.outputs().size(), std::size_t{1});
    const OutputId oid = OutputId::pack(1, 1);
    kms.bindOutputId(10, oid);
    QVERIFY(kms.hasWritebackConnector(oid));

    // Present a solid RGBA frame (R=0x22, G=0x77, B=0xCC, A=0xFF) onto the primary plane.
    constexpr std::int32_t kW = 64;
    constexpr std::int32_t kH = 48;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(kW * kH * 4), 0u);
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        rgba[i + 0] = 0x22;
        rgba[i + 1] = 0x77;
        rgba[i + 2] = 0xCC;
        rgba[i + 3] = 0xFF;
    }
    QVERIFY(kms.presentShmFrame(oid, rgba.data(), kW, kH, kW * 4, {}));

    // Complete the page flip before capturing writeback.
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 16'000'000ULL, 1, false, false, false});
    std::vector<KmsPageFlipEvent> flips;
    QVERIFY(kms.drainPageFlips(flips));
    QCOMPARE(flips.size(), std::size_t{1});

    kmsState->atomicCalls.clear();
    const std::size_t liveFbsBefore = kmsState->liveFbs.size();
    std::vector<std::uint8_t> captured;
    std::int32_t capW = 0;
    std::int32_t capH = 0;
    QVERIFY(kms.captureWritebackFrame(oid, captured, capW, capH));
    QCOMPARE(kmsState->liveFbs.size(), liveFbsBefore);
    QCOMPARE(capW, kW);
    QCOMPARE(capH, kH);
    QCOMPARE(captured.size(), static_cast<std::size_t>(kW * kH * 4));

    // DRM_FORMAT_XRGB8888 little-endian layout: [B, G, R, X].
    QCOMPARE(captured[0], std::uint8_t{0xCC});
    QCOMPARE(captured[1], std::uint8_t{0x77});
    QCOMPARE(captured[2], std::uint8_t{0x22});

    // Verify capture attached writeback (FB != 0, OUT_FENCE_PTR != 0) and then detached (CRTC_ID = 0, FB = 0).
    QVERIFY(kmsState->atomicCalls.size() >= 2);
    bool sawAttach = false;
    bool sawDetach = false;
    for (const RecordedAtomicCall& call : kmsState->atomicCalls) {
        bool hasCrtc = false;
        bool hasFb = false;
        bool hasFence = false;
        bool detachCrtc = false;
        bool detachFb = false;
        for (const AtomicPropUpdate& u : call.updates) {
            if (u.objectId != 19) {
                continue;
            }
            if (u.propId == 1901 && u.value == 20) {
                hasCrtc = true;
            } else if (u.propId == 1901 && u.value == 0) {
                detachCrtc = true;
            } else if (u.propId == 1902 && u.value != 0) {
                hasFb = true;
            } else if (u.propId == 1902 && u.value == 0) {
                detachFb = true;
            } else if (u.propId == 1903 && u.value != 0) {
                hasFence = true;
            }
        }
        if (hasCrtc && hasFb && hasFence) {
            sawAttach = true;
        } else if (sawAttach && detachCrtc && detachFb) {
            sawDetach = true;
        }
    }
    QVERIFY(sawAttach);
    QVERIFY(sawDetach);
}

void Phase8DrmTest::testOnlyModesOfTheMonitor()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0)};
    kmsState->crtcs = {makeCrtc(20, 0)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary)};
    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(std::make_shared<MockSeatState>());
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    const auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    const OutputId id = comp.outputByName("DP-1");
    QVERIFY(id.isValid());
    const QString name = QStringLiteral("DP-1");
    OutputsIpcTarget outputs(&comp, nullptr, nullptr);
    const auto mode = [&comp, id]() {
        const OutputHot& hot = *comp.outputs().hot(id);
        return OutputModeInfo{hot.pixelWidth, hot.pixelHeight, hot.refreshMilliHz, false};
    };
    const OutputModeInfo before = mode();
    QCOMPARE(before.width, 1920);
    const std::size_t modes = comp.outputs().cold(id)->modes.size();

    // The monitor has 1920x1080 and 1280x720 at 60 Hz only.
    kmsState->atomicCalls.clear();
    QVERIFY(!outputs.setMode(name, 1920, 1080, 144000));
    QVERIFY(!outputs.setMode(name, 1234, 777, 60000));
    QVERIFY(!outputs.addCustomMode(name, 1920, 1080, 144000));
    QVERIFY(!outputs.addCustomMode(name, 1600, 900, 60000));
    QVERIFY(mode() == before);
    QCOMPARE(comp.outputs().cold(id)->modes.size(), modes);
    QVERIFY(kmsState->atomicCalls.empty());

    // A rate near the one of the monitor gives the one of the monitor.
    QVERIFY(outputs.setMode(name, 1280, 720, 59940));
    QVERIFY((mode() == OutputModeInfo{1280, 720, 60000, false}));
    QVERIFY(!kmsState->atomicCalls.empty());

    // A custom mode is one of the monitor, so it adds none that a new list of the monitor could remove.
    QVERIFY(outputs.addCustomMode(name, 1280, 720, 59940));
    QCOMPARE(comp.outputs().cold(id)->modes.size(), modes);
    int updates = 0;
    comp.setPlacementObserver(PlacementObserver{
        .userData = &updates,
        .onOutputUpdated =
            [](void* d, OutputId, const OutputHot&, const OutputCold&) {
                ++*static_cast<int*>(d);
            },
    });
    const auto observerGuard = qScopeGuard([&comp]() {
        comp.setPlacementObserver(PlacementObserver{});
    });
    kmsState->connectors[0].modes.push_back(kmsModeFromRaw(makeRawMode(1920, 1080, 297000, 2200, 1125, false)));
    QVERIFY(static_cast<DrmBackend*>(comp.backend())->handleHotplug());
    QCOMPARE(comp.outputs().cold(id)->modes.size(), modes + 1);
    QVERIFY((mode() == OutputModeInfo{1280, 720, 60000, false}));
    QVERIFY(updates > 0);
}

/// The host applies the configuration of a new output inside the hotplug, so the hardware must know the output by then.
void Phase8DrmTest::testAHotpluggedOutputGetsItsConfiguration()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    auto kmsState = std::make_shared<MockKmsState>();
    // Each connector can use each CRTC, as on most hardware.
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11)};
    kmsState->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(31, 1u << 1, KmsPlaneType::Primary)};
    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(std::make_shared<MockSeatState>());
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    const auto compGuard = qScopeGuard([&comp]() {
        comp.shutdown();
    });
    auto* const drm = static_cast<DrmBackend*>(comp.backend());

    QTemporaryDir dir;
    QFile file(dir.filePath(QStringLiteral("config.json")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    // The monitor has 60 Hz only.
    file.write(R"({"outputs": [{"name": "HDMI-A-1", "width": 1280, "height": 720, "refreshMilliHz": 144000,
                                "scale": 1.25, "hdr": false, "customModes": [{"width": 1920, "height": 1080,
                                "refreshMilliHz": 59940}]}]})");
    file.close();
    struct Host
    {
        Compositor* comp;
        PhosphorConfigManager config;
        bool applied = false;
    } host{&comp, PhosphorConfigManager(file.fileName())};
    QVERIFY(host.config.reload());
    comp.setPlacementObserver(PlacementObserver{
        .userData = &host,
        .onOutputAdded =
            [](void* d, OutputId id, const OutputHot&, const OutputCold&) {
                auto* const self = static_cast<Host*>(d);
                self->applied = self->config.applyOutputConfig(*self->comp, id);
            },
    });
    const auto observerGuard = qScopeGuard([&comp]() {
        comp.setPlacementObserver(PlacementObserver{});
    });

    KmsConnectorInfo hdmi = makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11);
    hdmi.hdrCapable = true;
    hdmi.hdrSupportsPq = true;
    hdmi.props.hdrOutputMetadata = 1005;
    kmsState->connectors.push_back(hdmi);
    // The entry turns HDR off for this output only.
    comp.setGlobalHdr(true);
    const std::uint32_t firstCrtc = drm->kms().findOutputByConnector(10)->crtcId;
    QTest::failOnWarning(QRegularExpression(QStringLiteral("cannot use the custom mode|Backend rejected")));
    QVERIFY(drm->handleHotplug());
    QVERIFY(host.applied);
    const OutputId id = comp.outputByName("HDMI-A-1");
    QVERIFY(id.isValid());
    const OutputHot& hot = *comp.outputs().hot(id);
    QCOMPARE(hot.pixelWidth, 1280);
    QCOMPARE(hot.pixelHeight, 720);
    QCOMPARE(hot.refreshMilliHz, 60000);
    QVERIFY(std::abs(hot.fractionalScale - 1.25) < 1e-3);
    const KmsOutput* const kmsOutput = drm->kms().findOutputById(id);
    QCOMPARE(kmsOutput->currentMode.width, 1280);
    // The new output takes the free CRTC. The first one keeps the CRTC that shows its picture.
    QCOMPARE(drm->kms().findOutputByConnector(10)->crtcId, firstCrtc);
    QVERIFY(kmsOutput->crtcId != firstCrtc);
    QVERIFY(hot.hdrCapable);
    QVERIFY(!hot.hdrEnabled);
    QVERIFY(!kmsOutput->desiredHdrEnabled);

    // The stored configuration of the set of monitors also takes the rate of the hardware.
    std::vector<OutputIdentity> identities;
    for (const OutputId oid : comp.outputs().ids()) {
        const OutputCold& cold = *comp.outputs().cold(oid);
        identities.push_back(OutputIdentity{cold.name, cold.make, cold.model, cold.serial});
    }
    StoredOutputEntry entry;
    entry.name = "HDMI-A-1";
    entry.enabled = true;
    entry.width = 1920;
    entry.height = 1080;
    entry.refreshMilliHz = 144000;
    StoredOutputProfile profile;
    profile.monitorSetKey = OutputConfigStore::makeMonitorSetKey(identities);
    profile.outputs = {entry};
    comp.outputConfigStore().setProfile(std::move(profile));
    QVERIFY(comp.applyStoredOutputConfigForCurrentSet());
    QCOMPARE(comp.outputs().hot(id)->pixelWidth, 1920);
    QCOMPARE(comp.outputs().hot(id)->refreshMilliHz, 60000);
}

void Phase8DrmTest::testTheConfigurationOfAHotplugThatCannotApplyAtOnce_data()
{
    QTest::addColumn<bool>("otherTerminal");
    QTest::addColumn<bool>("stored");
    QTest::addColumn<bool>("moves");
    QTest::newRow("an output moves to another CRTC") << false << false << true;
    QTest::newRow("another terminal is active") << true << false << false;
    QTest::newRow("another terminal is active, an output moves") << true << false << true;
    QTest::newRow("another terminal is active, stored configuration") << true << true << false;
}

void Phase8DrmTest::testTheConfigurationOfAHotplugThatCannotApplyAtOnce()
{
    QFETCH(const bool, otherTerminal);
    QFETCH(const bool, stored);
    QFETCH(const bool, moves);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(stored ? "" : R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400));
    QVERIFY(rig.completeFlip(20, 0));
    QVERIFY(rig.isLit(10, 20));
    if (stored) {
        rig.store({HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.25)});
    }
    if (otherTerminal) {
        rig.seat->triggerDisable();
        // The mode is good, but the hardware cannot take it now.
        OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
        QVERIFY(!outputs.setMode(QStringLiteral("DP-1"), 1280, 720, 60000));
        QVERIFY(!outputs.setEnabled(QStringLiteral("DP-1"), false));
        QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
    }
    rig.framesDue.clear();
    // HDMI-A-1 can use only one CRTC. When DP-1 uses it, DP-1 must move to the other one.
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, moves ? 0b01 : 0b10));
    QTest::failOnWarning(QRegularExpression(QStringLiteral("Backend rejected")));
    QVERIFY(rig.drm->handleHotplug());
    if (otherTerminal) {
        QVERIFY(!rig.isConfigured("HDMI-A-1", 1280, 1.25));
        // One choice does not drop the configuration that waits.
        OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
        QVERIFY(outputs.setPrimary(QStringLiteral("HDMI-A-1")));
        rig.seat->triggerEnable();
    }
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
    QCOMPARE(rig.calls, otherTerminal && !stored ? 2 : 1);
    QVERIFY(rig.problems.empty());

    // Both outputs show their next frame, each on a CRTC of its own.
    QVERIFY(rig.onConnector(10)->enabled && rig.onConnector(10)->powerOn);
    QVERIFY(std::ranges::contains(rig.framesDue, dp));
    QVERIFY(rig.present(dp, 401));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 402));
    QVERIFY(rig.isLit(10, moves ? 21 : 20));
    QVERIFY(rig.isLit(11, moves ? 20 : 21));

    // A later resume does not apply the configuration again, because the user can have changed it.
    const int calls = rig.calls;
    QVERIFY(rig.comp.setOutputScale(rig.output("HDMI-A-1"), 1.5));
    rig.seat->triggerDisable();
    rig.seat->triggerEnable();
    QCOMPARE(rig.calls, calls);
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.5));
}

/// The event of a flip can arrive after another output has the CRTC.
void Phase8DrmTest::testAnOutputThatMovesWithAFlipInFlight()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400));
    QVERIFY(rig.drm->hasPendingPageFlip(dp));
    const std::uint64_t oldFlip = rig.kms->lastFlipOwner;
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    const OutputId hdmi = rig.output("HDMI-A-1");
    QVERIFY(rig.present(hdmi, 401));
    const std::uint64_t newFlip = rig.kms->lastFlipOwner;
    QVERIFY(rig.present(dp, 402));

    QVERIFY(rig.completeFlip(20, oldFlip));
    QVERIFY(rig.drm->hasPendingPageFlip(hdmi));
    QVERIFY(rig.drm->hasPendingPageFlip(dp));
    QVERIFY(rig.completeFlip(20, newFlip));
    QVERIFY(!rig.drm->hasPendingPageFlip(hdmi));
    QVERIFY(rig.drm->hasPendingPageFlip(dp));
}

void Phase8DrmTest::testAnOutputThatMovesWhileItIsPoweredDown()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400));
    QVERIFY(rig.completeFlip(20, 0));
    QVERIFY(rig.comp.setOutputPowerMode(dp, false));
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
    QVERIFY(rig.isLit(11, 20));
    QVERIFY(!rig.onConnector(10)->powerOn);
    QVERIFY(!rig.comp.outputs().hot(dp)->powerOn);

    QVERIFY(rig.comp.setOutputPowerMode(dp, true));
    QVERIFY(rig.present(dp, 402));
    QVERIFY(rig.isLit(10, 21));
}

void Phase8DrmTest::testAHotplugWhenTheHardwareRefusesToTurnOff_data()
{
    QTest::addColumn<bool>("severalAtOnce");
    QTest::newRow("several CRTCs in one request") << true;
    QTest::newRow("the output that moves") << false;
}

void Phase8DrmTest::testAHotplugWhenTheHardwareRefusesToTurnOff()
{
    QFETCH(const bool, severalAtOnce);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11),
                           makeConnector(12, DRM_MODE_CONNECTOR_DisplayPort, 2, true, 0b100),
                           makeConnector(15, DRM_MODE_CONNECTOR_DisplayPort, 3, severalAtOnce, 0b111)};
    rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1), makeCrtc(22, 2)};
    rig.kms->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(31, 1u << 1, KmsPlaneType::Primary),
                       makePlane(32, 1u << 2, KmsPlaneType::Primary)};
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
    const OutputId first = rig.output("DP-1");
    const OutputId second = rig.output("DP-2");
    const std::uint32_t secondCrtc = rig.onConnector(12)->crtcId;
    QVERIFY(rig.present(first, 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(second, 401) && rig.completeFlip(secondCrtc, 0));
    if (severalAtOnce) {
        QVERIFY(rig.present(rig.output("DP-3"), 405) && rig.completeFlip(21, 0));
    }
    rig.framesDue.clear();

    if (severalAtOnce) {
        // Both monitors of a dock go, and one comes on a CRTC that they used.
        rig.kms->rejectSeveralCrtcsOff = true;
        rig.kms->connectors[0].connected = false;
        rig.kms->connectors[1].connected = false;
    } else {
        rig.kms->stuckConnector = 10;
        rig.kms->connectors.pop_back(); // A connector with no monitor, which a dock took away.
    }
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 402));
    QVERIFY(rig.isLit(11, 20));
    if (severalAtOnce) {
        // DP-3 stays, so it keeps its frame.
        QVERIFY(rig.isLit(15, 21));
        QVERIFY(!std::ranges::contains(rig.framesDue, rig.output("DP-3")));
    } else {
        // Each output shows a new frame, also DP-2, which stays on its CRTC.
        QCOMPARE(rig.onConnector(12)->crtcId, secondCrtc);
        QVERIFY(std::ranges::contains(rig.framesDue, first));
        QVERIFY(std::ranges::contains(rig.framesDue, second));
        QVERIFY(rig.present(first, 403));
        QVERIFY(rig.present(second, 404));
        QVERIFY(rig.isLit(10, rig.onConnector(10)->crtcId));
        QVERIFY(rig.isLit(12, rig.onConnector(12)->crtcId));
    }
}

/// A dock gives its monitors new connectors. The kernel forgets an old connector that shows nothing at once.
void Phase8DrmTest::testADockThatEnumeratesAgain()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    // DP-1 is lit and stays. DP-2 has no frame yet, and DP-3 is lit.
    rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1), makeCrtc(22, 2)};
    rig.kms->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(31, 1u << 1, KmsPlaneType::Primary),
                       makePlane(32, 1u << 2, KmsPlaneType::Primary)};
    const KmsConnectorInfo dp1 = makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b001);
    rig.kms->connectors = {dp1, makeConnector(11, DRM_MODE_CONNECTOR_DisplayPort, 2, true, 0b010),
                           makeConnector(12, DRM_MODE_CONNECTOR_DisplayPort, 3, true, 0b100)};
    QVERIFY(rig.start(""));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(rig.output("DP-3"), 401) && rig.completeFlip(22, 0));
    rig.framesDue.clear();
    rig.kms->connectors = {dp1, makeConnector(13, DRM_MODE_CONNECTOR_DisplayPort, 4, true, 0b010),
                           makeConnector(14, DRM_MODE_CONNECTOR_DisplayPort, 5, true, 0b100)};
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isLit(10, 20));
    QVERIFY(!std::ranges::contains(rig.framesDue, rig.output("DP-1")));
    QVERIFY(rig.present(rig.output("DP-4"), 402));
    QVERIFY(rig.present(rig.output("DP-5"), 403));
    QVERIFY(rig.isLit(13, 21));
    QVERIFY(rig.isLit(14, 22));
}

/// The CRTC of a monitor that is gone can stay on. The next monitor that needs it must still get it.
void Phase8DrmTest::testAnOutputThatWentButStaysOn_data()
{
    QTest::addColumn<QString>("reason");
    QTest::addColumn<QString>("connector");
    for (const char* const reason :
         {"refused alone", "refused", "another terminal", "another terminal, one CRTC at a time"}) {
        for (const char* const connector : {"stays", "goes", "goes later"}) {
            QTest::addRow("%s, the connector %s", reason, connector)
                << QString::fromLatin1(reason) << QString::fromLatin1(connector);
        }
    }
}

void Phase8DrmTest::testAnOutputThatWentButStaysOn()
{
    QFETCH(const QString, reason);
    QFETCH(const QString, connector);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    if (reason == QLatin1String("refused alone")) {
        rig.kms->stuckConnector = 10;
    } else if (reason == QLatin1String("refused")) {
        rig.kms->failCommit = true;
    } else {
        rig.kms->rejectSeveralCrtcsOff = reason.endsWith(QLatin1String("at a time"));
        rig.seat->triggerDisable();
    }
    if (connector == QLatin1String("goes")) {
        rig.kms->connectors.clear();
    } else {
        rig.kms->connectors[0].connected = false;
    }
    QVERIFY(rig.drm->handleHotplug());
    if (connector == QLatin1String("goes later")) {
        rig.kms->connectors.clear();
        QVERIFY(rig.drm->handleHotplug());
    }
    QCOMPARE(rig.isLit(10, 20), reason != QLatin1String("refused alone"));
    rig.kms->failCommit = false;
    if (reason.startsWith(QLatin1String("another terminal"))) {
        rig.seat->triggerEnable();
        QVERIFY(!rig.isLit(10, 20));
    }
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
    QVERIFY(rig.isLit(11, 20));
}

/// An output moves or gets another monitor while its old CRTC stays on. Then a dock takes its connector away.
void Phase8DrmTest::testAConnectorThatGoesAfterItsOutputChanged_data()
{
    QTest::addColumn<bool>("moves");
    QTest::addColumn<bool>("otherTerminal");
    QTest::newRow("moves, another terminal") << true << true;
    QTest::newRow("moves, refused") << true << false;
    QTest::newRow("another monitor, another terminal") << false << true;
    QTest::newRow("another monitor, refused") << false << false;
}

void Phase8DrmTest::testAConnectorThatGoesAfterItsOutputChanged()
{
    QFETCH(const bool, moves);
    QFETCH(const bool, otherTerminal);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    if (otherTerminal) {
        rig.seat->triggerDisable();
    } else {
        rig.kms->failCommit = true;
    }
    const KmsConnectorInfo hdmi = makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01);
    if (moves) {
        rig.kms->connectors.push_back(hdmi);
    } else {
        rig.kms->connectors[0].serial = "another monitor";
    }
    QVERIFY(rig.drm->handleHotplug());
    // A refused move does not happen.
    QCOMPARE(rig.onConnector(10)->crtcId, moves && otherTerminal ? 21u : 20u);
    QVERIFY(rig.isLit(10, 20));
    rig.kms->failCommit = false;
    rig.kms->connectors = {hdmi};
    QVERIFY(rig.drm->handleHotplug());
    if (otherTerminal) {
        rig.seat->triggerEnable();
    }
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
    QVERIFY(rig.isLit(11, 20));
}

/// A dock takes two monitors away during another session, which used the CRTC of only one of them.
void Phase8DrmTest::testADockThatGoesWhenOneCrtcStaysOn()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b01),
                           makeConnector(12, DRM_MODE_CONNECTOR_DisplayPort, 2, true, 0b10)};
    QVERIFY(rig.start(""));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(rig.output("DP-2"), 401) && rig.completeFlip(21, 0));
    rig.seat->triggerDisable();
    rig.kms->connectors = {makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01)};
    QVERIFY(rig.drm->handleHotplug());
    rig.kms->kernel.crtcOfConnector.erase(12);
    rig.kms->kernel.crtcs.erase(21);
    std::erase_if(rig.kms->kernel.planes, [](const auto& entry) {
        return entry.second.crtc == 21;
    });
    rig.seat->triggerEnable();
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 402));
    QVERIFY(rig.isLit(11, 20));
}

/// The hardware turns off the CRTC of the monitor that went, but not the one of the monitor that stays.
void Phase8DrmTest::testAnOutputThatStaysOnKeepsItsFrame()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b01),
                           makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10)};
    QVERIFY(rig.start(""));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401) && rig.completeFlip(21, 0));
    rig.kms->failCommit = true;
    rig.kms->connectors[1].connected = false;
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isLit(11, 21));
    rig.kms->failCommit = false;
    rig.kms->stuckCrtc = 20;
    rig.framesDue.clear();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.isLit(11, 21));
    QVERIFY(rig.isLit(10, 20));
    QVERIFY(rig.drm->isDmabufBufferBusy(dp, 400));
    QVERIFY(!std::ranges::contains(rig.framesDue, dp));

    // DP-1 moves during another session, but at the resume its old CRTC still shows its frame.
    rig.seat->triggerDisable();
    rig.kms->connectors[0].possibleCrtcsMask = 0b11;
    rig.kms->connectors.push_back(makeConnector(12, DRM_MODE_CONNECTOR_HDMIA, 2, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QCOMPARE(rig.onConnector(10)->crtcId, 21u);
    rig.seat->triggerEnable();
    QVERIFY(rig.isLit(10, 20));
    QVERIFY(rig.drm->isDmabufBufferBusy(dp, 400));
    // So DP-1 is on that CRTC again, and it shows new frames.
    QCOMPARE(rig.onConnector(10)->crtcId, 20u);
    QVERIFY(rig.present(dp, 402));
}

/// The CRTC of an output that must move does not go off, and a flip of the output is pending. The output stays, and the
/// new monitor waits.
void Phase8DrmTest::testAnOutputThatCannotMove_data()
{
    QTest::addColumn<bool>("resume");
    QTest::newRow("the CRTC goes off at a hotplug") << false;
    QTest::newRow("the CRTC goes off at a resume") << true;
}

void Phase8DrmTest::testAnOutputThatCannotMove()
{
    QFETCH(const bool, resume);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(dp, 401));
    const std::uint64_t owner = rig.kms->lastFlipOwner;
    rig.kms->stuckCrtc = 20;
    rig.framesDue.clear();
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.output("HDMI-A-1").isValid());
    QVERIFY(rig.isLit(10, 20));
    QVERIFY(rig.drm->isDmabufBufferBusy(dp, 400));
    QVERIFY(rig.drm->isDmabufBufferBusy(dp, 401));
    QVERIFY(!std::ranges::contains(rig.framesDue, dp));
    QVERIFY(rig.completeFlip(20, owner));
    QVERIFY(!rig.drm->isDmabufBufferBusy(dp, 400));
    QVERIFY(rig.drm->isDmabufBufferBusy(dp, 401));
    QVERIFY(rig.present(dp, 402));
    QVERIFY(rig.completeFlip(20, rig.kms->lastFlipOwner));

    if (resume) {
        rig.seat->triggerDisable();
        rig.kms->stuckCrtc = 0;
        rig.seat->triggerEnable();
    } else {
        rig.kms->stuckCrtc = 0;
        QVERIFY(rig.drm->handleHotplug());
    }
    QVERIFY(!rig.drm->isDmabufBufferBusy(dp, 402));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
    QVERIFY(std::ranges::contains(rig.framesDue, dp));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 403));
    QVERIFY(rig.present(dp, 404));
    QVERIFY(rig.isLit(11, 20));
    QVERIFY(rig.isLit(10, 21));
}

/// DP-1 moves to another CRTC and plane during another session, but its old CRTC does not go off at the resume. DP-1
/// goes back to the CRTC and the plane that the kernel has.
void Phase8DrmTest::testAResumeWithARefusedMove()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
    rig.kms->planes = {makePlane(30, 0b11, KmsPlaneType::Primary), makePlane(31, 0b11, KmsPlaneType::Primary)};
    QVERIFY(rig.start(""));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
    rig.seat->triggerDisable();
    rig.kms->stuckCrtc = 20;
    rig.kms->connectors.insert(rig.kms->connectors.begin(), makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QCOMPARE(rig.onConnector(10)->crtcId, 21u);
    QCOMPARE(rig.onConnector(10)->primaryPlaneId, 31u);
    rig.seat->triggerEnable();
    QCOMPARE(rig.onConnector(10)->crtcId, 20u);
    QCOMPARE(rig.onConnector(10)->primaryPlaneId, 30u);
    QVERIFY(rig.present(dp, 401));
    QVERIFY(rig.isLit(10, 20));
    QCOMPARE(rig.kms->kernel.planes[31].crtc, 0u);
}

/// DP-1 goes off to move, but the CRTC that it needs stays on. The event of its old flip does not count for its next
/// one.
void Phase8DrmTest::testAnOutputThatGoesOffAndStays()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11),
                           makeConnector(12, DRM_MODE_CONNECTOR_DisplayPort, 2, true, 0b10)};
    QVERIFY(rig.start(""));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(rig.output("DP-2"), 500) && rig.completeFlip(21, 0));
    QVERIFY(rig.present(dp, 401));
    const std::uint64_t oldOwner = rig.kms->lastFlipOwner;
    rig.kms->stuckCrtc = 21;
    rig.framesDue.clear();
    rig.kms->connectors[1].connected = false;
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b01));
    QVERIFY(rig.drm->handleHotplug());
    QCOMPARE(rig.onConnector(10)->crtcId, 20u);
    QVERIFY(std::ranges::contains(rig.framesDue, dp));
    QVERIFY(rig.present(dp, 402));
    QVERIFY(rig.isLit(10, 20));
    QVERIFY(rig.completeFlip(20, oldOwner));
    QVERIFY(rig.drm->hasPendingPageFlip(dp));
    QVERIFY(rig.completeFlip(20, rig.kms->lastFlipOwner));
    QVERIFY(!rig.drm->hasPendingPageFlip(dp));
}

/// DP-1 stays, but goes off with the whole card while its flip is pending. The event of that flip still counts.
void Phase8DrmTest::testAFlipThatIsPendingWhenTheCardGoesOff()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b01),
                           makeConnector(12, DRM_MODE_CONNECTOR_DisplayPort, 2, true, 0b10)};
    QVERIFY(rig.start(""));
    const OutputId dp = rig.output("DP-1");
    QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(rig.output("DP-2"), 500) && rig.completeFlip(21, 0));
    QVERIFY(rig.present(dp, 401));
    const std::uint64_t owner = rig.kms->lastFlipOwner;
    rig.kms->stuckCrtc = 21;
    rig.kms->connectors[1].connected = false;
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.isLit(10, 20));
    QVERIFY(rig.drm->hasPendingPageFlip(dp));
    QVERIFY(rig.completeFlip(20, owner));
    QVERIFY(!rig.drm->hasPendingPageFlip(dp));
    QVERIFY(rig.present(dp, 402));
    QVERIFY(rig.isLit(10, 20));
}

/// A CRTC does not go off. Its planes can serve the other CRTC too, but no new monitor gets them.
void Phase8DrmTest::testThePlanesOfACrtcThatStaysOn()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const KmsConnectorInfo hdmi = makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10);
    {
        // The monitor of the CRTC went. Its primary plane is still on.
        HotplugRig rig;
        rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
        rig.kms->planes = {makePlane(30, 0b11, KmsPlaneType::Primary), makePlane(31, 0b11, KmsPlaneType::Primary)};
        QVERIFY(rig.start(""));
        QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
        rig.kms->stuckCrtc = 20;
        rig.kms->connectors[0].connected = false;
        QVERIFY(rig.drm->handleHotplug());
        rig.kms->connectors.push_back(hdmi);
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
        QVERIFY(rig.isLit(11, 21));
    }
    {
        // The new monitor can use only the cursor plane of DP-1.
        HotplugRig rig;
        rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
        rig.kms->planes = {makePlane(30, 0b01, KmsPlaneType::Primary), makePlane(31, 0b10, KmsPlaneType::Primary),
                           makePlane(40, 0b11, KmsPlaneType::Cursor), makePlane(41, 0b01, KmsPlaneType::Cursor)};
        QVERIFY(rig.start(""));
        QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
        QCOMPARE(rig.onConnector(10)->cursorPlaneId, 40u);
        rig.kms->stuckCrtc = 20;
        rig.framesDue.clear();
        rig.kms->connectors.push_back(hdmi);
        QVERIFY(rig.drm->handleHotplug());
        QCOMPARE(rig.onConnector(10)->cursorPlaneId, 40u);
        QVERIFY(!std::ranges::contains(rig.framesDue, rig.output("DP-1")));
        QCOMPARE(rig.onConnector(11)->cursorPlaneId, 0u);
        QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
        QVERIFY(rig.isLit(11, 21));
        QVERIFY(rig.isLit(10, 20));
    }
}

/// The session comes back before the hotplug of a connector that the kernel forgot, and the other session showed
/// HDMI-A-1 on another CRTC.
void Phase8DrmTest::testAResumeBeforeTheHotplug()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    const KmsConnectorInfo hdmi = makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11);
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b01), hdmi};
    QVERIFY(rig.start(""));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401) && rig.completeFlip(21, 0));
    rig.seat->triggerDisable();
    rig.kms->kernel = {};
    rig.kms->kernel.crtcOfConnector[11] = 20;
    rig.kms->kernel.crtcs[20] = {.active = 1, .mode = 1};
    rig.kms->connectors = {hdmi};
    rig.seat->triggerEnable();
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 402));
    QVERIFY(rig.isLit(11, 21));
}

/// The other session leaves DP-1 on another CRTC, and the hardware refuses the first request after the resume.
void Phase8DrmTest::testAResumeWhenTheHardwareRefusesToTurnOff()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    rig.seat->triggerDisable();
    rig.kms->kernel = {};
    rig.kms->kernel.crtcOfConnector[10] = 21;
    rig.kms->kernel.crtcs[21] = {.active = 1, .mode = 1};
    rig.kms->failCommit = true;
    rig.seat->triggerEnable();
    rig.kms->failCommit = false;
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
    QVERIFY(rig.isLit(11, 21));
    QVERIFY(rig.present(rig.output("DP-1"), 402));
    QVERIFY(rig.isLit(10, 20));
}

/// The other session can take a monitor off its CRTC before a dock takes the connector away.
void Phase8DrmTest::testAConnectorThatTheKernelForgotDuringAnotherSession()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
    rig.seat->triggerDisable();
    // Now the other session shows HDMI-A-1 on CRTC 20.
    rig.kms->kernel = {};
    rig.kms->kernel.crtcOfConnector[11] = 20;
    rig.kms->kernel.crtcs[20] = {.active = 1, .mode = 1};
    rig.kms->connectors = {makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10)};
    QVERIFY(rig.drm->handleHotplug());
    rig.seat->triggerEnable();
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
    QVERIFY(rig.isLit(11, 21));
}

/// A monitor can be there before its list of modes.
void Phase8DrmTest::testAMonitorThatGetsItsModesLater()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    KmsConnectorInfo hdmi = makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10);
    const std::vector<KmsMode> modes = std::exchange(hdmi.modes, {});
    rig.kms->connectors.push_back(hdmi);
    QVERIFY(rig.drm->handleHotplug());
    rig.kms->connectors[1].modes = modes;
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.0));
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 400));
    QVERIFY(rig.isLit(11, 21));
}

void Phase8DrmTest::testAChoiceOfTheUserAfterARefusal_data()
{
    QTest::addColumn<bool>("stored");
    QTest::addColumn<QString>("choice");
    for (const char* const choice : {"off and on", "the same mode", "scale", "reload"}) {
        QTest::addRow("entry, %s", choice) << false << QString::fromLatin1(choice);
        QTest::addRow("stored configuration, %s", choice) << true << QString::fromLatin1(choice);
    }
    QTest::newRow("entry, stored configuration") << false << QStringLiteral("stored");
}

void Phase8DrmTest::testAChoiceOfTheUserAfterARefusal()
{
    QFETCH(const bool, stored);
    QFETCH(const QString, choice);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11),
                           makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11)};
    QVERIFY(rig.start(stored ? "" : R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
    if (stored) {
        rig.store({HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.25)});
    }
    const OutputId id = rig.output("HDMI-A-1");
    rig.kms->failCommit = true;
    if (stored) {
        QVERIFY(!rig.comp.applyStoredOutputConfigForCurrentSet());
    } else {
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("Backend rejected.*HDMI-A-1")));
        rig.configure(id);
    }
    rig.kms->failCommit = false;

    const QString name = QStringLiteral("HDMI-A-1");
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    std::int32_t width = 1920;
    double scale = 1.0;
    if (choice == QLatin1String("off and on")) {
        QVERIFY(outputs.setEnabled(name, false));
        QVERIFY(outputs.setEnabled(name, true));
    } else if (choice == QLatin1String("the same mode")) {
        QVERIFY(outputs.setMode(name, 1920, 1080, 60000));
    } else if (choice == QLatin1String("scale")) {
        QVERIFY(outputs.setScale(name, scale = 1.5));
    } else if (choice == QLatin1String("stored")) {
        // The entry wins over the stored values, and the hardware takes it now.
        rig.store({HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.75)});
        QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
        width = 1280;
        scale = 1.25;
    } else {
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        if (stored) {
            // A reload applies the stored configuration again, and the hardware takes it now.
            width = 1280;
            scale = 1.25;
        } else {
            // The entry works now, and the user changes the scale without a call that forgets it.
            width = 1280;
            QVERIFY(rig.comp.setOutputScale(id, scale = 1.5));
        }
    }
    rig.seat->triggerDisable();
    rig.seat->triggerEnable();
    QVERIFY(rig.isConfigured("HDMI-A-1", width, scale));
}

void Phase8DrmTest::testAnEdidThatCannotBeRead()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(""));
    const OutputId id = rig.output("DP-1");
    KmsConnectorInfo& dp = rig.kms->connectors[0];
    const KmsConnectorInfo good = dp;
    dp.make.clear();
    dp.model.clear();
    dp.serial.clear();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.comp.outputs().alive(id));
    dp = good;
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.comp.outputs().alive(id));
    // Another identity after that is another monitor.
    dp.serial = "OTHER";
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.comp.outputs().alive(id));
}

/// On some hardware a primary plane can go to each CRTC. The kernel refuses to move one that is on.
void Phase8DrmTest::testPlanesThatServeSeveralCrtcs()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    {
        HotplugRig rig;
        rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
        rig.kms->planes = {makePlane(30, 0b11, KmsPlaneType::Primary), makePlane(31, 0b11, KmsPlaneType::Primary),
                           makePlane(40, 0b11, KmsPlaneType::Cursor), makePlane(41, 0b11, KmsPlaneType::Cursor)};
        QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
        const OutputId dp = rig.output("DP-1");
        QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
        rig.framesDue.clear();
        // The new connector comes first in the list of the kernel.
        rig.kms->connectors.insert(rig.kms->connectors.begin(),
                                   makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11));
        QVERIFY(rig.drm->handleHotplug());
        QCOMPARE(rig.onConnector(10)->primaryPlaneId, 30u);
        QCOMPARE(rig.onConnector(10)->cursorPlaneId, 40u);
        QCOMPARE(rig.onConnector(11)->primaryPlaneId, 31u);
        QCOMPARE(rig.onConnector(11)->cursorPlaneId, 41u);
        // DP-1 goes on without a break.
        QVERIFY(rig.isLit(10, 20));
        QVERIFY(!std::ranges::contains(rig.framesDue, dp));
        QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
        QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
        QVERIFY(rig.isLit(11, 21));
    }
    {
        // CRTC 21 can use only the plane that DP-1 has, so DP-1 takes the other one.
        HotplugRig rig;
        rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
        rig.kms->planes = {makePlane(30, 0b11, KmsPlaneType::Primary), makePlane(31, 0b01, KmsPlaneType::Primary)};
        QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
        const OutputId dp = rig.output("DP-1");
        QVERIFY(rig.present(dp, 400) && rig.completeFlip(20, 0));
        QCOMPARE(rig.onConnector(10)->primaryPlaneId, 30u);
        rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11));
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
        QCOMPARE(rig.onConnector(10)->primaryPlaneId, 31u);
        QVERIFY(rig.present(rig.output("HDMI-A-1"), 401));
        QVERIFY(rig.present(dp, 402));
        QVERIFY(rig.isLit(10, 20));
        QVERIFY(rig.isLit(11, 21));
    }
}

void Phase8DrmTest::testAnotherMonitorOnTheSameConnector_data()
{
    QTest::addColumn<bool>("otherTerminal");
    QTest::addColumn<bool>("stored");
    QTest::newRow("entry") << false << false;
    QTest::newRow("stored configuration") << false << true;
    QTest::newRow("entry, another terminal is active") << true << false;
    QTest::newRow("stored configuration, another terminal is active") << true << true;
}

void Phase8DrmTest::testAnotherMonitorOnTheSameConnector()
{
    QFETCH(const bool, otherTerminal);
    QFETCH(const bool, stored);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11),
                           makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11)};
    // The first monitor on HDMI-A-1 is not the one that has a configuration.
    rig.kms->connectors[1].serial = "OLD";
    QVERIFY(rig.start(stored ? "" : R"({"serial": "SN-11", "width": 1280, "height": 720, "scale": 1.25})"));
    if (stored) {
        rig.store({HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.25)});
    }
    QVERIFY(rig.present(rig.output("HDMI-A-1"), 400));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.0));
    if (otherTerminal) {
        rig.seat->triggerDisable();
    }
    rig.kms->connectors[1].serial = "SN-11";
    QVERIFY(rig.drm->handleHotplug());
    if (otherTerminal) {
        rig.seat->triggerEnable();
    }
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
    const OutputId id = rig.output("HDMI-A-1");
    QCOMPARE(rig.comp.outputs().cold(id)->serial, std::string("SN-11"));
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
    QVERIFY(std::ranges::contains(rig.framesDue, id));
    QVERIFY(rig.present(id, 401));
    QVERIFY(rig.isLit(11, rig.onConnector(11)->crtcId));
}

void Phase8DrmTest::testTheConfiguredModeAfterABadLink()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1280, "height": 720, "scale": 1.25})"));
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10));
    QVERIFY(rig.drm->handleHotplug());
    const OutputId id = rig.output("HDMI-A-1");
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
    QVERIFY(rig.present(id, 400) && rig.completeFlip(21, 0));
    rig.framesDue.clear();

    // The mode is still there, so it stays. The output needs a modeset that resets the link.
    KmsConnectorInfo& hdmi = rig.kms->connectors[1];
    const std::vector<KmsMode> allModes = hdmi.modes;
    hdmi.linkStatus = DRM_MODE_LINK_STATUS_BAD;
    QVERIFY(rig.comp.setOutputScale(id, 1.5));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.5));
    QVERIFY(rig.onConnector(11)->clearLinkStatus && rig.onConnector(11)->fullModesetRequired);
    QVERIFY(std::ranges::contains(rig.framesDue, id));
    QVERIFY(rig.present(id, 401));

    // The link can carry only one other mode, so the output uses that until the configured one is there again.
    hdmi.modes = {kmsModeFromRaw(makeRawMode(1024, 768, 65000, 1344, 806, true))};
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("HDMI-A-1.*has no mode with the size")));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1024, 1.25));
    hdmi.linkStatus = DRM_MODE_LINK_STATUS_GOOD;
    hdmi.modes = allModes;
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.25));
}

void Phase8DrmTest::testTheConfigurationOfAnOutputThatStaysOff()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11),
                           makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11)};
    QVERIFY(rig.start(R"({"name": "DP-1", "width": 1280, "height": 720, "scale": 1.25})"));
    const QString name = QStringLiteral("DP-1");
    const OutputId id = rig.output("DP-1");
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QVERIFY(outputs.setEnabled(name, false));
    rig.configure(id);
    QVERIFY(!rig.comp.outputs().hot(id)->enabled);
    // The compositor and the hardware agree about the mode, before and after the output goes on.
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.25));
    QVERIFY(outputs.setEnabled(name, true));
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.25));
    QVERIFY(outputs.setMode(name, 1280, 720, 60000));
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.25));
}

void Phase8DrmTest::testASizeThatTheMonitorDoesNotHave()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "width": 1234, "height": 777, "scale": 1.25, "transform": "90"})"));
    QVERIFY(rig.comp.outputs().alive(rig.output("DP-1")));
    rig.kms->connectors.push_back(makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b10));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("HDMI-A-1.*has no mode with the size")));
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.25));
    QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->transform, 1);

    // A stored size that the monitor does not have gives a report. The entry of HDMI-A-1 wins and has its own warning.
    rig.store({HotplugRig::storedEntry("HDMI-A-1", 1234, 777, 1.75), HotplugRig::storedEntry("DP-1", 1234, 777, 1.5)});
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.25));
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
    QCOMPARE(rig.problems.size(), std::size_t{1});
    QCOMPARE(rig.problems[0].first, std::string("DP-1"));
    QCOMPARE(rig.problems[0].second, StoredOutputProblem::ModeMissing);

    // A refusal of the hardware does not stay silent, and the configuration applies when the session comes back.
    rig.problems.clear();
    rig.store({HotplugRig::storedEntry("DP-1", 1280, 720, 1.0)});
    rig.kms->failCommit = true;
    QVERIFY(!rig.comp.applyStoredOutputConfigForCurrentSet());
    QCOMPARE(rig.problems.size(), std::size_t{1});
    QCOMPARE(rig.problems[0].second, StoredOutputProblem::Refused);
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
    rig.kms->failCommit = false;
    rig.seat->triggerDisable();
    rig.seat->triggerEnable();
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.0));

    // The output goes to its preferred mode, not to the one that it has now.
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QVERIFY(outputs.setMode(QStringLiteral("DP-1"), 1280, 720, 60000));
    rig.store({HotplugRig::storedEntry("DP-1", 1234, 777, 1.0)});
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
}

/// Two monitors, with the stored configurations in @p path.
static void useTwoMonitors(HotplugRig& rig, const std::filesystem::path& path = {})
{
    rig.statePath = path;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11),
                           makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b11)};
}

static std::filesystem::path stateFileIn(const QTemporaryDir& dir)
{
    return dir.filePath(QStringLiteral("state/outputs.json")).toStdString();
}

void Phase8DrmTest::testAMonitorChangeComesBackAfterARestart()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    QTemporaryDir state;
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
        QVERIFY(outputs.setMode(QStringLiteral("DP-1"), 1280, 720, 60000));
        QVERIFY(outputs.setScale(QStringLiteral("DP-1"), 1.5));
        QVERIFY(outputs.setTransform(QStringLiteral("DP-1"), QStringLiteral("90")));
        QVERIFY(outputs.setPosition(QStringLiteral("DP-1"), 100, 50));
        QVERIFY(outputs.setMode(QStringLiteral("HDMI-A-1"), 1280, 720, 60000));
        QVERIFY(outputs.setScale(QStringLiteral("HDMI-A-1"), 1.25));
        QVERIFY(outputs.setPosition(QStringLiteral("HDMI-A-1"), 700, 20));
        QVERIFY(outputs.setEnabled(QStringLiteral("HDMI-A-1"), false));
        QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    }
    HotplugRig rig;
    useTwoMonitors(rig, stateFileIn(state));
    // The rule for new outputs is not for a monitor with stored values.
    QVERIFY(rig.start("", R"({"newOutputFallback": {"placement": "right", "scale": 1.75}})"));
    const auto isAsStored = [&rig]() {
        const OutputHot& dp = *rig.comp.outputs().hot(rig.output("DP-1"));
        return rig.isConfigured("DP-1", 1280, 1.5) && dp.transform == 1 && dp.logicalGeometry.x == 100
            && dp.logicalGeometry.y == 50 && !rig.comp.outputs().hot(rig.output("HDMI-A-1"))->enabled
            && !rig.onConnector(11)->enabled;
    };
    // The start of the backend applies them, before the first frame.
    QVERIFY(isAsStored());
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(isAsStored());

    // A second pass over values that are in use asks nothing of the hardware.
    const std::size_t requests = rig.kms->atomicCalls.size();
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(isAsStored());
    QCOMPARE(rig.kms->atomicCalls.size(), requests);
    QVERIFY(rig.problems.empty());

    // The monitor that is off keeps its values through a change of the other one.
    const OutputHot& hdmi = *rig.comp.outputs().hot(rig.output("HDMI-A-1"));
    QCOMPARE(hdmi.fractionalScale, 1.25);
    QCOMPARE(hdmi.logicalGeometry.x, 700);
    QVERIFY(rig.comp.setOutputScale(rig.output("DP-1"), 2.0));
    QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    OutputConfigStore store;
    store.setPath(stateFileIn(state));
    QVERIFY(store.load());
    const StoredOutputProfile* const profile = store.findProfile("DP-1|DEL|U2723QE|SN-10,HDMI-A-1|DEL|U2723QE|SN-11");
    QVERIFY(profile);
    const auto kept = std::ranges::find(profile->outputs, "HDMI-A-1", &StoredOutputEntry::name);
    QVERIFY(kept != profile->outputs.end());
    QVERIFY(!kept->enabled);
    QCOMPARE(kept->width, 1280);
    QCOMPARE(kept->scale, 1.25);
    QCOMPARE(kept->x, 700);
}

void Phase8DrmTest::testAConfirmedChangeComesBackAfterARestart()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    QTemporaryDir state;
    const QVariantMap dpChange{{QStringLiteral("output"), QStringLiteral("DP-1")},
                               {QStringLiteral("scale"), 1.5},
                               {QStringLiteral("vrr"), QStringLiteral("fullscreen")}};
    const QVariantMap hdmiChange{
        {QStringLiteral("output"), QStringLiteral("HDMI-A-1")},
        {QStringLiteral("mode"), QVariantMap{{QStringLiteral("width"), 1280}, {QStringLiteral("height"), 720}}},
        {QStringLiteral("sdrBrightness"), 300.0},
        {QStringLiteral("primary"), true}};
    const auto storedScale = [&state]() {
        OutputConfigStore store;
        store.setPath(stateFileIn(state));
        const StoredOutputProfile* const profile =
            store.load() ? store.findProfile("DP-1|DEL|U2723QE|SN-10,HDMI-A-1|DEL|U2723QE|SN-11") : nullptr;
        return profile ? std::ranges::find(profile->outputs, "DP-1", &StoredOutputEntry::name)->scale : 0.0;
    };
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
        QVERIFY(!outputs.configure({dpChange, hdmiChange}, false, /*persist=*/true).isEmpty());
        QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
        QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.0));
        QCOMPARE(storedScale(), 0.0);
        // Another program saves before the user confirms.
        QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
        QCOMPARE(storedScale(), 1.0);
        // The file gets the later choice.
        QVERIFY(outputs.setVrr(QStringLiteral("DP-1"), QStringLiteral("off")));
        QVERIFY(outputs.confirm());
        QCOMPARE(storedScale(), 1.5);
        // Without persist, the change is for the session only.
        QVERIFY(!outputs
                     .configure({QVariantMap{{QStringLiteral("output"), QStringLiteral("DP-1")},
                                             {QStringLiteral("scale"), 2.0}}},
                                false, false, 0)
                     .isEmpty());
        QCOMPARE(storedScale(), 1.5);
    }
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start("", R"({"sdrBrightnessNits": 200})"));
        // The values of all outputs come after the ones of each output at a reload.
        for (int pass = 0; pass < 2; ++pass) {
            QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
            QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.0));
            QVERIFY(rig.comp.outputs().hot(rig.output("DP-1"))->vrrOverride == VrrMode::Off);
            QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->sdrBrightnessNits, 300.0F);
            QCOMPARE(rig.comp.primaryOutput(), rig.output("HDMI-A-1"));
            rig.config->applyTo(rig.comp, nullptr, nullptr);
        }
    }
    // The file of the user wins.
    HotplugRig rig;
    useTwoMonitors(rig, stateFileIn(state));
    QVERIFY(rig.start(R"({"name": "DP-1", "scale": 1.25, "vrr": "fullscreen", "primary": true},
                         {"name": "HDMI-A-1", "sdrBrightnessNits": 150})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.25));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.0));
    QVERIFY(rig.comp.outputs().hot(rig.output("DP-1"))->vrrOverride == VrrMode::Fullscreen);
    QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->sdrBrightnessNits, 150.0F);
    QCOMPARE(rig.comp.primaryOutput(), rig.output("DP-1"));
}

void Phase8DrmTest::testNobodyConfirmsOnAnotherTerminal()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(""));
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QSignalSpy reverted(&outputs, &OutputsIpcTarget::configurationReverted);
    QVERIFY(
        !outputs
             .configure({QVariantMap{{QStringLiteral("output"), QStringLiteral("DP-1")},
                                     {QStringLiteral("mode"),
                                      QVariantMap{{QStringLiteral("width"), 1280}, {QStringLiteral("height"), 720}}}},
                         QVariantMap{{QStringLiteral("output"), QStringLiteral("HDMI-A-1")},
                                     {QStringLiteral("enabled"), false}}},
                        false, false, 3600)
             .isEmpty());
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.0));
    QVERIFY(!rig.onConnector(11)->enabled);
    rig.seat->triggerDisable();
    rig.comp.revertOutputChanges();
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.0));
    QCOMPARE(reverted.count(), 0);
    rig.seat->triggerEnable();
    QTRY_COMPARE(reverted.count(), 1);
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
    QVERIFY(rig.onConnector(11)->enabled);
    QVERIFY(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->enabled);
}

void Phase8DrmTest::testTheOldStateComesBackAfterARefusal()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const auto change = [](const char* name) {
        return QVariantMap{
            {QStringLiteral("output"), QString::fromLatin1(name)},
            {QStringLiteral("mode"), QVariantMap{{QStringLiteral("width"), 1280}, {QStringLiteral("height"), 720}}}};
    };
    {
        // HDR waits for a frame while a flip is in flight, and the hardware refuses it then.
        HotplugRig rig;
        useTwoMonitors(rig);
        rig.kms->connectors[0].hdrCapable = true;
        rig.kms->connectors[0].hdrSupportsPq = true;
        rig.kms->connectors[0].props.hdrOutputMetadata = 1005;
        QVERIFY(rig.start(""));
        const OutputId dp = rig.output("DP-1");
        QVERIFY(rig.present(dp, 400));
        QVERIFY(rig.onConnector(10)->flipPending);
        rig.kms->refusesHdr = true;
        OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
        QVariantMap withHdr = change("DP-1");
        withHdr.insert(QStringLiteral("hdr"), true);
        QVERIFY(!outputs.configure({withHdr}).isEmpty());
        QVERIFY(rig.isConfigured("DP-1", 1280, 1.0));
        QVERIFY(rig.onConnector(10)->desiredHdrEnabled);
        rig.comp.revertOutputChanges();
        QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
        QVERIFY(!rig.onConnector(10)->desiredHdrEnabled);
        QVERIFY(!rig.comp.outputs().hot(dp)->hdrEnabled);
        QVERIFY(rig.problems.empty());
    }
    // DP-1 cannot take its old mode any more. The rest goes back.
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(""));
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QVariantMap dpChange = change("DP-1");
    dpChange.insert(QStringLiteral("scale"), 1.25);
    QVERIFY(!outputs
                 .configure({dpChange,
                             QVariantMap{{QStringLiteral("output"), QStringLiteral("HDMI-A-1")},
                                         {QStringLiteral("scale"), 1.5}}})
                 .isEmpty());
    rig.kms->refusedModeWidth = 1920;
    rig.comp.revertOutputChanges();
    rig.kms->refusedModeWidth = 0;
    QCOMPARE(rig.problems.size(), std::size_t{1});
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.0));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.0));

    // A display tool takes the values that wait.
    QVERIFY(!outputs.configure({dpChange}).isEmpty());
    rig.comp.acceptOutputEntries();
    rig.comp.revertOutputChanges();
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.25));
}

void Phase8DrmTest::testAConfirmationAfterTheMonitorsChanged()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    QTemporaryDir state;
    HotplugRig rig;
    useTwoMonitors(rig, stateFileIn(state));
    QVERIFY(rig.start(""));
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    const QVariantMap change{{QStringLiteral("output"), QStringLiteral("DP-1")}, {QStringLiteral("scale"), 1.5}};
    QVERIFY(!outputs.configure({change}, false, /*persist=*/true).isEmpty());
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!outputs.confirm());
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
    QVERIFY(!QFile::exists(QString::fromStdString(stateFileIn(state).string())));
}

void Phase8DrmTest::testKeptValuesOfAnotherSetEnd()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start("", R"({"sdrBrightnessNits": 180, "newOutputFallback": {"vrr": "on"}})"));
    StoredOutputEntry dp = HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0);
    dp.vrr = VrrMode::Off;
    dp.sdrBrightnessNits = 300.0F;
    StoredOutputEntry hdmi = HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0);
    hdmi.enabled = false;
    hdmi.vrr.emplace(); // The mode of all outputs, and not the one of the rule for new outputs
    hdmi.sdrBrightnessNits = 250.0F;
    rig.store({dp, hdmi});
    StoredOutputProfile alone;
    alone.monitorSetKey = OutputConfigStore::makeMonitorSetKey({OutputIdentity{"DP-1", "DEL", "U2723QE", "SN-10"}});
    alone.outputs = {HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0)};
    rig.comp.outputConfigStore().setProfile(std::move(alone));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const auto hot = [&rig](const char* name) -> const OutputHot& {
        return *rig.comp.outputs().hot(rig.output(name));
    };
    QVERIFY(hot("DP-1").vrrOverride == VrrMode::Off);
    QCOMPARE(hot("DP-1").sdrBrightnessNits, 300.0F);
    // An output that is off has its values when a tool turns it on.
    QVERIFY(!hot("HDMI-A-1").enabled);
    QVERIFY(!hot("HDMI-A-1").vrrOverride);
    QCOMPARE(hot("HDMI-A-1").sdrBrightnessNits, 250.0F);

    const KmsConnectorInfo hdmiConnector = rig.kms->connectors.back();
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(hot("DP-1").vrrOverride == VrrMode::On);
    QCOMPARE(hot("DP-1").sdrBrightnessNits, 180.0F);

    // A set with no file entry keeps the present values. A save of another value in it does not make them its own.
    rig.comp.outputConfigStore().clear();
    QTemporaryDir state;
    QVERIFY(rig.comp.setOutputConfigPath(stateFileIn(state)));
    StoredOutputEntry bright = HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0);
    bright.sdrBrightnessNits = 300.0F;
    StoredOutputProfile single;
    single.monitorSetKey = OutputConfigStore::makeMonitorSetKey({OutputIdentity{"DP-1", "DEL", "U2723QE", "SN-10"}});
    single.outputs = {bright};
    rig.comp.outputConfigStore().setProfile(std::move(single));
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    rig.kms->connectors.push_back(hdmiConnector);
    QVERIFY(rig.drm->handleHotplug());
    QCOMPARE(hot("DP-1").sdrBrightnessNits, 300.0F);
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QVERIFY(!outputs
                 .configure({QVariantMap{{QStringLiteral("output"), QStringLiteral("HDMI-A-1")},
                                         {QStringLiteral("scale"), 1.5}}},
                            false, /*persist=*/true, 0)
                 .isEmpty());
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QCOMPARE(hot("DP-1").sdrBrightnessNits, 180.0F);
}

void Phase8DrmTest::testAFaultyKeptValueIsLeftOut()
{
    QTemporaryDir state;
    const std::filesystem::path path = stateFileIn(state);
    StoredOutputEntry entry = HotplugRig::storedEntry("DP-1", 1280, 720, 1.5);
    entry.vrr = VrrMode::Off;
    entry.hdr = true;
    entry.sdrBrightnessNits = 300.0F;
    entry.primary = true;
    StoredOutputProfile profile;
    profile.monitorSetKey = "set";
    profile.outputs = {entry};
    OutputConfigStore store;
    store.setPath(path);
    QVERIFY(store.saveProfile(profile));
    const auto load = [&path]() {
        OutputConfigStore read;
        read.setPath(path);
        return read.load() ? read.findProfile("set")->outputs.front() : StoredOutputEntry{};
    };
    QVERIFY(load() == entry);
    entry.vrr.emplace();
    profile.outputs = {entry};
    QVERIFY(store.saveProfile(profile));
    QVERIFY(load() == entry);
    entry.vrr = VrrMode::Off;
    profile.outputs = {entry};
    QVERIFY(store.saveProfile(profile));

    QFile file(QString::fromStdString(path.string()));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QByteArray text = file.readAll();
    file.close();
    for (const auto& [good, wrong] :
         {std::pair{R"("vrr": "off")", R"("vrr": 3)"}, std::pair{R"("hdr": true)", R"("hdr": "yes")"},
          std::pair{R"("sdrBrightnessNits": 300)", R"("sdrBrightnessNits": 9000)"},
          std::pair{R"("primary": true)", R"("primary": null)"}}) {
        QVERIFY2(text.contains(good), text.constData());
        text.replace(good, wrong);
    }
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(text);
    file.close();
    QVERIFY(load() == HotplugRig::storedEntry("DP-1", 1280, 720, 1.5));
}

void Phase8DrmTest::testKeptHdr()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    const KmsConnectorInfo hdmiConnector = rig.kms->connectors[1];
    QVERIFY(rig.start(""));
    const auto entry = [](const char* name, bool enabled, std::optional<bool> hdr) {
        StoredOutputEntry made = HotplugRig::storedEntry(name, 1920, 1080, 1.0);
        made.enabled = enabled;
        made.hdr = hdr;
        return made;
    };
    const auto hasHdr = [&rig](const char* name) {
        return rig.comp.outputs().hot(rig.output(name))->hdrEnabled;
    };
    rig.store({entry("DP-1", true, true), entry("HDMI-A-1", false, true)});
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(hasHdr("DP-1"));
    // The hardware refuses to end HDR.
    const auto setHdr = [](const char* name, bool on) {
        return QVariantList{
            QVariantMap{{QStringLiteral("output"), QString::fromLatin1(name)}, {QStringLiteral("hdr"), on}}};
    };
    {
        QVERIFY(rig.present(rig.output("DP-1"), 400));
        QVERIFY(rig.completeFlip(20, 0));
        OutputsIpcTarget early(&rig.comp, nullptr, nullptr);
        rig.kms->failCommit = true;
        QVERIFY(early.configure(setHdr("DP-1", false), false, false, 0).isEmpty());
        rig.kms->failCommit = false;
        QVERIFY(hasHdr("DP-1"));
    }
    // HDR waits until the output goes on. A refusal does not keep the output off.
    QVERIFY(!hasHdr("HDMI-A-1"));
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    const auto turnHdmi = [&outputs](bool on) {
        return !outputs
                    .configure({QVariantMap{{QStringLiteral("output"), QStringLiteral("HDMI-A-1")},
                                            {QStringLiteral("enabled"), on}}},
                               false, false, 0)
                    .isEmpty();
    };
    rig.kms->refusesHdr = true;
    QVERIFY(turnHdmi(true));
    QVERIFY(rig.onConnector(11)->enabled);
    rig.kms->refusesHdr = false;
    QVERIFY(turnHdmi(false));
    QVERIFY(turnHdmi(true));
    QVERIFY(hasHdr("HDMI-A-1"));

    // DP-1 has HDR only when it is alone.
    rig.store({entry("DP-1", false, std::nullopt), entry("HDMI-A-1", true, std::nullopt)});
    StoredOutputProfile alone;
    alone.monitorSetKey = OutputConfigStore::makeMonitorSetKey({OutputIdentity{"DP-1", "DEL", "U2723QE", "SN-10"}});
    alone.outputs = {entry("DP-1", true, true)};
    rig.comp.outputConfigStore().setProfile(std::move(alone));
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(hasHdr("DP-1"));
    rig.kms->connectors.push_back(hdmiConnector);
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.comp.outputs().hot(rig.output("DP-1"))->enabled);
    QVERIFY(!hasHdr("DP-1"));
    QVERIFY(outputs.setEnabled(QStringLiteral("DP-1"), true));
    QVERIFY(!hasHdr("DP-1"));

    // The hardware checks no HDR for a dark output.
    QVERIFY(outputs.setPower(false, QStringLiteral("DP-1")));
    QVERIFY(outputs.configure(setHdr("DP-1", true), false, false, 0).isEmpty());
    QVERIFY(outputs.setPower(true, QStringLiteral("DP-1")));
    QVERIFY(!outputs.configure(setHdr("DP-1", true), false, false, 0).isEmpty());

    // Only the pair has a value, and all other outputs have HDR. DP-1 is off when the set changes.
    rig.store({entry("DP-1", true, false), entry("HDMI-A-1", true, std::nullopt)});
    rig.comp.setGlobalHdr(true);
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(!hasHdr("DP-1"));
    rig.store({entry("DP-1", false, std::nullopt), entry("HDMI-A-1", true, std::nullopt)});
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(outputs.setEnabled(QStringLiteral("DP-1"), true));
    QVERIFY(hasHdr("DP-1"));
}

void Phase8DrmTest::testHdrOfAnEntryComesAfterTheOutputGoesOn()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const auto prepare = [](HotplugRig& rig) {
        useTwoMonitors(rig);
        for (KmsConnectorInfo& connector : rig.kms->connectors) {
            connector.hdrCapable = true;
            connector.hdrSupportsPq = true;
            connector.props.hdrOutputMetadata = 1005;
        }
    };
    const auto hasHdr = [](HotplugRig& rig, const char* name) {
        return rig.comp.outputs().hot(rig.output(name))->hdrEnabled;
    };
    const auto set = [](HotplugRig& rig, const QString& path, const QJsonValue& value) {
        const PhosphorConfigManager before = *rig.config;
        const bool isDone = rig.config->changeSetting(**findConfigKey(path), value, false).has_value();
        rig.config->applySetting(path, before, rig.comp);
        return isDone;
    };
    const auto setOutputs = [&set](HotplugRig& rig, const char* entries) {
        return set(rig, QStringLiteral("outputs"), QJsonDocument::fromJson(entries).array());
    };
    {
        HotplugRig rig;
        prepare(rig);
        QVERIFY(rig.start(R"({"name": "HDMI-A-1", "enabled": false, "hdr": true})"));
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(!rig.onConnector(11)->enabled);
        QVERIFY(!rig.onConnector(11)->hdrEnabled);
        // The output goes on also when the hardware refuses HDR.
        rig.kms->refusesHdr = true;
        QVERIFY(setOutputs(rig, R"([{"name": "HDMI-A-1", "enabled": true, "hdr": true}])"));
        QVERIFY(rig.onConnector(11)->enabled);
        rig.kms->refusesHdr = false;
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(hasHdr(rig, "HDMI-A-1"));
        // The global value changes only the output that has no value of its own.
        const QString global = QStringLiteral("display.hdr");
        QVERIFY(set(rig, global, true));
        QVERIFY(hasHdr(rig, "DP-1"));
        QVERIFY(set(rig, global, false));
        QVERIFY(!hasHdr(rig, "DP-1"));
        QVERIFY(hasHdr(rig, "HDMI-A-1"));
        QVERIFY(rig.comp.setOutputHdr(rig.output("HDMI-A-1"), false));
        QVERIFY(set(rig, global, true));
        QVERIFY(!hasHdr(rig, "HDMI-A-1"));
    }
    {
        // The entry goes away, and the user kept HDR for the output.
        HotplugRig rig;
        prepare(rig);
        QVERIFY(rig.start(R"({"name": "HDMI-A-1", "enabled": false, "hdr": false})"));
        StoredOutputEntry kept = HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0);
        kept.hdr = true;
        rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), kept});
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(!rig.onConnector(11)->enabled);
        rig.kms->refusesHdr = true;
        QVERIFY(setOutputs(rig, "[]"));
        QVERIFY(rig.onConnector(11)->enabled);
        rig.kms->refusesHdr = false;
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(hasHdr(rig, "HDMI-A-1"));
    }
    {
        // An output that goes off gets the global value after that, so the hardware cannot refuse it.
        HotplugRig rig;
        prepare(rig);
        QVERIFY(rig.start(R"({"name": "HDMI-A-1", "hdr": false})", R"({"hdr": true})"));
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(!hasHdr(rig, "HDMI-A-1"));
        QVERIFY(rig.present(rig.output("HDMI-A-1"), 401) && rig.completeFlip(21, 0));
        rig.kms->refusesHdr = true;
        QVERIFY(setOutputs(rig, R"([{"name": "HDMI-A-1", "enabled": false}])"));
        QVERIFY(!rig.onConnector(11)->enabled);
        QVERIFY(hasHdr(rig, "HDMI-A-1"));
    }
    // The rule for new outputs counts only until the output has an entry.
    HotplugRig rig;
    prepare(rig);
    QVERIFY(rig.start("", R"({"newOutputFallback": {"hdr": true}})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(hasHdr(rig, "DP-1"));
    QVERIFY(setOutputs(rig, R"([{"name": "DP-1"}])"));
    QVERIFY(!hasHdr(rig, "DP-1"));
    QVERIFY(hasHdr(rig, "HDMI-A-1"));
}

void Phase8DrmTest::testARefusalOfHdrKeepsNoOutputDark_data()
{
    QTest::addColumn<QByteArray>("entry");
    QTest::addColumn<QByteArray>("display");
    QTest::newRow("the value for all outputs") << QByteArray() << QByteArray(R"({"hdr": true})");
    QTest::newRow("the rule for new outputs") << QByteArray() << QByteArray(R"({"newOutputFallback": {"hdr": true}})");
    QTest::newRow("an entry") << QByteArray(R"({"name": "HDMI-A-1", "hdr": true})") << QByteArray("{}");
    QTest::newRow("an entry that turns the output off")
        << QByteArray(R"({"name": "HDMI-A-1", "enabled": false, "hdr": true})") << QByteArray("{}");
}

void Phase8DrmTest::testARefusalOfHdrKeepsNoOutputDark()
{
    QFETCH(const QByteArray, entry);
    QFETCH(const QByteArray, display);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start(entry, display));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const QString hdmi = QStringLiteral("HDMI-A-1");
    const auto hasHdr = [&rig]() {
        return rig.comp.outputs().hot(rig.output("HDMI-A-1"))->hdrEnabled;
    };
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QVERIFY(outputs.setEnabled(hdmi, false));
    // A reload can give the value to an output that is off.
    QVERIFY(rig.comp.setOutputHdr(rig.output("HDMI-A-1"), false));
    rig.config->applyTo(rig.comp, nullptr, nullptr);

    rig.kms->refusesHdr = true;
    QVERIFY(outputs.setEnabled(hdmi, true));
    QVERIFY(rig.onConnector(11)->enabled);
    QVERIFY(!rig.onConnector(11)->hdrEnabled);
    QVERIFY(!hasHdr());

    rig.kms->refusesHdr = false;
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    if (entry.contains("false")) {
        QVERIFY(!rig.onConnector(11)->enabled);
    }
    QVERIFY(outputs.setEnabled(hdmi, false));
    QVERIFY(outputs.setEnabled(hdmi, true));
    QVERIFY(hasHdr());
    QVERIFY(rig.onConnector(11)->hdrEnabled);
}

void Phase8DrmTest::testARefusalOfHdrKeepsTheProfile()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "enabled": false})", "{}"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(!rig.onConnector(11)->enabled);
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    ConfigIpcTarget config(rig.config.get(), &rig.comp, nullptr, nullptr, nullptr);
    outputs.setConfig(&config);
    const QJsonArray profiles =
        QJsonDocument::fromJson(
            R"([{"name": "both", "outputs": [{"name": "DP-1"}, {"name": "HDMI-A-1", "enabled": true, "hdr": true}]}])")
            .array();
    QVERIFY(config.save(QStringLiteral("displayProfiles"), profiles));

    rig.kms->refusesHdr = true;
    QVERIFY(!outputs.applyProfile(QStringLiteral("both"), 60).isEmpty());
    QVERIFY(rig.onConnector(11)->enabled);
    QVERIFY(!rig.onConnector(11)->hdrEnabled);
    QVERIFY(outputs.confirm());
    QVERIFY(rig.onConnector(11)->enabled);
    QCOMPARE(rig.config->activeProfileName(), QStringLiteral("both"));
}

void Phase8DrmTest::testARefusedFirstFrameWithHdrGoesOnInSdr_data()
{
    QTest::addColumn<bool>("wakes");
    QTest::addColumn<bool>("hasNewMetadata");
    QTest::addColumn<bool>("isSlowLink");
    QTest::addColumn<bool>("isShm");
    QTest::newRow("a new monitor") << false << false << false << false;
    QTest::newRow("a new monitor on a slow link") << false << false << true << false;
    QTest::newRow("a new monitor without dma-buf") << false << false << false << true;
    QTest::newRow("a monitor that wakes on a slow link") << true << false << true << false;
    QTest::newRow("a monitor that wakes with new metadata") << true << true << false << false;
}

void Phase8DrmTest::testARefusedFirstFrameWithHdrGoesOnInSdr()
{
    QFETCH(const bool, wakes);
    QFETCH(const bool, hasNewMetadata);
    QFETCH(const bool, isSlowLink);
    QFETCH(const bool, isShm);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId hdmi = rig.output("HDMI-A-1");
    const auto show = [&](std::uint64_t key) {
        const OutputHot* const hot = rig.comp.outputs().hot(hdmi);
        if (!isShm) {
            return rig.present(hdmi, key);
        }
        const std::vector<std::uint8_t> pixels(std::size_t(hot->pixelWidth) * hot->pixelHeight * 4);
        return rig.drm->presentShmFrame(hdmi, pixels.data(), hot->pixelWidth, hot->pixelHeight, hot->pixelWidth * 4,
                                        {});
    };
    const auto hasHdr = [&]() {
        return rig.comp.outputs().hot(hdmi)->hdrEnabled;
    };
    QVERIFY(hasHdr());
    if (wakes) {
        QVERIFY(show(401) && rig.completeFlip(21, 0));
        QVERIFY(rig.onConnector(11)->hdrEnabled);
        QVERIFY(rig.comp.setOutputPowerMode(hdmi, false));
        QVERIFY(!rig.isLit(11, 21));
        if (hasNewMetadata) {
            QVERIFY(rig.comp.setOutputHdr(hdmi, false) && rig.comp.setOutputHdr(hdmi, true));
        }
        QVERIFY(rig.comp.setOutputPowerMode(hdmi, true));
    }

    // A frame that fails for another reason keeps HDR.
    rig.kms->failCommit = true;
    for (const bool failsTests : {false, true}) {
        rig.kms->rejectAllTestOnly = failsTests;
        QVERIFY(!show(402));
        rig.comp.applyCommits();
        QVERIFY(hasHdr());
    }
    rig.kms->rejectAllTestOnly = false;
    rig.kms->failCommit = false;

    (isSlowLink ? rig.kms->refusesTenBits : rig.kms->refusesHdr) = true;
    QVERIFY(!show(403));
    QVERIFY(hasHdr()); // Not in the middle of a frame.
    rig.comp.outputScheduler(hdmi)->damagePending = false;
    rig.comp.applyCommits();
    QVERIFY(!hasHdr());
    QVERIFY(rig.comp.outputScheduler(hdmi)->damagePending);
    QVERIFY(show(404));
    QVERIFY(rig.isLit(11, 21));
    QVERIFY(!rig.onConnector(11)->hdrEnabled);
    QVERIFY(rig.completeFlip(21, 0));

    // The user can turn HDR on again.
    QVERIFY(!rig.comp.setOutputHdr(hdmi, true));
    rig.kms->refusesHdr = false;
    rig.kms->refusesTenBits = false;
    QVERIFY(rig.comp.setOutputHdr(hdmi, true));
    QVERIFY(rig.onConnector(11)->hdrEnabled);
}

void Phase8DrmTest::testARefusalOfHdrKeepsTheStoredMode()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId hdmi = rig.output("HDMI-A-1");
    rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.5)});
    rig.kms->refusesHdr = true;
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.5));
    QVERIFY(rig.comp.outputs().hot(hdmi)->hdrEnabled);
    QVERIFY(!rig.present(hdmi, 401));
    rig.comp.applyCommits();
    QVERIFY(!rig.comp.outputs().hot(hdmi)->hdrEnabled);
    QVERIFY(rig.present(hdmi, 402) && rig.completeFlip(21, 0));
    QVERIFY(rig.isLit(11, 21));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.5));

    // The other output gets the HDR that waited, with its first frame.
    rig.kms->refusesHdr = false;
    QVERIFY(rig.present(rig.output("DP-1"), 400));
    QVERIFY(rig.onConnector(10)->hdrEnabled);
}

void Phase8DrmTest::testHdrAfterARefusalStays()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b11)};
    rig.kms->connectors[0].hdrCapable = true;
    rig.kms->connectors[0].hdrSupportsPq = true;
    rig.kms->connectors[0].props.hdrOutputMetadata = 1005;
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId dp = rig.output("DP-1");
    rig.kms->refusesHdr = true;
    QVERIFY(!rig.present(dp, 400));
    rig.kms->refusesHdr = false;
    // New metadata before the next frame is a new request. Compositor and hardware then have the same state.
    QVERIFY(rig.comp.setOutputColorManagement(dp, 0.01F, 800.0F, false));
    rig.comp.applyCommits();
    QVERIFY(rig.present(dp, 401));
    QCOMPARE(rig.comp.outputs().hot(dp)->hdrEnabled, rig.onConnector(10)->hdrEnabled);
}

void Phase8DrmTest::testARevertBringsTheRefusedHdrBack()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId hdmi = rig.output("HDMI-A-1");
    QVERIFY(rig.present(hdmi, 401) && rig.completeFlip(21, 0));
    QVERIFY(rig.onConnector(11)->hdrEnabled);
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    const QVariantMap smallMode{
        {QStringLiteral("output"), QStringLiteral("HDMI-A-1")},
        {QStringLiteral("mode"), QVariantMap{{QStringLiteral("width"), 1280}, {QStringLiteral("height"), 720}}}};
    QVERIFY(!outputs.configure({smallMode}).isEmpty());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.0));

    // The monitor wakes before the confirmation, and the link is too slow for HDR in the new mode.
    QVERIFY(rig.comp.setOutputPowerMode(hdmi, false) && rig.comp.setOutputPowerMode(hdmi, true));
    rig.kms->refusesTenBits = true;
    QVERIFY(!rig.present(hdmi, 402));
    rig.comp.applyCommits();
    QVERIFY(rig.present(hdmi, 403) && rig.completeFlip(21, 0));
    QVERIFY(!rig.comp.outputs().hot(hdmi)->hdrEnabled);

    rig.kms->refusesTenBits = false;
    rig.comp.revertOutputChanges();
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.0));
    QVERIFY(rig.comp.outputs().hot(hdmi)->hdrEnabled);
    QVERIFY(rig.present(hdmi, 404));
    QVERIFY(rig.onConnector(11)->hdrEnabled);
}

void Phase8DrmTest::testAWakingMonitorTakesTheStoredModeWithoutHdr()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId hdmi = rig.output("HDMI-A-1");
    QVERIFY(rig.present(hdmi, 401, DRM_FORMAT_XRGB2101010) && rig.completeFlip(21, 0));
    QVERIFY(rig.onConnector(11)->hdrEnabled);
    QVERIFY(rig.comp.setOutputPowerMode(hdmi, false) && rig.comp.setOutputPowerMode(hdmi, true));
    rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.5)});
    rig.kms->refusesTenBits = true;
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.5));
    QVERIFY(rig.comp.outputs().hot(hdmi)->hdrEnabled);
    rig.kms->refusesTenBits = false;
    QVERIFY(rig.present(hdmi, 402));
    QVERIFY(rig.onConnector(11)->hdrEnabled);
}

void Phase8DrmTest::testAResumeWithARefusedHdrKeepsTheMonitorOn()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId hdmi = rig.output("HDMI-A-1");
    QVERIFY(rig.present(hdmi, 401, DRM_FORMAT_XRGB2101010) && rig.completeFlip(21, 0));
    QVERIFY(rig.onConnector(11)->hdrEnabled);

    // Another session was active, and the link is too slow for HDR now.
    rig.seat->triggerDisable();
    rig.kms->refusesTenBits = true;
    rig.seat->triggerEnable();
    QVERIFY(rig.isLit(11, 21));
    QVERIFY(!rig.present(hdmi, 402));
    rig.comp.applyCommits();
    QVERIFY(rig.present(hdmi, 403));
    QVERIFY(rig.isLit(11, 21));
    QVERIFY(!rig.comp.outputs().hot(hdmi)->hdrEnabled);
}

void Phase8DrmTest::testAMonitorWithoutPictureAsksForEightBits_data()
{
    QTest::addColumn<bool>("isSessionSwitch");
    QTest::newRow("turned off and on") << false;
    QTest::newRow("HDR turned off during another session") << true;
}

void Phase8DrmTest::testAMonitorWithoutPictureAsksForEightBits()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    for (KmsConnectorInfo& connector : rig.kms->connectors) {
        connector.hdrCapable = true;
        connector.hdrSupportsPq = true;
        connector.props.hdrOutputMetadata = 1005;
    }
    QVERIFY(rig.start({}, R"({"hdr": true})"));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    const OutputId hdmi = rig.output("HDMI-A-1");
    QVERIFY(rig.present(hdmi, 401, DRM_FORMAT_XRGB2101010) && rig.completeFlip(21, 0));
    QVERIFY(rig.onConnector(11)->hdrEnabled);

    // The last frame had 10 bits, and the link is too slow for them now.
    QFETCH(const bool, isSessionSwitch);
    if (isSessionSwitch) {
        rig.seat->triggerDisable();
        (void)rig.comp.setOutputHdr(hdmi, false);
        rig.kms->refusesTenBits = true;
        rig.seat->triggerEnable();
    } else {
        OutputConfigProposal config;
        config.output = hdmi;
        config.enabled = false;
        QVERIFY(rig.drm->applyOutputConfiguration({config}, /*commit=*/true));
        QVERIFY(!rig.isLit(11, 21));
        rig.kms->refusesTenBits = true;
        config.enabled = true;
        QVERIFY(rig.drm->applyOutputConfiguration({config}, /*commit=*/true));
    }
    QVERIFY(rig.isLit(11, 21));
}

void Phase8DrmTest::testTheRuleAppliesWhenTheStoredModeIsRefused()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start("", R"({"newOutputFallback": {"vrr": "on"}})"));
    QVERIFY(rig.comp.setOutputVrrMode(rig.output("DP-1"), std::nullopt));
    rig.store({HotplugRig::storedEntry("DP-1", 1280, 720, 1.0)});
    rig.kms->refusedModeWidth = 1280;
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(!rig.problems.empty());
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
    QVERIFY(rig.comp.outputs().hot(rig.output("DP-1"))->vrrOverride == VrrMode::On);
}

void Phase8DrmTest::testEachSetOfMonitorsHasItsOwnValues()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    QTemporaryDir state;
    HotplugRig rig;
    useTwoMonitors(rig, stateFileIn(state));
    const KmsConnectorInfo hdmi = rig.kms->connectors[1];
    QVERIFY(rig.start(""));
    QVERIFY(rig.comp.setOutputScale(rig.output("DP-1"), 1.5));
    QVERIFY(rig.comp.setOutputScale(rig.output("HDMI-A-1"), 1.25));
    QVERIFY(rig.comp.saveCurrentOutputConfigProfile());

    // A new set keeps the values that its monitor has, until the user changes them.
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.output("HDMI-A-1").isValid());
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
    QVERIFY(rig.comp.setOutputScale(rig.output("DP-1"), 2.0));
    QVERIFY(rig.comp.saveCurrentOutputConfigProfile());

    rig.kms->connectors.push_back(hdmi);
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.25));
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("DP-1", 1920, 2.0));
}

void Phase8DrmTest::testAnEntryOfTheUserWinsOverAStoredValue()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    QTemporaryDir state;
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        rig.store(
            {HotplugRig::storedEntry("DP-1", 1280, 720, 1.5), HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.5)});
        QVERIFY(rig.comp.outputConfigStore().save());
    }
    HotplugRig rig;
    useTwoMonitors(rig, stateFileIn(state));
    const KmsConnectorInfo hdmi = rig.kms->connectors[1];
    // DP-1 sets only the scale, and HDMI-A-1 only the mode.
    QVERIFY(rig.start(R"({"name": "DP-1", "scale": 1.25}, {"name": "HDMI-A-1", "width": 1920, "height": 1080})"));
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.25));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.5));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.25));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.5));

    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    rig.kms->connectors.push_back(hdmi);
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.25));
    QVERIFY(rig.isConfigured("HDMI-A-1", 1920, 1.5));
    QVERIFY(rig.problems.empty());

    // The user turns a monitor off in the file. A change of the other one keeps the mode that a tool gave it.
    HotplugRig off;
    useTwoMonitors(off);
    QVERIFY(off.start(R"({"name": "HDMI-A-1", "enabled": false})"));
    off.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.0)});
    off.config->applyTo(off.comp, nullptr, nullptr);
    QVERIFY(!off.comp.outputs().hot(off.output("HDMI-A-1"))->enabled);
    QTemporaryDir offState;
    off.comp.outputConfigStore().setPath(stateFileIn(offState));
    QVERIFY(off.comp.saveCurrentOutputConfigProfile());
    const StoredOutputProfile* const kept =
        off.comp.outputConfigStore().findProfile("DP-1|DEL|U2723QE|SN-10,HDMI-A-1|DEL|U2723QE|SN-11");
    QVERIFY(kept);
    const auto keptHdmi = std::ranges::find(kept->outputs, "HDMI-A-1", &StoredOutputEntry::name);
    QVERIFY(keptHdmi != kept->outputs.end());
    QCOMPARE(keptHdmi->width, 1280);

    // An entry with a size only leaves the refresh rate to the user. The VRR mode, position and transform win.
    HotplugRig other;
    useTwoMonitors(other);
    other.kms->connectors[0].modes.push_back(kmsModeFromRaw(makeRawMode(1920, 1080, 297000, 2200, 1125, false)));
    QVERIFY(other.start(
        R"({"name": "DP-1", "width": 1920, "height": 1080, "x": 5, "y": 6, "transform": "180", "vrr": "off"})"));
    StoredOutputEntry entry = HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0);
    entry.refreshMilliHz = 120000;
    entry.x = 500;
    entry.transform = 1;
    entry.adaptiveSync = true;
    other.store({entry});
    QVERIFY(other.comp.applyStoredOutputConfigForCurrentSet());
    const OutputHot& dp = *other.comp.outputs().hot(other.output("DP-1"));
    QCOMPARE(dp.refreshMilliHz, 120000);
    QCOMPARE(dp.logicalGeometry.x, 5);
    QCOMPARE(dp.logicalGeometry.y, 6);
    QCOMPARE(dp.transform, 2);
    QVERIFY(!dp.adaptiveSync);
}

void Phase8DrmTest::testTheFileCannotTurnAllMonitorsOff()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const QByteArray bothOff = R"({"name": "DP-1", "enabled": false}, {"name": "HDMI-A-1", "enabled": false})";
    const auto isOn = [](const HotplugRig& rig, const char* name, std::uint32_t connector) {
        const OutputHot* const hot = rig.comp.outputs().hot(rig.output(name));
        const KmsOutput* const out = rig.onConnector(connector);
        return hot && hot->enabled && out && out->enabled;
    };
    const auto told = [](const HotplugRig& rig) {
        std::vector<std::string> names;
        for (const auto& [name, problem] : rig.problems) {
            if (problem == StoredOutputProblem::AllOff) {
                names.push_back(name);
            }
        }
        return names;
    };
    using Names = std::vector<std::string>;
    {
        // The primary monitor stays on. A reload with the same file gives no second message.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QCOMPARE(told(rig), Names{"DP-1"});

        // The monitor that stays on goes away.
        rig.kms->connectors.erase(rig.kms->connectors.begin());
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), (Names{"DP-1", "HDMI-A-1"}));

        // The same monitor goes and comes back.
        const KmsConnectorInfo hdmi = rig.kms->connectors.back();
        rig.kms->connectors.clear();
        QVERIFY(rig.drm->handleHotplug());
        rig.kms->connectors.push_back(hdmi);
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig).size(), std::size_t{2});
    }
    {
        // Two monitors that take turns give one message each. Then the entries go out of the file.
        HotplugRig rig;
        useTwoMonitors(rig);
        const std::vector<KmsConnectorInfo> both = rig.kms->connectors;
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        for (const std::vector<KmsConnectorInfo>& now : {std::vector{both[1]}, {}, std::vector{both[0]}, both}) {
            rig.kms->connectors = now;
            QVERIFY(rig.drm->handleHotplug());
        }
        QVERIFY(isOn(rig, "DP-1", 10));
        QCOMPARE(told(rig).size(), std::size_t{2});
        // A command makes the last monitor dark, and it is still the one that is on.
        QVERIFY(rig.comp.turnOutputOff(rig.output("DP-1"), /*wakesOnInput=*/true));
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QCOMPARE(told(rig).size(), std::size_t{2});
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{}");
        file.close();
        QVERIFY(rig.config->reload());
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
    }
    {
        // The hardware can show one picture only, so the monitor of the file needs the other one off first.
        HotplugRig rig;
        useTwoMonitors(rig);
        rig.kms->maxActiveCrtcs = 1;
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"outputs": [{"name": "HDMI-A-1", "enabled": true}, {"name": "DP-1", "enabled": false}]})");
        file.close();
        QVERIFY(rig.config->reload());
        rig.config->applyTo(rig.comp);
        QVERIFY(!isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(rig.comp.primaryOutput(), rig.output("HDMI-A-1"));
        QVERIFY(rig.problems.size() == told(rig).size());
    }
    {
        // Without this rule, the main monitor comes back as the primary one at the left.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(R"({"name": "HDMI-A-1", "enabled": false})"));
        rig.config->applyTo(rig.comp);
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        const KmsConnectorInfo main = rig.kms->connectors.front();
        rig.kms->connectors.erase(rig.kms->connectors.begin());
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        rig.kms->connectors.insert(rig.kms->connectors.begin(), main);
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(rig.comp.primaryOutput(), rig.output("DP-1"));
        QCOMPARE(rig.comp.outputs().hot(rig.output("DP-1"))->logicalGeometry.x, 0);
    }
    {
        // The file changes while another virtual terminal is active, and a command turned the other monitor off.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(""));
        QVERIFY(rig.comp.setOutputEnabled(rig.output("HDMI-A-1"), false));
        rig.comp.setOutputConfigurationDue(rig.output("DP-1"), true);
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"outputs": [{"name": "DP-1", "enabled": false}]})");
        file.close();
        QVERIFY(rig.config->reload());
        rig.comp.applyDueOutputConfigurations();
        QVERIFY(!rig.comp.outputs().hot(rig.output("DP-1"))->enabled);
        QVERIFY(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->enabled);
    }
    for (const bool isRefused : {false, true}) {
        // The entries go out of the file while another virtual terminal is active, or the hardware refuses the mode.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{}");
        file.close();
        QVERIFY(rig.config->reload());
        QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
        if (isRefused) {
            rig.kms->maxActiveCrtcs = 1;
        } else {
            rig.seat->triggerDisable();
        }
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        if (!isRefused) {
            rig.seat->triggerEnable();
            QVERIFY(isOn(rig, "HDMI-A-1", 11));
        }
    }
    for (const bool isOneAtATime : {false, true}) {
        // The other monitor comes on after the return to this virtual terminal, and it gets the primary role.
        HotplugRig rig;
        useTwoMonitors(rig);
        if (isOneAtATime) {
            rig.kms->maxActiveCrtcs = 1;
        }
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        QCOMPARE(rig.comp.primaryOutput(), rig.output("DP-1"));
        QVERIFY(rig.present(rig.output("DP-1"), 400) && rig.completeFlip(20, 0));
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"outputs": [{"name": "DP-1", "enabled": false}, {"name": "HDMI-A-1", "enabled": true}]})");
        file.close();
        QVERIFY(rig.config->reload());
        rig.seat->triggerDisable();
        rig.config->applyTo(rig.comp);
        rig.seat->triggerEnable();
        QVERIFY(!isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(rig.comp.primaryOutput(), rig.output("HDMI-A-1"));
    }
    for (const bool isSaved : {true, false}) {
        // config.set and config.unset change the same settings without a reload.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(""));
        rig.config->applyTo(rig.comp);
        const auto set = [&](const char* path, const QByteArray& json) {
            const auto key = std::ranges::find(configKeys(), QLatin1StringView(path), &ConfigKey::path);
            const PhosphorConfigManager before = *rig.config;
            const QJsonValue value =
                json.isEmpty() ? QJsonValue(QJsonValue::Undefined) : QJsonDocument::fromJson(json).array().first();
            const bool isDone = rig.config->changeSetting(*key, value, isSaved).has_value();
            rig.config->applySetting(QLatin1StringView(path), before, rig.comp);
            return isDone;
        };
        QVERIFY(set("outputs", "[[" + bothOff + "]]"));
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), Names{"DP-1"});
        QCOMPARE(rig.config->allOffMessage(QStringLiteral("DP-1")).startsWith(QLatin1StringView("config.json: ")),
                 isSaved);
        QVERIFY(set("outputs", R"([[{"name": "DP-1", "enabled": false}, {"name": "HDMI-A-1", "enabled": true}]])"));
        QVERIFY(!isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(rig.comp.primaryOutput(), rig.output("HDMI-A-1"));
        QVERIFY(set("displayProfiles", R"([[{"name": "Off", "outputs": [)" + bothOff + "]}]]"));
        QCOMPARE(told(rig).size(), std::size_t{1});
        QVERIFY(set("activeDisplayProfile", R"(["Off"])"));
        QVERIFY(!isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), (Names{"DP-1", "HDMI-A-1"}));
        QVERIFY(set("outputs", "[[" + bothOff + "]]"));
        QVERIFY(set("activeDisplayProfile", {}));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QVERIFY(set("outputs", {}));
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        // Only the primary monitor goes off, so none is kept on.
        QCOMPARE(rig.comp.primaryOutput(), rig.output("HDMI-A-1"));
        QVERIFY(set("outputs", R"([[{"name": "HDMI-A-1", "enabled": false}]])"));
        QCOMPARE(rig.comp.primaryOutput(), rig.output("DP-1"));
    }
    {
        // The other monitor waits for this virtual terminal. The user turned it off for the set that is there then.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{}");
        file.close();
        QVERIFY(rig.config->reload());
        rig.seat->triggerDisable();
        rig.config->applyTo(rig.comp);
        StoredOutputEntry off = HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0);
        off.enabled = false;
        rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), off});
        rig.seat->triggerEnable();
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
    }
    {
        // The user turned the primary monitor off. It stays off and keeps its role.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(R"({"name": "DP-1", "enabled": true})"));
        const OutputId primary = rig.output("DP-1");
        QCOMPARE(rig.comp.primaryOutput(), primary);
        QVERIFY(rig.comp.setOutputEnabled(primary, false));
        // Another virtual terminal was active, and nothing waits for the return.
        rig.seat->triggerDisable();
        rig.seat->triggerEnable();
        QVERIFY(!rig.comp.outputs().hot(primary)->enabled);
        QCOMPARE(rig.comp.primaryOutput(), primary);
    }
    {
        // The primary role on an output that is off does not move the choice, and a question changes nothing.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(bothOff));
        rig.config->applyTo(rig.comp);
        rig.store(
            {HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0)});
        QVERIFY(rig.comp.setOutputPrimary(rig.output("HDMI-A-1")));
        QVERIFY(rig.comp.storedOutputEntry(rig.output("HDMI-A-1")).has_value());
        rig.configure(rig.output("DP-1"));
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), Names{"DP-1"});
        QCOMPARE(rig.config->allOffMessage(QStringLiteral("DP-1")),
                 QStringLiteral("config.json: outputs turns every connected monitor off. Keeping DP-1 on."));
    }
    {
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(bothOff));
        QVERIFY(rig.comp.setOutputPrimary(rig.output("HDMI-A-1")));
        // The values that a tool kept do not change it.
        StoredOutputEntry off = HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0);
        off.enabled = false;
        rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), off});
        rig.config->applyTo(rig.comp);
        QVERIFY(!isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), Names{"HDMI-A-1"});
    }
    {
        // The active display profile counts, and not the list of outputs.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(""));
        QFile file(rig.dir.filePath(QStringLiteral("config.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"activeDisplayProfile": "Off", "displayProfiles": [{"name": "Off", "outputs": [)" + bothOff
                   + "]}]}");
        file.close();
        QVERIFY(rig.config->reload());
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        QVERIFY(!isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), Names{"DP-1"});
    }
    {
        // Only connected monitors count. When another one comes, the file is right again.
        HotplugRig rig;
        useTwoMonitors(rig);
        const KmsConnectorInfo hdmi = rig.kms->connectors.back();
        rig.kms->connectors.pop_back();
        QVERIFY(rig.start(R"({"name": "DP-1", "enabled": false}, {"name": "HDMI-A-1", "scale": 1.5})"));
        rig.config->applyTo(rig.comp);
        QVERIFY(isOn(rig, "DP-1", 10));
        rig.kms->connectors.push_back(hdmi);
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(!isOn(rig, "DP-1", 10));
        QVERIFY(isOn(rig, "HDMI-A-1", 11));
        QCOMPARE(told(rig), Names{"DP-1"});
        rig.kms->connectors.pop_back();
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(isOn(rig, "DP-1", 10));
        QCOMPARE(told(rig), (Names{"DP-1", "DP-1"}));
    }
    // A command made the monitor dark, but it is not off.
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(R"({"name": "DP-1", "enabled": false})"));
    QVERIFY(rig.comp.turnOutputOff(rig.output("HDMI-A-1"), /*wakesOnInput=*/true));
    rig.config->applyTo(rig.comp);
    QVERIFY(!isOn(rig, "DP-1", 10));
    QVERIFY(isOn(rig, "HDMI-A-1", 11));
    QVERIFY(told(rig).empty());
}

void Phase8DrmTest::testOneMonitorStaysOn()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const auto off = [](const char* name) {
        StoredOutputEntry entry = HotplugRig::storedEntry(name, 1920, 1080, 1.0);
        entry.enabled = false;
        return entry;
    };
    {
        // The stored set has no monitor that is on.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(""));
        rig.store({off("DP-1"), off("HDMI-A-1")});
        QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
        QVERIFY(rig.onConnector(10)->enabled);
        QVERIFY(rig.onConnector(11)->enabled);
    }
    {
        // The user turns one off in the file, and a tool turned the other one off.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(R"({"name": "DP-1", "enabled": false})"));
        rig.store({off("DP-1"), off("HDMI-A-1")});
        QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
        QVERIFY(!rig.onConnector(10)->enabled);
        QVERIFY(rig.onConnector(11)->enabled);
    }
    // The monitor that is on goes away, and the set of the rest is new.
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(""));
    OutputsIpcTarget outputs(&rig.comp, nullptr, nullptr);
    QVERIFY(outputs.setEnabled(QStringLiteral("DP-1"), false));
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.onConnector(10)->enabled);
    QVERIFY(rig.comp.outputs().hot(rig.output("DP-1"))->enabled);

    // The primary monitor goes while the other one is off.
    HotplugRig primary;
    useTwoMonitors(primary);
    QVERIFY(primary.start(""));
    QCOMPARE(primary.comp.primaryOutput(), primary.output("DP-1"));
    OutputsIpcTarget primaryOutputs(&primary.comp, nullptr, nullptr);
    QVERIFY(primaryOutputs.setEnabled(QStringLiteral("HDMI-A-1"), false));
    primary.kms->connectors.erase(primary.kms->connectors.begin());
    QVERIFY(primary.drm->handleHotplug());
    QVERIFY(primary.onConnector(11)->enabled);
    QCOMPARE(primary.comp.primaryOutput(), primary.output("HDMI-A-1"));

    // The same, but the monitor does not take its mode any more.
    HotplugRig weak;
    useTwoMonitors(weak);
    QVERIFY(weak.start(""));
    OutputsIpcTarget weakOutputs(&weak.comp, nullptr, nullptr);
    QVERIFY(weakOutputs.setMode(QStringLiteral("DP-1"), 1280, 720, 60000));
    QVERIFY(weakOutputs.setEnabled(QStringLiteral("DP-1"), false));
    weak.kms->refusedModeWidth = 1280;
    weak.kms->connectors.pop_back();
    QVERIFY(weak.drm->handleHotplug());
    QVERIFY(weak.onConnector(10)->enabled);
    QVERIFY(weak.isConfigured("DP-1", 1920, 1.0));
    QCOMPARE(weak.problems.size(), std::size_t{1});
    QCOMPARE(weak.problems[0].second, StoredOutputProblem::Refused);
}

void Phase8DrmTest::testAMirrorFollowsItsSource()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const auto storePositions = [](HotplugRig& rig) {
        StoredOutputEntry dp = HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0);
        dp.x = 300;
        StoredOutputEntry hdmi = HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0);
        hdmi.x = 2220;
        // The source comes last, so the mirror cannot take its position in one pass.
        rig.store({hdmi, dp});
    };
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "mirrorOf": "DP-1"})"));
    storePositions(rig);
    const auto x = [](const HotplugRig& of, const char* name) {
        return of.comp.outputs().hot(of.output(name))->logicalGeometry.x;
    };
    for (int pass = 0; pass < 2; ++pass) {
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QCOMPARE(x(rig, "DP-1"), 300);
        QCOMPARE(x(rig, "HDMI-A-1"), 300);
        QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->mirrorOf, rig.output("DP-1"));
    }
    // The source goes and comes back.
    const KmsConnectorInfo dp = rig.kms->connectors[0];
    rig.kms->connectors.erase(rig.kms->connectors.begin());
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(!rig.comp.outputs().hot(rig.output("HDMI-A-1"))->mirrorOf.isValid());
    rig.kms->connectors.push_back(dp);
    QVERIFY(rig.drm->handleHotplug());
    QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->mirrorOf, rig.output("DP-1"));
    QCOMPARE(x(rig, "DP-1"), 300);
    QCOMPARE(x(rig, "HDMI-A-1"), 300);

    // The stored set brings back the link that a tool ended.
    QVERIFY(rig.comp.setOutputMirror(rig.output("HDMI-A-1"), OutputId{}));
    QVERIFY(rig.comp.setOutputPosition(rig.output("HDMI-A-1"), 900, 0));
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->mirrorOf, rig.output("DP-1"));
    QCOMPARE(x(rig, "HDMI-A-1"), 300);

    // The stored position wins over the rule for new outputs, also when the source moves after it.
    HotplugRig ruled;
    useTwoMonitors(ruled);
    QVERIFY(ruled.start("", R"({"newOutputFallback": {"placement": "mirror-primary"}})"));
    storePositions(ruled);
    ruled.config->applyTo(ruled.comp, nullptr, nullptr);
    QCOMPARE(x(ruled, "DP-1"), 300);
    QCOMPARE(x(ruled, "HDMI-A-1"), 2220);
    QVERIFY(!ruled.comp.outputs().hot(ruled.output("HDMI-A-1"))->mirrorOf.isValid());
}

void Phase8DrmTest::testAMirrorLinkComesBack()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const auto hdmiMirrorsDp = [](const HotplugRig& rig) {
        const OutputId dp = rig.output("DP-1");
        const OutputId hdmi = rig.output("HDMI-A-1");
        return rig.comp.outputs().hot(hdmi)->mirrorOf == dp && rig.comp.followsMirrorSource(hdmi)
            && !rig.comp.outputs().hot(dp)->mirrorOf.isValid();
    };
    {
        // The rule for new outputs links the other way round when the source comes back.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start("", R"({"newOutputFallback": {"placement": "mirror-primary"}})"));
        QVERIFY(rig.comp.setOutputPrimary(rig.output("DP-1")));
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(rig.comp.setOutputMirror(rig.output("DP-1"), OutputId{}));
        QVERIFY(rig.comp.setOutputMirror(rig.output("HDMI-A-1"), rig.output("DP-1")));
        QTemporaryDir state;
        rig.comp.outputConfigStore().setPath(stateFileIn(state));
        QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
        const KmsConnectorInfo dp = rig.kms->connectors[0];
        rig.kms->connectors.erase(rig.kms->connectors.begin());
        QVERIFY(rig.drm->handleHotplug());
        rig.kms->connectors.push_back(dp);
        QVERIFY(rig.drm->handleHotplug());
        QVERIFY(hdmiMirrorsDp(rig));
    }
    // A link that no entry has comes back after a restart. A position of the user ends it.
    QTemporaryDir state;
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        QVERIFY(rig.comp.setOutputMirror(rig.output("HDMI-A-1"), rig.output("DP-1")));
        QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    }
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        QVERIFY(hdmiMirrorsDp(rig));
    }
    // A mirror that is off keeps its link through a restart and another change.
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        QVERIFY(rig.comp.setOutputEnabled(rig.output("HDMI-A-1"), false));
        QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    }
    {
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(state));
        QVERIFY(rig.start(""));
        QVERIFY(!rig.comp.outputs().hot(rig.output("HDMI-A-1"))->enabled);
        QVERIFY(hdmiMirrorsDp(rig));
        QVERIFY(rig.comp.setOutputEnabled(rig.output("HDMI-A-1"), true));
        QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    }
    // The user makes the source a mirror of its mirror. The entry wins over the stored link, whichever comes first.
    for (const auto& [mirror, source] : {std::pair{"DP-1", "HDMI-A-1"}, std::pair{"HDMI-A-1", "DP-1"}}) {
        const QByteArray entry = QByteArrayLiteral("{\"name\": \"") + mirror + "\", \"mirrorOf\": \"" + source + "\"}";
        const auto isOnlyLink = [mirror, source](const HotplugRig& rig) {
            return rig.comp.outputs().hot(rig.output(mirror))->mirrorOf == rig.output(source)
                && !rig.comp.outputs().hot(rig.output(source))->mirrorOf.isValid();
        };
        QTemporaryDir reversed;
        {
            HotplugRig rig;
            useTwoMonitors(rig, stateFileIn(reversed));
            QVERIFY(rig.start(""));
            QVERIFY(rig.comp.setOutputMirror(rig.output(source), rig.output(mirror)));
            QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
            QFile file(rig.dir.filePath(QStringLiteral("config.json")));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(R"({"outputs": [)" + entry + "]}");
            file.close();
            QVERIFY(rig.config->reload());
            rig.config->applyTo(rig.comp, nullptr, nullptr);
            QVERIFY(isOnlyLink(rig));
        }
        HotplugRig rig;
        useTwoMonitors(rig, stateFileIn(reversed));
        QVERIFY(rig.start(entry));
        QVERIFY(isOnlyLink(rig));
        rig.config->applyTo(rig.comp, nullptr, nullptr);
        QVERIFY(isOnlyLink(rig));
    }
    HotplugRig rig;
    useTwoMonitors(rig, stateFileIn(state));
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "x": 2500, "y": 0})"));
    QVERIFY(!rig.comp.outputs().hot(rig.output("HDMI-A-1"))->mirrorOf.isValid());
    QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->logicalGeometry.x, 2500);
}

void Phase8DrmTest::testAChainOfMirrorsInARequest()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    rig.kms->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 0b111),
                           makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 0b111),
                           makeConnector(12, DRM_MODE_CONNECTOR_DisplayPort, 2, true, 0b111)};
    const QByteArray vrrEntry = R"({"name": "DP-1", "vrr": "on"})";
    rig.kms->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1), makeCrtc(22, 2)};
    rig.kms->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(31, 1u << 1, KmsPlaneType::Primary),
                       makePlane(32, 1u << 2, KmsPlaneType::Primary)};
    QVERIFY(rig.start(vrrEntry));
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(rig.onConnector(10)->desiredAdaptiveSync);

    struct Client
    {
        zwlr_output_manager_v1* manager = nullptr;
        std::vector<std::pair<zwlr_output_head_v1*, std::string>> heads;
        /// They stay until the end. The event for the current mode names one of them, and the Wayland library keeps a
        /// mode forever when the client releases it before that event.
        std::vector<zwlr_output_mode_v1*> modes;
        std::uint32_t serial = 0;
        int succeeded = 0;
    } client;
    wl_display* const display = wl_display_connect(rig.comp.display().socketName().c_str());
    QVERIFY(display);
    wl_registry* const registry = wl_display_get_registry(display);
    const auto guard = qScopeGuard([&]() {
        for (zwlr_output_mode_v1* const mode : client.modes) {
            zwlr_output_mode_v1_release(mode);
        }
        for (const auto& [head, name] : client.heads) {
            zwlr_output_head_v1_release(head);
        }
        if (client.manager) {
            zwlr_output_manager_v1_destroy(client.manager);
        }
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
    });
    static const zwlr_output_head_v1_listener headListener = {
        .name =
            [](void* data, zwlr_output_head_v1* head, const char* name) {
                std::ranges::find(static_cast<Client*>(data)->heads, head,
                                  &std::pair<zwlr_output_head_v1*, std::string>::first)
                    ->second = name;
            },
        .description = [](void*, zwlr_output_head_v1*, const char*) { },
        .physical_size = [](void*, zwlr_output_head_v1*, std::int32_t, std::int32_t) { },
        .mode =
            [](void* data, zwlr_output_head_v1*, zwlr_output_mode_v1* mode) {
                static_cast<Client*>(data)->modes.push_back(mode);
            },
        .enabled = [](void*, zwlr_output_head_v1*, std::int32_t) { },
        .current_mode = [](void*, zwlr_output_head_v1*, zwlr_output_mode_v1*) { },
        .position = [](void*, zwlr_output_head_v1*, std::int32_t, std::int32_t) { },
        .transform = [](void*, zwlr_output_head_v1*, std::int32_t) { },
        .scale = [](void*, zwlr_output_head_v1*, wl_fixed_t) { },
        .finished = [](void*, zwlr_output_head_v1*) { },
        .make = [](void*, zwlr_output_head_v1*, const char*) { },
        .model = [](void*, zwlr_output_head_v1*, const char*) { },
        .serial_number = [](void*, zwlr_output_head_v1*, const char*) { },
        .adaptive_sync = [](void*, zwlr_output_head_v1*, std::uint32_t) { },
    };
    static const zwlr_output_manager_v1_listener managerListener = {
        .head =
            [](void* data, zwlr_output_manager_v1*, zwlr_output_head_v1* head) {
                static_cast<Client*>(data)->heads.emplace_back(head, std::string{});
                zwlr_output_head_v1_add_listener(head, &headListener, data);
            },
        .done =
            [](void* data, zwlr_output_manager_v1*, std::uint32_t serial) {
                static_cast<Client*>(data)->serial = serial;
            },
        .finished = [](void*, zwlr_output_manager_v1*) { },
    };
    static const wl_registry_listener registryListener = {
        .global =
            [](void* data, wl_registry* from, std::uint32_t name, const char* interface, std::uint32_t version) {
                if (std::strcmp(interface, zwlr_output_manager_v1_interface.name) == 0) {
                    auto* const self = static_cast<Client*>(data);
                    self->manager = static_cast<zwlr_output_manager_v1*>(wl_registry_bind(
                        from, name, &zwlr_output_manager_v1_interface, std::min<std::uint32_t>(version, 4)));
                    zwlr_output_manager_v1_add_listener(self->manager, &managerListener, data);
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(registry, &registryListener, &client);
    pumpWayland(rig.comp, display);
    QVERIFY(client.manager);
    QCOMPARE(client.heads.size(), std::size_t{3});

    static const zwlr_output_configuration_v1_listener configurationListener = {
        .succeeded =
            [](void* data, zwlr_output_configuration_v1*) {
                ++static_cast<Client*>(data)->succeeded;
            },
        .failed = [](void*, zwlr_output_configuration_v1*) { },
        .cancelled = [](void*, zwlr_output_configuration_v1*) { },
    };
    const auto request = [&](const std::map<std::string, std::int32_t>& x) {
        pumpWayland(rig.comp, display);
        const int before = client.succeeded;
        zwlr_output_configuration_v1* const configuration =
            zwlr_output_manager_v1_create_configuration(client.manager, client.serial);
        zwlr_output_configuration_v1_add_listener(configuration, &configurationListener, &client);
        for (const auto& [head, name] : client.heads) {
            zwlr_output_configuration_head_v1* const part =
                zwlr_output_configuration_v1_enable_head(configuration, head);
            zwlr_output_configuration_head_v1_set_position(part, x.at(name), 0);
            zwlr_output_configuration_head_v1_set_adaptive_sync(part, ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED);
            zwlr_output_configuration_head_v1_destroy(part);
        }
        zwlr_output_configuration_v1_apply(configuration);
        pumpWayland(rig.comp, display);
        zwlr_output_configuration_v1_destroy(configuration);
        pumpWayland(rig.comp, display);
        return client.succeeded == before + 1;
    };
    // DP-2 mirrors HDMI-A-1, which mirrors DP-1.
    const OutputId a = rig.output("DP-1");
    const OutputId b = rig.output("HDMI-A-1");
    const OutputId c = rig.output("DP-2");
    const auto x = [&rig](OutputId id) {
        return rig.comp.outputs().hot(id)->logicalGeometry.x;
    };
    const auto source = [&rig](OutputId id) {
        return rig.comp.outputs().hot(id)->mirrorOf;
    };
    QVERIFY(rig.comp.setOutputPosition(a, 0, 0));
    QVERIFY(rig.comp.setOutputMirror(b, a));
    QVERIFY(rig.comp.setOutputMirror(c, b));

    // The first output moves, and the tool sends the old positions of the other ones.
    QVERIFY(request({{"DP-1", 300}, {"HDMI-A-1", 0}, {"DP-2", 0}}));
    QCOMPARE(x(a), 300);
    QCOMPARE(x(b), 300);
    QCOMPARE(x(c), 300);
    QCOMPARE(source(b), a);
    QCOMPARE(source(c), b);
    // All move together.
    QVERIFY(request({{"DP-1", 500}, {"HDMI-A-1", 500}, {"DP-2", 500}}));
    QCOMPARE(x(c), 500);
    QCOMPARE(source(b), a);
    QCOMPARE(source(c), b);
    // The one in the middle moves away, and its mirror goes with it.
    QVERIFY(request({{"DP-1", 500}, {"HDMI-A-1", 2420}, {"DP-2", 500}}));
    QCOMPARE(x(a), 500);
    QCOMPARE(x(b), 2420);
    QCOMPARE(x(c), 2420);
    QVERIFY(!source(b).isValid());
    QCOMPARE(source(c), b);
    // The first one and the one in the middle move apart, and the last one moves with its source. This does not depend
    // on the order of the heads in the request.
    for (int order = 0; order < 2; ++order) {
        QVERIFY(rig.comp.setOutputPosition(a, 500, 0));
        QVERIFY(rig.comp.setOutputMirror(b, a));
        QCOMPARE(x(c), 500);
        QCOMPARE(source(c), b);
        QVERIFY(request({{"DP-1", 700}, {"HDMI-A-1", 2620}, {"DP-2", 2620}}));
        QCOMPARE(x(a), 700);
        QCOMPARE(x(b), 2620);
        QCOMPARE(x(c), 2620);
        QVERIFY(!source(b).isValid());
        QCOMPARE(source(c), b);
        std::ranges::reverse(client.heads);
    }
    // The VRR mode of the user wins over the flag of the request.
    QVERIFY(rig.onConnector(10)->desiredAdaptiveSync);
    QVERIFY(!rig.onConnector(11)->desiredAdaptiveSync);
}

void Phase8DrmTest::testTheVrrModeWinsOverAStoredValue()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(R"({"name": "HDMI-A-1", "vrr": "on"})"));
    rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.0)});
    const KmsConnectorInfo hdmi = rig.kms->connectors[1];
    rig.kms->connectors.pop_back();
    QVERIFY(rig.drm->handleHotplug());
    rig.kms->connectors.push_back(hdmi);
    QVERIFY(rig.drm->handleHotplug());
    QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.0));
    QVERIFY(rig.onConnector(11)->desiredAdaptiveSync);
    QVERIFY(!rig.onConnector(10)->desiredAdaptiveSync);
}

void Phase8DrmTest::testAReloadKeepsTheStoredScale()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start("", R"({"newOutputFallback": {"scale": 2.0, "transform": 1}})"));
    rig.store({HotplugRig::storedEntry("DP-1", 1920, 1080, 1.0), HotplugRig::storedEntry("HDMI-A-1", 1920, 1080, 1.0)});
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));

    // The windows of an output move at each change of its size, so a reload makes none.
    std::vector<double> seen;
    rig.comp.setObserver(CompositorObserver{
        .userData = &seen,
        .onOutputUpdated =
            [](void* data, OutputId, const OutputHot& hot, const OutputCold&) {
                static_cast<std::vector<double>*>(data)->push_back(hot.fractionalScale + hot.transform);
            },
    });
    rig.config->applyTo(rig.comp, nullptr, nullptr);
    rig.comp.setObserver(CompositorObserver{});
    QVERIFY(std::ranges::all_of(seen, [](double value) {
        return value == 1.0;
    }));
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
    QCOMPARE(rig.comp.outputs().hot(rig.output("DP-1"))->transform, 0);
}

void Phase8DrmTest::testTheOtherModesWhenAllMonitorsAreOff()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    const auto startAllOff = [](HotplugRig& rig) {
        useTwoMonitors(rig);
        if (!rig.start("")) {
            return false;
        }
        for (const char* name : {"DP-1", "HDMI-A-1"}) {
            const OutputId id = rig.output(name);
            OutputConfigProposal off;
            off.output = id;
            off.enabled = false;
            if (!rig.drm->applyOutputConfiguration({off}, /*commit=*/true)) {
                return false;
            }
            (void)rig.comp.setOutputEnabled(id, false);
        }
        return true;
    };
    const auto countOn = [](const HotplugRig& rig) {
        return int(rig.onConnector(10)->enabled) + int(rig.onConnector(11)->enabled);
    };
    {
        // The hardware takes one of the monitors, but not both.
        HotplugRig rig;
        QVERIFY(startAllOff(rig));
        QCOMPARE(countOn(rig), 0);
        rig.kms->maxActiveCrtcs = 1;
        QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
        QCOMPARE(countOn(rig), 1);
        for (const char* name : {"DP-1", "HDMI-A-1"}) {
            const OutputId id = rig.output(name);
            QCOMPARE(rig.comp.outputs().hot(id)->enabled, rig.drm->kms().findOutputById(id)->enabled);
        }
    }
    {
        // The stored set has no entry to turn on.
        HotplugRig rig;
        QVERIFY(startAllOff(rig));
        rig.store({});
        QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
        QCOMPARE(countOn(rig), 2);
    }
    {
        // A monitor that the stored set misses keeps its values.
        HotplugRig rig;
        useTwoMonitors(rig);
        QVERIFY(rig.start(""));
        QVERIFY(rig.comp.setOutputScale(rig.output("DP-1"), 1.5));
        QVERIFY(rig.comp.setOutputPosition(rig.output("DP-1"), 40, 0));
        rig.store({HotplugRig::storedEntry("HDMI-A-1", 1280, 720, 1.0)});
        QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
        QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.0));
        QVERIFY(rig.isConfigured("DP-1", 1920, 1.5));
        QCOMPARE(rig.comp.outputs().hot(rig.output("DP-1"))->logicalGeometry.x, 40);
    }
    // No monitor takes its preferred mode.
    HotplugRig rig;
    QVERIFY(startAllOff(rig));
    rig.kms->refusedModeWidth = 1920;
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QCOMPARE(countOn(rig), 1);
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.0) || rig.isConfigured("HDMI-A-1", 1280, 1.0));
}

void Phase8DrmTest::testTwoProcessesKeepTheirSets()
{
    QTemporaryDir state;
    const auto profile = [](const char* key, double scale) {
        return StoredOutputProfile{.monitorSetKey = key,
                                   .outputs = {HotplugRig::storedEntry("DP-1", 1920, 1080, scale)}};
    };
    OutputConfigStore first;
    OutputConfigStore second;
    for (OutputConfigStore* const store : {&first, &second}) {
        store->setPath(stateFileIn(state));
        QVERIFY(store->load());
    }
    QVERIFY(first.saveProfile(profile("A", 1.5)));
    QVERIFY(second.saveProfile(profile("B", 2.0)));
    QVERIFY(first.saveProfile(profile("C", 1.25)));
    OutputConfigStore result;
    result.setPath(stateFileIn(state));
    QVERIFY(result.load());
    QCOMPARE(result.profileCount(), std::size_t{3});
    QVERIFY(result.findProfile("A") && result.findProfile("B"));
    QCOMPARE(result.findProfile("B")->outputs[0].scale, 2.0);

    // Both write at the same time.
    const auto saveTen = [&profile](OutputConfigStore& store, char name) {
        for (char i = '0'; i <= '9'; ++i) {
            const char key[] = {name, i, '\0'};
            (void)store.saveProfile(profile(key, 1.0));
            // The lock has no queue, so give the other one time to take it.
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    };
    {
        const std::jthread one([&] {
            saveTen(first, 'X');
        });
        const std::jthread two([&] {
            saveTen(second, 'Y');
        });
    }
    QVERIFY(result.load());
    QCOMPARE(result.profileCount(), std::size_t{23});
}

void Phase8DrmTest::testAStoredFileWithBadValues()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    QTemporaryDir state;
    const std::filesystem::path path = state.filePath(QStringLiteral("outputs.json")).toStdString();
    const auto write = [&path](const QByteArray& json) {
        QFile file(QString::fromStdString(path.string()));
        return file.open(QIODevice::WriteOnly) && file.write(json) == json.size();
    };
    const QByteArray key = "DP-1|DEL|U2723QE|SN-10,HDMI-A-1|DEL|U2723QE|SN-11";
    QVERIFY(
        write(R"({"version": 1, "later": [1, {"a": 2}], "monitorSets": {")" + key + R"(": {"later": "x", "outputs": [
        {"name": "DP-1", "width": -5, "height": 720, "refreshMilliHz": 60000, "scale": 1e9, "transform": 9, "x": 40},
        {"name": "HDMI-A-1", "width": 1280, "height": 720, "refreshMilliHz": 60000, "scale": 1.5, "adaptiveSync": 7,
         "x": 700, "y": 20},
        {"width": 1280}]}, "DP-9": {"outputs": [{"name": "DP-9", "width": 99999999999, "scale": null}]}}})"));
    {
        HotplugRig rig;
        useTwoMonitors(rig, path);
        QVERIFY(rig.start(""));
        QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
        QCOMPARE(rig.comp.outputs().hot(rig.output("DP-1"))->transform, 0);
        // A position with one value is none.
        QCOMPARE(rig.comp.outputs().hot(rig.output("DP-1"))->logicalGeometry.x, 0);
        QCOMPARE(rig.comp.outputs().hot(rig.output("HDMI-A-1"))->logicalGeometry.x, 700);
        QVERIFY(rig.isConfigured("HDMI-A-1", 1280, 1.5));
        QCOMPARE(rig.problems.size(), std::size_t{1});
        QCOMPARE(rig.problems[0].second, StoredOutputProblem::ModeMissing);
    }
    // The second entry of a name does not count, so it does not turn the last monitor off.
    QVERIFY(write(R"({"monitorSets": {")" + key + R"(": {"outputs": [{"name": "DP-1", "enabled": true},
        {"name": "DP-1", "enabled": false}, {"name": "HDMI-A-1", "enabled": false}]}}})"));
    {
        HotplugRig rig;
        useTwoMonitors(rig, path);
        QVERIFY(rig.start(""));
        QVERIFY(rig.comp.outputs().hot(rig.output("DP-1"))->enabled);
        QVERIFY(!rig.comp.outputs().hot(rig.output("HDMI-A-1"))->enabled);
    }
    // The file ends too early. The monitors take their defaults, and the next change makes a good file.
    QVERIFY(write(R"({"version": 1, "monitorSets": {"DP-1": {"outputs": [{"name")"));
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(!rig.comp.setOutputConfigPath(path));
    QVERIFY(rig.start(""));
    QVERIFY(rig.isConfigured("DP-1", 1920, 1.0));
    QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    OutputConfigStore store;
    store.setPath(path);
    QVERIFY(store.load());
    QCOMPARE(store.profileCount(), std::size_t{1});
    QVERIFY(store.findProfile(key.toStdString()));
}

void Phase8DrmTest::testAChangeThatCannotBeSaved()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    HotplugRig rig;
    useTwoMonitors(rig);
    QVERIFY(rig.start(""));
    // A file stands where the directory must be.
    QFile file(rig.dir.filePath(QStringLiteral("blocked")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    rig.comp.outputConfigStore().setPath((file.fileName() + QStringLiteral("/outputs.json")).toStdString());
    QVERIFY(!rig.comp.saveCurrentOutputConfigProfile());
    QCOMPARE(rig.comp.outputConfigStore().profileCount(), std::size_t{0});
    QCOMPARE(rig.problems.size(), std::size_t{1});
    QCOMPARE(rig.problems[0].second, StoredOutputProblem::NotSaved);

    rig.store({HotplugRig::storedEntry("DP-1", 1280, 720, 1.5)});
    QVERIFY(!rig.comp.saveCurrentOutputConfigProfile());
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.5));

    // A good file stays as it is.
    if (geteuid() == 0) {
        return; // Root can write to a directory that is read-only.
    }
    QTemporaryDir state;
    const QString path = state.filePath(QStringLiteral("outputs.json"));
    rig.comp.outputConfigStore().setPath(path.toStdString());
    QVERIFY(rig.comp.saveCurrentOutputConfigProfile());
    const auto content = [&path]() {
        QFile saved(path);
        return saved.open(QIODevice::ReadOnly) ? saved.readAll() : QByteArray();
    };
    const QByteArray before = content();
    QVERIFY(!before.isEmpty());
    QVERIFY(QFile::setPermissions(state.path(), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    const auto restore = qScopeGuard([&state]() {
        (void)QFile::setPermissions(state.path(),
                                    QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    });
    QVERIFY(rig.comp.setOutputScale(rig.output("DP-1"), 2.0));
    QVERIFY(!rig.comp.saveCurrentOutputConfigProfile());
    QCOMPARE(content(), before);
    QVERIFY(rig.comp.applyStoredOutputConfigForCurrentSet());
    QVERIFY(rig.isConfigured("DP-1", 1280, 1.5));
}

void Phase8DrmTest::testKmsDpmsPowerOffWakeAndDeferredPageFlip()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    KmsConnectorInfo dpConn = makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0);
    // Give DP-1 a 144 Hz preferred mode so frame-pacing pause is distinguishable from 60 Hz HDMI-A-1.
    drmModeModeInfo mode144 = makeRawMode(1920, 1080, 356400, 2200, 1125, true);
    mode144.vrefresh = 144;
    dpConn.modes = {kmsModeFromRaw(mode144)};
    KmsConnectorInfo hdmiConn = makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1);
    kmsState->connectors = {dpConn, hdmiConn};
    kmsState->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
    kmsState->planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary),
        makePlane(31, 1u << 1, KmsPlaneType::Primary),
        makePlane(40, 1u << 0, KmsPlaneType::Cursor),
        makePlane(50, 1u << 0, KmsPlaneType::Overlay),
    };
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    const OutputId dp1 = comp.outputByName("DP-1");
    const OutputId hdmi1 = comp.outputByName("HDMI-A-1");
    QVERIFY(dp1.isValid() && hdmi1.isValid());
    QVERIFY(drm->supportsHardwareOutputPower(dp1));
    QVERIFY(drm->supportsHardwareOutputPower(hdmi1));

    std::vector<OutputId> wokenOutputs;
    drm->setFrameReadyCallback(
        [](void* ud, OutputId id) {
            static_cast<std::vector<OutputId>*>(ud)->push_back(id);
        },
        &wokenOutputs);

    auto findProp = [](const RecordedAtomicCall& call, std::uint32_t objId, std::uint32_t propId,
                       std::uint64_t& outVal) -> bool {
        for (const AtomicPropUpdate& u : call.updates) {
            if (u.objectId == objId && u.propId == propId) {
                outVal = u.value;
                return true;
            }
        }
        return false;
    };

    // 1. Cold DPMS OFF before any modeset (activeModeBlobId == 0) detaches CRTC_ID/MODE_ID cleanly
    //    so DRM atomic check never hits EINVAL ("enabled without mode").
    kmsState->atomicCalls.clear();
    QVERIFY(comp.setOutputPowerMode(hdmi1, false));
    QVERIFY(!comp.outputs().hot(hdmi1)->powerOn);
    QVERIFY(!drm->canPresentOutput(hdmi1));
    QCOMPARE(kmsState->atomicCalls.size(), std::size_t{2}); // TEST_ONLY + commit
    const RecordedAtomicCall& coldOff = kmsState->atomicCalls.back();
    QVERIFY((coldOff.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    QVERIFY((coldOff.flags & DRM_MODE_ATOMIC_NONBLOCK) == 0);
    QVERIFY((coldOff.flags & DRM_MODE_PAGE_FLIP_EVENT) == 0);
    std::uint64_t val = 999;
    QVERIFY(findProp(coldOff, 21, 2001, val) && val == 0); // CRTC ACTIVE = 0
    QVERIFY(findProp(coldOff, 11, 1001, val) && val == 0); // Connector CRTC_ID = 0 (no mode blob yet)
    QVERIFY(findProp(coldOff, 21, 2002, val) && val == 0); // CRTC MODE_ID = 0
    QVERIFY(findProp(coldOff, 31, 3002, val) && val == 0); // Primary FB_ID = 0
    QVERIFY(findProp(coldOff, 31, 3003, val) && val == 0); // Primary CRTC_ID = 0

    // Idempotent second power-off issues zero additional atomic calls.
    const std::size_t callsAfterColdOff = kmsState->atomicCalls.size();
    QVERIFY(drm->setOutputPowerMode(hdmi1, false));
    QCOMPARE(kmsState->atomicCalls.size(), callsAfterColdOff);

    // Wake HDMI-A-1 and present a frame to restore ACTIVE=1 with full atomic modeset.
    wokenOutputs.clear();
    kmsState->atomicCalls.clear();
    QVERIFY(comp.setOutputPowerMode(hdmi1, true));
    QVERIFY(comp.outputs().hot(hdmi1)->powerOn);
    QVERIFY(drm->canPresentOutput(hdmi1));
    QCOMPARE(wokenOutputs.size(), std::size_t{1});
    QCOMPARE(wokenOutputs.front(), hdmi1);
    // Wake defers ACTIVE=1 to the first rendered frame so drivers never see ACTIVE=1 with FB_ID=0.
    QVERIFY(kmsState->atomicCalls.empty());

    DmabufExportInfo hdmiBuf;
    hdmiBuf.bufferKey = 1001;
    hdmiBuf.width = 1920;
    hdmiBuf.height = 1080;
    hdmiBuf.drmFormat = DRM_FORMAT_XRGB8888;
    hdmiBuf.modifier = DRM_FORMAT_MOD_LINEAR;
    hdmiBuf.planeCount = 1;
    hdmiBuf.planes[0] = DmabufPlane{401, 0, 1920 * 4};
    OutputDamageRing::DamageList fullDmg;
    fullDmg.add(RectI{0, 0, 1920, 1080});
    QVERIFY(drm->presentDmabufFrame(hdmi1, hdmiBuf, -1, fullDmg));
    QVERIFY(!kmsState->atomicCalls.empty());
    const RecordedAtomicCall& hdmiWakeCommit = kmsState->atomicCalls.back();
    QVERIFY((hdmiWakeCommit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    QVERIFY(findProp(hdmiWakeCommit, 21, 2001, val) && val == 1); // CRTC ACTIVE = 1
    QVERIFY(findProp(hdmiWakeCommit, 21, 2002, val) && val != 0); // CRTC MODE_ID != 0
    QVERIFY(findProp(hdmiWakeCommit, 11, 1001, val) && val == 21); // Connector CRTC_ID = 21
    QVERIFY(findProp(hdmiWakeCommit, 31, 3002, val) && val != 0); // Primary FB_ID != 0
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{21, 100'000'000ULL, 1});
    QVERIFY(drm->dispatchPageFlips());

    // An output that a configuration turns on has no frame yet, so it starts with a black FB. Each request goes to the
    // driver, also one that comes before the first frame.
    kmsState->rejectActiveWithoutFb = true;
    KmsOutput* const hdmiOut = drm->kms().findOutputById(hdmi1);
    QVERIFY(hdmiOut != nullptr);
    OutputConfigProposal hdmiConfig;
    hdmiConfig.output = hdmi1;
    hdmiConfig.enabled = false;
    kmsState->atomicCalls.clear();
    QVERIFY(drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    QVERIFY(findProp(kmsState->atomicCalls.back(), 21, 2001, val) && val == 0); // CRTC ACTIVE = 0
    QVERIFY(!drm->canPresentOutput(hdmi1));
    const std::size_t fbsWhileOff = kmsState->liveFbs.size();
    hdmiConfig.enabled = true;
    QVERIFY(drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/false));
    QVERIFY(!drm->canPresentOutput(hdmi1));
    kmsState->rejectAllTestOnly = true;
    QVERIFY(!drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    QVERIFY(!drm->canPresentOutput(hdmi1));
    kmsState->rejectAllTestOnly = false;
    QCOMPARE(kmsState->liveFbs.size(), fbsWhileOff);
    QVERIFY(drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    QVERIFY(drm->canPresentOutput(hdmi1));
    const RecordedAtomicCall hdmiEnableCommit = kmsState->atomicCalls.back();
    QVERIFY(findProp(hdmiEnableCommit, 21, 2001, val) && val == 1); // CRTC ACTIVE = 1
    QVERIFY(findProp(hdmiEnableCommit, 21, 2002, val) && val != 0); // CRTC MODE_ID != 0
    QVERIFY(findProp(hdmiEnableCommit, 31, 3002, val) && val == hdmiOut->blackBuffer.fbId);
    hdmiConfig.hasMode = true;
    hdmiConfig.width = 1280;
    hdmiConfig.height = 720;
    hdmiConfig.refreshMilliHz = 60000;
    QVERIFY(drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    QCOMPARE(hdmiOut->blackBuffer.width, 1280u);
    hdmiConfig.width = 1920;
    hdmiConfig.height = 1080;
    QVERIFY(drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    QCOMPARE(hdmiOut->blackBuffer.width, 1920u);
    QCOMPARE(kmsState->liveFbs.size(), fbsWhileOff + 1);
    // A request that fails leaves the black FB that is on the screen alone.
    kmsState->failDumbBuffer = true;
    QVERIFY(!drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    kmsState->failDumbBuffer = false;
    kmsState->failCommit = true;
    QVERIFY(!drm->applyOutputConfiguration({hdmiConfig}, /*commit=*/true));
    kmsState->failCommit = false;
    QCOMPARE(kmsState->liveFbs.size(), fbsWhileOff + 1);
    QCOMPARE(kmsState->liveFbs.count(hdmiOut->blackBuffer.fbId), std::size_t{1});
    QCOMPARE(hdmiOut->currentFbId, hdmiOut->blackBuffer.fbId);
    // The black FB goes when a frame is on the screen in its place, and not before.
    const std::uint32_t blackFb = hdmiOut->blackBuffer.fbId;
    QVERIFY(drm->presentDmabufFrame(hdmi1, hdmiBuf, -1, fullDmg));
    QVERIFY(findProp(kmsState->atomicCalls.back(), 31, 3002, val) && val != 0 && val != blackFb);
    QCOMPARE(kmsState->liveFbs.count(blackFb), std::size_t{1});
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{21, 150'000'000ULL, 2});
    QVERIFY(drm->dispatchPageFlips());
    QCOMPARE(kmsState->liveFbs.count(blackFb), std::size_t{0});
    kmsState->rejectActiveWithoutFb = false;

    // 2. DPMS OFF on active DP-1 keeps connector routing, sets ACTIVE=0, and disables planes.
    //    It also unpins scanout FBs and pauses 144 Hz frame pacing.
    DirectScanoutBuffer dsBuf;
    dsBuf.dmabuf.bufferKey = 2001;
    dsBuf.dmabuf.width = 1920;
    dsBuf.dmabuf.height = 1080;
    dsBuf.dmabuf.drmFormat = DRM_FORMAT_XRGB8888;
    dsBuf.dmabuf.modifier = DRM_FORMAT_MOD_LINEAR;
    dsBuf.dmabuf.planeCount = 1;
    dsBuf.dmabuf.planes[0] = DmabufPlane{402, 0, 1920 * 4};
    dsBuf.crtcW = 1920;
    dsBuf.crtcH = 1080;
    dsBuf.srcW16 = 1920u << 16;
    dsBuf.srcH16 = 1080u << 16;

    QVERIFY(drm->presentDirectScanout(dp1, dsBuf, -1, fullDmg));
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 200'000'000ULL, 1});
    QVERIFY(drm->dispatchPageFlips());
    KmsOutput* const dpOut = drm->kms().findOutputById(dp1);
    QVERIFY(dpOut != nullptr);
    QVERIFY(dpOut->activeModeBlobId != 0);
    const std::uint32_t dsFbId = dpOut->currentFbId;
    QVERIFY(dsFbId != 0);
    QVERIFY(drm->isDmabufBufferBusy(dp1, 2001));
    // Retire the scanout buffer while active so it stays live until DPMS OFF disables the plane.
    drm->retireDmabufBuffer(dp1, 2001);
    QCOMPARE(kmsState->liveFbs.count(dsFbId), std::size_t{1});

    // Also verify active 144 Hz DP-1 dominates nextFrameTickNs (~6.94 ms) before DPMS OFF.
    const std::uint64_t nowNs = 500'000'000ULL;
    const std::uint64_t tickBeforeOff = comp.nextFrameTickNs(nowNs);
    QVERIFY(tickBeforeOff - nowNs <= 7'500'000ULL);

    kmsState->atomicCalls.clear();
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    QVERIFY(!comp.outputs().hot(dp1)->powerOn);
    QVERIFY(!drm->canPresentOutput(dp1));
    QVERIFY(!drm->isDmabufBufferBusy(dp1, 2001));
    QCOMPARE(kmsState->liveFbs.count(dsFbId), std::size_t{0});
    QCOMPARE(kmsState->atomicCalls.size(), std::size_t{2}); // TEST_ONLY + commit
    const RecordedAtomicCall& activeOff = kmsState->atomicCalls.back();
    QVERIFY((activeOff.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    QVERIFY((activeOff.flags & DRM_MODE_ATOMIC_NONBLOCK) == 0);
    QVERIFY(findProp(activeOff, 20, 2001, val) && val == 0); // CRTC ACTIVE = 0
    QVERIFY(findProp(activeOff, 10, 1001, val) && val == 20); // Routing kept because MODE_ID is valid
    QVERIFY(findProp(activeOff, 30, 3002, val) && val == 0); // Primary FB_ID = 0
    QVERIFY(findProp(activeOff, 40, 3002, val) && val == 0); // Cursor FB_ID = 0
    QVERIFY(findProp(activeOff, 50, 3002, val) && val == 0); // Overlay FB_ID = 0
    QVERIFY(dpOut->fullModesetRequired);

    // Sleeping 144 Hz DP-1 pauses frame scheduling, so nextFrameTickNs follows 60 Hz HDMI-A-1.
    // Damage calls do not re-arm DP-1's scheduler while DP-1 sleeps.
    comp.damageAllOutputs();
    const OutputFrameScheduler* const dpSched = comp.outputScheduler(dp1);
    QVERIFY(dpSched != nullptr);
    QVERIFY(!dpSched->damagePending);
    QVERIFY(!dpSched->needsRender());
    // With DP-1 sleeping, next tick is paced only by 60 Hz HDMI-A-1 (period ~16.67 ms).
    const std::uint64_t t1 = comp.nextFrameTickNs(nowNs);
    const std::uint64_t t2 = comp.nextFrameTickNs(t1);
    QVERIFY(t2 - t1 >= 15'000'000ULL);
    // Reject frames while powered off.
    QVERIFY(!drm->presentDmabufFrame(dp1, dsBuf.dmabuf, -1, fullDmg));

    // 3. Deferred DPMS OFF while a page flip is in flight avoids -EBUSY and commits ACTIVE=0 on flip done.
    // Also mark link-status BAD before wake to verify wake modeset resets link-status to GOOD.
    dpOut->clearLinkStatus = true;
    wokenOutputs.clear();
    QVERIFY(comp.setOutputPowerMode(dp1, true));
    QCOMPARE(wokenOutputs.size(), std::size_t{1});
    QCOMPARE(wokenOutputs.front(), dp1);
    QVERIFY(dpSched->damagePending);

    kmsState->atomicCalls.clear();
    dsBuf.dmabuf.bufferKey = 2002;
    dsBuf.dmabuf.planes[0].fd = 403;
    QVERIFY(drm->presentDmabufFrame(dp1, dsBuf.dmabuf, -1, fullDmg));
    QVERIFY(findProp(kmsState->atomicCalls.back(), 10, 1002, val) && val == DRM_MODE_LINK_STATUS_GOOD);
    QVERIFY(findProp(kmsState->atomicCalls.back(), 20, 2001, val) && val == 1);
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 600'000'000ULL, 2});
    QVERIFY(drm->dispatchPageFlips());

    // Submit a new flip and request DPMS OFF while flipPending == true.
    dsBuf.dmabuf.bufferKey = 2003;
    dsBuf.dmabuf.planes[0].fd = 404;
    QVERIFY(drm->presentDmabufFrame(dp1, dsBuf.dmabuf, -1, fullDmg));
    QVERIFY(drm->hasPendingPageFlip(dp1));
    const std::uint32_t pendingFbId = dpOut->currentFbId;
    QVERIFY(pendingFbId != 0);
    drm->retireDmabufBuffer(dp1, 2003);
    QCOMPARE(kmsState->liveFbs.count(pendingFbId), std::size_t{1});

    kmsState->atomicCalls.clear();
    wokenOutputs.clear();
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    // Only TEST_ONLY ran while flip was in flight (zero real commit -> no -EBUSY collision).
    QCOMPARE(kmsState->atomicCalls.size(), std::size_t{1});
    QVERIFY((kmsState->atomicCalls.back().flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0);
    QVERIFY(dpOut->flipPending);
    QVERIFY(dpOut->pendingPowerOff);
    QVERIFY(!drm->canPresentOutput(dp1));
    QCOMPARE(kmsState->liveFbs.count(pendingFbId), std::size_t{1});
    // Idempotent second call while pendingPowerOff does not emit extra calls.
    QVERIFY(drm->setOutputPowerMode(dp1, false));
    QCOMPARE(kmsState->atomicCalls.size(), std::size_t{1});

    // When the in-flight page flip completes, drainPageFlips commits deferred ACTIVE=0.
    // It also frees retired FBs and suppresses frameReadyCallback for the sleeping output.
    kmsState->atomicCalls.clear();
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 616'000'000ULL, 3});
    QVERIFY(drm->dispatchPageFlips());
    QVERIFY(!dpOut->flipPending);
    QVERIFY(!dpOut->pendingPowerOff);
    QVERIFY(!dpOut->powerOn);
    QCOMPARE(dpOut->currentFbId, 0u);
    QVERIFY(!drm->isDmabufBufferBusy(dp1, 2003));
    QCOMPARE(kmsState->liveFbs.count(pendingFbId), std::size_t{0});
    QVERIFY(wokenOutputs.empty());
    QCOMPARE(kmsState->atomicCalls.size(), std::size_t{2}); // TEST_ONLY + deferred ACTIVE=0 commit
    QVERIFY((kmsState->atomicCalls.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    QVERIFY(findProp(kmsState->atomicCalls.back(), 20, 2001, val) && val == 0);

    // 4. Waking BEFORE an in-flight flip finishes cancels deferred power-off cleanly with no ACTIVE=0 commit.
    QVERIFY(comp.setOutputPowerMode(dp1, true));
    dsBuf.dmabuf.bufferKey = 2004;
    dsBuf.dmabuf.planes[0].fd = 405;
    QVERIFY(drm->presentDmabufFrame(dp1, dsBuf.dmabuf, -1, fullDmg));
    QVERIFY(drm->hasPendingPageFlip(dp1));

    QVERIFY(comp.setOutputPowerMode(dp1, false));
    QVERIFY(dpOut->pendingPowerOff);
    QVERIFY(dpOut->flipPending);

    kmsState->atomicCalls.clear();
    wokenOutputs.clear();
    QVERIFY(comp.setOutputPowerMode(dp1, true));
    QVERIFY(!dpOut->pendingPowerOff);
    QVERIFY(dpOut->powerOn);
    QVERIFY(dpOut->flipPending);
    // Flip finishes cleanly without powering down the CRTC, and wakes frameReadyCallback.
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 633'000'000ULL, 4});
    QVERIFY(drm->dispatchPageFlips());
    QVERIFY(kmsState->atomicCalls.empty());
    QVERIFY(dpOut->powerOn);
    QCOMPARE(wokenOutputs.size(), std::size_t{1});
    QCOMPARE(wokenOutputs.front(), dp1);
}

void Phase8DrmTest::testResumeWithTheRoutingOfAnotherSession_data()
{
    QTest::addColumn<bool>("oneIsOff");
    QTest::newRow("both outputs on") << false;
    QTest::newRow("one output off") << true;
}

/// Another session used a CRTC that Phosphor does not use. The outputs that are off go off all the same, and the others
/// show their next frame.
void Phase8DrmTest::testResumeWithTheRoutingOfAnotherSession()
{
    QFETCH(const bool, oneIsOff);
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0),
                            makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1)};
    kmsState->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1), makeCrtc(22, 2)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(31, 1u << 1, KmsPlaneType::Primary),
                        makePlane(40, 1u << 0, KmsPlaneType::Cursor)};
    kmsState->rejectActiveWithoutFb = true;
    auto seatState = std::make_shared<MockSeatState>();
    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* const drm = static_cast<DrmBackend*>(comp.backend());
    const OutputId dp1 = comp.outputByName("DP-1");
    const OutputId hdmi1 = comp.outputByName("HDMI-A-1");
    QVERIFY(dp1.isValid() && hdmi1.isValid());
    KmsOutput* const dpOut = drm->kms().findOutputById(dp1);
    QVERIFY(dpOut != nullptr);

    // DP-1 shows the cursor and a frame that is smaller than the mode.
    DirectScanoutBuffer small;
    small.dmabuf.bufferKey = 900;
    small.dmabuf.width = 1280;
    small.dmabuf.height = 720;
    small.dmabuf.drmFormat = DRM_FORMAT_XRGB8888;
    small.dmabuf.modifier = DRM_FORMAT_MOD_LINEAR;
    small.dmabuf.planeCount = 1;
    small.dmabuf.planes[0] = DmabufPlane{400, 0, 1280 * 4};
    small.crtcW = 1920;
    small.crtcH = 1080;
    small.srcW16 = 1280u << 16;
    small.srcH16 = 720u << 16;
    QVERIFY(drm->presentDirectScanout(dp1, small, -1, {}));
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 100'000'000ULL, 1});
    QVERIFY(drm->dispatchPageFlips());
    const std::vector<std::uint8_t> cursorPixels(16 * 16 * 4, 255);
    SoftwareCursorState cursor;
    cursor.visible = true;
    QVERIFY(drm->updateHardwareCursor(dp1, cursor, cursorPixels.data(), 16, 16, 16 * 4, 1));
    drm->flushHardwareCursor(dp1);
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 116'000'000ULL, 2});
    QVERIFY(drm->dispatchPageFlips());
    QVERIFY(drm->isDmabufBufferBusy(dp1, 900));
    QVERIFY(dpOut->hwCursorVisible && dpOut->cursorFbId != 0);
    if (oneIsOff) {
        QVERIFY(comp.setOutputPowerMode(hdmi1, false));
    }

    // With the routing of our own, a resume turns off only what must be off.
    const auto turnsOff = [&](std::uint32_t crtcId) {
        return std::any_of(
            kmsState->atomicCalls.begin(), kmsState->atomicCalls.end(), [&](const RecordedAtomicCall& call) {
                return (call.flags & DRM_MODE_ATOMIC_TEST_ONLY) == 0
                    && std::any_of(call.updates.begin(), call.updates.end(), [&](const AtomicPropUpdate& u) {
                           return u.objectId == crtcId && u.propId == 2001 && u.value == 0;
                       });
            });
    };
    seatState->triggerDisable();
    kmsState->atomicCalls.clear();
    seatState->triggerEnable();
    QVERIFY(!turnsOff(20));
    QCOMPARE(turnsOff(21), oneIsOff);
    QVERIFY(drm->isDmabufBufferBusy(dp1, 900));
    // A cursor that moves before the next frame does not take the place of the modeset.
    cursor.logicalX = 50;
    QVERIFY(drm->updateHardwareCursor(dp1, cursor, cursorPixels.data(), 16, 16, 16 * 4, 1));
    drm->flushHardwareCursor(dp1);
    QVERIFY(dpOut->cursorCommitPending);
    QVERIFY(dpOut->fullModesetRequired);
    QVERIFY(drm->presentDirectScanout(dp1, small, -1, {}));
    QVERIFY(valueInCall(kmsState->atomicCalls.back(), 20, 2002).value_or(0) != 0); // CRTC MODE_ID
    QVERIFY(valueInCall(kmsState->atomicCalls.back(), 40, 3002) == dpOut->cursorFbId);
    QVERIFY(!dpOut->fullModesetRequired);
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 150'000'000ULL, 3});
    QVERIFY(drm->dispatchPageFlips());

    seatState->triggerDisable();
    kmsState->foreignCrtc = 22;
    kmsState->atomicCalls.clear();
    seatState->triggerEnable();
    QCOMPARE(kmsState->foreignCrtc, 0u);
    QVERIFY(turnsOff(21));
    QCOMPARE(drm->canPresentOutput(hdmi1), !oneIsOff);
    // The planes are off too, so the frame and the cursor from before are not on the screen.
    QVERIFY(!drm->isDmabufBufferBusy(dp1, 900));
    QCOMPARE(dpOut->currentFbId, 0u);
    QCOMPARE(dpOut->cursorFbId, 0u);
    QVERIFY(!dpOut->hwCursorVisible);
    DmabufExportInfo frame;
    frame.bufferKey = 1001;
    frame.width = 1920;
    frame.height = 1080;
    frame.drmFormat = DRM_FORMAT_XRGB8888;
    frame.modifier = DRM_FORMAT_MOD_LINEAR;
    frame.planeCount = 1;
    frame.planes[0] = DmabufPlane{401, 0, 1920 * 4};
    QVERIFY(drm->presentDmabufFrame(dp1, frame, -1, {}));
    QVERIFY((kmsState->atomicCalls.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 200'000'000ULL, 2});
    QVERIFY(drm->dispatchPageFlips());

    // Without a request that turns all pipes off, each output that must be off goes off on its own.
    (void)comp.setOutputPowerMode(dp1, false);
    (void)comp.setOutputPowerMode(hdmi1, false);
    seatState->triggerDisable();
    kmsState->rejectSeveralCrtcsOff = true;
    kmsState->atomicCalls.clear();
    seatState->triggerEnable();
    const auto goesOffAlone = [&](std::uint32_t crtcId, std::uint32_t otherCrtcId) {
        return std::any_of(kmsState->atomicCalls.begin(), kmsState->atomicCalls.end(),
                           [&](const RecordedAtomicCall& call) {
                               return (call.flags & DRM_MODE_ATOMIC_TEST_ONLY) == 0
                                   && valueInCall(call, crtcId, 2001) == 0u && !valueInCall(call, otherCrtcId, 2001);
                           });
    };
    QVERIFY(goesOffAlone(20, 21));
    QVERIFY(goesOffAlone(21, 20));
}

void Phase8DrmTest::testModeChangeWithAFrameOfAnotherSize_data()
{
    QTest::addColumn<bool>("shm");
    QTest::addColumn<bool>("flipInFlight");
    QTest::addColumn<bool>("cursorFlip");
    QTest::addColumn<bool>("newMonitor");
    QTest::addColumn<int>("frameWidth");
    QTest::newRow("frame on the screen") << false << false << false << false << 960;
    QTest::newRow("flip in flight") << false << true << false << false << 960;
    QTest::newRow("cursor flip in flight") << false << true << true << false << 960;
    QTest::newRow("frame that fits, in flight") << false << true << false << false << 1280;
    QTest::newRow("monitor with other modes") << false << false << false << true << 960;
    QTest::newRow("software frame") << true << false << false << false << 1920;
}

/// A mode change with a frame of another size on the screen shows black until the next frame. Without a mode change,
/// the frame stays.
void Phase8DrmTest::testModeChangeWithAFrameOfAnotherSize()
{
    QFETCH(const bool, shm);
    QFETCH(const bool, flipInFlight);
    QFETCH(const bool, cursorFlip);
    QFETCH(const bool, newMonitor);
    QFETCH(const int, frameWidth);
    const std::int32_t frameHeight = frameWidth * 9 / 16;
    const bool fits = frameWidth == 1280;
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0)};
    kmsState->crtcs = {makeCrtc(20, 0)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary), makePlane(40, 1u << 0, KmsPlaneType::Cursor)};
    kmsState->rejectActiveWithoutFb = true;
    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(std::make_shared<MockSeatState>());
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* const drm = static_cast<DrmBackend*>(comp.backend());
    const OutputId dp1 = comp.outputByName("DP-1");
    QVERIFY(dp1.isValid());
    KmsOutput* const out = drm->kms().findOutputById(dp1);
    QVERIFY(out != nullptr);
    const auto completeFlip = [&]() {
        kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 100'000'000ULL, 1});
        return drm->dispatchPageFlips();
    };
    if (shm) {
        const std::vector<std::uint8_t> pixels(1920 * 1080 * 4, 255);
        QVERIFY(drm->presentShmFrame(dp1, pixels.data(), 1920, 1080, 1920 * 4, {}));
    } else {
        // A client frame that the plane scales to the mode.
        DirectScanoutBuffer frame;
        frame.dmabuf.bufferKey = 1001;
        frame.dmabuf.width = frameWidth;
        frame.dmabuf.height = frameHeight;
        frame.dmabuf.drmFormat = DRM_FORMAT_XRGB8888;
        frame.dmabuf.modifier = DRM_FORMAT_MOD_LINEAR;
        frame.dmabuf.planeCount = 1;
        frame.dmabuf.planes[0] = DmabufPlane{401, 0, static_cast<std::uint32_t>(frameWidth) * 4};
        frame.crtcW = 1920;
        frame.crtcH = 1080;
        frame.srcW16 = static_cast<std::uint32_t>(frameWidth) << 16;
        frame.srcH16 = static_cast<std::uint32_t>(frameHeight) << 16;
        QVERIFY(drm->presentDirectScanout(dp1, frame, -1, {}));
    }
    if (!flipInFlight || cursorFlip) {
        QVERIFY(completeFlip());
    }
    if (cursorFlip) {
        const std::vector<std::uint8_t> pixels(16 * 16 * 4, 255);
        SoftwareCursorState cursor;
        cursor.visible = true;
        QVERIFY(drm->updateHardwareCursor(dp1, cursor, pixels.data(), 16, 16, 16 * 4, 1));
        drm->flushHardwareCursor(dp1);
        QVERIFY(out->flipPending);
    }
    const std::uint32_t frameFb = out->currentFbId;

    OutputConfigProposal config;
    config.output = dp1;
    config.enabled = true;
    QVERIFY(drm->applyOutputConfiguration({config}, /*commit=*/true));
    QCOMPARE(out->currentFbId, frameFb);
    QVERIFY(valueInCall(kmsState->atomicCalls.back(), 30, 3002) == frameFb);
    QVERIFY(valueInCall(kmsState->atomicCalls.back(), 30, 3010) == static_cast<std::uint64_t>(frameWidth) << 16);

    drm->retireDmabufBuffer(dp1, 1001);
    QCOMPARE(kmsState->liveFbs.count(frameFb), std::size_t{1});
    if (newMonitor) {
        std::erase_if(kmsState->connectors[0].modes, [](const KmsMode& mode) {
            return mode.width != 1280;
        });
        QVERIFY(drm->handleHotplug());
        QCOMPARE(out->currentMode.width, 1280);
    }
    config.hasMode = true;
    config.width = 1280;
    config.height = 720;
    QVERIFY(drm->applyOutputConfiguration({config}, /*commit=*/true));
    if (flipInFlight) {
        kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 200'000'000ULL, 2});
        std::vector<KmsPageFlipEvent> flips;
        QVERIFY(drm->kms().drainPageFlips(flips));
        QCOMPARE(flips.size(), std::size_t{1});
        QCOMPARE(flips.front().wasCursorOnly, cursorFlip);
    }
    QVERIFY(!out->currentHasCustomRect);
    if (fits) {
        QCOMPARE(out->currentFbId, frameFb);
        QCOMPARE(kmsState->liveFbs.count(frameFb), std::size_t{1});
        return;
    }
    QVERIFY(out->blackBuffer.fbId != 0);
    QVERIFY(valueInCall(kmsState->atomicCalls.back(), 30, 3002) == out->blackBuffer.fbId);
    QCOMPARE(out->currentFbId, out->blackBuffer.fbId);
    QCOMPARE(out->blackBuffer.width, 1280u);
    QCOMPARE(kmsState->liveFbs.count(out->blackBuffer.fbId), std::size_t{1});
    // The old frame is not on the screen any more. A software buffer stays for the next frame.
    QVERIFY(!drm->isDmabufBufferBusy(dp1, 1001));
    QCOMPARE(kmsState->liveFbs.count(frameFb), std::size_t{shm ? 1u : 0u});
}

void Phase8DrmTest::testKmsDpmsVtSwitchHotplugAndHeadlessFallback()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {
        makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0),
        makeConnector(11, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 1),
    };
    kmsState->crtcs = {makeCrtc(20, 0), makeCrtc(21, 1)};
    kmsState->planes = {
        makePlane(30, 1u << 0, KmsPlaneType::Primary),
        makePlane(31, 1u << 1, KmsPlaneType::Primary),
    };
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    OutputId dp1 = comp.outputByName("DP-1");
    const OutputId hdmi1 = comp.outputByName("HDMI-A-1");
    QVERIFY(dp1.isValid() && hdmi1.isValid());

    std::vector<OutputId> wokenOutputs;
    drm->setFrameReadyCallback(
        [](void* ud, OutputId id) {
            static_cast<std::vector<OutputId>*>(ud)->push_back(id);
        },
        &wokenOutputs);

    // 1. Power HDMI-A-1 off before VT switch, then switch VT away.
    QVERIFY(comp.setOutputPowerMode(hdmi1, false));
    seatState->triggerDisable();
    QVERIFY(!drm->isSessionActive());

    // While VT is inactive, powering DP-1 OFF and HDMI-A-1 ON records desired state with zero KMS commits.
    kmsState->atomicCalls.clear();
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    QVERIFY(comp.setOutputPowerMode(hdmi1, true));
    QVERIFY(kmsState->atomicCalls.empty());
    QVERIFY(!comp.outputs().hot(dp1)->powerOn);
    QVERIFY(comp.outputs().hot(hdmi1)->powerOn);
    QVERIFY(!drm->kms().findOutputById(dp1)->powerOn);
    QVERIFY(drm->kms().findOutputById(hdmi1)->powerOn);

    // VT resume re-enforces ACTIVE=0 on DP-1 (sleeping) and wakes only HDMI-A-1 (powered on).
    wokenOutputs.clear();
    kmsState->atomicCalls.clear();
    seatState->triggerEnable();
    QVERIFY(drm->isSessionActive());
    QVERIFY(!drm->canPresentOutput(dp1));
    QVERIFY(drm->canPresentOutput(hdmi1));
    QCOMPARE(wokenOutputs.size(), std::size_t{1});
    QCOMPARE(wokenOutputs.front(), hdmi1);

    bool enforcedDp1OffOnResume = false;
    for (const RecordedAtomicCall& call : kmsState->atomicCalls) {
        if ((call.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            continue;
        }
        bool hasActiveZero = false;
        bool hasDetachCrtc = false;
        for (const AtomicPropUpdate& u : call.updates) {
            if (u.objectId == 20 && u.propId == 2001 && u.value == 0) {
                hasActiveZero = true;
            }
            if (u.objectId == 10 && u.propId == 1001 && u.value == 0) {
                hasDetachCrtc = true;
            }
        }
        if (hasActiveZero && hasDetachCrtc && (call.flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0) {
            enforcedDp1OffOnResume = true;
        }
    }
    QVERIFY(enforcedDp1OffOnResume);

    // 2. Hotplugging a brand-new monitor (different EDID identity) on sleeping connector DP-1 resets DPMS
    //    to ON, notifies zwlr_output_power_v1 clients, and wakes frameReadyCallback once.
    wl_display* const cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);
    struct PowerClient
    {
        zwlr_output_power_manager_v1* mgr = nullptr;
        wl_output* dpWlOutput = nullptr;
        std::vector<std::uint32_t> modes;
        bool failed = false;
    } pc;
    wl_registry* const reg = wl_display_get_registry(cDisp);
    zwlr_output_power_v1* dpPower = nullptr;
    auto clientGuard = qScopeGuard([&]() {
        if (dpPower) {
            zwlr_output_power_v1_destroy(dpPower);
        }
        if (pc.dpWlOutput) {
            wl_output_destroy(pc.dpWlOutput);
        }
        if (pc.mgr) {
            zwlr_output_power_manager_v1_destroy(pc.mgr);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        wl_display_disconnect(cDisp);
    });
    static const wl_registry_listener kRegL = {
        .global =
            [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                auto* cli = static_cast<PowerClient*>(data);
                if (std::strcmp(iface, zwlr_output_power_manager_v1_interface.name) == 0) {
                    cli->mgr = static_cast<zwlr_output_power_manager_v1*>(
                        wl_registry_bind(r, name, &zwlr_output_power_manager_v1_interface, 1));
                } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !cli->dpWlOutput) {
                    cli->dpWlOutput = static_cast<wl_output*>(
                        wl_registry_bind(r, name, &wl_output_interface, std::min<std::uint32_t>(ver, 4)));
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &pc);
    pumpWayland(comp, cDisp);
    QVERIFY(pc.mgr && pc.dpWlOutput);

    dpPower = zwlr_output_power_manager_v1_get_output_power(pc.mgr, pc.dpWlOutput);
    static const zwlr_output_power_v1_listener kPowL = {
        .mode =
            [](void* d, zwlr_output_power_v1*, std::uint32_t mode) {
                static_cast<PowerClient*>(d)->modes.push_back(mode);
            },
        .failed =
            [](void* d, zwlr_output_power_v1*) {
                static_cast<PowerClient*>(d)->failed = true;
            },
    };
    zwlr_output_power_v1_add_listener(dpPower, &kPowL, &pc);
    pumpWayland(comp, cDisp);
    QVERIFY(!pc.modes.empty());
    QCOMPARE(pc.modes.back(), static_cast<std::uint32_t>(ZWLR_OUTPUT_POWER_V1_MODE_OFF));

    wokenOutputs.clear();
    kmsState->connectors[0].make = "LGD";
    kmsState->connectors[0].model = "27GP950";
    kmsState->connectors[0].serial = "SN-REPLACEMENT-99";
    kmsState->connectors[0].modes = {kmsModeFromRaw(makeRawMode(2560, 1440, 241500, 2720, 1481, true))};
    QVERIFY(drm->handleHotplug());
    pumpWayland(comp, cDisp);

    // Another monitor is another output, which is on. The power object of the old one ends.
    QVERIFY(!comp.outputs().alive(dp1));
    QVERIFY(pc.failed);
    dp1 = comp.outputByName("DP-1");
    QVERIFY(dp1.isValid());
    QCOMPARE(comp.outputs().cold(dp1)->serial, std::string("SN-REPLACEMENT-99"));
    QVERIFY(comp.outputs().hot(dp1)->powerOn);
    QVERIFY(drm->kms().findOutputById(dp1)->powerOn);
    QVERIFY(drm->kms().findOutputById(dp1)->fullModesetRequired);
    QVERIFY(drm->canPresentOutput(dp1));
    QCOMPARE(comp.outputs().hot(dp1)->pixelWidth, 2560);
    QCOMPARE(comp.outputs().hot(dp1)->pixelHeight, 1440);
    QCOMPARE(wokenOutputs.size(), std::size_t{1});
    QCOMPARE(wokenOutputs.front(), dp1);

    // 3. Disconnecting a monitor removes it cleanly so stale wake cannot resurrect it.
    kmsState->connectors[0].connected = false;
    QVERIFY(drm->handleHotplug());
    QVERIFY(!comp.outputs().alive(dp1));
    QVERIFY(!drm->setOutputPowerMode(dp1, true));

    // 4. Headless backend (no KMS connector) preserves software black-blank fallback.
    OutputSpec headlessSpec;
    headlessSpec.name = "HEADLESS-1";
    headlessSpec.width = 640;
    headlessSpec.height = 480;
    Compositor headlessComp;
    QVERIFY(headlessComp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{headlessSpec})));
    auto headlessGuard = qScopeGuard([&]() {
        headlessComp.shutdown();
    });
    QVERIFY(!headlessComp.outputs().ids().empty());
    const OutputId hOut = headlessComp.outputs().ids().front();
    QVERIFY(!headlessComp.backend()->supportsHardwareOutputPower(hOut));
    QVERIFY(headlessComp.setOutputPowerMode(hOut, false));
    QVERIFY(!headlessComp.outputs().hot(hOut)->powerOn);
    QVERIFY(headlessComp.outputScheduler(hOut)->damagePending);
    QVERIFY(headlessComp.backend()->canPresentOutput(hOut));

    OutputFramePlan blankPlan(headlessComp.frameArena().resource());
    headlessComp.buildOutputPlan(hOut, 1, blankPlan);
    QVERIFY(blankPlan.draws.empty());
    QVERIFY(blankPlan.needsBackgroundClear);
    QCOMPARE(blankPlan.backgroundColor[0], 0.0f);
    QCOMPARE(blankPlan.backgroundColor[1], 0.0f);
    QCOMPARE(blankPlan.backgroundColor[2], 0.0f);
    QCOMPARE(blankPlan.backgroundColor[3], 1.0f);
}

void Phase8DrmTest::testKmsDpmsWaylandProtocolsAndFailureRollback_data()
{
    QTest::addColumn<bool>("configurationTurnsOff");
    QTest::newRow("the flip turns off") << false;
    QTest::newRow("a configuration turns off first") << true;
}

void Phase8DrmTest::testKmsDpmsWaylandProtocolsAndFailureRollback()
{
    QFETCH(const bool, configurationTurnsOff);
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    auto kmsState = std::make_shared<MockKmsState>();
    kmsState->connectors = {makeConnector(10, DRM_MODE_CONNECTOR_DisplayPort, 1, true, 1u << 0)};
    kmsState->crtcs = {makeCrtc(20, 0, 0, /*gammaLutSize=*/256)};
    kmsState->planes = {makePlane(30, 1u << 0, KmsPlaneType::Primary)};
    auto seatState = std::make_shared<MockSeatState>();

    DrmBackendOptions opts;
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>(seatState);
    opts.kmsOps = std::make_unique<MockKmsOps>(kmsState);

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
    auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    auto* drm = static_cast<DrmBackend*>(comp.backend());
    const OutputId dp1 = comp.outputByName("DP-1");
    QVERIFY(dp1.isValid());
    KmsOutput* const dpOut = drm->kms().findOutputById(dp1);
    QVERIFY(dpOut != nullptr);

    wl_display* const cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);

    struct ProtoState
    {
        wl_compositor* compositor = nullptr;
        wl_shm* shm = nullptr;
        wl_output* wlOutput = nullptr;
        wp_presentation* presentation = nullptr;
        zwlr_output_power_manager_v1* powerMgr = nullptr;
        ext_session_lock_manager_v1* lockMgr = nullptr;
#ifdef PHOSPHOR_HAVE_FIFO_V1
        wp_fifo_manager_v1* fifoMgr = nullptr;
#endif
        int presentedCount = 0;
        int discardedCount = 0;
        int frameCallbacksDone = 0;
        int lockLockedCount = 0;
        int lockFinishedCount = 0;
        std::vector<std::uint32_t> powerModes;
    } ps;

    wl_registry* const reg = wl_display_get_registry(cDisp);
    wl_surface* cSurf = nullptr;
    wl_shm_pool* shmPool = nullptr;
    wl_buffer* shmBuf = nullptr;
    zwlr_output_power_v1* powerObj = nullptr;
    ext_session_lock_v1* lockObj = nullptr;
    std::vector<struct wp_presentation_feedback*> feedbacks;
#ifdef PHOSPHOR_HAVE_FIFO_V1
    wp_fifo_v1* fifoObj = nullptr;
#endif
    int shmFd = -1;
    auto clientGuard = qScopeGuard([&]() {
        for (struct wp_presentation_feedback* fb : feedbacks) {
            if (fb) {
                wp_presentation_feedback_destroy(fb);
            }
        }
#ifdef PHOSPHOR_HAVE_FIFO_V1
        if (fifoObj) {
            wp_fifo_v1_destroy(fifoObj);
        }
        if (ps.fifoMgr) {
            wp_fifo_manager_v1_destroy(ps.fifoMgr);
        }
#endif
        if (lockObj) {
            ext_session_lock_v1_unlock_and_destroy(lockObj);
        }
        if (ps.lockMgr) {
            ext_session_lock_manager_v1_destroy(ps.lockMgr);
        }
        if (powerObj) {
            zwlr_output_power_v1_destroy(powerObj);
        }
        if (ps.powerMgr) {
            zwlr_output_power_manager_v1_destroy(ps.powerMgr);
        }
        if (shmBuf) {
            wl_buffer_destroy(shmBuf);
        }
        if (shmPool) {
            wl_shm_pool_destroy(shmPool);
        }
        if (shmFd >= 0) {
            ::close(shmFd);
        }
        if (cSurf) {
            wl_surface_destroy(cSurf);
        }
        if (ps.presentation) {
            wp_presentation_destroy(ps.presentation);
        }
        if (ps.wlOutput) {
            wl_output_destroy(ps.wlOutput);
        }
        if (ps.shm) {
            wl_shm_destroy(ps.shm);
        }
        if (ps.compositor) {
            wl_compositor_destroy(ps.compositor);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        wl_display_disconnect(cDisp);
    });

    static const wl_registry_listener kRegL = {
        .global =
            [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                auto* s = static_cast<ProtoState*>(data);
                if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                    s->compositor = static_cast<wl_compositor*>(
                        wl_registry_bind(r, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
                } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                    s->shm = static_cast<wl_shm*>(wl_registry_bind(r, name, &wl_shm_interface, 1));
                } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !s->wlOutput) {
                    s->wlOutput = static_cast<wl_output*>(
                        wl_registry_bind(r, name, &wl_output_interface, std::min<std::uint32_t>(ver, 4)));
                } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
                    s->presentation = static_cast<wp_presentation*>(
                        wl_registry_bind(r, name, &wp_presentation_interface, std::min<std::uint32_t>(ver, 1)));
                } else if (std::strcmp(iface, zwlr_output_power_manager_v1_interface.name) == 0) {
                    s->powerMgr = static_cast<zwlr_output_power_manager_v1*>(
                        wl_registry_bind(r, name, &zwlr_output_power_manager_v1_interface, 1));
                } else if (std::strcmp(iface, ext_session_lock_manager_v1_interface.name) == 0) {
                    s->lockMgr = static_cast<ext_session_lock_manager_v1*>(
                        wl_registry_bind(r, name, &ext_session_lock_manager_v1_interface, 1));
                }
#ifdef PHOSPHOR_HAVE_FIFO_V1
                else if (std::strcmp(iface, wp_fifo_manager_v1_interface.name) == 0) {
                    s->fifoMgr =
                        static_cast<wp_fifo_manager_v1*>(wl_registry_bind(r, name, &wp_fifo_manager_v1_interface, 1));
                }
#endif
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &ps);
    pumpWayland(comp, cDisp);
    QVERIFY(ps.compositor && ps.shm && ps.wlOutput && ps.presentation && ps.powerMgr && ps.lockMgr);

    powerObj = zwlr_output_power_manager_v1_get_output_power(ps.powerMgr, ps.wlOutput);
    static const zwlr_output_power_v1_listener kPowL = {
        .mode =
            [](void* d, zwlr_output_power_v1*, std::uint32_t m) {
                static_cast<ProtoState*>(d)->powerModes.push_back(m);
            },
        .failed = [](void*, zwlr_output_power_v1*) { },
    };
    zwlr_output_power_v1_add_listener(powerObj, &kPowL, &ps);

    cSurf = wl_compositor_create_surface(ps.compositor);
    pumpWayland(comp, cDisp);
    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId sid = comp.surfaces().ids().front();
    SurfaceHot* const sh = comp.surfaces().hot(sid);
    QVERIFY(sh != nullptr);
    sh->role = SurfaceRole::XdgToplevel;

    shmFd = ::memfd_create("phosphor-dpms-proto", MFD_CLOEXEC);
    QVERIFY(shmFd >= 0);
    QVERIFY(::ftruncate(shmFd, 16 * 16 * 4) == 0);
    shmPool = wl_shm_create_pool(ps.shm, shmFd, 16 * 16 * 4);
    shmBuf = wl_shm_pool_create_buffer(shmPool, 0, 16, 16, 16 * 4, WL_SHM_FORMAT_XRGB8888);

    static const wp_presentation_feedback_listener kFbL = {
        .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
        .presented =
            [](void* data, struct wp_presentation_feedback*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
               std::uint32_t, std::uint32_t, std::uint32_t) {
                ++static_cast<ProtoState*>(data)->presentedCount;
            },
        .discarded =
            [](void* data, struct wp_presentation_feedback*) {
                ++static_cast<ProtoState*>(data)->discardedCount;
            },
    };
    static const wl_callback_listener kFrameL = {
        .done =
            [](void* data, wl_callback* cb, std::uint32_t) {
                ++static_cast<ProtoState*>(data)->frameCallbacksDone;
                wl_callback_destroy(cb);
            },
    };
    static const ext_session_lock_v1_listener kLockL = {
        .locked =
            [](void* data, ext_session_lock_v1*) {
                ++static_cast<ProtoState*>(data)->lockLockedCount;
            },
        .finished =
            [](void* data, ext_session_lock_v1*) {
                ++static_cast<ProtoState*>(data)->lockFinishedCount;
            },
    };

    wl_surface_attach(cSurf, shmBuf, 0, 0);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();
    sh->committed.primaryOutput = dp1;
    sh->committed.activeOutputsMask = std::uint64_t{1} << comp.outputs().hot(dp1)->bitIndex;
    sh->committed.visible = true;

    OutputDamageRing::DamageList fullDmg;
    fullDmg.add(RectI{0, 0, 1920, 1080});
    DmabufExportInfo frameBuf;
    frameBuf.bufferKey = 3001;
    frameBuf.width = 1920;
    frameBuf.height = 1080;
    frameBuf.drmFormat = DRM_FORMAT_XRGB8888;
    frameBuf.modifier = DRM_FORMAT_MOD_LINEAR;
    frameBuf.planeCount = 1;
    frameBuf.planes[0] = DmabufPlane{601, 0, 1920 * 4};

    // Complete an initial frame so DP-1 has an active mode blob and no pending modeset.
    QVERIFY(drm->presentDmabufFrame(dp1, frameBuf, -1, fullDmg));
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 100'000'000ULL, 1});
    QVERIFY(drm->dispatchPageFlips());

    // 1. Deferred DPMS OFF retains pending wp_presentation_feedback until ACTIVE=0 commits,
    //    and canceling by waking before flip completion still delivers presented().
    struct wp_presentation_feedback* fbCancel = wp_presentation_feedback(ps.presentation, cSurf);
    wp_presentation_feedback_add_listener(fbCancel, &kFbL, &ps);
    feedbacks.push_back(fbCancel);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();

    frameBuf.bufferKey = 3002;
    frameBuf.planes[0].fd = 602;
    comp.commitOutputFrame(dp1, 3002, 0);
    QVERIFY(drm->presentDmabufFrame(dp1, frameBuf, -1, fullDmg));
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    pumpWayland(comp, cDisp);
    // Flip is still in flight, so feedback must not be discarded yet.
    QCOMPARE(ps.discardedCount, 0);
    QCOMPARE(ps.presentedCount, 0);

    // Wake before the flip finishes. Canceling deferred power-off lets the flip deliver presented().
    QVERIFY(comp.setOutputPowerMode(dp1, true));
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 116'000'000ULL, 2});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);
    QCOMPARE(ps.presentedCount, 1);
    QCOMPARE(ps.discardedCount, 0);

    // 2. Failed deferred ACTIVE=0 commit rolls back powerOn to true, notifies MODE_ON, and
    //    delivers presented() for the completed flip instead of stranding feedbacks.
    struct wp_presentation_feedback* fbFail = wp_presentation_feedback(ps.presentation, cSurf);
    wp_presentation_feedback_add_listener(fbFail, &kFbL, &ps);
    feedbacks.push_back(fbFail);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();

    frameBuf.bufferKey = 3003;
    frameBuf.planes[0].fd = 603;
    comp.commitOutputFrame(dp1, 3003, 0);
    QVERIFY(drm->presentDmabufFrame(dp1, frameBuf, -1, fullDmg));
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    pumpWayland(comp, cDisp);
    QVERIFY(!ps.powerModes.empty());
    QCOMPARE(ps.powerModes.back(), static_cast<std::uint32_t>(ZWLR_OUTPUT_POWER_V1_MODE_OFF));

    kmsState->failCommit = true;
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 132'000'000ULL, 3});
    QVERIFY(drm->dispatchPageFlips());
    kmsState->failCommit = false;
    pumpWayland(comp, cDisp);
    QVERIFY(dpOut->powerOn);
    QVERIFY(comp.outputs().hot(dp1)->powerOn);
    QCOMPARE(ps.powerModes.back(), static_cast<std::uint32_t>(ZWLR_OUTPUT_POWER_V1_MODE_ON));
    QCOMPARE(ps.presentedCount, 2);
    QCOMPARE(ps.discardedCount, 0);

    // 3. Successful deferred ACTIVE=0 discards pending flip feedback only when ACTIVE=0 commits.
    struct wp_presentation_feedback* fbDeferredOff = wp_presentation_feedback(ps.presentation, cSurf);
    wp_presentation_feedback_add_listener(fbDeferredOff, &kFbL, &ps);
    feedbacks.push_back(fbDeferredOff);
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();

    frameBuf.bufferKey = 3004;
    frameBuf.planes[0].fd = 604;
    comp.commitOutputFrame(dp1, 3004, 0);
    QVERIFY(drm->presentDmabufFrame(dp1, frameBuf, -1, fullDmg));
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    pumpWayland(comp, cDisp);
    QCOMPARE(ps.discardedCount, 0);

    if (configurationTurnsOff) {
        OutputConfigProposal unchanged;
        unchanged.output = dp1;
        unchanged.enabled = true;
        QVERIFY(drm->applyOutputConfiguration({unchanged}, /*commit=*/true));
        QVERIFY(!dpOut->pendingPowerOff);
    }
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 148'000'000ULL, 4});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);
    QVERIFY(!dpOut->powerOn);
    QCOMPARE(ps.discardedCount, 1);

    // 4. While DP-1 is hardware DPMS-off, verify session lock, feedback discard, and barriers.
    //    A fresh ext_session_lock_surface_v1 committed while sleeping also discards feedback.
    lockObj = ext_session_lock_manager_v1_lock(ps.lockMgr);
    ext_session_lock_v1_add_listener(lockObj, &kLockL, &ps);
    pumpWayland(comp, cDisp);
    QCOMPARE(ps.lockLockedCount, 1);
    QCOMPARE(ps.lockFinishedCount, 0);

    wl_surface* const lockSurf = wl_compositor_create_surface(ps.compositor);
    QVERIFY(lockSurf != nullptr);
    ext_session_lock_surface_v1* const lockSurface =
        ext_session_lock_v1_get_lock_surface(lockObj, lockSurf, ps.wlOutput);
    QVERIFY(lockSurface != nullptr);
    struct LockSurfaceState
    {
        std::uint32_t serial = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    } ls;
    static const ext_session_lock_surface_v1_listener kLockSurfL = {
        .configure =
            [](void* data, ext_session_lock_surface_v1*, std::uint32_t serial, std::uint32_t width,
               std::uint32_t height) {
                auto* st = static_cast<LockSurfaceState*>(data);
                st->serial = serial;
                st->width = width;
                st->height = height;
            },
    };
    ext_session_lock_surface_v1_add_listener(lockSurface, &kLockSurfL, &ls);
    pumpWayland(comp, cDisp);
    QVERIFY(ls.serial != 0);
    QCOMPARE(ls.width, 1920u);
    QCOMPARE(ls.height, 1080u);

    const int lockShmFd = ::memfd_create("phosphor-lock-dpms", MFD_CLOEXEC);
    QVERIFY(lockShmFd >= 0);
    const std::size_t lockBytes = static_cast<std::size_t>(ls.width) * ls.height * 4u;
    QVERIFY(::ftruncate(lockShmFd, static_cast<off_t>(lockBytes)) == 0);
    wl_shm_pool* const lockPool = wl_shm_create_pool(ps.shm, lockShmFd, static_cast<std::int32_t>(lockBytes));
    wl_buffer* const lockBuf = wl_shm_pool_create_buffer(
        lockPool, 0, static_cast<std::int32_t>(ls.width), static_cast<std::int32_t>(ls.height),
        static_cast<std::int32_t>(ls.width * 4u), WL_SHM_FORMAT_XRGB8888);
    ext_session_lock_surface_v1_ack_configure(lockSurface, ls.serial);
    struct wp_presentation_feedback* fbNewLockSurf = wp_presentation_feedback(ps.presentation, lockSurf);
    wp_presentation_feedback_add_listener(fbNewLockSurf, &kFbL, &ps);
    feedbacks.push_back(fbNewLockSurf);
    wl_surface_attach(lockSurf, lockBuf, 0, 0);
    wl_surface_commit(lockSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();
    pumpWayland(comp, cDisp);
    QCOMPARE(ps.discardedCount, 2);

    ext_session_lock_surface_v1_destroy(lockSurface);
    wl_buffer_destroy(lockBuf);
    wl_shm_pool_destroy(lockPool);
    ::close(lockShmFd);
    wl_surface_destroy(lockSurf);
    ext_session_lock_v1_unlock_and_destroy(lockObj);
    lockObj = nullptr;
    pumpWayland(comp, cDisp);

    wl_callback* throttledCb = wl_surface_frame(cSurf);
    wl_callback_add_listener(throttledCb, &kFrameL, &ps);
    struct wp_presentation_feedback* fbWhileOff = wp_presentation_feedback(ps.presentation, cSurf);
    wp_presentation_feedback_add_listener(fbWhileOff, &kFbL, &ps);
    feedbacks.push_back(fbWhileOff);
#ifdef PHOSPHOR_HAVE_FIFO_V1
    QVERIFY(ps.fifoMgr != nullptr);
    fifoObj = wp_fifo_manager_v1_get_fifo(ps.fifoMgr, cSurf);
    QVERIFY(fifoObj != nullptr);
    wp_fifo_v1_set_barrier(fifoObj);
#endif
    wl_surface_commit(cSurf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();
#ifdef PHOSPHOR_HAVE_FIFO_V1
    QVERIFY(sh->committed.fifoBarrierActive);
#endif
    comp.finishFrame(200);
    pumpWayland(comp, cDisp);
    QCOMPARE(ps.frameCallbacksDone, 0);
    QCOMPARE(ps.discardedCount, 3);
#ifdef PHOSPHOR_HAVE_FIFO_V1
    QVERIFY(!sh->committed.fifoBarrierActive);
#endif

    // 5. Gamma LUT set immediately after wake (before first wake frame) queues into
    //    pendingGammaOnResume and applies atomically with the wake modeset frame.
    QVERIFY(comp.setOutputPowerMode(dp1, true));
    QVERIFY(dpOut->fullModesetRequired);
    QCOMPARE(dpOut->currentFbId, 0u);
    kmsState->atomicCalls.clear();
    const std::vector<std::uint16_t> wakeLut(256, 40000u);
    QVERIFY(comp.setOutputGammaLut(dp1, wakeLut, wakeLut, wakeLut));
    QVERIFY(kmsState->atomicCalls.empty());
    QVERIFY(dpOut->hasPendingGammaOnResume);

    frameBuf.bufferKey = 3005;
    frameBuf.planes[0].fd = 605;
    QVERIFY(drm->presentDmabufFrame(dp1, frameBuf, -1, fullDmg));
    bool sawGammaOnWakeModeset = false;
    for (const AtomicPropUpdate& u : kmsState->atomicCalls.back().updates) {
        if (u.objectId == 20 && u.propId == 2003 && u.value != 0) {
            sawGammaOnWakeModeset = true;
        }
    }
    QVERIFY(sawGammaOnWakeModeset);
    QVERIFY(!dpOut->hasPendingGammaOnResume);

    // Completing the wake flip releases the throttled wl_surface.frame callback.
    kmsState->pendingFlips.push_back(KmsPageFlipEvent{20, 220'000'000ULL, 5});
    QVERIFY(drm->dispatchPageFlips());
    pumpWayland(comp, cDisp);
    QCOMPARE(ps.frameCallbacksDone, 1);
}

void Phase8DrmTest::testLiveVkmsAtomicScanoutAndWriteback()
{
    const QByteArray devPath = qgetenv("PHOSPHOR_VKMS_DEVICE");
    if (devPath.isEmpty()) {
        QSKIP("PHOSPHOR_VKMS_DEVICE is not set (run via scripts/vkms/run-vkms-writeback.sh)");
    }

    const int drmFd = ::open(devPath.constData(), O_RDWR | O_CLOEXEC);
    QVERIFY2(drmFd >= 0,
             qPrintable(QStringLiteral("Failed to open PHOSPHOR_VKMS_DEVICE (%1): %2")
                            .arg(QString::fromLocal8Bit(devPath), QString::fromLocal8Bit(std::strerror(errno)))));
    auto fdGuard = qScopeGuard([&]() {
        ::close(drmFd);
    });

    KmsDevice kms(createRealKmsOps());
    QVERIFY2(kms.init(drmFd), "KmsDevice initialization failed on PHOSPHOR_VKMS_DEVICE (DRM master required)");
    auto kmsGuard = qScopeGuard([&]() {
        kms.shutdown();
    });

    QVERIFY(!kms.outputs().empty());
    const KmsOutput& firstOut = kms.outputs().front();
    const OutputId oid = OutputId::pack(1, 1);
    kms.bindOutputId(firstOut.connectorId, oid);
    QVERIFY2(kms.hasWritebackConnector(oid),
             "vkms device has no compatible DRM writeback connector (load vkms with enable_writeback=1)");

    const std::int32_t w = firstOut.currentMode.width;
    const std::int32_t h = firstOut.currentMode.height;
    QVERIFY(w > 0 && h > 0);

    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0u);
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        rgba[i + 0] = 0x30;
        rgba[i + 1] = 0x90;
        rgba[i + 2] = 0xD0;
        rgba[i + 3] = 0xFF;
    }
    QVERIFY(kms.presentShmFrame(oid, rgba.data(), w, h, w * 4, {}));

    // Wait for kernel vkms page flip completion before requesting writeback capture.
    std::vector<KmsPageFlipEvent> flips;
    for (int attempt = 0; attempt < 100 && flips.empty(); ++attempt) {
        struct pollfd pfd{};
        pfd.fd = drmFd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 20) > 0) {
            QVERIFY(kms.drainPageFlips(flips));
        }
    }
    QVERIFY(!flips.empty());

    std::vector<std::uint8_t> captured;
    std::int32_t capW = 0;
    std::int32_t capH = 0;
    QVERIFY(kms.captureWritebackFrame(oid, captured, capW, capH, 4000));
    QCOMPARE(capW, w);
    QCOMPARE(capH, h);
    QCOMPARE(captured.size(), static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);

    const std::size_t center =
        (static_cast<std::size_t>(h / 2) * static_cast<std::size_t>(w) + static_cast<std::size_t>(w / 2)) * 4u;
    QCOMPARE(captured[center + 0], std::uint8_t{0xD0});
    QCOMPARE(captured[center + 1], std::uint8_t{0x90});
    QCOMPARE(captured[center + 2], std::uint8_t{0x30});
}

QTEST_GUILESS_MAIN(Phase8DrmTest)
#include "test_phase8_drm.moc"
