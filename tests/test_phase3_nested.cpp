// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/WaylandBackend.h>
#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "ProcessLimits.h"
#include "cursor-shape-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/phosphor-nested-XXXXXX"))
    {
        if (m_dir.isValid()) {
            const QByteArray path = m_dir.path().toUtf8();
            ::chmod(path.constData(), 0700);
            m_hadPrev = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            m_prev = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", path);
        }
    }

    ~ScopedRuntimeDir()
    {
        if (m_hadPrev) {
            qputenv("XDG_RUNTIME_DIR", m_prev);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_dir.isValid();
    }

    [[nodiscard]] QString path() const
    {
        return m_dir.path();
    }

private:
    QTemporaryDir m_dir;
    QByteArray m_prev;
    bool m_hadPrev = false;
};

int createShmFile(std::size_t size)
{
    const int fd = memfd_create("phosphor-nested-client-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

QStringList readCompleteStdoutLines(QProcess& proc, int count, int timeoutMs)
{
    QByteArray buffer;
    QStringList lines;
    QElapsedTimer deadline;
    deadline.start();
    while (lines.size() < count && deadline.elapsed() < timeoutMs
           && (proc.state() != QProcess::NotRunning || proc.bytesAvailable() > 0)) {
        if (proc.waitForReadyRead(200) || proc.bytesAvailable() > 0) {
            buffer.append(proc.readAllStandardOutput());
            int nl = -1;
            while ((nl = buffer.indexOf('\n')) != -1) {
                const QString line = QString::fromUtf8(buffer.left(nl)).trimmed();
                buffer.remove(0, nl + 1);
                if (!line.isEmpty()) {
                    lines.append(line);
                }
            }
        }
    }
    return lines;
}

void stopProcess(QProcess& proc)
{
    if (proc.state() != QProcess::NotRunning) {
        proc.terminate();
        if (!proc.waitForFinished(ProcessLimits::kAnswerMs)) {
            proc.kill();
            proc.waitForFinished(2000);
        }
    }
}

void verifyPixelNear(const QImage& img, int x, int y, int expR, int expG, int expB, int expA, int tol = 3)
{
    QCOMPARE(img.format(), QImage::Format_RGBA8888_Premultiplied);
    QVERIFY2(x >= 0 && x < img.width() && y >= 0 && y < img.height(), "Pixel coordinate out of bounds");
    const uchar* px = img.constScanLine(y) + x * 4;
    QVERIFY2(std::abs(int(px[0]) - expR) <= tol && std::abs(int(px[1]) - expG) <= tol
                 && std::abs(int(px[2]) - expB) <= tol && std::abs(int(px[3]) - expA) <= tol,
             qPrintable(QStringLiteral("Pixel (%1,%2) = (%3,%4,%5,%6), expected (%7,%8,%9,%10) +/- %11")
                            .arg(x)
                            .arg(y)
                            .arg(px[0])
                            .arg(px[1])
                            .arg(px[2])
                            .arg(px[3])
                            .arg(expR)
                            .arg(expG)
                            .arg(expB)
                            .arg(expA)
                            .arg(tol)));
}

struct SimpleClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint32_t* pixels = nullptr;
    std::size_t byteSize = 0;
    bool configured = false;

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* self = static_cast<SimpleClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor =
                static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 6u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, std::min(ver, 2u)));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->xdgWmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 6u)));
        }
    }

    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    static constexpr wl_registry_listener kRegListener = {
        .global = onGlobal,
        .global_remove = onGlobalRemove,
    };

    static void onPing(void*, xdg_wm_base* base, std::uint32_t serial)
    {
        xdg_wm_base_pong(base, serial);
    }

    static constexpr xdg_wm_base_listener kWmListener = {
        .ping = onPing,
    };

    static void onConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* self = static_cast<SimpleClient*>(data);
        self->configured = true;
        xdg_surface_ack_configure(xs, serial);
    }

    static constexpr xdg_surface_listener kXdgListener = {
        .configure = onConfigure,
    };

    static void onTlConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
    {
    }
    static void onTlClose(void*, xdg_toplevel*)
    {
    }
    static void onTlBounds(void*, xdg_toplevel*, std::int32_t, std::int32_t)
    {
    }
    static void onTlCaps(void*, xdg_toplevel*, wl_array*)
    {
    }

    static constexpr xdg_toplevel_listener kTlListener = {
        .configure = onTlConfigure,
        .close = onTlClose,
        .configure_bounds = onTlBounds,
        .wm_capabilities = onTlCaps,
    };

    bool mapSolidRect(const char* sockName, int w, int h, std::uint32_t xrgb)
    {
        display = wl_display_connect(sockName);
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegListener, this);
        wl_display_roundtrip(display);
        if (!compositor || !shm || !xdgWmBase) {
            destroy();
            return false;
        }
        xdg_wm_base_add_listener(xdgWmBase, &kWmListener, this);

        surface = wl_compositor_create_surface(compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(xdgWmBase, surface);
        xdg_surface_add_listener(xdgSurface, &kXdgListener, this);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        xdg_toplevel_add_listener(toplevel, &kTlListener, this);
        wl_surface_commit(surface);
        wl_display_roundtrip(display);
        if (!configured) {
            destroy();
            return false;
        }

        byteSize = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4;
        const int fd = createShmFile(byteSize);
        if (fd < 0) {
            destroy();
            return false;
        }
        void* mapped = mmap(nullptr, byteSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            close(fd);
            destroy();
            return false;
        }
        pixels = static_cast<std::uint32_t*>(mapped);
        for (int i = 0; i < w * h; ++i) {
            pixels[i] = xrgb;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(byteSize));
        close(fd);
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        wl_display_roundtrip(display);
        return true;
    }

    void destroy()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (pixels) {
            munmap(pixels, byteSize);
            pixels = nullptr;
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (xdgSurface) {
            xdg_surface_destroy(xdgSurface);
            xdgSurface = nullptr;
        }
        if (surface) {
            wl_surface_destroy(surface);
            surface = nullptr;
        }
        if (xdgWmBase) {
            xdg_wm_base_destroy(xdgWmBase);
            xdgWmBase = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
            compositor = nullptr;
        }
        if (registry) {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (display) {
            wl_display_disconnect(display);
            display = nullptr;
        }
    }
};

struct ObserverWiring
{
    Renderer* renderer = nullptr;
};

void wireOutputAdded(void* ud, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputAdded(id, hot, cold);
    }
    if (auto* w = static_cast<ObserverWiring*>(ud); w && w->renderer && w->renderer->isInitialized()) {
        w->renderer->onOutputAdded(id, hot.pixelWidth, hot.pixelHeight);
    }
}

void wireOutputUpdated(void* ud, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputUpdated(id, hot, cold);
    }
    if (auto* w = static_cast<ObserverWiring*>(ud); w && w->renderer && w->renderer->isInitialized()) {
        w->renderer->onOutputUpdated(id, hot.pixelWidth, hot.pixelHeight);
    }
}

void wireOutputRemoved(void* ud, OutputId id)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputRemoved(id);
    }
    if (auto* w = static_cast<ObserverWiring*>(ud); w && w->renderer && w->renderer->isInitialized()) {
        w->renderer->onOutputRemoved(id);
    }
}

void wireSurfaceDestroyed(void* ud, SurfaceId id)
{
    if (auto* w = static_cast<ObserverWiring*>(ud); w && w->renderer && w->renderer->isInitialized()) {
        w->renderer->onSurfaceDestroyed(id);
    }
}

} // namespace

class TestPhase3Nested : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void outputSpecFlagsAndResizeOutputRegressions();
    void nestedPhosphorInsideHostPhosphorEndToEnd_data();
    void nestedPhosphorInsideHostPhosphorEndToEnd();
    void nestedHarnessScriptsCaptureAndDump();
    void headlessFrameClockRunsAtTheOutputRefreshRate();
    void recordingEndsWhenItsOutputGoesAway();
    void recordingKeepsAnUnknownRefreshRateAndEndsOnHdr();
    void nestedWaylandCursorShapeAndHardwareCursor();
    void nestedShortcutsInhibitPointerConstraintsRelativeAndClipboard();

private:
    std::unique_ptr<ScopedRuntimeDir> m_runtimeDir;
    GpuDevice m_device;
};

void TestPhase3Nested::initTestCase()
{
    m_runtimeDir = std::make_unique<ScopedRuntimeDir>();
    QVERIFY(m_runtimeDir->isValid());
    QCOMPARE(QGuiApplication::platformName(), QStringLiteral("phosphor"));
    QVERIFY2(m_device.initVulkan(/*enableValidation=*/true), qPrintable(m_device.lastError()));
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase3Nested::cleanupTestCase()
{
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    m_device.shutdown();
    m_runtimeDir.reset();
}

void TestPhase3Nested::outputSpecFlagsAndResizeOutputRegressions()
{
    // Verify explicit position (+0,1080) and explicit scale (@1) tracking in parseOutputSpec.
    const auto explicitPosScale = parseOutputSpec("1920x1080@1+0,1080");
    QVERIFY(explicitPosScale.has_value());
    QVERIFY(explicitPosScale->hasExplicitPosition);
    QVERIFY(explicitPosScale->hasExplicitScale);
    QCOMPARE(explicitPosScale->x, 0);
    QCOMPARE(explicitPosScale->y, 1080);
    QCOMPARE(explicitPosScale->scale, 1.0);

    const auto implicitPosScale = parseOutputSpec("1280x720");
    QVERIFY(implicitPosScale.has_value());
    QVERIFY(!implicitPosScale->hasExplicitPosition);
    QVERIFY(!implicitPosScale->hasExplicitScale);

    // Verify Compositor::resizeOutput rejects non-finite scales and invalidates
    // the output damage ring on a scale-only change with identical logical size.
    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"OUT-1", 200, 100, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });
    QVERIFY(outId.isValid());
    QCOMPARE(comp.outputs().cold(outId)->model, std::string("headless"));

    QVERIFY(!comp.resizeOutput(outId, 200, 100, std::numeric_limits<double>::quiet_NaN()));
    QVERIFY(!comp.resizeOutput(outId, 200, 100, std::numeric_limits<double>::infinity()));
    QVERIFY(!comp.resizeOutput(outId, 200, 100, 0.0));
    QVERIFY(!comp.resizeOutput(outId, 0, 100, 1.0));

    // Commit a buffer key so the damage ring has valid history.
    comp.commitOutputFrame(outId, 42, 1000);
    OutputDamageRing* ring = comp.outputDamageRing(outId);
    QVERIFY(ring != nullptr);
    QVERIFY(!ring->hasCurrentDamage());

    // Scale-only change: 200x100@1 -> 400x200@2 keeps logicalGeometry (200x100) unchanged,
    // yet must still invalidate the buffer ring and mark damage.
    QVERIFY(comp.resizeOutput(outId, 400, 200, 2.0));
    QCOMPARE(comp.outputs().hot(outId)->pixelWidth, 400);
    QCOMPARE(comp.outputs().hot(outId)->pixelHeight, 200);
    QCOMPARE(comp.outputs().hot(outId)->wlScale, 2);
    QCOMPARE(comp.outputs().hot(outId)->logicalGeometry, (RectI{0, 0, 200, 100}));
    QVERIFY(ring->hasCurrentDamage());
    OutputDamageRing::DamageList acquired;
    ring->acquireBufferDamage(42, acquired);
    QCOMPARE(acquired.extents(), (RectI{0, 0, 200, 100}));
}

void TestPhase3Nested::nestedPhosphorInsideHostPhosphorEndToEnd_data()
{
    // With dma-buf, the nested Phosphor presents its own buffers, which the host holds until it releases them.
    QTest::addColumn<bool>("dmabufHost");
    QTest::newRow("shm host") << false;
    QTest::newRow("dma-buf host") << true;
}

void TestPhase3Nested::nestedPhosphorInsideHostPhosphorEndToEnd()
{
    QFETCH(const bool, dmabufHost);
    if (dmabufHost && (!m_device.canImportDmabuf() || !m_device.canExportDmabuf())) {
        QSKIP("Vulkan device lacks dma-buf import/export support");
    }

    // 1. Start in-process HOST headless Phosphor compositor (320x240, black background).
    Renderer hostRenderer;
    QVERIFY(hostRenderer.init(&m_device));
    const auto rendererGuard = qScopeGuard([&]() {
        hostRenderer.shutdown();
    });

    ObserverWiring hostWiring{&hostRenderer};
    Compositor hostComp;
    const auto compGuard = qScopeGuard([&]() {
        if (dmabufHost) {
            hostRenderer.detachCompositor(hostComp);
        }
        hostComp.shutdown();
    });
    hostComp.setObserver(CompositorObserver{
        &hostWiring,
        &wireOutputAdded,
        &wireOutputUpdated,
        &wireOutputRemoved,
        &wireSurfaceDestroyed,
    });
    hostComp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    std::vector<OutputSpec> hostSpecs;
    hostSpecs.push_back(OutputSpec{"HOST-1", 320, 240, 60000, 0, 0, 1.0});
    QVERIFY(hostComp.init(std::make_unique<HeadlessBackend>(std::move(hostSpecs))));
    if (dmabufHost) {
        hostRenderer.attachCompositor(hostComp);
    }

    OutputId hostOutId;
    hostComp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        hostOutId = id;
    });
    QVERIFY(hostOutId.isValid());
    const QString hostWaylandSock = QString::fromStdString(hostComp.display().socketName());

    QElapsedTimer hostClock;
    hostClock.start();

    // Pump hostComp on a short timer while the child nested Phosphor starts and communicates.
    auto pumpHost = [&](int ms) {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < ms) {
            hostComp.display().dispatchPending(2);
            (void)hostRenderer.renderFrame(hostComp, static_cast<std::uint32_t>(hostClock.elapsed()));
        }
    };

    // 2. Spawn NESTED Phosphor (--backend=wayland --output 200x160 --test-mode) pointing at HOST.
    QProcess nestedProc;
    const auto procGuard = qScopeGuard([&]() {
        stopProcess(nestedProc);
    });
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), m_runtimeDir->path());
    env.insert(QStringLiteral("WAYLAND_DISPLAY"), hostWaylandSock);
    env.remove(QStringLiteral("PHOSPHOR_SOCKET"));
    env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    nestedProc.setProcessEnvironment(env);
    nestedProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                     {QStringLiteral("--backend=wayland"), QStringLiteral("--output"), QStringLiteral("200x160"),
                      QStringLiteral("--test-mode"), QStringLiteral("--vulkan-validation"),
                      QStringLiteral("--print-socket"), QStringLiteral("--print-ipc-socket")});
    QVERIFY2(nestedProc.waitForStarted(ProcessLimits::kAnswerMs), qPrintable(nestedProc.errorString()));

    QByteArray stdoutBuf;
    QStringList nestedLines;
    QElapsedTimer deadline;
    deadline.start();
    while (nestedLines.size() < 2 && deadline.elapsed() < ProcessLimits::kAnswerMs
           && nestedProc.state() != QProcess::NotRunning) {
        hostComp.display().dispatchPending(5);
        (void)hostRenderer.renderFrame(hostComp, static_cast<std::uint32_t>(hostClock.elapsed()));
        if (nestedProc.waitForReadyRead(10) || nestedProc.bytesAvailable() > 0) {
            stdoutBuf.append(nestedProc.readAllStandardOutput());
            int nl = -1;
            while ((nl = stdoutBuf.indexOf('\n')) != -1) {
                const QString line = QString::fromUtf8(stdoutBuf.left(nl)).trimmed();
                stdoutBuf.remove(0, nl + 1);
                if (!line.isEmpty()) {
                    nestedLines.append(line);
                }
            }
        }
    }
    QVERIFY2(nestedLines.size() >= 2,
             qPrintable(QStringLiteral("nested stderr: ") + QString::fromUtf8(nestedProc.readAllStandardError())));
    const QString nestedWaylandSock = nestedLines[0];
    const QString nestedIpcSock = nestedLines[1];
    QVERIFY(!nestedWaylandSock.isEmpty());
    QVERIFY(!nestedIpcSock.isEmpty());

    // 3. Connect a Wayland SHM client to NESTED Phosphor drawing solid bright green (120x100).
    SimpleClient innerClient;
    const auto clientGuard = qScopeGuard([&]() {
        innerClient.destroy();
    });
    const QByteArray nestedSockUtf8 = nestedWaylandSock.toUtf8();
    QVERIFY(innerClient.mapSolidRect(nestedSockUtf8.constData(), 120, 100, 0xFF00FF00u));

    // Pump host compositor so nested Phosphor renders innerClient, reads back to host SHM,
    // commits to host xdg_toplevel, and host Phosphor renders that xdg_toplevel.
    int hostPeriodMs = 0;
    qint64 longestHostGapMs = 0;
    QElapsedTimer hostStepClock;
    hostStepClock.start();
    auto runCtl = [&](const QStringList& args, QByteArray& outStdout) -> int {
        QProcess ctl;
        const auto ctlGuard = qScopeGuard([&]() {
            stopProcess(ctl);
        });
        ctl.setProcessEnvironment(env);
        ctl.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH), ProcessLimits::withCallLimit(args));
        QElapsedTimer waitT;
        waitT.start();
        while (ctl.state() != QProcess::NotRunning && waitT.elapsed() < ProcessLimits::kCtlMs) {
            if (hostStepClock.elapsed() >= hostPeriodMs) {
                hostComp.display().dispatchPending(5);
                (void)hostRenderer.renderFrame(hostComp, static_cast<std::uint32_t>(hostClock.elapsed()));
                longestHostGapMs = std::max(longestHostGapMs, hostStepClock.restart());
                // The wl_buffer.release of the last frame goes out right after its release point, as from a real host.
                hostComp.display().dispatchPending(5);
            }
            ctl.waitForFinished(10);
        }
        longestHostGapMs = std::max(longestHostGapMs, hostStepClock.elapsed());
        if (ctl.state() != QProcess::NotRunning) {
            ctl.kill();
            ctl.waitForFinished(2000);
            return -1;
        }
        if (ctl.exitStatus() != QProcess::NormalExit) {
            return -2;
        }
        outStdout = ctl.readAllStandardOutput();
        return ctl.exitCode();
    };

    QByteArray renderNowOut;
    QCOMPARE(
        runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"), QStringLiteral("test.renderNow")},
               renderNowOut),
        0);

    // Wait for host compositor to see the mapped nested xdg_toplevel and receive its green SHM pixels.
    deadline.restart();
    bool sawGreenOnHost = false;
    QImage hostImg;
    // Sample at (60, 80) to stay well inside the 120x100 green inner client below the 42 px SSD titlebar.
    while (deadline.elapsed() < ProcessLimits::kAnswerMs && !sawGreenOnHost) {
        pumpHost(20);
        if (hostRenderer.captureOutput(hostComp, hostOutId, hostImg) && hostImg.width() == 320
            && hostImg.height() == 240) {
            const uchar* px = hostImg.constScanLine(80) + 60 * 4;
            if (px[0] <= 3 && px[1] >= 252 && px[2] <= 3 && px[3] == 255) {
                sawGreenOnHost = true;
            }
        }
    }
    QVERIFY2(sawGreenOnHost, "Host compositor did not receive green client pixels presented by nested Phosphor");
    verifyPixelNear(hostImg, 60, 80, 0, 255, 0, 255);
    // Outside nested 200x160 window on host 320x240 output: host black background.
    verifyPixelNear(hostImg, 280, 200, 0, 0, 0, 255);

    // A recording of the nested output keeps up with the frame clock. The host owns each presented buffer until it
    // releases it, so the recording must not read back the presented buffer itself.
    {
        QByteArray debugOut;
        QCOMPARE(runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"),
                         QStringLiteral("test.setDebugMode"), QStringLiteral("--arg"),
                         QStringLiteral("mode=damage=rerender")},
                        debugOut),
                 0);
        const QString recordPath = m_runtimeDir->path() + QStringLiteral("/nested-record.rgba");
        QByteArray startOut;
        QCOMPARE(runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"),
                         QStringLiteral("test.recordStart"), QStringLiteral("--arg"), QStringLiteral("output="),
                         QStringLiteral("--arg"), QStringLiteral("path=") + recordPath},
                        startOut),
                 0);
        // Count the frames that reach the host, and not the frames of one second, because a busy machine is slow. A
        // recording that waits for the host needs a second for each frame, so it does not reach the count in time.
        const auto framesOnHost = [&]() -> std::uint64_t {
            const ViewHot* const view =
                hostComp.stackingOrder().empty() ? nullptr : hostComp.views().hot(hostComp.stackingOrder().front());
            const SurfaceHot* const surface = view ? hostComp.surfaces().hot(view->surface) : nullptr;
            return surface ? surface->committed.contentSerial : 0;
        };
        const std::uint64_t framesAtStart = framesOnHost();
        QVERIFY(framesAtStart > 0);
        QElapsedTimer recordClock;
        recordClock.start();
        while (framesOnHost() < framesAtStart + 25 && recordClock.elapsed() < 15000) {
            pumpHost(20);
        }
        QByteArray stopOut;
        QCOMPARE(runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"),
                         QStringLiteral("test.recordStop")},
                        stopOut),
                 0);
        const QJsonObject stats = QJsonDocument::fromJson(stopOut).object();
        QVERIFY2(stats.value(QStringLiteral("ok")).toBool(), stopOut.constData());
        QVERIFY2(stats.value(QStringLiteral("framesPresented")).toInt() >= 20, stopOut.constData());
        QVERIFY2(stats.value(QStringLiteral("readbackMsAverage")).toDouble() < 100.0, stopOut.constData());

        // The last recorded frame shows what test.capture shows, in the same channel order.
        const QString capturePath = m_runtimeDir->path() + QStringLiteral("/nested-capture.png");
        QByteArray captureOut;
        QCOMPARE(runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"),
                         QStringLiteral("test.capture"), QStringLiteral("--arg"), QStringLiteral("output="),
                         QStringLiteral("--arg"), QStringLiteral("pngPath=") + capturePath},
                        captureOut),
                 0);
        const QImage captured = QImage(capturePath).convertToFormat(QImage::Format_RGBA8888);
        QCOMPARE(captured.size(), QSize(200, 160));

        // The host gives the presented buffer back only when it has the next frame. A capture that waits for that
        // buffer always runs into the time limit of the wait. So count how the waits end. The time of a call only shows
        // how busy the machine is.
        struct Waits
        {
            int released = 0;
            int timedOut = 0;
        };
        const auto readWaits = [&](Waits& waits) {
            QByteArray dumpOut;
            QCOMPARE(
                runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"), QStringLiteral("test.dump")},
                       dumpOut),
                0);
            const QJsonObject counters =
                QJsonDocument::fromJson(dumpOut).object().value(QStringLiteral("stats")).toObject();
            QVERIFY(counters.contains(QStringLiteral("hostBufferWaitsReleased")));
            waits = {.released = counters.value(QStringLiteral("hostBufferWaitsReleased")).toInt(),
                     .timedOut = counters.value(QStringLiteral("hostBufferWaitsTimedOut")).toInt()};
        };
        // One capture, while the host takes a frame each periodMs. It gives the waits, the longest time without a frame
        // of the host, and the time of the call. The host takes no frame between two captures.
        constexpr int kStopped = std::numeric_limits<int>::max();
        qint64 hostGapMs = 0;
        qint64 callMs = 0;
        const auto captureOnce = [&](int periodMs, Waits& waits) {
            Waits before;
            readWaits(before);
            hostPeriodMs = periodMs;
            longestHostGapMs = 0;
            hostStepClock.restart();
            QElapsedTimer callClock;
            callClock.start();
            QCOMPARE(runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"),
                             QStringLiteral("test.capture"), QStringLiteral("--arg"), QStringLiteral("output="),
                             QStringLiteral("--arg"), QStringLiteral("pngPath=") + capturePath},
                            captureOut),
                     0);
            callMs = callClock.elapsed();
            hostGapMs = longestHostGapMs;
            hostPeriodMs = kStopped;
            QCOMPARE(QImage(capturePath).convertToFormat(QImage::Format_RGBA8888), captured);
            Waits after;
            readWaits(after);
            waits = {.released = after.released - before.released, .timedOut = after.timedOut - before.timedOut};
        };
        Waits waits;

        // A host that takes each frame costs no time limit. On a busy machine it can miss one, so two good captures are
        // enough.
        int good = 0;
        qint64 freeCallMs = 0;
        for (deadline.restart();
             good < 2 && !QTest::currentTestFailed() && deadline.elapsed() < ProcessLimits::kAnswerMs;) {
            captureOnce(0, waits);
            if (waits.timedOut == 0) {
                ++good;
                freeCallMs = callMs;
            }
        }
        QCOMPARE(good, 2);

        // A host with a copy of the frame, or without release points, gives no buffer to wait for.
        const bool hostHoldsBuffers = dmabufHost && hostComp.syncObj().drmFd() >= 0;
        if (hostHoldsBuffers) {
            // The captures use up all three buffers. The next capture waits for the oldest one, and the host gives that
            // one back when it takes its next frame. The host takes it later than a capture without a wait would end.
            int released = 0;
            for (deadline.restart();
                 released < 4 && !QTest::currentTestFailed() && deadline.elapsed() < ProcessLimits::kAnswerMs;) {
                captureOnce(int(freeCallMs) + 200, waits);
                // The time limit is one second. When it ends between two frames of the host, the capture waited for a
                // buffer that the host does not give back.
                QVERIFY2(waits.timedOut == 0 || hostGapMs >= 900, qPrintable(QStringLiteral("%1 ms").arg(hostGapMs)));
                released += waits.released;
            }
            QVERIFY(released >= 4);
        }

        // A host that takes no frame at all costs a capture one time limit, not two.
        int timedOut = 0;
        for (int i = 0; i < 5; ++i) {
            captureOnce(kStopped, waits);
            QVERIFY2(waits.timedOut <= 1, qPrintable(QString::number(waits.timedOut)));
            timedOut += waits.timedOut;
        }
        QCOMPARE(timedOut > 0, hostHoldsBuffers);
        hostPeriodMs = 0;
        const qint64 frameBytes = 200 * 160 * 4;
        QFile recording(recordPath);
        QVERIFY(recording.open(QIODevice::ReadOnly));
        QVERIFY(recording.size() >= frameBytes);
        QCOMPARE(recording.size() % frameBytes, 0);
        QVERIFY(recording.seek(recording.size() - frameBytes));
        const QByteArray lastFrame = recording.read(frameBytes);
        recording.close();
        const QImage recordedFrame(reinterpret_cast<const uchar*>(lastFrame.constData()), 200, 160, 200 * 4,
                                   QImage::Format_RGBA8888);
        QCOMPARE(recordedFrame, captured);
        QFile::remove(recordPath);
        QFile::remove(capturePath);
        QCOMPARE(runCtl({QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"),
                         QStringLiteral("test.setDebugMode"), QStringLiteral("--arg"), QStringLiteral("mode=none")},
                        debugOut),
                 0);
    }

    // 4. Send a same-size configure(200, 160) and verify nested Phosphor commits the ack cleanly.
    QVERIFY2(!hostComp.stackingOrder().empty(),
             qPrintable(QStringLiteral("nestedState=%1 exitCode=%2 stderr=%3")
                            .arg(static_cast<int>(nestedProc.state()))
                            .arg(nestedProc.exitCode())
                            .arg(QString::fromUtf8(nestedProc.readAllStandardError()))));
    const ViewId hostViewId = hostComp.stackingOrder().front();
    const ViewHot* const hostView = hostComp.views().hot(hostViewId);
    QVERIFY(hostView != nullptr);
    const XdgToplevelId hostTlId = hostView->toplevel;
    QVERIFY(hostTlId.isValid());
    const XdgToplevelHot* const hostTl = hostComp.xdgToplevels().hot(hostTlId);
    QVERIFY(hostTl != nullptr);
    const XdgSurfaceId hostXdgSurfId = hostTl->xdgSurface;
    QVERIFY(hostXdgSurfId.isValid());

    const std::uint32_t sameSizeSerial = hostComp.xdgShell().sendToplevelConfigure(hostTlId, 200, 160);
    hostComp.display().flushClients();
    bool sameSizeAcked = false;
    deadline.restart();
    while (deadline.elapsed() < ProcessLimits::kAnswerMs && !sameSizeAcked) {
        pumpHost(20);
        if (const XdgSurfaceHot* xsh = hostComp.xdgSurfaces().hot(hostXdgSurfId)) {
            if (xsh->lastAckedSerial == sameSizeSerial) {
                sameSizeAcked = true;
            }
        }
    }
    QVERIFY2(sameSizeAcked, "Nested Phosphor did not commit ack_configure for same-size configure");

    // 5. Send host xdg_toplevel.configure(121, 91) and verify nested output resizes to 121x91.
    hostComp.xdgShell().sendToplevelConfigure(hostTlId, 121, 91);
    hostComp.display().flushClients();

    bool resizedObserved = false;
    QByteArray lastDumpOut;
    int lastDumpRc = 0;
    deadline.restart();
    while (deadline.elapsed() < ProcessLimits::kAnswerMs && !resizedObserved) {
        pumpHost(30);
        QByteArray dumpOut;
        lastDumpRc = runCtl(
            {QStringLiteral("--socket"), nestedIpcSock, QStringLiteral("call"), QStringLiteral("test.dump")}, dumpOut);
        if (lastDumpRc == 0) {
            lastDumpOut = dumpOut;
            const QJsonDocument doc = QJsonDocument::fromJson(dumpOut);
            const QJsonArray outputs = doc.object().value(QStringLiteral("outputs")).toArray();
            if (!outputs.isEmpty()) {
                const QJsonObject out0 = outputs.at(0).toObject();
                if (out0.value(QStringLiteral("pixelWidth")).toInt() == 121
                    && out0.value(QStringLiteral("pixelHeight")).toInt() == 91) {
                    QCOMPARE(doc.object().value(QStringLiteral("validationErrors")).toInt(-1), 0);
                    resizedObserved = true;
                }
            }
        }
    }
    QVERIFY2(resizedObserved,
             qPrintable(QStringLiteral("Nested Phosphor did not resize output on host xdg_toplevel.configure(121, 91); "
                                       "lastDumpRc=%1 lastDump=%2 procState=%3 stderr=%4")
                            .arg(lastDumpRc)
                            .arg(QString::fromUtf8(lastDumpOut))
                            .arg(static_cast<int>(nestedProc.state()))
                            .arg(QString::fromUtf8(nestedProc.readAllStandardError()))));

    // 6. Send host xdg_toplevel.close and verify closing the last host window stops nested Phosphor cleanly.
    hostComp.xdgShell().sendToplevelClose(hostTlId);
    hostComp.display().flushClients();

    deadline.restart();
    while (nestedProc.state() != QProcess::NotRunning && deadline.elapsed() < ProcessLimits::kAnswerMs) {
        hostComp.display().dispatchPending(5);
        nestedProc.waitForFinished(20);
    }
    QCOMPARE(nestedProc.state(), QProcess::NotRunning);
    QCOMPARE(nestedProc.exitStatus(), QProcess::NormalExit);
    QCOMPARE(nestedProc.exitCode(), 0);

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase3Nested::nestedHarnessScriptsCaptureAndDump()
{
    QProcess compositorProc;
    const auto procGuard = qScopeGuard([&]() {
        stopProcess(compositorProc);
    });

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), m_runtimeDir->path());
    env.remove(QStringLiteral("WAYLAND_DISPLAY"));
    env.remove(QStringLiteral("PHOSPHOR_SOCKET"));
    env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    compositorProc.setProcessEnvironment(env);
    compositorProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                         {QStringLiteral("--backend=headless"), QStringLiteral("--test-mode"),
                          QStringLiteral("--vulkan-validation"), QStringLiteral("--output"), QStringLiteral("144x96"),
                          QStringLiteral("--print-socket"), QStringLiteral("--print-ipc-socket")});
    QVERIFY2(compositorProc.waitForStarted(ProcessLimits::kAnswerMs), qPrintable(compositorProc.errorString()));

    const QStringList lines = readCompleteStdoutLines(compositorProc, 2, ProcessLimits::kAnswerMs);
    QVERIFY2(lines.size() >= 2,
             qPrintable(QStringLiteral("stderr: ") + QString::fromUtf8(compositorProc.readAllStandardError())));

    QProcessEnvironment scriptEnv = env;
    scriptEnv.insert(QStringLiteral("PHOSPHOR_SOCKET"), lines[1]);
    // The scripts find phosphorctl in <build>/bin, as the build lays it out.
    scriptEnv.remove(QStringLiteral("PHOSPHORCTL_BIN"));
    scriptEnv.insert(
        QStringLiteral("PHOSPHOR_BUILD_DIR"),
        QFileInfo(QStringLiteral(PHOSPHORCTL_BINARY_PATH)).absoluteDir().absoluteFilePath(QStringLiteral("..")));

    // Verify scripts/nested/dump-windows.sh
    QProcess dumpProc;
    const auto dumpGuard = qScopeGuard([&]() {
        stopProcess(dumpProc);
    });
    dumpProc.setProcessEnvironment(scriptEnv);
    dumpProc.start(QStringLiteral(PHOSPHOR_NESTED_SCRIPTS_DIR "/dump-windows.sh"));
    QVERIFY2(dumpProc.waitForFinished(ProcessLimits::kScriptMs), qPrintable(dumpProc.errorString()));
    QCOMPARE(dumpProc.exitStatus(), QProcess::NormalExit);
    QCOMPARE(dumpProc.exitCode(), 0);
    const QJsonDocument dumpDoc = QJsonDocument::fromJson(dumpProc.readAllStandardOutput());
    QVERIFY(dumpDoc.isObject());
    QCOMPARE(dumpDoc.object().value(QStringLiteral("outputs")).toArray().size(), 1);

    // Verify scripts/nested/capture.sh with a relative path
    QProcess capProc;
    const auto capGuard = qScopeGuard([&]() {
        stopProcess(capProc);
    });
    capProc.setProcessEnvironment(scriptEnv);
    capProc.setWorkingDirectory(m_runtimeDir->path());
    capProc.start(QStringLiteral(PHOSPHOR_NESTED_SCRIPTS_DIR "/capture.sh"), {QStringLiteral("harness-capture.png")});
    QVERIFY2(capProc.waitForFinished(ProcessLimits::kScriptMs), qPrintable(capProc.errorString()));
    QCOMPARE(capProc.exitStatus(), QProcess::NormalExit);
    QVERIFY2(capProc.exitCode() == 0,
             qPrintable(QStringLiteral("capture.sh rc=%1 err=%2 compositorState=%3 stderr=%4")
                            .arg(capProc.exitCode())
                            .arg(QString::fromUtf8(capProc.readAllStandardError()))
                            .arg(static_cast<int>(compositorProc.state()))
                            .arg(QString::fromUtf8(compositorProc.readAllStandardError()))));

    const QString pngPath = m_runtimeDir->path() + QStringLiteral("/harness-capture.png");
    QImage img(pngPath);
    QVERIFY(!img.isNull());
    QCOMPARE(img.size(), QSize(144, 96));

    // Verify scripts/nested/record.sh. Each run has a process group of its own. A run must leave no process in its
    // group, and the guard kills every group when a check fails.
    std::vector<pid_t> recordGroups;
    const auto recordGroupsGuard = qScopeGuard([&recordGroups]() {
        for (const pid_t group : recordGroups) {
            ::kill(-group, SIGKILL);
        }
    });
    const auto startRecord = [&](QProcess& proc, const QStringList& args,
                                 const QProcessEnvironment& env = QProcessEnvironment()) {
        proc.setProcessEnvironment(env.isEmpty() ? scriptEnv : env);
        proc.setWorkingDirectory(m_runtimeDir->path());
        proc.setChildProcessModifier([]() {
            ::setpgid(0, 0);
        });
        proc.start(QStringLiteral(PHOSPHOR_NESTED_SCRIPTS_DIR "/record.sh"), args);
        if (proc.waitForStarted(ProcessLimits::kAnswerMs)) {
            recordGroups.push_back(static_cast<pid_t>(proc.processId()));
        }
    };
    // Take the group id before the process ends: processId() is 0 after the end, and kill(0, 0) tests the own group.
    const auto groupLeft = [](pid_t group) {
        return group <= 0 || ::kill(-group, 0) == 0;
    };
    const auto runRecord = [&](const QStringList& args, int timeoutMs) {
        QProcess proc;
        startRecord(proc, args);
        const pid_t group = static_cast<pid_t>(proc.processId());
        const bool finished = proc.waitForFinished(timeoutMs);
        if (!finished) {
            stopProcess(proc);
        }
        const bool clean = group > 0 && !groupLeft(group);
        return finished && clean && proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
    };
    // After each run of record.sh, no recording is left.
    const auto recordingLeft = [&scriptEnv]() {
        QProcess ctl;
        ctl.setProcessEnvironment(scriptEnv);
        ctl.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH),
                  ProcessLimits::withCallLimit({QStringLiteral("--socket"),
                                                scriptEnv.value(QStringLiteral("PHOSPHOR_SOCKET")),
                                                QStringLiteral("call"), QStringLiteral("test.recordStop")}));
        ctl.waitForFinished(ProcessLimits::kCtlMs);
        // A recording that ended with an error fails the call too.
        return !ctl.readAllStandardError().contains("No single recording");
    };

    // A descriptor that the caller passes on, such as the lock of a run-slot slot, must not reach a child that can
    // outlive the script. The marker is a named file, opened without O_CLOEXEC, so that /proc shows its path in each
    // process that holds it.
    const QString markerPath = m_runtimeDir->path() + QStringLiteral("/inherited-marker");
    const int inherited = ::open(QFile::encodeName(markerPath).constData(), O_CREAT | O_RDWR, 0600);
    QVERIFY(inherited >= 0);
    const QString markerTarget = QFileInfo(markerPath).canonicalFilePath();
    const auto closeInherited = qScopeGuard([inherited, markerPath]() {
        ::close(inherited);
        QFile::remove(markerPath);
    });
    // Whether the process holds the marker, or nothing when its descriptors could not be read, for example because
    // it ended already. Each process has at least stdin, stdout and stderr.
    const auto holdsMarker = [&markerTarget](qint64 pid) -> std::optional<bool> {
        // Each entry is a link. QDir lists a link to a regular file among the files, and one to a socket or a pipe
        // among the system entries.
        const QDir fdDir(QStringLiteral("/proc/%1/fd").arg(pid));
        const QStringList fds = fdDir.entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot);
        if (fds.size() < 3) {
            return std::nullopt;
        }
        return std::any_of(fds.cbegin(), fds.cend(), [&](const QString& fd) {
            return QFile::symLinkTarget(fdDir.filePath(fd)) == markerTarget;
        });
    };
    // Stop a process only while its name still shows that it is the ffmpeg of the test, never a reused pid.
    const auto stopFfmpeg = [](qint64 pid) {
        QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
        if (pid > 0 && comm.open(QIODevice::ReadOnly) && comm.readAll().trimmed() == "ffmpeg") {
            ::kill(static_cast<pid_t>(pid), SIGKILL);
        }
    };
    const auto findChild = [](qint64 parentPid, const QByteArray& name) -> qint64 {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ProcessLimits::kAnswerMs) {
            QFile children(QStringLiteral("/proc/%1/task/%1/children").arg(parentPid));
            if (children.open(QIODevice::ReadOnly)) {
                for (const QByteArray& child : children.readAll().split(' ')) {
                    QFile comm(QStringLiteral("/proc/%1/comm").arg(QString::fromLatin1(child.trimmed())));
                    if (!child.trimmed().isEmpty() && comm.open(QIODevice::ReadOnly)
                        && comm.readAll().trimmed() == name) {
                        return child.trimmed().toLongLong();
                    }
                }
            }
            QTest::qWait(20);
        }
        return 0;
    };

    // Whether ffmpeg opened the FIFO of record.sh. Before that, the recording has no reader.
    const auto readsStream = [](qint64 pid) {
        const QDir fdDir(QStringLiteral("/proc/%1/fd").arg(pid));
        const QStringList fds = fdDir.entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot);
        return std::any_of(fds.cbegin(), fds.cend(), [&](const QString& fd) {
            return QFile::symLinkTarget(fdDir.filePath(fd)).endsWith(QLatin1String("/frames.fifo"));
        });
    };
    // All output of the process until now. A check also reads it when it passes, so the process object keeps it.
    const auto outputOf = [](QProcess& proc) -> QByteArray {
        const QByteArray output =
            proc.property("output").toByteArray() + proc.readAllStandardOutput() + proc.readAllStandardError();
        proc.setProperty("output", output);
        return output;
    };
    // QProcess::waitForFinished() is false for a process that ended before the call.
    const auto hasEnded = [](QProcess& proc, int timeoutMs) {
        return proc.state() == QProcess::NotRunning || proc.waitForFinished(timeoutMs);
    };

    // A raw stream needs no encoder.
    {
        QProcess rawProc;
        startRecord(rawProc, {QStringLiteral("harness-record.rgba"), QStringLiteral("1")});
        const auto scriptPid = static_cast<qint64>(rawProc.processId());
        const qint64 sleepPid = findChild(scriptPid, "sleep");
        QVERIFY2(sleepPid > 0, "record.sh started no sleep");
        QVERIFY2(holdsMarker(scriptPid) == true, "record.sh did not inherit the marker, so the check tests nothing");
        QVERIFY2(holdsMarker(sleepPid) == false, "the sleep of record.sh inherited a descriptor of the caller");
        QVERIFY2(hasEnded(rawProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh did not finish: ") + outputOf(rawProc)).constData());
        QVERIFY2(rawProc.exitCode() == 0, outputOf(rawProc).constData());
        QVERIFY(!groupLeft(static_cast<pid_t>(scriptPid)));
    }
    const QFileInfo recorded(m_runtimeDir->path() + QStringLiteral("/harness-record.rgba"));
    const qint64 frameBytes = 144 * 96 * 4;
    QVERIFY(recorded.size() >= frameBytes);
    QCOMPARE(recorded.size() % frameBytes, 0);
    QVERIFY(!recordingLeft());

    // A duration that is not a number fails before the recording starts.
    QCOMPARE(runRecord({QStringLiteral("harness-bad.rgba"), QStringLiteral("abc")}, 10000), 2);
    QVERIFY(!recordingLeft());

    // A signal stops the recording at once.
    {
        QProcess termProc;
        // The time to record is longer than all waits here, so only the signal can end the script in time.
        startRecord(termProc, {QStringLiteral("harness-term.rgba"), QStringLiteral("300")});
        const auto termGroup = static_cast<pid_t>(termProc.processId());
        const QString termPath = m_runtimeDir->path() + QStringLiteral("/harness-term.rgba");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(termPath).size() > 0, ProcessLimits::kAnswerMs);
        termProc.terminate();
        QVERIFY2(hasEnded(termProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh did not stop after SIGTERM: ") + outputOf(termProc)).constData());
        QVERIFY2(termProc.exitCode() == 143, outputOf(termProc).constData());
        QVERIFY(!groupLeft(termGroup));
        QVERIFY(!recordingLeft());
    }

    // record.sh keeps its work folder in TMPDIR, so the test can check that each run removes it.
    const QString workParent = m_runtimeDir->path() + QStringLiteral("/record-tmp");
    QVERIFY(QDir().mkpath(workParent));
    QProcessEnvironment workEnv = scriptEnv;
    workEnv.insert(QStringLiteral("TMPDIR"), workParent);
    const auto workLeft = [&workParent]() {
        return !QDir(workParent).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty();
    };

    // A Ctrl-C during the start call also stops the recording. A slow phosphorctl keeps the call running, and the
    // signal goes to the whole process group, as from a terminal.
    {
        const QString slowCtl = m_runtimeDir->path() + QStringLiteral("/slow-phosphorctl");
        const QString slowStarted = m_runtimeDir->path() + QStringLiteral("/slow-started");
        QFile script(slowCtl);
        QVERIFY(script.open(QIODevice::WriteOnly));
        // The compositor starts the recording, and the call returns one second later. The signal comes in between.
        const QByteArray ctl = QByteArrayLiteral("\"" PHOSPHORCTL_BINARY_PATH "\"");
        script.write(QByteArrayLiteral("#!/bin/sh\n") + "case \"$*\" in\n" + "*test.recordStart*)\n" + "    out=$("
                     + ctl + " \"$@\")\n" + "    rc=$?\n" + "    : >\"" + QFile::encodeName(slowStarted) + "\"\n"
                     + "    sleep 1\n" + "    printf '%s\\n' \"$out\"\n" + "    exit \"$rc\" ;;\n" + "esac\n" + "exec "
                     + ctl + " \"$@\"\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QProcessEnvironment slowEnv = workEnv;
        slowEnv.insert(QStringLiteral("PHOSPHORCTL_BIN"), slowCtl);
        QProcess intProc;
        startRecord(intProc, {QStringLiteral("harness-int.rgba"), QStringLiteral("30")}, slowEnv);
        const auto intGroup = static_cast<pid_t>(intProc.processId());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(slowStarted), ProcessLimits::kAnswerMs);
        ::kill(-intGroup, SIGINT);
        QVERIFY2(hasEnded(intProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh did not stop after SIGINT: ") + outputOf(intProc)).constData());
        QVERIFY2(intProc.exitCode() == 130, outputOf(intProc).constData());
        QVERIFY(!groupLeft(intGroup));
        QVERIFY2(!recordingLeft(), "a SIGINT during test.recordStart left the recording running");
        QVERIFY(!workLeft());
    }

    // CMake sets PHOSPHOR_TEST_REQUIRE_FFMPEG when it finds the tools at configure time. Then a missing tool fails
    // the test, so a CI job cannot skip these cases without a trace.
    const bool toolsFound = !QStandardPaths::findExecutable(QStringLiteral("ffmpeg")).isEmpty()
        && !QStandardPaths::findExecutable(QStringLiteral("setsid")).isEmpty()
        && !QStandardPaths::findExecutable(QStringLiteral("setpriv")).isEmpty();
    if (!toolsFound) {
        if (qEnvironmentVariable("PHOSPHOR_TEST_REQUIRE_FFMPEG") == QLatin1String("1")) {
            QFAIL("CMake found ffmpeg, setsid and setpriv, but the test does not find them in PATH");
        }
        QSKIP("ffmpeg, setsid or setpriv is not in PATH, so the record.sh cases with ffmpeg do not run");
    }
    QProcess ffProc;
    startRecord(ffProc, {QStringLiteral("harness-ffmpeg.mp4"), QStringLiteral("2")});
    const auto scriptPid = static_cast<qint64>(ffProc.processId());
    const qint64 ffmpegPid = findChild(scriptPid, "ffmpeg");
    QVERIFY2(ffmpegPid > 0, "record.sh started no ffmpeg");
    // ffmpeg has a session of its own, so the guard of the process groups does not reach it.
    const auto killFfmpeg = qScopeGuard([&stopFfmpeg, ffmpegPid]() {
        stopFfmpeg(ffmpegPid);
    });
    QVERIFY2(holdsMarker(scriptPid) == true, "record.sh did not inherit the marker, so the check tests nothing");
    QVERIFY2(holdsMarker(ffmpegPid) == false, "ffmpeg inherited a descriptor of the caller");
    QVERIFY2(hasEnded(ffProc, ProcessLimits::kScriptMs),
             (QByteArrayLiteral("record.sh with ffmpeg did not finish: ") + outputOf(ffProc)).constData());
    QVERIFY2(ffProc.exitCode() == 0, outputOf(ffProc).constData());
    QVERIFY(!groupLeft(static_cast<pid_t>(scriptPid)));
    QVERIFY(::kill(static_cast<pid_t>(ffmpegPid), 0) != 0);
    QVERIFY(QFileInfo(m_runtimeDir->path() + QStringLiteral("/harness-ffmpeg.mp4")).size() > 0);
    QVERIFY(!recordingLeft());

    // On a busy machine ffmpeg starts late, here after the time to record. The recording waits for it. This ffmpeg
    // starts when the test makes a file.
    const QString startFfmpeg = m_runtimeDir->path() + QStringLiteral("/start-ffmpeg");
    const auto allowFfmpeg = [&startFfmpeg]() {
        QFile file(startFfmpeg);
        return file.open(QIODevice::WriteOnly);
    };
    const QString lateDir = m_runtimeDir->path() + QStringLiteral("/late");
    QVERIFY(QDir().mkpath(lateDir));
    QFile lateFfmpeg(lateDir + QStringLiteral("/ffmpeg"));
    QVERIFY(lateFfmpeg.open(QIODevice::WriteOnly));
    lateFfmpeg.write("#!/bin/sh\nwhile [ ! -e \"" + QFile::encodeName(startFfmpeg) + "\" ]; do sleep 0.1; done\nexec \""
                     + QFile::encodeName(QStandardPaths::findExecutable(QStringLiteral("ffmpeg"))) + "\" \"$@\"\n");
    lateFfmpeg.close();
    QVERIFY(lateFfmpeg.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    QProcessEnvironment lateEnv = workEnv;
    lateEnv.insert(QStringLiteral("PATH"), lateDir + QLatin1Char(':') + workEnv.value(QStringLiteral("PATH")));
    {
        QProcess lateProc;
        startRecord(lateProc, {QStringLiteral("harness-late.mp4"), QStringLiteral("1")}, lateEnv);
        const qint64 latePid = findChild(static_cast<qint64>(lateProc.processId()), "ffmpeg");
        QVERIFY2(latePid > 0, "record.sh started no ffmpeg");
        const auto killFfmpeg = qScopeGuard([&stopFfmpeg, latePid]() {
            stopFfmpeg(latePid);
        });
        QVERIFY2(!hasEnded(lateProc, 2000), outputOf(lateProc).constData());
        QVERIFY(allowFfmpeg());
        QVERIFY2(hasEnded(lateProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh with a late ffmpeg did not finish: ") + outputOf(lateProc)).constData());
        QVERIFY2(lateProc.exitCode() == 0, outputOf(lateProc).constData());
        QVERIFY(QFileInfo(m_runtimeDir->path() + QStringLiteral("/harness-late.mp4")).size() > 0);
        QVERIFY(!recordingLeft());
        QVERIFY(!workLeft());
    }

    // A Ctrl-C before ffmpeg opens the FIFO ends soon too. Without the release of the FIFO, the script would wait
    // 30 s and then kill ffmpeg. No video exists, so the status is 1.
    {
        QVERIFY(QFile::remove(startFfmpeg));
        QProcess earlyProc;
        startRecord(earlyProc, {QStringLiteral("harness-early.mp4"), QStringLiteral("30")}, lateEnv);
        const auto earlyGroup = static_cast<pid_t>(earlyProc.processId());
        const qint64 earlyFfmpeg = findChild(earlyGroup, "ffmpeg");
        QVERIFY2(earlyFfmpeg > 0, "record.sh started no ffmpeg");
        const auto killFfmpeg = qScopeGuard([&stopFfmpeg, earlyFfmpeg]() {
            stopFfmpeg(earlyFfmpeg);
        });
        QVERIFY(!readsStream(earlyFfmpeg));
        ::kill(-earlyGroup, SIGINT);
        // The recording stops while it has no reader. Only after that, ffmpeg opens the FIFO.
        QTRY_VERIFY2_WITH_TIMEOUT(outputOf(earlyProc).contains("no reader opened the FIFO"),
                                  outputOf(earlyProc).constData(), ProcessLimits::kAnswerMs);
        // The signal ended the script, and not its own limit for a stream that does not start.
        QVERIFY2(!outputOf(earlyProc).contains("the stream did not start"), outputOf(earlyProc).constData());
        QVERIFY(allowFfmpeg());
        QElapsedTimer earlyTimer;
        earlyTimer.start();
        QVERIFY2(hasEnded(earlyProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh did not stop after SIGINT: ") + outputOf(earlyProc)).constData());
        QVERIFY2(earlyTimer.elapsed() < 25000, "record.sh waited for the ffmpeg kill");
        QVERIFY2(earlyProc.exitCode() == 1, outputOf(earlyProc).constData());
        QVERIFY(!groupLeft(earlyGroup));
        QVERIFY(!recordingLeft());
        QVERIFY(!workLeft());
    }

    // A Ctrl-C to the process group, and a second one during the cleanup, stop the recording. ffmpeg runs in a session
    // of its own, so it reads the end of the stream and finishes its file. The script then exits with 130, not 1.
    {
        QProcess intProc;
        startRecord(intProc, {QStringLiteral("harness-int.mp4"), QStringLiteral("30")}, workEnv);
        const auto intGroup = static_cast<pid_t>(intProc.processId());
        const qint64 intFfmpeg = findChild(intGroup, "ffmpeg");
        QVERIFY2(intFfmpeg > 0, "record.sh started no ffmpeg");
        const auto killFfmpeg = qScopeGuard([&stopFfmpeg, intFfmpeg]() {
            stopFfmpeg(intFfmpeg);
        });
        // The FIFO is in the work folder, so the later check of its removal tests something.
        QVERIFY2(workLeft(), "record.sh made no work folder in TMPDIR");
        QTRY_VERIFY2_WITH_TIMEOUT(readsStream(intFfmpeg), "ffmpeg did not open the stream", 30000);
        QTest::qWait(500);
        ::kill(-intGroup, SIGINT);
        QTest::qWait(50);
        ::kill(-intGroup, SIGINT);
        QVERIFY2(hasEnded(intProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh did not stop after SIGINT: ") + outputOf(intProc)).constData());
        QVERIFY2(intProc.exitCode() == 130, outputOf(intProc).constData());
        QVERIFY(!groupLeft(intGroup));
        QVERIFY(::kill(static_cast<pid_t>(intFfmpeg), 0) != 0);
        QVERIFY(QFileInfo(m_runtimeDir->path() + QStringLiteral("/harness-int.mp4")).size() > 0);
        QVERIFY(!recordingLeft());
        QVERIFY(!workLeft());
    }

    // A run of 0 seconds stops as soon as ffmpeg opens the FIFO, maybe before the first frame.
    {
        QProcess zeroProc;
        startRecord(zeroProc, {QStringLiteral("harness-zero.mp4"), QStringLiteral("0")});
        const auto zeroGroup = static_cast<pid_t>(zeroProc.processId());
        QVERIFY2(hasEnded(zeroProc, ProcessLimits::kScriptMs),
                 (QByteArrayLiteral("record.sh with 0 seconds did not finish: ") + outputOf(zeroProc)).constData());
        QCOMPARE(zeroProc.exitStatus(), QProcess::NormalExit);
        QVERIFY2(!outputOf(zeroProc).contains("ffmpeg did not finish"), outputOf(zeroProc).constData());
        QVERIFY(!groupLeft(zeroGroup));
        QVERIFY(!recordingLeft());
    }

    // A SIGKILL to the process group skips the cleanup. ffmpeg is in a session of its own, but it gets SIGTERM when
    // the script dies. It then closes the FIFO, and the compositor ends the recording by itself.
    {
        const QString killParent = m_runtimeDir->path() + QStringLiteral("/record-kill-tmp");
        QVERIFY(QDir().mkpath(killParent));
        QProcessEnvironment killEnv = scriptEnv;
        killEnv.insert(QStringLiteral("TMPDIR"), killParent);
        QProcess killProc;
        startRecord(killProc, {QStringLiteral("harness-kill.mp4"), QStringLiteral("30")}, killEnv);
        const auto killGroup = static_cast<pid_t>(killProc.processId());
        const qint64 killFfmpeg = findChild(killGroup, "ffmpeg");
        QVERIFY2(killFfmpeg > 0, "record.sh started no ffmpeg");
        // The process that adopts ffmpeg may not reap it, for example the PID 1 of a CI container. A zombie has
        // ended too.
        const auto processEnded = [](qint64 pid) {
            QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
            if (!stat.open(QIODevice::ReadOnly)) {
                return true;
            }
            const QByteArray line = stat.readAll();
            const qsizetype nameEnd = line.lastIndexOf(')');
            return nameEnd >= 0 && line.mid(nameEnd + 1).trimmed().startsWith('Z');
        };
        const auto stopKillFfmpeg = qScopeGuard([&stopFfmpeg, killFfmpeg]() {
            stopFfmpeg(killFfmpeg);
        });
        QTRY_VERIFY2_WITH_TIMEOUT(readsStream(killFfmpeg), "ffmpeg did not open the stream", 30000);
        QTest::qWait(500);
        ::kill(-killGroup, SIGKILL);
        QVERIFY(hasEnded(killProc, 10000));
        QTRY_VERIFY2_WITH_TIMEOUT(processEnded(killFfmpeg), "ffmpeg outlived the script that started it", 10000);
        QProcess ctl;
        ctl.setProcessEnvironment(scriptEnv);
        ctl.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH),
                  ProcessLimits::withCallLimit({QStringLiteral("--socket"),
                                                scriptEnv.value(QStringLiteral("PHOSPHOR_SOCKET")),
                                                QStringLiteral("call"), QStringLiteral("test.recordStop")}));
        QVERIFY(ctl.waitForFinished(ProcessLimits::kCtlMs));
        const QByteArray stopError = ctl.readAllStandardError();
        QVERIFY(ctl.exitCode() != 0);
        QVERIFY2(!stopError.isEmpty() && !stopError.contains("No single recording"), stopError.constData());
        QVERIFY(!recordingLeft());
    }
}

void TestPhase3Nested::recordingEndsWhenItsOutputGoesAway()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));
    const auto rendererGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });
    ObserverWiring wiring{&renderer};
    Compositor comp;
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    comp.setObserver(CompositorObserver{
        &wiring,
        &wireOutputAdded,
        &wireOutputUpdated,
        &wireOutputRemoved,
        &wireSurfaceDestroyed,
    });
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"REC-1", 64, 48, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"KEEP-1", 64, 48, 60000, 64, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    OutputId recordedId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold& cold) {
        if (cold.name == "REC-1") {
            recordedId = id;
        }
    });
    QVERIFY(recordedId.isValid());

    const QString path = m_runtimeDir->path() + QStringLiteral("/removed-output.rgba");
    const auto removeFile = qScopeGuard([&path]() {
        QFile::remove(path);
    });
    const Renderer::RecordingInfo info = renderer.startRecording(comp, recordedId, path);
    QVERIFY2(info.ok, qPrintable(info.error));
    constexpr int kFrames = 3;
    for (int i = 0; i < kFrames; ++i) {
        QVERIFY(renderer.renderFrame(comp, static_cast<std::uint32_t>(16 * (i + 1)), /*forceRenderAll=*/true) >= 1u);
    }

    // The last frame waits for its read-back when the output goes away. The stream keeps it, and recordStop still
    // gets the totals and the reason.
    comp.removeOutput(recordedId);
    const std::optional<Renderer::StoppedRecording> stopped = renderer.stopRecording(comp, "REC-1");
    QVERIFY(stopped.has_value());
    QCOMPARE(stopped->output, std::string("REC-1"));
    QCOMPARE(stopped->stats.framesPresented, std::uint64_t{kFrames});
    QVERIFY2(stopped->stats.error.contains(QLatin1String("went away")), qPrintable(stopped->stats.error));
    const qint64 frameBytes = 64 * 48 * 4;
    QVERIFY(QFileInfo(path).size() >= frameBytes);
    QCOMPARE(QFileInfo(path).size() % frameBytes, 0);
    QVERIFY(!renderer.stopRecording(comp, "REC-1").has_value());
}

void TestPhase3Nested::recordingKeepsAnUnknownRefreshRateAndEndsOnHdr()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));
    const auto rendererGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });
    ObserverWiring wiring{&renderer};
    Compositor comp;
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    comp.setObserver(CompositorObserver{
        &wiring,
        &wireOutputAdded,
        &wireOutputUpdated,
        &wireOutputRemoved,
        &wireSurfaceDestroyed,
    });
    // The output does not know its refresh rate at first.
    OutputSpec spec{"REC-1", 64, 48, 0, 0, 0, 1.0};
    spec.hdrCapable = true;
    spec.hdrMaxLuminanceNits = 1000.0f;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    const OutputId outId = comp.outputs().ids().front();
    QCOMPARE(comp.outputs().hot(outId)->refreshMilliHz, 0);

    const QString path = m_runtimeDir->path() + QStringLiteral("/unknown-rate-hdr.rgba");
    const auto removeFile = qScopeGuard([&path]() {
        QFile::remove(path);
    });
    const Renderer::RecordingInfo info = renderer.startRecording(comp, outId, path);
    QVERIFY2(info.ok, qPrintable(info.error));
    QCOMPARE(info.refreshMilliHz, 60000u);
    std::uint32_t ts = 0;
    for (int i = 0; i < 2; ++i) {
        QVERIFY(renderer.renderFrame(comp, ts += 16, /*forceRenderAll=*/true) >= 1u);
    }

    // The rate becomes known. The stream keeps the rate that it started with, and the recording goes on.
    QVERIFY(comp.setOutputMode(outId, 64, 48, 59940));
    for (int i = 0; i < 2; ++i) {
        QVERIFY(renderer.renderFrame(comp, ts += 16, /*forceRenderAll=*/true) >= 1u);
    }

    // HDR changes what the swapchain holds, so the recording ends with the frames that it has.
    QVERIFY(comp.setOutputHdr(outId, true));
    QVERIFY(renderer.renderFrame(comp, ts += 16, /*forceRenderAll=*/true) >= 1u);
    const std::optional<Renderer::StoppedRecording> stopped = renderer.stopRecording(comp, "REC-1");
    QVERIFY(stopped.has_value());
    QCOMPARE(stopped->stats.framesPresented, std::uint64_t{4});
    QVERIFY2(stopped->stats.error.contains(QLatin1String("changed its mode")), qPrintable(stopped->stats.error));
}

namespace {

/// A client of a compositor in another process: one toplevel that draws a frame for each frame callback
/// and records the presentation feedback of each frame.
struct PacedClient
{
    struct Presented
    {
        std::uint64_t timeNs = 0;
        std::uint64_t seq = 0;
        std::uint32_t refreshNs = 0;
    };

    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    wp_presentation* presentation = nullptr;
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_buffer* buffers[2] = {nullptr, nullptr};
    bool configured = false;
    int frameCallbacks = 0;
    int nextBuffer = 0;
    std::vector<Presented> presented;
    wl_callback* frame = nullptr; ///< The one that the compositor did not answer yet
    std::vector<struct wp_presentation_feedback*> feedbacks; ///< Those without an answer

    static void onFrameDone(void* data, wl_callback* cb, std::uint32_t)
    {
        wl_callback_destroy(cb);
        auto* self = static_cast<PacedClient*>(data);
        self->frame = nullptr;
        ++self->frameCallbacks;
        self->drawFrame();
    }

    void drawFrame()
    {
        static constexpr wl_callback_listener kFrameListener{&PacedClient::onFrameDone};
        static constexpr struct wp_presentation_feedback_listener kFeedbackListener = {
            .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
            .presented =
                [](void* d, struct wp_presentation_feedback* fb, std::uint32_t tvSecHi, std::uint32_t tvSecLo,
                   std::uint32_t tvNsec, std::uint32_t refresh, std::uint32_t seqHi, std::uint32_t seqLo,
                   std::uint32_t) {
                    std::erase(static_cast<PacedClient*>(d)->feedbacks, fb);
                    static_cast<PacedClient*>(d)->presented.push_back(
                        Presented{(((static_cast<std::uint64_t>(tvSecHi) << 32) | tvSecLo) * 1'000'000'000ULL) + tvNsec,
                                  (static_cast<std::uint64_t>(seqHi) << 32) | seqLo, refresh});
                    wp_presentation_feedback_destroy(fb);
                },
            .discarded =
                [](void* d, struct wp_presentation_feedback* fb) {
                    std::erase(static_cast<PacedClient*>(d)->feedbacks, fb);
                    wp_presentation_feedback_destroy(fb);
                },
        };
        frame = wl_surface_frame(surface);
        wl_callback_add_listener(frame, &kFrameListener, this);
        feedbacks.push_back(wp_presentation_feedback(presentation, surface));
        wp_presentation_feedback_add_listener(feedbacks.back(), &kFeedbackListener, this);
        wl_surface_attach(surface, buffers[nextBuffer], 0, 0);
        nextBuffer ^= 1;
        wl_surface_damage_buffer(surface, 0, 0, 64, 64);
        wl_surface_commit(surface);
    }

    /// Dispatch events for up to @p timeoutMs, or until @p done returns true.
    template<typename Done>
    bool pumpUntil(int timeoutMs, Done done)
    {
        QElapsedTimer t;
        t.start();
        while (!done()) {
            if (t.elapsed() > timeoutMs) {
                return false;
            }
            while (wl_display_prepare_read(display) != 0) {
                wl_display_dispatch_pending(display);
            }
            wl_display_flush(display);
            pollfd pfd{wl_display_get_fd(display), POLLIN, 0};
            if (::poll(&pfd, 1, 20) > 0) {
                wl_display_read_events(display);
            } else {
                wl_display_cancel_read(display);
            }
            if (wl_display_dispatch_pending(display) < 0) {
                return false;
            }
        }
        return true;
    }

    bool start(const QByteArray& socketPath)
    {
        display = wl_display_connect(socketPath.constData());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static constexpr wl_registry_listener kRegistry{
            [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
                auto* self = static_cast<PacedClient*>(data);
                if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                    self->compositor =
                        static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
                } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                    self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                    self->wmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
                    static constexpr xdg_wm_base_listener kWmBase{
                        [](void*, xdg_wm_base* base, std::uint32_t serial) {
                            xdg_wm_base_pong(base, serial);
                        },
                    };
                    xdg_wm_base_add_listener(self->wmBase, &kWmBase, self);
                } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
                    self->presentation =
                        static_cast<wp_presentation*>(wl_registry_bind(reg, name, &wp_presentation_interface, 1));
                }
            },
            [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegistry, this);
        if (!pumpUntil(ProcessLimits::kAnswerMs, [this]() {
                return compositor && shm && wmBase && presentation;
            })) {
            return false;
        }

        const std::size_t size = 64 * 64 * 4;
        for (int i = 0; i < 2; ++i) {
            const int fd = createShmFile(size);
            if (fd < 0) {
                return false;
            }
            void* const data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (data == MAP_FAILED) {
                ::close(fd);
                return false;
            }
            std::memset(data, i == 0 ? 0x40 : 0xC0, size);
            ::munmap(data, size);
            wl_shm_pool* const pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
            buffers[i] = wl_shm_pool_create_buffer(pool, 0, 64, 64, 64 * 4, WL_SHM_FORMAT_XRGB8888);
            wl_shm_pool_destroy(pool);
            ::close(fd);
        }

        surface = wl_compositor_create_surface(compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, surface);
        static constexpr xdg_surface_listener kXdgSurface{
            [](void* data, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
                static_cast<PacedClient*>(data)->configured = true;
            },
        };
        xdg_surface_add_listener(xdgSurface, &kXdgSurface, this);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        static constexpr xdg_toplevel_listener kToplevel{
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            [](void*, xdg_toplevel*) { },
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_toplevel_add_listener(toplevel, &kToplevel, this);
        wl_surface_commit(surface);
        if (!pumpUntil(ProcessLimits::kAnswerMs, [this]() {
                return configured;
            })) {
            return false;
        }
        drawFrame();
        return true;
    }

    ~PacedClient()
    {
        if (!display) {
            return;
        }
        for (struct wp_presentation_feedback* const feedback : feedbacks) {
            wp_presentation_feedback_destroy(feedback);
        }
        if (frame) {
            wl_callback_destroy(frame);
        }
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
        }
        if (xdgSurface) {
            xdg_surface_destroy(xdgSurface);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
        for (wl_buffer* const buffer : buffers) {
            if (buffer) {
                wl_buffer_destroy(buffer);
            }
        }
        if (presentation) {
            wp_presentation_destroy(presentation);
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
        }
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
    }
};

} // namespace

void TestPhase3Nested::headlessFrameClockRunsAtTheOutputRefreshRate()
{
    QProcess compositorProc;
    const auto procGuard = qScopeGuard([&]() {
        stopProcess(compositorProc);
    });
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), m_runtimeDir->path());
    env.remove(QStringLiteral("WAYLAND_DISPLAY"));
    env.remove(QStringLiteral("PHOSPHOR_SOCKET"));
    env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    compositorProc.setProcessEnvironment(env);
    compositorProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                         {QStringLiteral("--backend=headless"), QStringLiteral("--no-xwayland"),
                          QStringLiteral("--output"), QStringLiteral("320x240"), QStringLiteral("--print-socket")});
    QVERIFY2(compositorProc.waitForStarted(ProcessLimits::kAnswerMs), qPrintable(compositorProc.errorString()));
    const QStringList lines = readCompleteStdoutLines(compositorProc, 1, ProcessLimits::kAnswerMs);
    QVERIFY2(lines.size() >= 1,
             qPrintable(QStringLiteral("stderr: ") + QString::fromUtf8(compositorProc.readAllStandardError())));

    PacedClient client;
    QVERIFY(client.start((m_runtimeDir->path() + QLatin1Char('/') + lines[0]).toUtf8()));

    // 150 frames at 60 Hz take 2.5 s. The old 16 ms interval timer ran them in 2.4 s, off the vblank grid.
    constexpr std::size_t kFrames = 150;
    QVERIFY2(client.pumpUntil(ProcessLimits::kAnswerMs,
                              [&client]() {
                                  return client.presented.size() >= kFrames;
                              }),
             qPrintable(QStringLiteral("presented %1 frames").arg(client.presented.size())));

    // Skip the first frames: the window maps and the first commit is outside the steady state.
    const std::size_t first = 20;
    const std::uint64_t period = client.presented[first].refreshNs;
    QCOMPARE(period, std::uint64_t{16'666'666});
    for (std::size_t i = first; i < kFrames; ++i) {
        const PacedClient::Presented& cur = client.presented[i];
        QVERIFY2(
            cur.timeNs % period == 0,
            qPrintable(QStringLiteral("frame %1 presented %2 ns off the vblank grid").arg(i).arg(cur.timeNs % period)));
        if (i > first) {
            const PacedClient::Presented& prev = client.presented[i - 1];
            QVERIFY(cur.timeNs > prev.timeNs);
            // The sequence is the refresh counter: its step is the number of periods between two frames.
            QCOMPARE(cur.seq - prev.seq, (cur.timeNs - prev.timeNs) / period);
        }
    }
    QVERIFY(client.frameCallbacks >= static_cast<int>(kFrames) - 2);
}

void TestPhase3Nested::nestedWaylandCursorShapeAndHardwareCursor()
{
    // 1. Start in-process HOST headless Phosphor compositor (640x480).
    Compositor hostComp;
    const auto hostGuard = qScopeGuard([&]() {
        hostComp.shutdown();
    });
    std::vector<OutputSpec> hostSpecs{OutputSpec{"HOST-1", 640, 480, 60000, 0, 0, 1.0}};
    QVERIFY(hostComp.init(std::make_unique<HeadlessBackend>(std::move(hostSpecs))));

    // 2. Start in-process NESTED Phosphor compositor using WaylandBackend connected to hostComp.
    Compositor nestedComp;
    const auto nestedGuard = qScopeGuard([&]() {
        nestedComp.shutdown();
    });

    const std::string hostSocket = hostComp.display().socketName();
    std::atomic<bool> initDone{false};
    std::thread hostPump([&]() {
        while (!initDone.load(std::memory_order_acquire)) {
            hostComp.display().dispatchPending(2);
            hostComp.applyCommits();
            hostComp.display().flushClients();
        }
    });
    const auto pumpJoinGuard = qScopeGuard([&]() {
        initDone.store(true, std::memory_order_release);
        if (hostPump.joinable()) {
            hostPump.join();
        }
    });
    std::vector<OutputSpec> nestedSpecs{OutputSpec{"WL-1", 640, 480, 60000, 0, 0, 1.0}};
    const bool nestedOk =
        nestedComp.init(std::make_unique<WaylandBackend>(std::move(nestedSpecs), hostSocket, /*forceShmPresent=*/true));
    initDone.store(true, std::memory_order_release);
    hostPump.join();
    QVERIFY(nestedOk);

    // Enable software cursor flag just like src/main.cpp does in a real session.
    SoftwareCursorState sw = nestedComp.softwareCursor();
    sw.visible = true;
    nestedComp.setSoftwareCursor(sw);

    DecorationStyle style = nestedComp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 28;
    style.borderWidth = 2;
    nestedComp.setDecorationStyle(style);

    auto pumpPair = [&]() {
        for (int i = 0; i < 6; ++i) {
            hostComp.display().dispatchPending(0);
            hostComp.applyCommits();
            hostComp.display().flushClients();
            if (nestedComp.backend()) {
                (void)nestedComp.backend()->dispatchEvents();
            }
            nestedComp.display().dispatchPending(0);
            nestedComp.applyCommits();
            nestedComp.display().flushClients();
        }
    };

    pumpPair();
    QVERIFY(!nestedComp.outputs().ids().empty());
    const OutputId nestedOut = nestedComp.outputs().ids().front();

    // Wait for host window to map so host pointer enters nested surface cleanly.
    QVERIFY(!hostComp.stackingOrder().empty());
    const ViewId hostView = hostComp.stackingOrder().front();
    QVERIFY(hostComp.setViewGeometry(hostView, RectI{0, 0, 640, 480}));
    // Force an initial SHM frame so hostView's wl_surface is mapped and hit-testable.
    const std::vector<std::uint8_t> blackFrame(640u * 480u * 4u, 0u);
    QVERIFY(nestedComp.backend()->presentShmFrame(nestedOut, blackFrame.data(), 640, 480, 640 * 4, {}));
    pumpPair();

    // 3. Connect a Wayland client with pointer + cursor-shape to nestedComp and map a 200x150 toplevel at (100, 100).
    struct NestedClient
    {
        wl_display* display = nullptr;
        wl_registry* registry = nullptr;
        wl_compositor* compositor = nullptr;
        wl_shm* shm = nullptr;
        xdg_wm_base* wmBase = nullptr;
        wl_seat* seat = nullptr;
        wl_pointer* pointer = nullptr;
        wp_cursor_shape_manager_v1* cursorShapeMgr = nullptr;
        wp_cursor_shape_device_v1* cursorShapeDev = nullptr;
        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_toplevel* toplevel = nullptr;
        wl_shm_pool* pool = nullptr;
        wl_buffer* buffer = nullptr;
        wl_surface* cursorSurface = nullptr;
        wl_shm_pool* cursorPool = nullptr;
        wl_buffer* cursorBuffer = nullptr;
        std::uint32_t pointerEnterSerial = 0;
        bool configured = false;
        bool pointerEntered = false;

        ~NestedClient()
        {
            if (cursorBuffer) {
                wl_buffer_destroy(cursorBuffer);
            }
            if (cursorPool) {
                wl_shm_pool_destroy(cursorPool);
            }
            if (cursorSurface) {
                wl_surface_destroy(cursorSurface);
            }
            if (buffer) {
                wl_buffer_destroy(buffer);
            }
            if (pool) {
                wl_shm_pool_destroy(pool);
            }
            if (toplevel) {
                xdg_toplevel_destroy(toplevel);
            }
            if (xdgSurface) {
                xdg_surface_destroy(xdgSurface);
            }
            if (surface) {
                wl_surface_destroy(surface);
            }
            if (cursorShapeDev) {
                wp_cursor_shape_device_v1_destroy(cursorShapeDev);
            }
            if (cursorShapeMgr) {
                wp_cursor_shape_manager_v1_destroy(cursorShapeMgr);
            }
            if (pointer) {
                wl_pointer_destroy(pointer);
            }
            if (seat) {
                wl_seat_destroy(seat);
            }
            if (wmBase) {
                xdg_wm_base_destroy(wmBase);
            }
            if (shm) {
                wl_shm_destroy(shm);
            }
            if (compositor) {
                wl_compositor_destroy(compositor);
            }
            if (registry) {
                wl_registry_destroy(registry);
            }
            if (display) {
                wl_display_disconnect(display);
            }
        }
    };

    NestedClient nc;
    nc.display = wl_display_connect(nestedComp.display().socketName().c_str());
    QVERIFY(nc.display != nullptr);

    static const wl_pointer_listener kPtrListener = []() {
        wl_pointer_listener l{};
        l.enter = [](void* data, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t) {
            auto* c = static_cast<NestedClient*>(data);
            c->pointerEnterSerial = serial;
            c->pointerEntered = true;
        };
        l.leave = [](void* data, wl_pointer*, std::uint32_t, wl_surface*) {
            static_cast<NestedClient*>(data)->pointerEntered = false;
        };
        l.motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { };
        l.button = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) { };
        l.axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { };
        l.frame = [](void*, wl_pointer*) { };
        l.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
        l.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
        l.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
        l.axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
        l.axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
        return l;
    }();
    static const wl_seat_listener kSeatListener = {
        .capabilities =
            [](void* data, wl_seat* seat, std::uint32_t caps) {
                auto* c = static_cast<NestedClient*>(data);
                if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && !c->pointer) {
                    c->pointer = wl_seat_get_pointer(seat);
                    wl_pointer_add_listener(c->pointer, &kPtrListener, c);
                }
            },
        .name = [](void*, wl_seat*, const char*) { },
    };
    static const xdg_wm_base_listener kWmListener = {
        .ping =
            [](void*, xdg_wm_base* base, std::uint32_t serial) {
                xdg_wm_base_pong(base, serial);
            },
    };
    static const xdg_surface_listener kXdgSurfListener = {
        .configure =
            [](void* data, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
                static_cast<NestedClient*>(data)->configured = true;
            },
    };
    static const xdg_toplevel_listener kToplevelListener = {
        .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
        .close = [](void*, xdg_toplevel*) { },
        .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
        .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
    };
    static const wl_registry_listener kRegListener = {
        .global =
            [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version) {
                auto* c = static_cast<NestedClient*>(data);
                if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                    c->compositor =
                        static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
                } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                    c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                    c->wmBase = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
                    xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
                } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                    c->seat = static_cast<wl_seat*>(
                        wl_registry_bind(reg, name, &wl_seat_interface, std::min<std::uint32_t>(version, 5)));
                    wl_seat_add_listener(c->seat, &kSeatListener, c);
                } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
                    c->cursorShapeMgr = static_cast<wp_cursor_shape_manager_v1*>(
                        wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1));
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };

    auto pumpAll = [&]() {
        for (int i = 0; i < 6; ++i) {
            wl_display_flush(nc.display);
            nestedComp.display().dispatchPending(0);
            nestedComp.applyCommits();
            nestedComp.display().flushClients();
            if (wl_display_dispatch_pending(nc.display) < 0) {
                break;
            }
            int prep = wl_display_prepare_read(nc.display);
            while (prep != 0) {
                if (wl_display_dispatch_pending(nc.display) < 0) {
                    break;
                }
                prep = wl_display_prepare_read(nc.display);
            }
            if (prep == 0) {
                wl_display_flush(nc.display);
                struct pollfd pfd{wl_display_get_fd(nc.display), POLLIN, 0};
                if (::poll(&pfd, 1, 0) > 0) {
                    (void)wl_display_read_events(nc.display);
                    (void)wl_display_dispatch_pending(nc.display);
                } else {
                    wl_display_cancel_read(nc.display);
                }
            }
            hostComp.display().dispatchPending(0);
            hostComp.applyCommits();
            hostComp.display().flushClients();
            if (nestedComp.backend()) {
                (void)nestedComp.backend()->dispatchEvents();
            }
        }
    };

    nc.registry = wl_display_get_registry(nc.display);
    wl_registry_add_listener(nc.registry, &kRegListener, &nc);
    pumpAll();
    QVERIFY(nc.compositor != nullptr);
    QVERIFY(nc.shm != nullptr);
    QVERIFY(nc.wmBase != nullptr);
    QVERIFY(nc.pointer != nullptr);
    QVERIFY(nc.cursorShapeMgr != nullptr);
    nc.cursorShapeDev = wp_cursor_shape_manager_v1_get_pointer(nc.cursorShapeMgr, nc.pointer);

    nc.surface = wl_compositor_create_surface(nc.compositor);
    nc.xdgSurface = xdg_wm_base_get_xdg_surface(nc.wmBase, nc.surface);
    xdg_surface_add_listener(nc.xdgSurface, &kXdgSurfListener, &nc);
    nc.toplevel = xdg_surface_get_toplevel(nc.xdgSurface);
    xdg_toplevel_add_listener(nc.toplevel, &kToplevelListener, &nc);
    wl_surface_commit(nc.surface);
    pumpAll();
    QVERIFY(nc.configured);

    const int bufFd = createShmFile(200u * 150u * 4u);
    QVERIFY(bufFd >= 0);
    nc.pool = wl_shm_create_pool(nc.shm, bufFd, 200 * 150 * 4);
    close(bufFd);
    nc.buffer = wl_shm_pool_create_buffer(nc.pool, 0, 200, 150, 200 * 4, WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(nc.surface, nc.buffer, 0, 0);
    wl_surface_damage_buffer(nc.surface, 0, 0, 200, 150);
    wl_surface_commit(nc.surface);
    pumpAll();

    QVERIFY(!nestedComp.stackingOrder().empty());
    const ViewId nestedView = nestedComp.stackingOrder().front();
    nestedComp.setViewServerDecorations(nestedView, true);
    QVERIFY(nestedComp.setViewGeometry(nestedView, RectI{100, 100, 200, 150}));
    pumpAll();

    // 4. WaylandBackend uses the host cursor so OutputFramePlan emits no 16x16 white fallback square.
    hostComp.injectPointerMotionAbsolute(10, 20.0, 20.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QVERIFY(nestedComp.backend()->usesHardwareCursor(nestedOut));

    OutputFramePlan plan(std::pmr::get_default_resource());
    nestedComp.damageAllOutputs();
    nestedComp.buildOutputPlan(nestedOut, 1, plan);
    const bool hasWhiteCursorFallback = std::any_of(plan.draws.begin(), plan.draws.end(), [](const QuadDrawItem& q) {
        return q.op == DrawOpKind::SolidRect && q.dstPixels.width == 16 && q.dstPixels.height == 16
            && q.colorRgba[0] > 0.99f && q.colorRgba[1] > 0.99f && q.colorRgba[2] > 0.99f;
    });
    QVERIFY2(!hasWhiteCursorFallback, "WaylandBackend must not draw the 16x16 white fallback cursor square");
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT});

    // 5. SSD resize edges, corners, titlebar buttons, titlebar, and move or resize grabs update the host cursor.
    // Right resize edge of [100, 100, 200, 150] (x = 301, y = 160) shows E_RESIZE.
    hostComp.injectPointerMotionAbsolute(20, 301.0, 160.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE});

    // Pressing on the right resize edge starts an interactive resize grab and keeps E_RESIZE.
    hostComp.injectPointerButton(21, BTN_LEFT, true);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(nestedComp.interactiveGrab().kind, InteractiveGrabKind::Resize);
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE});

    hostComp.injectPointerButton(22, BTN_LEFT, false);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(nestedComp.interactiveGrab().kind, InteractiveGrabKind::None);

    // Bottom-right corner (x = 301, y = 251) shows SE_RESIZE.
    hostComp.injectPointerMotionAbsolute(30, 301.0, 251.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE});

    // Hovering the SSD close button shows POINTER.
    const NodeId closeBtnNode = nestedComp.views().hot(nestedView)->ssdBtnCloseNode;
    QVERIFY(closeBtnNode.isValid());
    const RectI closeBtnRect = nestedComp.scene().globalGeometry(closeBtnNode);
    QVERIFY(!closeBtnRect.isEmpty());
    hostComp.injectPointerMotionAbsolute(35, static_cast<double>(closeBtnRect.x + closeBtnRect.width / 2),
                                         static_cast<double>(closeBtnRect.y + closeBtnRect.height / 2));
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER});

    // Titlebar body (x = 120, y = 85) shows DEFAULT. Pressing starts a move grab and shows GRABBING.
    hostComp.injectPointerMotionAbsolute(40, 120.0, 85.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT});

    hostComp.injectPointerButton(41, BTN_LEFT, true);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(nestedComp.interactiveGrab().kind, InteractiveGrabKind::Move);
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING});

    hostComp.injectPointerButton(42, BTN_LEFT, false);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(nestedComp.interactiveGrab().kind, InteractiveGrabKind::None);
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT});

    // Move into client surface (x = 150, y = 150) and set TEXT shape on the host.
    hostComp.injectPointerMotionAbsolute(50, 150.0, 150.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QVERIFY(nc.pointerEntered);
    wp_cursor_shape_device_v1_set_shape(nc.cursorShapeDev, nc.pointerEnterSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    pumpAll();
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT});
    QVERIFY(nestedComp.backend()->usesHardwareCursor(nestedOut));

    // Attach a mapped custom cursor surface so the host hides its cursor and the frame plan draws the client texture.
    nc.cursorSurface = wl_compositor_create_surface(nc.compositor);
    const int curFd = createShmFile(24u * 24u * 4u);
    QVERIFY(curFd >= 0);
    nc.cursorPool = wl_shm_create_pool(nc.shm, curFd, 24 * 24 * 4);
    close(curFd);
    nc.cursorBuffer = wl_shm_pool_create_buffer(nc.cursorPool, 0, 24, 24, 24 * 4, WL_SHM_FORMAT_ARGB8888);
    wl_pointer_set_cursor(nc.pointer, nc.pointerEnterSerial, nc.cursorSurface, 4, 5);
    wl_surface_attach(nc.cursorSurface, nc.cursorBuffer, 0, 0);
    wl_surface_damage_buffer(nc.cursorSurface, 0, 0, 24, 24);
    wl_surface_commit(nc.cursorSurface);
    pumpAll();
    QVERIFY(!nestedComp.backend()->usesHardwareCursor(nestedOut));
    QVERIFY(hostComp.input().cursorState().hidden);

    OutputFramePlan clientCursorPlan(std::pmr::get_default_resource());
    nestedComp.damageAllOutputs();
    nestedComp.buildOutputPlan(nestedOut, 2, clientCursorPlan);
    const bool hasClientCursorQuad =
        std::any_of(clientCursorPlan.draws.begin(), clientCursorPlan.draws.end(), [](const QuadDrawItem& q) {
            return q.op == DrawOpKind::TexturedSurface && q.dstPixels.width == 24 && q.dstPixels.height == 24;
        });
    QVERIFY2(hasClientCursorQuad, "Mapped custom client cursor surface must render as a 24x24 TexturedSurface quad");

    // Committing a NULL buffer hides the cursor while keeping the surface bound for reuse.
    wl_surface_attach(nc.cursorSurface, nullptr, 0, 0);
    wl_surface_commit(nc.cursorSurface);
    pumpAll();
    QVERIFY(nestedComp.backend()->usesHardwareCursor(nestedOut));
    QVERIFY(hostComp.input().cursorState().hidden);

    // Re-attaching a buffer without another set_cursor re-shows the custom cursor surface.
    wl_surface_attach(nc.cursorSurface, nc.cursorBuffer, 0, 0);
    wl_surface_damage_buffer(nc.cursorSurface, 0, 0, 24, 24);
    wl_surface_commit(nc.cursorSurface);
    pumpAll();
    QVERIFY(!nestedComp.backend()->usesHardwareCursor(nestedOut));
    QVERIFY(hostComp.input().cursorState().hidden);

    // Destroying the active cursor surface while focused keeps the host cursor hidden.
    wl_surface_destroy(nc.cursorSurface);
    nc.cursorSurface = nullptr;
    pumpAll();
    QVERIFY(nestedComp.backend()->usesHardwareCursor(nestedOut));
    QVERIFY(hostComp.input().cursorState().hidden);

    // Moving back onto the SSD right resize edge restores the host cursor and updates shape to E_RESIZE.
    hostComp.injectPointerMotionAbsolute(60, 301.0, 160.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QVERIFY(nestedComp.backend()->usesHardwareCursor(nestedOut));
    QVERIFY(!hostComp.input().cursorState().hidden);
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE});

    // Locking the session during an active move grab must not send wl_pointer.enter to the regular client.
    hostComp.injectPointerMotionAbsolute(600, 120.0, 85.0);
    hostComp.injectPointerFrame();
    pumpAll();
    hostComp.injectPointerButton(601, BTN_LEFT, true);
    hostComp.injectPointerFrame();
    pumpAll();
    QCOMPARE(nestedComp.interactiveGrab().kind, InteractiveGrabKind::Move);
    QVERIFY(!nc.pointerEntered);
    nestedComp.setSessionLocked(true);
    pumpAll();
    QCOMPARE(nestedComp.interactiveGrab().kind, InteractiveGrabKind::None);
    QVERIFY(!nc.pointerEntered);
    QCOMPARE(hostComp.input().cursorState().shape, std::uint32_t{WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT});
    nestedComp.setSessionLocked(false);
    hostComp.injectPointerButton(602, BTN_LEFT, false);
    hostComp.injectPointerFrame();
    pumpAll();
}

void TestPhase3Nested::nestedShortcutsInhibitPointerConstraintsRelativeAndClipboard()
{
    Compositor hostComp;
    const auto hostGuard = qScopeGuard([&]() {
        hostComp.shutdown();
    });
    std::vector<OutputSpec> hostSpecs{OutputSpec{"HOST-1", 640, 480, 60000, 0, 0, 1.0}};
    QVERIFY(hostComp.init(std::make_unique<HeadlessBackend>(std::move(hostSpecs))));

    Compositor nestedComp;
    const auto nestedGuard = qScopeGuard([&]() {
        nestedComp.shutdown();
    });

    const std::string hostSocket = hostComp.display().socketName();
    std::atomic<bool> initDone{false};
    std::thread hostPump([&]() {
        while (!initDone.load(std::memory_order_acquire)) {
            hostComp.display().dispatchPending(2);
            hostComp.applyCommits();
            hostComp.display().flushClients();
        }
    });
    const auto pumpJoinGuard = qScopeGuard([&]() {
        initDone.store(true, std::memory_order_release);
        if (hostPump.joinable()) {
            hostPump.join();
        }
    });
    std::vector<OutputSpec> nestedSpecs{OutputSpec{"WL-1", 640, 480, 60000, 0, 0, 1.0}};
    auto backendOwned = std::make_unique<WaylandBackend>(std::move(nestedSpecs), hostSocket, /*forceShmPresent=*/true);
    WaylandBackend* const waylandBackend = backendOwned.get();
    const bool nestedOk = nestedComp.init(std::move(backendOwned));
    initDone.store(true, std::memory_order_release);
    hostPump.join();
    QVERIFY(nestedOk);

    struct ProtoClient
    {
        wl_display* display = nullptr;
        wl_registry* registry = nullptr;
        wl_compositor* compositor = nullptr;
        wl_shm* shm = nullptr;
        xdg_wm_base* wmBase = nullptr;
        wl_seat* seat = nullptr;
        wl_pointer* pointer = nullptr;
        wl_keyboard* keyboard = nullptr;
        zwp_pointer_constraints_v1* constraintsMgr = nullptr;
        zwp_relative_pointer_manager_v1* relPtrMgr = nullptr;
        zwp_relative_pointer_v1* relPtr = nullptr;
        zwp_locked_pointer_v1* lockedPtr = nullptr;
        zwp_confined_pointer_v1* confinedPtr = nullptr;
        wl_data_device_manager* dataMgr = nullptr;
        wl_data_device* dataDev = nullptr;
        wl_data_source* dataSource = nullptr;
        wl_data_offer* pendingOffer = nullptr;
        wl_data_offer* selectionOffer = nullptr;
        std::vector<std::string> pendingMimes;
        std::vector<std::string> selectionMimes;
        std::string payloadToSend;

        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_toplevel* toplevel = nullptr;
        wl_shm_pool* pool = nullptr;
        wl_buffer* buffer = nullptr;

        bool configured = false;
        bool pointerEntered = false;
        bool locked = false;
        bool confined = false;
        std::uint32_t lastSerial = 0;
        int relMotionCount = 0;
        double lastRelDx = 0.0;
        double lastRelDy = 0.0;
        double lastRelDxUnaccel = 0.0;
        double lastRelDyUnaccel = 0.0;

        void dispatchNonBlocking()
        {
            if (!display) {
                return;
            }
            wl_display_flush(display);
            while (wl_display_prepare_read(display) != 0) {
                if (wl_display_dispatch_pending(display) < 0) {
                    return;
                }
            }
            struct pollfd pfd{};
            pfd.fd = wl_display_get_fd(display);
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0) {
                if (wl_display_read_events(display) < 0) {
                    return;
                }
            } else {
                wl_display_cancel_read(display);
            }
            (void)wl_display_dispatch_pending(display);
            wl_display_flush(display);
        }

        void destroy()
        {
            if (selectionOffer) {
                wl_data_offer_destroy(selectionOffer);
                selectionOffer = nullptr;
            }
            if (pendingOffer) {
                wl_data_offer_destroy(pendingOffer);
                pendingOffer = nullptr;
            }
            if (dataSource) {
                wl_data_source_destroy(dataSource);
                dataSource = nullptr;
            }
            if (dataDev) {
                wl_data_device_destroy(dataDev);
                dataDev = nullptr;
            }
            if (lockedPtr) {
                zwp_locked_pointer_v1_destroy(lockedPtr);
                lockedPtr = nullptr;
            }
            if (confinedPtr) {
                zwp_confined_pointer_v1_destroy(confinedPtr);
                confinedPtr = nullptr;
            }
            if (relPtr) {
                zwp_relative_pointer_v1_destroy(relPtr);
                relPtr = nullptr;
            }
            if (buffer) {
                wl_buffer_destroy(buffer);
                buffer = nullptr;
            }
            if (pool) {
                wl_shm_pool_destroy(pool);
                pool = nullptr;
            }
            if (toplevel) {
                xdg_toplevel_destroy(toplevel);
                toplevel = nullptr;
            }
            if (xdgSurface) {
                xdg_surface_destroy(xdgSurface);
                xdgSurface = nullptr;
            }
            if (surface) {
                wl_surface_destroy(surface);
                surface = nullptr;
            }
            if (keyboard) {
                wl_keyboard_destroy(keyboard);
                keyboard = nullptr;
            }
            if (pointer) {
                wl_pointer_destroy(pointer);
                pointer = nullptr;
            }
            if (seat) {
                wl_seat_destroy(seat);
                seat = nullptr;
            }
            if (dataMgr) {
                wl_data_device_manager_destroy(dataMgr);
                dataMgr = nullptr;
            }
            if (relPtrMgr) {
                zwp_relative_pointer_manager_v1_destroy(relPtrMgr);
                relPtrMgr = nullptr;
            }
            if (constraintsMgr) {
                zwp_pointer_constraints_v1_destroy(constraintsMgr);
                constraintsMgr = nullptr;
            }
            if (wmBase) {
                xdg_wm_base_destroy(wmBase);
                wmBase = nullptr;
            }
            if (shm) {
                wl_shm_destroy(shm);
                shm = nullptr;
            }
            if (compositor) {
                wl_compositor_destroy(compositor);
                compositor = nullptr;
            }
            if (registry) {
                wl_registry_destroy(registry);
                registry = nullptr;
            }
            if (display) {
                wl_display_disconnect(display);
                display = nullptr;
            }
        }
    };

    ProtoClient nestedClient;
    ProtoClient hostClient;
    const auto clientsGuard = qScopeGuard([&]() {
        nestedClient.destroy();
        hostClient.destroy();
    });

    auto pumpAll = [&]() {
        for (int i = 0; i < 8; ++i) {
            hostClient.dispatchNonBlocking();
            nestedClient.dispatchNonBlocking();
            hostComp.display().dispatchPending(0);
            hostComp.applyCommits();
            hostComp.display().flushClients();
            if (nestedComp.backend()) {
                (void)nestedComp.backend()->dispatchEvents();
            }
            nestedComp.display().dispatchPending(0);
            nestedComp.applyCommits();
            nestedComp.display().flushClients();
        }
    };

    auto connectClient = [&](ProtoClient& cl, const std::string& socketName) -> bool {
        cl.display = wl_display_connect(socketName.c_str());
        if (!cl.display) {
            return false;
        }
        static constexpr zwp_relative_pointer_v1_listener kRelListener = {
            .relative_motion =
                [](void* d, zwp_relative_pointer_v1*, std::uint32_t, std::uint32_t, std::int32_t dx, std::int32_t dy,
                   std::int32_t dxu, std::int32_t dyu) {
                    auto* c = static_cast<ProtoClient*>(d);
                    c->relMotionCount++;
                    c->lastRelDx = wl_fixed_to_double(dx);
                    c->lastRelDy = wl_fixed_to_double(dy);
                    c->lastRelDxUnaccel = wl_fixed_to_double(dxu);
                    c->lastRelDyUnaccel = wl_fixed_to_double(dyu);
                },
        };
        static const wl_pointer_listener kPtrListener = []() {
            wl_pointer_listener l{};
            l.enter = [](void* d, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t) {
                auto* c = static_cast<ProtoClient*>(d);
                c->pointerEntered = true;
                c->lastSerial = serial;
            };
            l.leave = [](void* d, wl_pointer*, std::uint32_t, wl_surface*) {
                static_cast<ProtoClient*>(d)->pointerEntered = false;
            };
            l.motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { };
            l.button = [](void* d, wl_pointer*, std::uint32_t serial, std::uint32_t, std::uint32_t, std::uint32_t) {
                static_cast<ProtoClient*>(d)->lastSerial = serial;
            };
            l.axis = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t) { };
            l.frame = [](void*, wl_pointer*) { };
            l.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
            l.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
            l.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
            l.axis_value120 = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
            l.axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
            return l;
        }();
        static constexpr wl_keyboard_listener kKbListener = {
            .keymap =
                [](void*, wl_keyboard*, std::uint32_t, std::int32_t fd, std::uint32_t) {
                    if (fd >= 0) {
                        ::close(fd);
                    }
                },
            .enter =
                [](void* d, wl_keyboard*, std::uint32_t serial, wl_surface*, wl_array*) {
                    static_cast<ProtoClient*>(d)->lastSerial = serial;
                },
            .leave = [](void*, wl_keyboard*, std::uint32_t, wl_surface*) { },
            .key =
                [](void* d, wl_keyboard*, std::uint32_t serial, std::uint32_t, std::uint32_t, std::uint32_t) {
                    static_cast<ProtoClient*>(d)->lastSerial = serial;
                },
            .modifiers = [](void*, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                            std::uint32_t) { },
            .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) { },
        };
        static constexpr wl_seat_listener kSeatListener = {
            .capabilities =
                [](void* d, wl_seat* s, std::uint32_t caps) {
                    auto* c = static_cast<ProtoClient*>(d);
                    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->pointer) {
                        c->pointer = wl_seat_get_pointer(s);
                        wl_pointer_add_listener(c->pointer, &kPtrListener, c);
                        if (c->relPtrMgr && !c->relPtr) {
                            c->relPtr = zwp_relative_pointer_manager_v1_get_relative_pointer(c->relPtrMgr, c->pointer);
                            zwp_relative_pointer_v1_add_listener(c->relPtr, &kRelListener, c);
                        }
                    }
                    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c->keyboard) {
                        c->keyboard = wl_seat_get_keyboard(s);
                        wl_keyboard_add_listener(c->keyboard, &kKbListener, c);
                    }
                },
            .name = [](void*, wl_seat*, const char*) { },
        };
        static constexpr wl_data_offer_listener kOfferListener = {
            .offer =
                [](void* d, wl_data_offer*, const char* mime) {
                    auto* c = static_cast<ProtoClient*>(d);
                    if (mime) {
                        c->pendingMimes.emplace_back(mime);
                    }
                },
            .source_actions = [](void*, wl_data_offer*, std::uint32_t) { },
            .action = [](void*, wl_data_offer*, std::uint32_t) { },
        };
        static constexpr wl_data_device_listener kDataDevListener = {
            .data_offer =
                [](void* d, wl_data_device*, wl_data_offer* offer) {
                    auto* c = static_cast<ProtoClient*>(d);
                    if (c->pendingOffer) {
                        wl_data_offer_destroy(c->pendingOffer);
                    }
                    c->pendingOffer = offer;
                    c->pendingMimes.clear();
                    wl_data_offer_add_listener(offer, &kOfferListener, c);
                },
            .enter = [](void*, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) { },
            .leave = [](void*, wl_data_device*) { },
            .motion = [](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) { },
            .drop = [](void*, wl_data_device*) { },
            .selection =
                [](void* d, wl_data_device*, wl_data_offer* offer) {
                    auto* c = static_cast<ProtoClient*>(d);
                    if (c->selectionOffer && c->selectionOffer != offer) {
                        wl_data_offer_destroy(c->selectionOffer);
                    }
                    c->selectionOffer = offer;
                    if (offer && offer == c->pendingOffer) {
                        c->selectionMimes = c->pendingMimes;
                        c->pendingOffer = nullptr;
                        c->pendingMimes.clear();
                    } else if (!offer) {
                        c->selectionMimes.clear();
                    }
                },
        };
        static constexpr xdg_wm_base_listener kWmListener = {
            .ping =
                [](void*, xdg_wm_base* b, std::uint32_t serial) {
                    xdg_wm_base_pong(b, serial);
                },
        };
        static constexpr wl_registry_listener kRegListener = {
            .global =
                [](void* d, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* c = static_cast<ProtoClient*>(d);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        c->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1u));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        c->wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 2u)));
                        xdg_wm_base_add_listener(c->wmBase, &kWmListener, c);
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
                        c->seat =
                            static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 5u)));
                        wl_seat_add_listener(c->seat, &kSeatListener, c);
                    } else if (std::strcmp(iface, zwp_pointer_constraints_v1_interface.name) == 0) {
                        c->constraintsMgr = static_cast<zwp_pointer_constraints_v1*>(
                            wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1u));
                    } else if (std::strcmp(iface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
                        c->relPtrMgr = static_cast<zwp_relative_pointer_manager_v1*>(
                            wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1u));
                    } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
                        c->dataMgr = static_cast<wl_data_device_manager*>(
                            wl_registry_bind(reg, name, &wl_data_device_manager_interface, std::min(ver, 3u)));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };

        cl.registry = wl_display_get_registry(cl.display);
        wl_registry_add_listener(cl.registry, &kRegListener, &cl);
        pumpAll();
        if (!cl.compositor || !cl.shm || !cl.wmBase || !cl.seat || !cl.dataMgr) {
            return false;
        }
        cl.dataDev = wl_data_device_manager_get_data_device(cl.dataMgr, cl.seat);
        wl_data_device_add_listener(cl.dataDev, &kDataDevListener, &cl);
        if (cl.relPtrMgr && cl.pointer && !cl.relPtr) {
            cl.relPtr = zwp_relative_pointer_manager_v1_get_relative_pointer(cl.relPtrMgr, cl.pointer);
            zwp_relative_pointer_v1_add_listener(cl.relPtr, &kRelListener, &cl);
        }

        cl.surface = wl_compositor_create_surface(cl.compositor);
        cl.xdgSurface = xdg_wm_base_get_xdg_surface(cl.wmBase, cl.surface);
        static constexpr xdg_surface_listener kXsListener = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t serial) {
                    xdg_surface_ack_configure(xs, serial);
                    static_cast<ProtoClient*>(d)->configured = true;
                },
        };
        xdg_surface_add_listener(cl.xdgSurface, &kXsListener, &cl);
        cl.toplevel = xdg_surface_get_toplevel(cl.xdgSurface);
        wl_surface_commit(cl.surface);
        pumpAll();

        const int fd = createShmFile(200u * 150u * 4u);
        if (fd < 0) {
            return false;
        }
        cl.pool = wl_shm_create_pool(cl.shm, fd, 200 * 150 * 4);
        ::close(fd);
        cl.buffer = wl_shm_pool_create_buffer(cl.pool, 0, 200, 150, 200 * 4, WL_SHM_FORMAT_XRGB8888);
        wl_surface_attach(cl.surface, cl.buffer, 0, 0);
        wl_surface_damage_buffer(cl.surface, 0, 0, 200, 150);
        wl_surface_commit(cl.surface);
        pumpAll();
        return cl.configured;
    };

    pumpAll();
    QVERIFY(!nestedComp.outputs().ids().empty());
    const OutputId nestedOut = nestedComp.outputs().ids().front();

    QVERIFY(!hostComp.stackingOrder().empty());
    const ViewId hostNestedView = hostComp.stackingOrder().front();
    QVERIFY(hostComp.setViewGeometry(hostNestedView, RectI{0, 0, 640, 480}));
    const std::vector<std::uint8_t> blackFrame(640u * 480u * 4u, 0u);
    QVERIFY(nestedComp.backend()->presentShmFrame(nestedOut, blackFrame.data(), 640, 480, 640 * 4, {}));
    pumpAll();

    // 1. Shortcuts inhibit, relative pointer, and data device bound on host.
    hostComp.focusView(hostNestedView);
    pumpAll();
    QVERIFY(waylandBackend->hasHostShortcutsInhibitor());
    QVERIFY(waylandBackend->hasActiveHostShortcutsInhibitor());
    QVERIFY(waylandBackend->hasHostRelativePointer());
    QVERIFY(waylandBackend->hasHostDataDevice());

    // 2. Connect nested client, lock pointer, and verify host pointer lock + relative motion forwarding.
    QVERIFY(connectClient(nestedClient, nestedComp.display().socketName()));
    QVERIFY(!nestedComp.stackingOrder().empty());
    const ViewId nestedView = nestedComp.stackingOrder().front();
    QVERIFY(nestedComp.setViewGeometry(nestedView, RectI{100, 100, 200, 150}));
    nestedComp.focusView(nestedView);
    pumpAll();

    hostComp.injectPointerMotionAbsolute(10, 150.0, 150.0);
    hostComp.injectPointerFrame();
    pumpAll();
    QVERIFY(nestedClient.pointerEntered);
    QVERIFY(nestedClient.constraintsMgr != nullptr);
    QVERIFY(nestedClient.relPtr != nullptr);

    static constexpr zwp_locked_pointer_v1_listener kLockListener = {
        .locked =
            [](void* d, zwp_locked_pointer_v1*) {
                static_cast<ProtoClient*>(d)->locked = true;
            },
        .unlocked =
            [](void* d, zwp_locked_pointer_v1*) {
                static_cast<ProtoClient*>(d)->locked = false;
            },
    };
    nestedClient.lockedPtr =
        zwp_pointer_constraints_v1_lock_pointer(nestedClient.constraintsMgr, nestedClient.surface, nestedClient.pointer,
                                                nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(nestedClient.lockedPtr, &kLockListener, &nestedClient);
    pumpAll();
    QVERIFY(nestedClient.locked);
    QVERIFY(waylandBackend->hasHostPointerConstraint());
    QVERIFY(waylandBackend->isHostPointerLocked());

    const int beforeRelCount = nestedClient.relMotionCount;
    hostComp.injectPointerMotionRelative(20, 17.5, -9.25, 18.0, -9.5);
    hostComp.injectPointerFrame();
    pumpAll();
    QVERIFY(nestedClient.relMotionCount > beforeRelCount);
    QCOMPARE(nestedClient.lastRelDx, 17.5);
    QCOMPARE(nestedClient.lastRelDy, -9.25);
    QCOMPARE(nestedClient.lastRelDxUnaccel, 18.0);
    QCOMPARE(nestedClient.lastRelDyUnaccel, -9.5);

    zwp_locked_pointer_v1_destroy(nestedClient.lockedPtr);
    nestedClient.lockedPtr = nullptr;
    pumpAll();
    QVERIFY(!waylandBackend->hasHostPointerConstraint());
    QVERIFY(!waylandBackend->isHostPointerLocked());

    // Confine pointer mirrors onto host zwp_pointer_constraints_v1 and cleans up on destroy.
    static constexpr zwp_confined_pointer_v1_listener kConfineListener = {
        .confined =
            [](void* d, zwp_confined_pointer_v1*) {
                static_cast<ProtoClient*>(d)->confined = true;
            },
        .unconfined =
            [](void* d, zwp_confined_pointer_v1*) {
                static_cast<ProtoClient*>(d)->confined = false;
            },
    };
    nestedClient.confinedPtr = zwp_pointer_constraints_v1_confine_pointer(
        nestedClient.constraintsMgr, nestedClient.surface, nestedClient.pointer, nullptr,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_confined_pointer_v1_add_listener(nestedClient.confinedPtr, &kConfineListener, &nestedClient);
    pumpAll();
    QVERIFY(nestedClient.confined);
    QVERIFY(waylandBackend->hasHostPointerConstraint());
    QVERIFY(waylandBackend->isHostPointerConfined());

    zwp_confined_pointer_v1_destroy(nestedClient.confinedPtr);
    nestedClient.confinedPtr = nullptr;
    pumpAll();
    QVERIFY(!waylandBackend->hasHostPointerConstraint());
    QVERIFY(!waylandBackend->isHostPointerConfined());

    // 3. Bidirectional host <-> nested clipboard via wl_data_device.
    QVERIFY(connectClient(hostClient, hostSocket));
    QVERIFY(hostComp.stackingOrder().size() >= 2);
    const ViewId hostPeerView = hostComp.stackingOrder().back();
    QVERIFY(hostPeerView != hostNestedView);
    QVERIFY(hostComp.setViewGeometry(hostPeerView, RectI{420, 20, 200, 150}));
    hostComp.focusView(hostPeerView);
    pumpAll();

    static constexpr wl_data_source_listener kSrcListener = {
        .target = [](void*, wl_data_source*, const char*) { },
        .send =
            [](void* d, wl_data_source*, const char*, std::int32_t fd) {
                auto* c = static_cast<ProtoClient*>(d);
                if (fd >= 0) {
                    const ssize_t written = ::write(fd, c->payloadToSend.data(), c->payloadToSend.size());
                    (void)written;
                    ::close(fd);
                }
            },
        .cancelled =
            [](void* d, wl_data_source* s) {
                auto* c = static_cast<ProtoClient*>(d);
                if (c->dataSource == s) {
                    c->dataSource = nullptr;
                }
                wl_data_source_destroy(s);
            },
        .dnd_drop_performed = [](void*, wl_data_source*) { },
        .dnd_finished = [](void*, wl_data_source*) { },
        .action = [](void*, wl_data_source*, std::uint32_t) { },
    };

    auto readOfferText = [&](ProtoClient& receiver, const char* mime) -> std::string {
        if (!receiver.selectionOffer) {
            return {};
        }
        int fds[2]{-1, -1};
        if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
            return {};
        }
        wl_data_offer_receive(receiver.selectionOffer, mime, fds[1]);
        ::close(fds[1]);
        pumpAll();
        std::string out;
        char buf[128];
        for (int attempt = 0; attempt < 8; ++attempt) {
            const ssize_t n = ::read(fds[0], buf, sizeof(buf));
            if (n > 0) {
                out.append(buf, static_cast<std::size_t>(n));
            } else if (n == 0) {
                break;
            }
            pumpAll();
        }
        ::close(fds[0]);
        return out;
    };

    // Host -> Nested clipboard copy/paste.
    hostClient.payloadToSend = "hello-from-host";
    hostClient.dataSource = wl_data_device_manager_create_data_source(hostClient.dataMgr);
    wl_data_source_add_listener(hostClient.dataSource, &kSrcListener, &hostClient);
    wl_data_source_offer(hostClient.dataSource, "text/plain");
    wl_data_device_set_selection(hostClient.dataDev, hostClient.dataSource, hostClient.lastSerial);
    pumpAll();

    hostComp.focusView(hostNestedView);
    nestedComp.focusView(nestedView);
    pumpAll();
    QVERIFY(nestedClient.selectionOffer != nullptr);
    QVERIFY(std::find(nestedClient.selectionMimes.begin(), nestedClient.selectionMimes.end(), "text/plain")
            != nestedClient.selectionMimes.end());
    QCOMPARE(readOfferText(nestedClient, "text/plain"), std::string("hello-from-host"));

    // Returning focus to hostPeerView (sending selection(nullptr) to nested backend) must not clear host clipboard.
    hostComp.focusView(hostPeerView);
    pumpAll();
    QVERIFY(hostClient.dataSource != nullptr);
    QVERIFY(hostClient.selectionOffer != nullptr);
    QCOMPARE(readOfferText(hostClient, "text/plain"), std::string("hello-from-host"));

    // Nested -> Host clipboard copy/paste.
    hostComp.focusView(hostNestedView);
    nestedComp.focusView(nestedView);
    pumpAll();
    nestedClient.payloadToSend = "hello-from-nested";
    nestedClient.dataSource = wl_data_device_manager_create_data_source(nestedClient.dataMgr);
    wl_data_source_add_listener(nestedClient.dataSource, &kSrcListener, &nestedClient);
    wl_data_source_offer(nestedClient.dataSource, "text/plain");
    wl_data_device_set_selection(nestedClient.dataDev, nestedClient.dataSource, nestedClient.lastSerial);
    pumpAll();

    hostComp.focusView(hostPeerView);
    pumpAll();
    QVERIFY(hostClient.selectionOffer != nullptr);
    QVERIFY(std::find(hostClient.selectionMimes.begin(), hostClient.selectionMimes.end(), "text/plain")
            != hostClient.selectionMimes.end());
    QCOMPARE(readOfferText(hostClient, "text/plain"), std::string("hello-from-nested"));
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase3Nested tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase3_nested.moc"
