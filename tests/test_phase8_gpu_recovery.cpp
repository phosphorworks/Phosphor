// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <placement/InProcessOverlayHost.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "xdg-shell-client-protocol.h"

#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>
#include <QtTest/QtTest>

#include <poll.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-client.h>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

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

} // namespace

class Phase8GpuRecoveryTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testDrmDeviceMatching();
    void testDeviceLossRecoveryWithOverlay();
    void testCaptureEndsWithTheDeviceLoss();
    void testRecordingEndsWithTheDeviceLoss();
};

void Phase8GpuRecoveryTest::testDrmDeviceMatching()
{
    // 1. Default Vulkan init succeeds without requiring a specific DRM device.
    GpuDevice dev;
    QVERIFY2(dev.initVulkan(/*enableValidation=*/false), qPrintable(dev.lastError()));
    const dev_t discoveredPrimary = dev.capabilities().drmPrimaryNodeDev;
    const dev_t discoveredRender = dev.capabilities().drmRenderNodeDev;
    dev.shutdown();

    // 2. Requesting a non-existent DRM device major:minor must fail cleanly.
    GpuDevice unmatched;
    QVERIFY(!unmatched.initVulkan(/*enableValidation=*/false, /*preferSoftware=*/false, makedev(226, 250)));
    QVERIFY(unmatched.lastError().contains(QStringLiteral("226:250")));

    // 3. When the host GPU exposes VK_EXT_physical_device_drm, matching its exact dev_t succeeds.
    const dev_t matchTarget = discoveredPrimary != 0 ? discoveredPrimary : discoveredRender;
    if (matchTarget != 0) {
        GpuDevice matched;
        QVERIFY2(matched.initVulkan(/*enableValidation=*/false, /*preferSoftware=*/false, matchTarget),
                 qPrintable(matched.lastError()));
        QVERIFY(matched.isValid());
        matched.shutdown();
    }
}

void Phase8GpuRecoveryTest::testDeviceLossRecoveryWithOverlay()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());

    GpuDevice gpu;
    QVERIFY2(gpu.initVulkan(/*enableValidation=*/true), qPrintable(gpu.lastError()));

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 160;
    spec.height = 120;
    spec.scale = 1.0;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId oid = comp.outputs().ids().front();
    renderer.onOutputAdded(oid, 160, 120);
    renderer.attachCompositor(comp);

    // Attach a live InProcessOverlayManager with a visible offscreen QQuickWindow
    // to verify pre/post device-reset callbacks safely tear down and rebind QRhi.
    InProcessOverlayManager overlayMgr(&comp, &gpu, &renderer);
    overlayMgr.start();
    auto transport = overlayMgr.createTransport();
    PhosphorLayer::WindowCreateArgs winArgs;
    winArgs.layer = PhosphorLayer::Layer::Overlay;
    winArgs.scope = QStringLiteral("recovery-test");
    std::unique_ptr<QQuickWindow> overlayWin(overlayMgr.createOverlayWindow(winArgs));
    QVERIFY(overlayWin != nullptr);
    overlayWin->setColor(QColor(0, 0, 255, 255));
    PhosphorLayer::TransportAttachArgs attachArgs;
    attachArgs.layer = PhosphorLayer::Layer::Overlay;
    attachArgs.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Left;
    attachArgs.scope = winArgs.scope;
    auto overlayHandle = overlayMgr.attachOverlayWindow(overlayWin.get(), attachArgs);
    QVERIFY(overlayHandle != nullptr);
    overlayHandle->setDesiredSize(QSize(32, 32));
    overlayWin->setVisible(true);

    wl_display* const cDisp = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(cDisp != nullptr);

    struct Client
    {
        wl_compositor* compositor = nullptr;
        wl_shm* shm = nullptr;
        xdg_wm_base* wmBase = nullptr;
        int configureCount = 0;
        std::uint32_t lastConfigureSerial = 0;
    } c;

    wl_registry* const reg = wl_display_get_registry(cDisp);
    wl_surface* surf = nullptr;
    xdg_surface* xdgSurf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buf = nullptr;
    std::uint32_t* pixels = nullptr;
    int shmFd = -1;
    const std::size_t bufBytes = 160 * 120 * 4;

    auto cleanupGuard = qScopeGuard([&]() {
        if (buf) {
            wl_buffer_destroy(buf);
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
        }
        if (pixels && pixels != MAP_FAILED) {
            ::munmap(pixels, bufBytes);
        }
        if (shmFd >= 0) {
            ::close(shmFd);
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
        }
        if (xdgSurf) {
            xdg_surface_destroy(xdgSurf);
        }
        if (surf) {
            wl_surface_destroy(surf);
        }
        if (c.wmBase) {
            xdg_wm_base_destroy(c.wmBase);
        }
        if (c.shm) {
            wl_shm_destroy(c.shm);
        }
        if (c.compositor) {
            wl_compositor_destroy(c.compositor);
        }
        if (reg) {
            wl_registry_destroy(reg);
        }
        wl_display_disconnect(cDisp);

        overlayHandle.reset();
        overlayWin.reset();
        transport.reset();
        overlayMgr.shutdown();
        renderer.detachCompositor(comp);
        comp.shutdown();
        renderer.shutdown();
        gpu.shutdown();
    });

    static const wl_registry_listener kRegL = {
        .global =
            [](void* data, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t ver) {
                auto* s = static_cast<Client*>(data);
                if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                    s->compositor = static_cast<wl_compositor*>(
                        wl_registry_bind(r, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
                } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                    s->shm = static_cast<wl_shm*>(wl_registry_bind(r, name, &wl_shm_interface, 1));
                } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                    s->wmBase = static_cast<xdg_wm_base*>(
                        wl_registry_bind(r, name, &xdg_wm_base_interface, std::min<std::uint32_t>(ver, 2)));
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &c);
    pumpWayland(comp, cDisp);
    QVERIFY(c.compositor && c.shm && c.wmBase);

    surf = wl_compositor_create_surface(c.compositor);
    xdgSurf = xdg_wm_base_get_xdg_surface(c.wmBase, surf);
    toplevel = xdg_surface_get_toplevel(xdgSurf);

    static const xdg_surface_listener kXdgSurfL = {
        .configure =
            [](void* data, xdg_surface* xs, std::uint32_t serial) {
                auto* s = static_cast<Client*>(data);
                ++s->configureCount;
                s->lastConfigureSerial = serial;
                xdg_surface_ack_configure(xs, serial);
            },
    };
    static const xdg_toplevel_listener kTopL = {
        .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
        .close = [](void*, xdg_toplevel*) { },
        .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
        .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
    };
    xdg_surface_add_listener(xdgSurf, &kXdgSurfL, &c);
    xdg_toplevel_add_listener(toplevel, &kTopL, &c);

    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);
    comp.applyCommits();
    pumpWayland(comp, cDisp);
    QCOMPARE(c.configureCount, 1);

    // Attach a 160x120 solid red ARGB8888 SHM buffer and render frame 1 (plus blue overlay).
    shmFd = ::memfd_create("phosphor-devloss", MFD_CLOEXEC);
    QVERIFY(shmFd >= 0);
    QVERIFY(::ftruncate(shmFd, static_cast<off_t>(bufBytes)) == 0);
    pixels = static_cast<std::uint32_t*>(::mmap(nullptr, bufBytes, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0));
    QVERIFY(pixels != MAP_FAILED);
    for (std::size_t i = 0; i < 160 * 120; ++i) {
        pixels[i] = 0xFFFF0000u;
    }
    pool = wl_shm_create_pool(c.shm, shmFd, static_cast<std::int32_t>(bufBytes));
    buf = wl_shm_pool_create_buffer(pool, 0, 160, 120, 160 * 4, WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, 160, 120);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    QVERIFY(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true) >= 1);
    pumpWayland(comp, cDisp);
    QImage before;
    QVERIFY(renderer.captureOutput(comp, oid, before));
    QCOMPARE(before.pixelColor(140, 100), QColor(255, 0, 0, 255));
    QCOMPARE(before.pixelColor(10, 10), QColor(0, 0, 255, 255));
    const int configuresBeforeRecovery = c.configureCount;

    // Trigger GPU device-loss recovery and verify overlay rebinds without use-after-free.
    const std::uint64_t oldGeneration = gpu.deviceGeneration();
    QVERIFY(renderer.recoverFromDeviceLoss(comp));
    QCOMPARE(renderer.stats().deviceRecoveries, std::uint64_t{1});
    QCOMPARE(gpu.deviceGeneration(), oldGeneration + 1);
    QVERIFY(gpu.isValid());
    QVERIFY(gpu.vkDevice() != VK_NULL_HANDLE);
    QVERIFY(renderer.isInitialized());

    // Mapped view must receive a fresh configure event so the client re-commits.
    pumpWayland(comp, cDisp);
    QCOMPARE(c.configureCount, configuresBeforeRecovery + 1);

    // Render immediately after recovery before the client re-commits to verify the overlay
    // rebinds and renders cleanly on the recreated QRhi.
    QVERIFY(renderer.renderFrame(comp, 24) >= 1);
    QImage afterOverlayRebind;
    QVERIFY(renderer.captureOutput(comp, oid, afterOverlayRebind));
    QCOMPARE(afterOverlayRebind.pixelColor(10, 10), QColor(0, 0, 255, 255));

    // Client re-commits its SHM buffer with solid green after reconfigure.
    // The renderer uploads and draws it cleanly on the new device.
    for (std::size_t i = 0; i < 160 * 120; ++i) {
        pixels[i] = 0xFF00FF00u;
    }
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, 160, 120);
    wl_surface_commit(surf);
    pumpWayland(comp, cDisp);

    QVERIFY(renderer.renderFrame(comp, 32) >= 1);
    QImage after;
    QVERIFY(renderer.captureOutput(comp, oid, after));
    QCOMPARE(after.pixelColor(140, 100), QColor(0, 255, 0, 255));
    QCOMPARE(after.pixelColor(10, 10), QColor(0, 0, 255, 255));
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

/// The device goes away during the frame that a capture presents. The copy of the frame goes with it.
void Phase8GpuRecoveryTest::testCaptureEndsWithTheDeviceLoss()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    GpuDevice gpu;
    QVERIFY2(gpu.initVulkan(/*enableValidation=*/true), qPrintable(gpu.lastError()));
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{OutputSpec{"CAP-1", 64, 48}})));
    const OutputId oid = comp.outputs().ids().front();
    renderer.onOutputAdded(oid, 64, 48);
    renderer.attachCompositor(comp);
    const auto guard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
        renderer.shutdown();
        gpu.shutdown();
    });
    renderer.setPreFrameCallback(
        [](void* userData, std::uint32_t) {
            static_cast<Renderer*>(userData)->markDeviceLost();
        },
        &renderer);
    // Nothing is presented yet, so the capture presents a frame.
    QImage image;
    QVERIFY(!renderer.captureOutput(comp, oid, image));
    QCOMPARE(renderer.stats().deviceRecoveries, std::uint64_t{1});
    renderer.setPreFrameCallback(nullptr, nullptr);
    QVERIFY(renderer.captureOutput(comp, oid, image));
    QCOMPARE(image.size(), QSize(64, 48));
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

void Phase8GpuRecoveryTest::testRecordingEndsWithTheDeviceLoss()
{
    ScopedTestEnv env;
    QVERIFY(env.isValid());
    GpuDevice gpu;
    QVERIFY2(gpu.initVulkan(/*enableValidation=*/true), qPrintable(gpu.lastError()));
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{OutputSpec{"REC-1", 64, 48}})));
    const OutputId oid = comp.outputs().ids().front();
    renderer.onOutputAdded(oid, 64, 48);
    renderer.attachCompositor(comp);
    const auto guard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
        renderer.shutdown();
        gpu.shutdown();
    });

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("lost.rgba"));
    const Renderer::RecordingInfo info = renderer.startRecording(comp, oid, path);
    QVERIFY2(info.ok, qPrintable(info.error));
    constexpr int kFrames = 3;
    for (int i = 0; i < kFrames; ++i) {
        QVERIFY(renderer.renderFrame(comp, static_cast<std::uint32_t>(16 * (i + 1)), /*forceRenderAll=*/true) >= 1u);
    }
    // Less than OutputRecorder::kLiveDelayNs, so the writer does not repeat the last frame by itself yet.
    QTest::qWait(50);

    // The recording ends at the loss with the true reason. The last frame fills the slots until the loss, so the
    // stream keeps the real duration.
    QVERIFY(renderer.recoverFromDeviceLoss(comp));
    const std::optional<Renderer::StoppedRecording> stopped = renderer.stopRecording(comp, "REC-1");
    QVERIFY(stopped.has_value());
    QVERIFY2(stopped->stats.error.contains(QLatin1String("GPU device was lost")), qPrintable(stopped->stats.error));
    QVERIFY(stopped->stats.framesPresented >= std::uint64_t{kFrames - 1});
    QVERIFY2(stopped->stats.framesWritten > stopped->stats.framesPresented,
             qPrintable(QStringLiteral("%1 written, %2 presented")
                            .arg(stopped->stats.framesWritten)
                            .arg(stopped->stats.framesPresented)));

    // A loss that a subsystem reports before the next read-back also ends the recording with the true reason, also
    // when the output changed its mode in the same frame.
    const QString secondPath = dir.filePath(QStringLiteral("lost-pending.rgba"));
    const Renderer::RecordingInfo second = renderer.startRecording(comp, oid, secondPath);
    QVERIFY2(second.ok, qPrintable(second.error));
    QVERIFY(renderer.renderFrame(comp, 100, /*forceRenderAll=*/true) >= 1u);
    QVERIFY(comp.setOutputMode(oid, 64, 48, 30000));
    renderer.markDeviceLost();
    const std::optional<Renderer::StoppedRecording> pending = renderer.stopRecording(comp, "REC-1");
    QVERIFY(pending.has_value());
    QVERIFY2(pending->stats.error.contains(QLatin1String("GPU device was lost")), qPrintable(pending->stats.error));
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase8GpuRecoveryTest tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase8_gpu_recovery.moc"
