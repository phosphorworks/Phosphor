// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/IBackend.h>
#include <backend/drm/DrmBackend.h>
#include <backend/drm/KmsDevice.h>
#include <backend/drm/KmsHelpers.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "ext-session-lock-v1-client-protocol.h"

#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>
#include <QtTest/QtTest>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Phosphor;

namespace {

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
    c.make = "PHW";
    c.model = "MultiGpuMon";
    c.serial = "MG-" + std::to_string(id);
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

KmsCrtcInfo makeCrtc(std::uint32_t id, std::uint32_t pipeIndex)
{
    KmsCrtcInfo c;
    c.crtcId = id;
    c.pipeIndex = pipeIndex;
    c.active = false;
    c.gammaLutSize = 256;
    c.props.active = 2001;
    c.props.modeId = 2002;
    c.props.gammaLut = 2003;
    c.props.gammaLutSize = 2004;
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
    return p;
}

struct RecordedAtomicCall
{
    std::vector<AtomicPropUpdate> updates;
    std::uint32_t flags = 0;
};

struct MockKmsState
{
    std::vector<KmsConnectorInfo> connectors;
    std::vector<KmsCrtcInfo> crtcs;
    std::vector<KmsPlaneInfo> planes;

    std::uint32_t nextBlobId = 100;
    std::uint32_t nextFbId = 500;
    std::uint32_t nextDumbHandle = 900;
    std::uint32_t nextAutoHandle = 700;
    std::unordered_map<int, std::uint32_t> primeFdHandles;

    std::unordered_set<std::uint32_t> liveBlobs;
    std::unordered_set<std::uint32_t> liveFbs;
    std::vector<RecordedAtomicCall> atomicCalls;
    std::vector<KmsPageFlipEvent> pendingFlips;

    bool rejectAllTestOnly = false;
    bool failCommit = false;
    /// The commits that still succeed before each later one fails. Negative means no limit.
    int commitsBeforeFailure = -1;
    bool failHandleEvents = false;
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
        outTimestampMonotonic = true;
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

    // This mock does not keep the routing.
    std::uint32_t connectorCrtc(int /*drmFd*/, const KmsConnectorInfo& /*connector*/) override
    {
        return 0;
    }

    std::uint32_t planeCrtc(int /*drmFd*/, std::uint32_t /*planeId*/) override
    {
        return 0;
    }

    bool createPropertyBlob(int /*drmFd*/, const void* /*data*/, std::size_t /*length*/,
                            std::uint32_t& outBlobId) override
    {
        outBlobId = m_state->nextBlobId++;
        m_state->liveBlobs.insert(outBlobId);
        return true;
    }

    bool destroyPropertyBlob(int /*drmFd*/, std::uint32_t blobId) override
    {
        m_state->liveBlobs.erase(blobId);
        return true;
    }

    int atomicCommit(int /*drmFd*/, std::span<const AtomicPropUpdate> updates, std::uint32_t flags,
                     void* /*userData*/) override
    {
        RecordedAtomicCall rec;
        rec.updates.assign(updates.begin(), updates.end());
        rec.flags = flags;
        m_state->atomicCalls.push_back(std::move(rec));

        const bool isTest = (flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
        if (isTest && m_state->rejectAllTestOnly) {
            return -EINVAL;
        }
        if (!isTest && m_state->failCommit) {
            return -EBUSY;
        }
        if (!isTest && m_state->commitsBeforeFailure >= 0 && m_state->commitsBeforeFailure-- == 0) {
            m_state->commitsBeforeFailure = 0;
            return -EBUSY;
        }
        return 0;
    }

    bool primeFdToHandle(int /*drmFd*/, int dmabufFd, std::uint32_t& outHandle) override
    {
        if (auto it = m_state->primeFdHandles.find(dmabufFd); it != m_state->primeFdHandles.end()) {
            outHandle = it->second;
            return true;
        }
        outHandle = m_state->nextAutoHandle++;
        m_state->primeFdHandles[dmabufFd] = outHandle;
        return true;
    }

    bool closeBufferHandle(int /*drmFd*/, std::uint32_t /*handle*/) override
    {
        return true;
    }

    bool addFb2(int /*drmFd*/, std::uint32_t /*w*/, std::uint32_t /*h*/, std::uint32_t /*drmFormat*/,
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

    bool createDumbBuffer(int /*drmFd*/, std::uint32_t w, std::uint32_t h, std::uint32_t /*drmFormat*/,
                          KmsDumbBuffer& outBuffer) override
    {
        outBuffer.handle = m_state->nextDumbHandle++;
        outBuffer.width = w;
        outBuffer.height = h;
        outBuffer.pitch = w * 4;
        outBuffer.size = static_cast<std::uint64_t>(outBuffer.pitch) * h;
        outBuffer.fbId = m_state->nextFbId++;
        m_state->liveFbs.insert(outBuffer.fbId);
        return true;
    }

    void destroyDumbBuffer(int /*drmFd*/, KmsDumbBuffer& buffer) override
    {
        if (buffer.fbId != 0) {
            m_state->liveFbs.erase(buffer.fbId);
        }
        buffer = KmsDumbBuffer{};
    }

    bool handleDrmEvents(int drmFd, std::vector<KmsPageFlipEvent>& outEvents) override
    {
        if (drmFd >= 0) {
            std::uint64_t val = 0;
            (void)::read(drmFd, &val, sizeof(val));
        }
        if (m_state->failHandleEvents) {
            return false;
        }
        outEvents = std::move(m_state->pendingFlips);
        m_state->pendingFlips.clear();
        return true;
    }

private:
    std::shared_ptr<MockKmsState> m_state;
};

class MockSeatOps final : public ISeatOps
{
public:
    MockSeatOps()
    {
        m_eventFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }

    ~MockSeatOps() override
    {
        if (m_eventFd >= 0) {
            ::close(m_eventFd);
            m_eventFd = -1;
        }
    }

    bool open(const SeatSessionCallbacks& callbacks) override
    {
        m_callbacks = callbacks;
        if (m_callbacks.onEnableSeat) {
            m_callbacks.onEnableSeat(m_callbacks.userData);
        }
        return true;
    }

    void close() override
    {
    }

    int fd() const noexcept override
    {
        return m_eventFd;
    }

    std::string seatName() const override
    {
        return "seat0";
    }

    bool dispatch(int /*timeoutMs*/) override
    {
        std::uint64_t val = 0;
        if (m_eventFd >= 0) {
            (void)::read(m_eventFd, &val, sizeof(val));
        }
        return true;
    }

    int openDevice(const char* /*path*/, int& outFd) override
    {
        const int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (efd < 0) {
            return -1;
        }
        const int id = m_nextDeviceId++;
        m_openDeviceIds.insert(id);
        outFd = efd;
        return id;
    }

    bool closeDevice(int deviceId) override
    {
        return m_openDeviceIds.erase(deviceId) > 0;
    }

    bool acknowledgeDisable() override
    {
        return true;
    }

    bool switchSession(int /*vt*/) override
    {
        return true;
    }

    void triggerDisable()
    {
        if (m_callbacks.onDisableSeat) {
            m_callbacks.onDisableSeat(m_callbacks.userData);
        }
    }

    void triggerEnable()
    {
        if (m_callbacks.onEnableSeat) {
            m_callbacks.onEnableSeat(m_callbacks.userData);
        }
    }

private:
    int m_eventFd = -1;
    int m_nextDeviceId = 1;
    std::unordered_set<int> m_openDeviceIds;
    SeatSessionCallbacks m_callbacks{};
};

/// Minimal mock IBackend exposing one primary-GPU output and one secondary-GPU output
/// so Renderer's full Vulkan two-GpuDevice linear-copy and scanout-blit pipeline runs in CTest.
class MockMultiGpuBackend final : public IBackend
{
public:
    struct OutputCfg
    {
        std::string name;
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t width = 160;
        std::int32_t height = 120;
        dev_t drmDevId = 0;
        bool secondary = false;
        std::vector<DrmFormatModifier> formats;
    };

    explicit MockMultiGpuBackend(std::vector<OutputCfg> cfgs)
        : m_cfgs(std::move(cfgs))
    {
    }

    ~MockMultiGpuBackend() override
    {
        m_outputs.clear();
        m_outputOrder.clear();
        m_compositor = nullptr;
    }

    bool start(Compositor& compositor) override
    {
        m_compositor = &compositor;
        for (const OutputCfg& cfg : m_cfgs) {
            OutputSpec spec;
            spec.name = cfg.name;
            spec.x = cfg.x;
            spec.y = cfg.y;
            spec.width = cfg.width;
            spec.height = cfg.height;
            spec.scale = 1.0;
            spec.refreshMilliHz = 60000;
            spec.make = "PHW";
            spec.model = cfg.secondary ? "SecondaryGpu" : "PrimaryGpu";
            spec.serial = cfg.name;

            const OutputId id = compositor.addOutput(spec);
            if (!id.isValid()) {
                return false;
            }
            OutputRecord rec;
            rec.id = id;
            rec.cfg = cfg;
            m_outputs[id] = std::move(rec);
            m_outputOrder.push_back(id);
        }
        return true;
    }

    void stop(Compositor& /*compositor*/) override
    {
        m_outputs.clear();
        m_outputOrder.clear();
        m_compositor = nullptr;
    }

    int eventFd() const noexcept override
    {
        return -1;
    }

    bool dispatchEvents() override
    {
        return true;
    }

    std::string_view name() const noexcept override
    {
        return "mock-multigpu";
    }

    bool supportsDmabufPresent() const noexcept override
    {
        return true;
    }

    std::vector<DrmFormatModifier> preferredDmabufFormats(OutputId outputId) const override
    {
        if (auto it = m_outputs.find(outputId); it != m_outputs.end()) {
            return it->second.cfg.formats;
        }
        return {};
    }

    bool presentDmabufFrame(OutputId outputId, const DmabufExportInfo& info, int renderDoneSyncFd,
                            const OutputDamageRing::DamageList& /*damagePx*/, bool /*allowAsync*/) override
    {
        if (renderDoneSyncFd >= 0) {
            (void)waitSyncFile(renderDoneSyncFd, 1000);
            ::close(renderDoneSyncFd);
        }
        auto it = m_outputs.find(outputId);
        if (it == m_outputs.end()) {
            return false;
        }
        it->second.presentedCount++;
        it->second.lastPresented = info;
        it->second.presentedKeys.push_back(info.bufferKey);
        return true;
    }

    bool isDmabufBufferBusy(OutputId /*outputId*/, std::uint64_t /*bufferKey*/) const noexcept override
    {
        return buffersBusy;
    }

    bool buffersBusy = false;

    bool supportsHardwareOutputPower(OutputId /*outputId*/) const noexcept override
    {
        return true;
    }

    void retireDmabufBuffer(OutputId outputId, std::uint64_t bufferKey) override
    {
        if (auto it = m_outputs.find(outputId); it != m_outputs.end()) {
            it->second.retiredKeys.push_back(bufferKey);
        }
    }

    dev_t outputDrmDeviceId(OutputId outputId) const noexcept override
    {
        if (auto it = m_outputs.find(outputId); it != m_outputs.end()) {
            return it->second.cfg.drmDevId;
        }
        return 0;
    }

    bool isSecondaryGpuOutput(OutputId outputId) const noexcept override
    {
        if (auto it = m_outputs.find(outputId); it != m_outputs.end()) {
            return it->second.cfg.secondary;
        }
        return false;
    }

    struct OutputRecord
    {
        OutputId id;
        OutputCfg cfg;
        std::uint64_t presentedCount = 0;
        DmabufExportInfo lastPresented{};
        std::vector<std::uint64_t> presentedKeys;
        std::vector<std::uint64_t> retiredKeys;
    };

    const OutputRecord* record(OutputId id) const noexcept
    {
        auto it = m_outputs.find(id);
        return it == m_outputs.end() ? nullptr : &it->second;
    }

    const std::vector<OutputId>& outputOrder() const noexcept
    {
        return m_outputOrder;
    }

    bool resizeOutput(OutputId id, std::int32_t newW, std::int32_t newH)
    {
        auto it = m_outputs.find(id);
        if (it == m_outputs.end() || !m_compositor) {
            return false;
        }
        it->second.cfg.width = newW;
        it->second.cfg.height = newH;
        return m_compositor->resizeOutput(id, newW, newH, 1.0);
    }

private:
    Compositor* m_compositor = nullptr;
    std::vector<OutputCfg> m_cfgs;
    std::unordered_map<OutputId, OutputRecord> m_outputs;
    std::vector<OutputId> m_outputOrder;
};

[[nodiscard]] bool initVulkanWithFallback(GpuDevice& dev)
{
    if (dev.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/false)) {
        if (dev.canExportDmabuf() && dev.canImportDmabuf()) {
            return true;
        }
    }
    return dev.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true) && dev.canExportDmabuf()
        && dev.canImportDmabuf();
}

void verifyPixelNear(const QImage& img, int x, int y, int expR, int expG, int expB, int tol = 4)
{
    QVERIFY2(x >= 0 && x < img.width() && y >= 0 && y < img.height(), "Sample coordinates out of bounds");
    const QColor c = img.pixelColor(x, y);
    QVERIFY2(std::abs(c.red() - expR) <= tol && std::abs(c.green() - expG) <= tol && std::abs(c.blue() - expB) <= tol,
             qPrintable(QStringLiteral("Pixel (%1,%2) got (%3,%4,%5) expected (%6,%7,%8)")
                            .arg(x)
                            .arg(y)
                            .arg(c.red())
                            .arg(c.green())
                            .arg(c.blue())
                            .arg(expR)
                            .arg(expG)
                            .arg(expB)));
}

} // namespace

class TestPhase13eMultiGpu : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testMultiCardDrmBackendLifecycleAndRouting()
    {
        ScopedTestEnv env;
        QVERIFY(env.isValid());

        auto primaryState = std::make_shared<MockKmsState>();
        primaryState->crtcs.push_back(makeCrtc(10, 0));
        primaryState->planes.push_back(makePlane(20, 1u << 0, KmsPlaneType::Primary));
        primaryState->planes.push_back(makePlane(21, 1u << 0, KmsPlaneType::Overlay));
        primaryState->planes.push_back(makePlane(22, 1u << 0, KmsPlaneType::Cursor));
        primaryState->connectors.push_back(makeConnector(30, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 0));

        auto secondaryState = std::make_shared<MockKmsState>();
        secondaryState->crtcs.push_back(makeCrtc(110, 0));
        secondaryState->crtcs.push_back(makeCrtc(111, 1));
        secondaryState->planes.push_back(makePlane(120, 1u << 0, KmsPlaneType::Primary));
        secondaryState->planes.push_back(makePlane(121, 1u << 0, KmsPlaneType::Overlay));
        secondaryState->planes.push_back(makePlane(122, 1u << 1, KmsPlaneType::Primary));
        secondaryState->connectors.push_back(makeConnector(130, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 0));
        secondaryState->connectors.push_back(makeConnector(131, DRM_MODE_CONNECTOR_DisplayPort, 1, false, 1u << 1));

        auto seatOwned = std::make_unique<MockSeatOps>();
        MockSeatOps* const seatRaw = seatOwned.get();

        const dev_t primaryDevId = makedev(226, 0);
        const dev_t secondaryDevId = makedev(226, 1);

        DrmBackendOptions opts;
        opts.preferredCardPath = "/dev/dri/card0";
        opts.primaryDrmDeviceIdOverride = primaryDevId;
        opts.seatOps = std::move(seatOwned);
        opts.kmsOps = std::make_unique<MockKmsOps>(primaryState);
        opts.enableLibinput = false;
        opts.enableUdev = false;
        opts.discoverSecondaryCards = false;

        SecondaryCardConfig secCfg;
        secCfg.cardPath = "/dev/dri/card1";
        secCfg.overrideDrmDeviceId = secondaryDevId;
        secCfg.kmsOps = std::make_unique<MockKmsOps>(secondaryState);
        opts.secondaryCards.push_back(std::move(secCfg));

        auto drmOwned = std::make_unique<DrmBackend>(std::move(opts));
        DrmBackend* const drm = drmOwned.get();

        Compositor comp;
        QVERIFY(comp.init(std::move(drmOwned)));
        QCOMPARE(drm->secondaryGpuCount(), std::size_t{1});
        QCOMPARE(comp.outputs().ids().size(), std::size_t{2});

        OutputId primaryOut;
        OutputId secondaryOut;
        std::string primaryName;
        std::string secondaryName;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold& oc) {
            if (drm->isSecondaryGpuOutput(id)) {
                secondaryOut = id;
                secondaryName = oc.name;
            } else {
                primaryOut = id;
                primaryName = oc.name;
            }
        });

        QVERIFY(primaryOut.isValid());
        QVERIFY(secondaryOut.isValid());
        QCOMPARE(primaryName, std::string("HDMI-A-1"));
        // Colliding connector name on secondary card is disambiguated with card label.
        QCOMPARE(secondaryName, std::string("card1-HDMI-A-1"));
        QCOMPARE(drm->outputDrmDeviceId(primaryOut), primaryDevId);
        QCOMPARE(drm->outputDrmDeviceId(secondaryOut), secondaryDevId);

        // Direct scanout and overlay planes stay enabled on primary and disabled on secondary.
        QVERIFY(drm->supportsDirectScanout(primaryOut));
        QVERIFY(!drm->supportsDirectScanout(secondaryOut));
        QVERIFY(drm->supportsOverlayPlanes(primaryOut));
        QVERIFY(!drm->supportsOverlayPlanes(secondaryOut));

        DmabufExportInfo dummyExport{};
        dummyExport.bufferKey = 1;
        dummyExport.width = 1920;
        dummyExport.height = 1080;
        dummyExport.drmFormat = DRM_FORMAT_XRGB8888;
        dummyExport.modifier = DRM_FORMAT_MOD_LINEAR;
        dummyExport.planeCount = 1;
        dummyExport.planes[0].fd = 42;
        dummyExport.planes[0].stride = 1920 * 4;
        OverlayPlaneBuffer ovBuf{};
        ovBuf.dmabuf = dummyExport;
        ovBuf.crtcW = 1920;
        ovBuf.crtcH = 1080;
        ovBuf.srcW16 = 1920u << 16;
        ovBuf.srcH16 = 1080u << 16;
        QVERIFY(!drm->stageOverlayPlane(secondaryOut, ovBuf, -1));

        // Presenting frames routes each output to its own KMS card and completes flips independently.
        const std::size_t primCallsBefore = primaryState->atomicCalls.size();
        const std::size_t secCallsBefore = secondaryState->atomicCalls.size();
        DmabufExportInfo primFrame = dummyExport;
        primFrame.bufferKey = 101;
        DmabufExportInfo secFrame = dummyExport;
        secFrame.bufferKey = 201;
        QVERIFY(drm->presentDmabufFrame(primaryOut, primFrame, -1, {}));
        QVERIFY(drm->presentDmabufFrame(secondaryOut, secFrame, -1, {}));
        QVERIFY(primaryState->atomicCalls.size() > primCallsBefore);
        QVERIFY(secondaryState->atomicCalls.size() > secCallsBefore);
        QVERIFY(!drm->canPresentOutput(primaryOut));
        QVERIFY(!drm->canPresentOutput(secondaryOut));

        // Signal page flip completion on both cards through epoll.
        primaryState->pendingFlips.push_back(KmsPageFlipEvent{10, 100, 0, 1});
        secondaryState->pendingFlips.push_back(KmsPageFlipEvent{110, 100, 1000, 1});
        const std::uint64_t one = 1;
        QCOMPARE(::write(drm->kms().drmFd(), &one, sizeof(one)), static_cast<ssize_t>(sizeof(one)));
        QVERIFY(drm->secondaryKms(0) != nullptr);
        QCOMPARE(::write(drm->secondaryKms(0)->drmFd(), &one, sizeof(one)), static_cast<ssize_t>(sizeof(one)));
        QVERIFY(drm->dispatchEvents());
        QVERIFY(drm->canPresentOutput(primaryOut));
        QVERIFY(drm->canPresentOutput(secondaryOut));

        // A failed secondary TEST_ONLY in applyOutputConfiguration must not commit primary.
        secondaryState->rejectAllTestOnly = true;
        OutputConfigProposal cfgPrim;
        cfgPrim.output = primaryOut;
        cfgPrim.enabled = true;
        cfgPrim.hasMode = true;
        cfgPrim.width = 1280;
        cfgPrim.height = 720;
        cfgPrim.refreshMilliHz = 60000;
        cfgPrim.hasPosition = true;
        cfgPrim.x = 0;
        cfgPrim.y = 0;

        OutputConfigProposal cfgSec;
        cfgSec.output = secondaryOut;
        cfgSec.enabled = true;
        cfgSec.hasMode = true;
        cfgSec.width = 1280;
        cfgSec.height = 720;
        cfgSec.refreshMilliHz = 60000;
        cfgSec.hasPosition = true;
        cfgSec.x = 1280;
        cfgSec.y = 0;

        const std::size_t primCallsBeforeReject = primaryState->atomicCalls.size();
        const std::vector<OutputConfigProposal> bothConfigs{cfgPrim, cfgSec};
        QVERIFY(!drm->applyOutputConfiguration(bothConfigs, /*commit=*/true));
        const KmsOutput* const primKmsOut = drm->kms().findOutputById(primaryOut);
        const KmsOutput* const secKmsOut = drm->secondaryKms(0)->findOutputById(secondaryOut);
        QVERIFY(primKmsOut != nullptr && secKmsOut != nullptr);
        QCOMPARE(primKmsOut->currentMode.width, 1920);
        QCOMPARE(secKmsOut->currentMode.width, 1920);
        for (std::size_t idx = primCallsBeforeReject; idx < primaryState->atomicCalls.size(); ++idx) {
            QVERIFY((primaryState->atomicCalls[idx].flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0u);
        }

        // Unknown OutputId proposals must be rejected rather than silently ignored.
        OutputConfigProposal unknownProp = cfgPrim;
        unknownProp.output = OutputId{(std::uint64_t{99} << 32) | 99u};
        QVERIFY(!drm->applyOutputConfiguration({cfgPrim, unknownProp}, /*commit=*/true));

        // Once secondary TEST_ONLY passes, both cards commit cleanly.
        secondaryState->rejectAllTestOnly = false;
        QVERIFY(drm->applyOutputConfiguration(bothConfigs, /*commit=*/true));
        QCOMPARE(drm->kms().findOutputById(primaryOut)->currentMode.width, 1280);
        QCOMPARE(drm->secondaryKms(0)->findOutputById(secondaryOut)->currentMode.width, 1280);

        // Hotplug connect + disconnect on secondary card adds and removes a secondary output.
        secondaryState->connectors[1].connected = true;
        drm->handleHotplug();
        QCOMPARE(comp.outputs().ids().size(), std::size_t{3});
        OutputId hotpluggedOut;
        std::string hotpluggedName;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold& oc) {
            if (id != primaryOut && id != secondaryOut) {
                hotpluggedOut = id;
                hotpluggedName = oc.name;
            }
        });
        QVERIFY(hotpluggedOut.isValid());
        QVERIFY(drm->isSecondaryGpuOutput(hotpluggedOut));
        QCOMPARE(drm->outputDrmDeviceId(hotpluggedOut), secondaryDevId);
        // Secondary card outputs always carry the card label prefix regardless of plug order.
        QCOMPARE(hotpluggedName, std::string("card1-DP-1"));

        secondaryState->connectors[1].connected = false;
        drm->handleHotplug();
        QCOMPARE(comp.outputs().ids().size(), std::size_t{2});
        QVERIFY(comp.outputs().hot(hotpluggedOut) == nullptr);

        // VT switch disables both cards, and resume marks modeset needed on both cards for next present.
        seatRaw->triggerDisable();
        QVERIFY(!drm->canPresentOutput(primaryOut));
        QVERIFY(!drm->canPresentOutput(secondaryOut));
        const std::size_t primPreResume = primaryState->atomicCalls.size();
        const std::size_t secPreResume = secondaryState->atomicCalls.size();
        seatRaw->triggerEnable();
        QVERIFY(drm->canPresentOutput(primaryOut));
        QVERIFY(drm->canPresentOutput(secondaryOut));

        DmabufExportInfo resumePrim = dummyExport;
        resumePrim.bufferKey = 102;
        resumePrim.width = 1280;
        resumePrim.height = 720;
        resumePrim.planes[0].stride = 1280 * 4;
        DmabufExportInfo resumeSec = resumePrim;
        resumeSec.bufferKey = 202;
        QVERIFY(drm->presentDmabufFrame(primaryOut, resumePrim, -1, {}));
        QVERIFY(drm->presentDmabufFrame(secondaryOut, resumeSec, -1, {}));
        QVERIFY(primaryState->atomicCalls.size() > primPreResume);
        QVERIFY(secondaryState->atomicCalls.size() > secPreResume);
        QVERIFY((primaryState->atomicCalls.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
        QVERIFY((secondaryState->atomicCalls.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);

        // Losing a secondary DRM card detaches that card without failing dispatchEvents() or primary outputs.
        // XWayland hears once of both outputs that the card takes with it.
        secondaryState->connectors[1].connected = true;
        drm->handleHotplug();
        QCOMPARE(comp.outputs().ids().size(), std::size_t{3});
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
        secondaryState->failHandleEvents = true;
        QCOMPARE(::write(drm->secondaryKms(0)->drmFd(), &one, sizeof(one)), static_cast<ssize_t>(sizeof(one)));
        QVERIFY(drm->dispatchEvents());
        QCOMPARE(xwaylandReports, 1);
        QCOMPARE(drm->secondaryGpuCount(), std::size_t{0});
        QCOMPARE(comp.outputs().ids().size(), std::size_t{1});
        QVERIFY(comp.outputs().hot(primaryOut) != nullptr);
        QVERIFY(comp.outputs().hot(secondaryOut) == nullptr);
    }

    void testFailedCommitPutsTheOtherCardBack_data()
    {
        QTest::addColumn<bool>("turnOff");
        QTest::addColumn<bool>("restoreWorks");
        QTest::newRow("off, put back") << true << true;
        QTest::newRow("off, stays off") << true << false;
        QTest::newRow("mode, put back") << false << true;
        QTest::newRow("mode, stays") << false << false;
    }

    /// One configuration changes two cards, and the commit of the second card fails.
    void testFailedCommitPutsTheOtherCardBack()
    {
        QFETCH(const bool, turnOff);
        QFETCH(const bool, restoreWorks);
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const auto makeCard = [](std::uint32_t base) {
            auto state = std::make_shared<MockKmsState>();
            state->crtcs.push_back(makeCrtc(base, 0));
            state->planes.push_back(makePlane(base + 10, 1u << 0, KmsPlaneType::Primary));
            state->connectors.push_back(makeConnector(base + 20, DRM_MODE_CONNECTOR_HDMIA, 1, true, 1u << 0));
            return state;
        };
        const auto firstCard = makeCard(10);
        const auto secondCard = makeCard(110);
        firstCard->connectors[0].hdrCapable = true;
        firstCard->connectors[0].hdrSupportsPq = true;
        firstCard->connectors[0].props.hdrOutputMetadata = 1005;

        DrmBackendOptions opts;
        opts.preferredCardPath = "/dev/dri/card0";
        opts.primaryDrmDeviceIdOverride = makedev(226, 0);
        opts.seatOps = std::make_unique<MockSeatOps>();
        opts.kmsOps = std::make_unique<MockKmsOps>(firstCard);
        opts.enableLibinput = false;
        opts.enableUdev = false;
        opts.discoverSecondaryCards = false;
        SecondaryCardConfig secCfg;
        secCfg.cardPath = "/dev/dri/card1";
        secCfg.overrideDrmDeviceId = makedev(226, 1);
        secCfg.kmsOps = std::make_unique<MockKmsOps>(secondCard);
        opts.secondaryCards.push_back(std::move(secCfg));

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<DrmBackend>(std::move(opts))));
        const auto compGuard = qScopeGuard([&]() {
            comp.shutdown();
        });
        auto* const drm = static_cast<DrmBackend*>(comp.backend());
        const OutputId first = comp.outputByName("HDMI-A-1");
        const OutputId second = comp.outputByName("card1-HDMI-A-1");
        QVERIFY(first.isValid() && second.isValid());
        QVERIFY(comp.setOutputHdr(first, true));
        std::vector<OutputId> repainted;
        drm->setFrameReadyCallback(
            [](void* ud, OutputId id) {
                static_cast<std::vector<OutputId>*>(ud)->push_back(id);
            },
            &repainted);

        OutputConfigProposal firstConfig;
        firstConfig.output = first;
        firstConfig.enabled = !turnOff;
        firstConfig.hasMode = !turnOff;
        firstConfig.width = 1280;
        firstConfig.height = 720;
        OutputConfigProposal secondConfig = firstConfig;
        secondConfig.output = second;
        secondConfig.enabled = true;
        secondConfig.hasMode = true;
        firstCard->commitsBeforeFailure = restoreWorks ? -1 : 1;
        secondCard->failCommit = true;
        QVERIFY(!drm->applyOutputConfiguration({firstConfig, secondConfig}, /*commit=*/true));

        const KmsOutput* const out = drm->kms().findOutputById(first);
        QVERIFY(out != nullptr);
        QCOMPARE(out->enabled, !turnOff || restoreWorks);
        QCOMPARE(out->currentMode.width, turnOff || restoreWorks ? 1920 : 1280);
        // The compositor has the state of the hardware in each case.
        QCOMPARE(comp.outputs().hot(first)->enabled, out->enabled);
        QCOMPARE(comp.outputs().hot(first)->pixelWidth, out->currentMode.width);
        QVERIFY(comp.outputs().hot(first)->hdrEnabled);
        // A new mode leaves HDR to the first frame. An output that comes back on gets it at once.
        QCOMPARE(out->activeHdrBlobId != 0, out->enabled && turnOff);
        QCOMPARE(out->desiredHdrEnabled && out->hdrUpdatePending, out->enabled && !turnOff);
        QCOMPARE(drm->canPresentOutput(first), out->enabled);
        QCOMPARE(std::find(repainted.begin(), repainted.end(), first) != repainted.end(), out->enabled);
        QVERIFY(comp.outputs().hot(second)->enabled);
        QCOMPARE(comp.outputs().hot(second)->pixelWidth, 1920);
        QCOMPARE(drm->secondaryKms(0)->findOutputById(second)->currentMode.width, 1920);
    }

    /// An output that gets no frame, because each buffer stays busy, does not keep the lock from the confirmation.
    void testLockWhenTheRendererMakesNoFrame()
    {
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        GpuDevice device;
        if (!device.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true) || !device.canExportDmabuf()) {
            QSKIP("Software Vulkan with dma-buf export is not available on this host");
        }
        const std::vector<DrmFormatModifier> formats{DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
                                                     DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
                                                     DrmFormatModifier{DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_LINEAR},
                                                     DrmFormatModifier{DRM_FORMAT_ABGR8888, DRM_FORMAT_MOD_LINEAR}};
        auto owned = std::make_unique<MockMultiGpuBackend>(std::vector<MockMultiGpuBackend::OutputCfg>{
            {"PRIMARY-1", 0, 0, 160, 120, makedev(226, 10), false, formats}});
        MockMultiGpuBackend* const backend = owned.get();
        Compositor comp;
        QVERIFY(comp.init(std::move(owned)));
        const OutputId output = backend->outputOrder().front();
        Renderer renderer;
        QVERIFY(renderer.init(&device));
        const auto rendererGuard = qScopeGuard([&]() {
            renderer.detachCompositor(comp);
            renderer.shutdown();
        });
        renderer.attachCompositor(comp);
        std::uint64_t now = 1'000'000'000ULL;
        comp.setClockOverrideNs(now);

        wl_display* const display = wl_display_connect(comp.display().socketName().c_str());
        QVERIFY(display != nullptr);
        ext_session_lock_manager_v1* manager = nullptr;
        wl_registry* const registry = wl_display_get_registry(display);
        static const wl_registry_listener kRegistryListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
                    if (std::string_view(iface) == ext_session_lock_manager_v1_interface.name) {
                        *static_cast<ext_session_lock_manager_v1**>(data) = static_cast<ext_session_lock_manager_v1*>(
                            wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegistryListener, &manager);
        pumpWayland(comp, display);
        QVERIFY(manager != nullptr);

        backend->buffersBusy = true;
        bool confirmed = false;
        ext_session_lock_v1* const lock = ext_session_lock_manager_v1_lock(manager);
        static const ext_session_lock_v1_listener kLockListener = {
            .locked =
                [](void* data, ext_session_lock_v1*) {
                    *static_cast<bool*>(data) = true;
                },
            .finished = [](void*, ext_session_lock_v1*) { },
        };
        ext_session_lock_v1_add_listener(lock, &kLockListener, &confirmed);
        const auto clientGuard = qScopeGuard([&]() {
            ext_session_lock_v1_destroy(lock);
            ext_session_lock_manager_v1_destroy(manager);
            wl_registry_destroy(registry);
            wl_display_disconnect(display);
        });
        pumpWayland(comp, display);
        QVERIFY(comp.isSessionLocked());

        comp.damageAllOutputs();
        const auto renderFor = [&](std::uint64_t durationNs) {
            for (const std::uint64_t end = now + durationNs; now < end;) {
                now += 100'000'000ULL;
                comp.setClockOverrideNs(now);
                (void)renderer.renderFrame(comp, static_cast<std::uint32_t>(now / 1'000'000ULL));
            }
            pumpWayland(comp, display);
        };
        renderFor(Compositor::MaxLockedFrameFailureNs);
        QVERIFY(!confirmed);
        QVERIFY(comp.outputs().hot(output)->powerOn);
        // Time with no request for a frame does not count.
        now += 10 * Compositor::MaxLockedFrameFailureNs;
        renderFor(Compositor::MaxLockedFrameFailureNs);
        QVERIFY(!confirmed);
        renderFor(200'000'000ULL);
        QVERIFY(confirmed);
        QVERIFY(!comp.outputs().hot(output)->powerOn);
        comp.setSessionLocked(false);
        QVERIFY(comp.outputs().hot(output)->powerOn);
    }

    void testRealVulkanCrossDeviceLinearCopyAndBlit()
    {
        ScopedTestEnv env;
        QVERIFY(env.isValid());

        GpuDevice primaryDev;
        if (!initVulkanWithFallback(primaryDev)) {
            QSKIP("Vulkan with dma-buf export/import is not available on this host");
        }
        GpuDevice secondaryDev;
        if (!initVulkanWithFallback(secondaryDev)) {
            QSKIP("Could not initialize second Vulkan GpuDevice for cross-device test");
        }

        const dev_t primaryDevId = makedev(226, 10);
        const dev_t secondaryDevId = makedev(226, 11);

        const std::vector<DrmFormatModifier> defaultFormats{
            DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
            DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
            DrmFormatModifier{DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_LINEAR},
            DrmFormatModifier{DRM_FORMAT_ABGR8888, DRM_FORMAT_MOD_LINEAR},
        };

        std::vector<MockMultiGpuBackend::OutputCfg> cfgs{
            MockMultiGpuBackend::OutputCfg{"PRIMARY-1", 0, 0, 160, 120, primaryDevId, false, defaultFormats},
            MockMultiGpuBackend::OutputCfg{"SECONDARY-1", 160, 0, 160, 120, secondaryDevId, true, defaultFormats},
        };
        auto backendOwned = std::make_unique<MockMultiGpuBackend>(std::move(cfgs));
        MockMultiGpuBackend* const backend = backendOwned.get();

        Compositor comp;
        QVERIFY(comp.init(std::move(backendOwned)));
        QCOMPARE(backend->outputOrder().size(), std::size_t{2});
        const OutputId outPrimary = backend->outputOrder()[0];
        const OutputId outSecondary = backend->outputOrder()[1];

        Renderer renderer;
        QVERIFY(renderer.init(&primaryDev));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.detachCompositor(comp);
            renderer.shutdown();
        });
        renderer.attachCompositor(comp);
        QVERIFY(renderer.secondaryGpuBlitter().registerExternalDevice(secondaryDevId, &secondaryDev));

        // Add distinct colored rectangles on each output (scene renders only on primaryDev).
        const NodeId topLayer = comp.layerRoot(2);
        const NodeId primRect = comp.scene().createNode(NodeKind::Rect, topLayer, "prim-rect");
        QVERIFY(primRect.isValid());
        QVERIFY(comp.scene().setGeometry(primRect, RectI{20, 20, 120, 80}));
        QVERIFY(comp.scene().setColor(primRect, {0.9f, 0.2f, 0.1f, 1.0f}));
        QVERIFY(comp.scene().setOpaque(primRect, true));

        const NodeId secRect = comp.scene().createNode(NodeKind::Rect, topLayer, "sec-rect");
        QVERIFY(secRect.isValid());
        QVERIFY(comp.scene().setGeometry(secRect, RectI{180, 20, 120, 80}));
        QVERIFY(comp.scene().setColor(secRect, {0.1f, 0.85f, 0.3f, 1.0f}));
        QVERIFY(comp.scene().setOpaque(secRect, true));

        comp.setBackgroundColor({0.05f, 0.1f, 0.25f, 1.0f});
        comp.damageAllOutputs();

        const std::uint32_t rendered = renderer.renderFrame(comp, 16, /*forceRenderAll=*/true);
        QCOMPARE(rendered, std::uint32_t{2});
        QCOMPARE(renderer.stats().secondaryGpuBlitFrames, std::uint64_t{1});
        QCOMPARE(renderer.secondaryGpuBlitter().totalBlitsSubmitted(), std::uint64_t{1});
        QCOMPARE(renderer.secondaryGpuBlitter().totalCopyBlits(), std::uint64_t{1});

        const auto* primRec = backend->record(outPrimary);
        const auto* secRec = backend->record(outSecondary);
        QVERIFY(primRec != nullptr && secRec != nullptr);
        QCOMPARE(primRec->presentedCount, std::uint64_t{1});
        QCOMPARE(secRec->presentedCount, std::uint64_t{1});
        QCOMPARE(secRec->lastPresented.width, 160);
        QCOMPARE(secRec->lastPresented.height, 120);
        QVERIFY(secRec->lastPresented.bufferKey != 0);
        QVERIFY(secRec->lastPresented.bufferKey != primRec->lastPresented.bufferKey);
        QVERIFY(secRec->lastPresented.planeCount >= 1);
        QVERIFY(secRec->lastPresented.planes[0].fd >= 0);

        // Read back the actual secondary GPU scanout swapchain via captureOutput().
        QImage secImg;
        QVERIFY(renderer.captureOutput(comp, outSecondary, secImg));
        QCOMPARE(secImg.width(), 160);
        QCOMPARE(secImg.height(), 120);
        verifyPixelNear(secImg, 5, 5, 13, 26, 64); // background
        verifyPixelNear(secImg, 80, 60, 26, 217, 77); // secondary green rect

        QImage primImg;
        QVERIFY(renderer.captureOutput(comp, outPrimary, primImg));
        QCOMPARE(primImg.width(), 160);
        QCOMPARE(primImg.height(), 120);
        verifyPixelNear(primImg, 80, 60, 230, 51, 26); // primary red rect

        // Render several consecutive frames to exercise all 3 swapchain slots + zero per-frame re-imports.
        // With non-blocking DmabufSwapchain fence polling, drive each frame until both outputs present
        // so an in-flight GPU slot defers and completes on the retry rather than stalling the main thread.
        for (int f = 0; f < 5; ++f) {
            const std::uint64_t targetPrim = primRec->presentedCount + 1;
            const std::uint64_t targetSec = secRec->presentedCount + 1;
            const std::uint32_t ts = static_cast<std::uint32_t>(32 + f * 16);
            comp.damageAllOutputs();
            QElapsedTimer deadline;
            deadline.start();
            while ((primRec->presentedCount < targetPrim || secRec->presentedCount < targetSec)
                   && deadline.elapsed() < 2000) {
                (void)renderer.renderFrame(comp, ts, /*forceRenderAll=*/false);
                if (primRec->presentedCount < targetPrim || secRec->presentedCount < targetSec) {
                    QTest::qWait(1);
                }
            }
            QCOMPARE(primRec->presentedCount, targetPrim);
            QCOMPARE(secRec->presentedCount, targetSec);
        }
        QCOMPARE(renderer.stats().secondaryGpuBlitFrames, std::uint64_t{6});
        QCOMPARE(secRec->presentedCount, std::uint64_t{6});

        // Resize the secondary output and verify old secondary scanout buffers are retired cleanly.
        const std::size_t retiredBeforeResize = secRec->retiredKeys.size();
        QVERIFY(backend->resizeOutput(outSecondary, 200, 140));
        renderer.onOutputUpdated(outSecondary, 200, 140);
        comp.damageAllOutputs();
        QCOMPARE(renderer.renderFrame(comp, 200, /*forceRenderAll=*/true), std::uint32_t{2});
        QVERIFY(secRec->retiredKeys.size() > retiredBeforeResize);
        QCOMPARE(secRec->lastPresented.width, 200);
        QCOMPARE(secRec->lastPresented.height, 140);

        QImage resizedImg;
        QVERIFY(renderer.captureOutput(comp, outSecondary, resizedImg));
        QCOMPARE(resizedImg.width(), 200);
        QCOMPARE(resizedImg.height(), 140);
        verifyPixelNear(resizedImg, 80, 60, 26, 217, 77);

        // Removing the secondary output cleans up secondary blitter state and retires remaining scanout buffers.
        const std::size_t retiredBeforeRemove = secRec->retiredKeys.size();
        renderer.onOutputRemoved(outSecondary);
        QVERIFY(secRec->retiredKeys.size() > retiredBeforeRemove);
        QVERIFY(!renderer.secondaryGpuBlitter().hasOutput(outSecondary));
        QCOMPARE(renderer.secondaryGpuBlitter().outputCount(), std::size_t{0});

        renderer.detachCompositor(comp);
        renderer.shutdown();
        shutdownRenderer.dismiss();

        QCOMPARE(primaryDev.validationErrorCount(), std::uint64_t{0});
        QCOMPARE(secondaryDev.validationErrorCount(), std::uint64_t{0});
    }

    void testCrossDeviceFormatConversionBlit()
    {
        ScopedTestEnv env;
        QVERIFY(env.isValid());

        GpuDevice primaryDev;
        if (!initVulkanWithFallback(primaryDev)) {
            QSKIP("Vulkan with dma-buf export/import is not available on this host");
        }
        GpuDevice secondaryDev;
        if (!initVulkanWithFallback(secondaryDev)) {
            QSKIP("Could not initialize second Vulkan GpuDevice");
        }

        // Directly exercise SecondaryGpuBlitter when primary exports XRGB8888 (BGRA8)
        // and secondary scanout requires XBGR8888 (RGBA8), forcing vkCmdBlitImage conversion.
        DmabufSwapchain primarySwapchain;
        const QSize sz(96, 64);
        const std::vector<DrmFormatModifier> primFormats{
            DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
        };
        const std::vector<DrmFormatModifier> secFormats{
            DrmFormatModifier{DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_LINEAR},
        };
        if (!primarySwapchain.ensureSize(primaryDev, sz, primFormats, nullptr, nullptr, /*prefer10Bit=*/false,
                                         /*forBlitDestination=*/true)) {
            QSKIP("Primary GPU does not support DRM_FORMAT_XRGB8888 LINEAR export");
        }

        const dev_t secDevId = makedev(226, 12);
        const OutputId outId{(std::uint64_t{1} << 32) | 1u};
        SecondaryGpuBlitter blitter;
        auto cleanupBlitter = qScopeGuard([&]() {
            blitter.shutdown();
            primarySwapchain.reset();
        });
        QVERIFY(blitter.registerExternalDevice(secDevId, &secondaryDev));
        if (!blitter.ensureOutput(outId, secDevId, sz, secFormats)) {
            QSKIP("Secondary GPU does not support DRM_FORMAT_XBGR8888 blit destination");
        }

        // Upload solid BGRA8 pixels (B=16, G=32, R=240, A=255 -> RGB=(240,32,16)) into primary slot
        // so channel swizzle bugs during BGRA8->RGBA8 vkCmdBlitImage are caught immediately.
        DmabufSwapchain::Slot* const slot = primarySwapchain.acquireNext();
        QVERIFY(slot != nullptr);
        QVERIFY(primarySwapchain.prepareSlotForRender(primaryDev, *slot));
        QByteArray bgraPixels(sz.width() * sz.height() * 4, Qt::Uninitialized);
        auto* px = reinterpret_cast<std::uint8_t*>(bgraPixels.data());
        for (int i = 0; i < sz.width() * sz.height(); ++i) {
            px[i * 4 + 0] = 16; // B
            px[i * 4 + 1] = 32; // G
            px[i * 4 + 2] = 240; // R
            px[i * 4 + 3] = 255; // A
        }
        QRhiCommandBuffer* cb = nullptr;
        QCOMPARE(primaryDev.rhi()->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
        QVERIFY(cb != nullptr);
        QRhiResourceUpdateBatch* up = primaryDev.rhi()->nextResourceUpdateBatch();
        QRhiTextureSubresourceUploadDescription sub(bgraPixels.constData(), bgraPixels.size());
        sub.setSourceSize(sz);
        up->uploadTexture(slot->texture.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, sub)}));
        cb->resourceUpdate(up);
        QCOMPARE(primaryDev.rhi()->endOffscreenFrame(), QRhi::FrameOpSuccess);
        primarySwapchain.markPresented(slot->index);

        int primarySyncFd = -1;
        QVERIFY(primarySwapchain.exportSlotAfterRender(primaryDev, *slot, primarySyncFd));

        DmabufExportInfo secExport{};
        int secSyncFd = -1;
        QVERIFY(blitter.blitAndExport(outId, slot->exportInfo, primarySyncFd, nullptr, nullptr, nullptr, nullptr,
                                      secExport, secSyncFd));
        if (secSyncFd >= 0) {
            (void)waitSyncFile(secSyncFd, 1000);
            ::close(secSyncFd);
        }
        QCOMPARE(blitter.totalBlitsSubmitted(), std::uint64_t{1});
        QCOMPARE(blitter.totalConvertBlits(), std::uint64_t{1});
        QCOMPARE(secExport.drmFormat, static_cast<std::uint32_t>(DRM_FORMAT_XBGR8888));

        QImage secImg;
        QVERIFY(blitter.readbackLastPresented(outId, secImg));
        QCOMPARE(secImg.size(), sz);
        verifyPixelNear(secImg, 48, 32, 240, 32, 16);

        blitter.shutdown();
        primarySwapchain.reset();
        cleanupBlitter.dismiss();

        QCOMPARE(primaryDev.validationErrorCount(), std::uint64_t{0});
        QCOMPARE(secondaryDev.validationErrorCount(), std::uint64_t{0});
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase13eMultiGpu tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase13e_multigpu.moc"
