// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "ProcessLimits.h"
#include "cursor-shape-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QScreen>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <atomic>
#include <cstring>
#include <limits>
#include <memory>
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
        : m_dir(QStringLiteral("/tmp/phosphor-gpu-XXXXXX"))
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
    const int fd = memfd_create("phosphor-gpu-test-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct ShmBufferClient
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint32_t* pixels = nullptr;
    std::size_t byteSize = 0;
    int width = 0;
    int height = 0;
    int releasedCount = 0;

    static void onRelease(void* data, wl_buffer*)
    {
        ++static_cast<ShmBufferClient*>(data)->releasedCount;
    }

    static constexpr wl_buffer_listener kListener = {
        .release = onRelease,
    };

    bool create(wl_shm* shm, int w, int h, std::uint32_t format)
    {
        width = w;
        height = h;
        const int stride = w * 4;
        byteSize = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        const int fd = createShmFile(byteSize);
        if (fd < 0) {
            return false;
        }
        void* mapped = mmap(nullptr, byteSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            close(fd);
            return false;
        }
        pixels = static_cast<std::uint32_t*>(mapped);
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(byteSize));
        close(fd);
        if (!pool) {
            munmap(pixels, byteSize);
            pixels = nullptr;
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, format);
        if (!buffer) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
            munmap(pixels, byteSize);
            pixels = nullptr;
            return false;
        }
        wl_buffer_add_listener(buffer, &kListener, this);
        return true;
    }

    void fill(std::uint32_t argbOrAbgr)
    {
        for (int i = 0; i < width * height; ++i) {
            pixels[i] = argbOrAbgr;
        }
    }

    void destroyBufferOnly()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
    }

    void destroy()
    {
        destroyBufferOnly();
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (pixels) {
            munmap(pixels, byteSize);
            pixels = nullptr;
        }
    }
};

struct TestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wp_cursor_shape_manager_v1* cursorShapeMgr = nullptr;
    wp_cursor_shape_device_v1* cursorShapeDev = nullptr;
    std::uint32_t pointerEnterSerial = 0;

    static void onPointerEnter(void* data, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t)
    {
        static_cast<TestClient*>(data)->pointerEnterSerial = serial;
    }
    static void onPointerLeave(void*, wl_pointer*, std::uint32_t, wl_surface*)
    {
    }
    static void onPointerMotion(void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t)
    {
    }
    static void onPointerButton(void*, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t)
    {
    }
    static void onPointerAxis(void*, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t)
    {
    }
    static void onPointerFrame(void*, wl_pointer*)
    {
    }
    static void onPointerAxisSource(void*, wl_pointer*, std::uint32_t)
    {
    }
    static void onPointerAxisStop(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }
    static void onPointerAxisDiscrete(void*, wl_pointer*, std::uint32_t, std::int32_t)
    {
    }
    static void onPointerAxisValue120(void*, wl_pointer*, std::uint32_t, std::int32_t)
    {
    }
    static void onPointerAxisRelDir(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }

    static const wl_pointer_listener& pointerListener() noexcept
    {
        static const wl_pointer_listener listener = []() {
            wl_pointer_listener v{};
            v.enter = onPointerEnter;
            v.leave = onPointerLeave;
            v.motion = onPointerMotion;
            v.button = onPointerButton;
            v.axis = onPointerAxis;
            v.frame = onPointerFrame;
            v.axis_source = onPointerAxisSource;
            v.axis_stop = onPointerAxisStop;
            v.axis_discrete = onPointerAxisDiscrete;
            v.axis_value120 = onPointerAxisValue120;
            v.axis_relative_direction = onPointerAxisRelDir;
            return v;
        }();
        return listener;
    }

    static void onSeatCapabilities(void* data, wl_seat* s, std::uint32_t caps)
    {
        auto* self = static_cast<TestClient*>(data);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && !self->pointer) {
            self->pointer = wl_seat_get_pointer(s);
            wl_pointer_add_listener(self->pointer, &pointerListener(), self);
        }
    }
    static void onSeatName(void*, wl_seat*, const char*)
    {
    }

    static constexpr wl_seat_listener kSeatListener = {
        .capabilities = onSeatCapabilities,
        .name = onSeatName,
    };

    static void onRegistryGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface,
                                 std::uint32_t version)
    {
        auto* self = static_cast<TestClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 6u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, std::min(version, 2u)));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->xdgWmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 6u)));
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            self->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 9u)));
            wl_seat_add_listener(self->seat, &kSeatListener, self);
        } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
            self->cursorShapeMgr = static_cast<wp_cursor_shape_manager_v1*>(
                wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, std::min(version, 1u)));
        }
    }

    static void onRegistryRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    static constexpr wl_registry_listener kRegistryListener = {
        .global = onRegistryGlobal,
        .global_remove = onRegistryRemove,
    };

    static void onWmBasePing(void*, xdg_wm_base* base, std::uint32_t serial)
    {
        xdg_wm_base_pong(base, serial);
    }

    static constexpr xdg_wm_base_listener kWmBaseListener = {
        .ping = onWmBasePing,
    };

    [[nodiscard]] bool connectAndBind(const char* socketName)
    {
        display = wl_display_connect(socketName);
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegistryListener, this);
        wl_display_roundtrip(display);
        if (!compositor || !shm || !xdgWmBase) {
            disconnect();
            return false;
        }
        xdg_wm_base_add_listener(xdgWmBase, &kWmBaseListener, this);
        return true;
    }

    void disconnect()
    {
        if (cursorShapeDev) {
            wp_cursor_shape_device_v1_destroy(cursorShapeDev);
            cursorShapeDev = nullptr;
        }
        if (cursorShapeMgr) {
            wp_cursor_shape_manager_v1_destroy(cursorShapeMgr);
            cursorShapeMgr = nullptr;
        }
        if (pointer) {
            if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(pointer)) >= WL_POINTER_RELEASE_SINCE_VERSION) {
                wl_pointer_release(pointer);
            } else {
                wl_pointer_destroy(pointer);
            }
            pointer = nullptr;
        }
        if (seat) {
            if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
                wl_seat_release(seat);
            } else {
                wl_seat_destroy(seat);
            }
            seat = nullptr;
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
            wl_display_roundtrip(display);
            wl_display_disconnect(display);
            display = nullptr;
        }
    }
};

struct ClientWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    std::uint32_t lastConfigureSerial = 0;
    bool configured = false;

    static void onXdgSurfaceConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* self = static_cast<ClientWindow*>(data);
        self->lastConfigureSerial = serial;
        self->configured = true;
        xdg_surface_ack_configure(xs, serial);
    }

    static constexpr xdg_surface_listener kXdgSurfaceListener = {
        .configure = onXdgSurfaceConfigure,
    };

    static void onToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
    {
    }
    static void onToplevelClose(void*, xdg_toplevel*)
    {
    }
    static void onToplevelConfigureBounds(void*, xdg_toplevel*, std::int32_t, std::int32_t)
    {
    }
    static void onToplevelWmCapabilities(void*, xdg_toplevel*, wl_array*)
    {
    }

    static constexpr xdg_toplevel_listener kToplevelListener = {
        .configure = onToplevelConfigure,
        .close = onToplevelClose,
        .configure_bounds = onToplevelConfigureBounds,
        .wm_capabilities = onToplevelWmCapabilities,
    };

    void create(TestClient& client)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(client.xdgWmBase, surface);
        xdg_surface_add_listener(xdgSurface, &kXdgSurfaceListener, this);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, this);
        wl_surface_commit(surface);
    }

    void destroy()
    {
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
    }
};

void pumpServerWhile(Compositor& comp, const std::atomic<bool>& running)
{
    while (running.load(std::memory_order_acquire)) {
        comp.display().dispatchPending(2);
    }
    comp.display().dispatchPending(0);
}

void verifyPixelNear(const QImage& img, int x, int y, int expR, int expG, int expB, int expA, int tol = 2)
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

class TestPhase2Gpu : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void qpaPluginAndScreenSync();
    void shmClientPixelReadbackAndAlphaBlend();
    void destroyedReleasedShmBufferOpaqueRegionAndIntMaxDamage();
    void allEightWaylandBufferTransforms();
    void partialRedrawIdenticalToFullRedraw();
    void softwareCursorDebugModesAndClearCulling();
    void cursorShapeSpritesAndBuiltInArrowFallback();
    void offscreenPassFrameGraphAndPoolClear();
    void fenceGatedDeferredDestroyAndFrameCompletion();
    void ipcTestModeAndPhosphorctl();

private:
    std::unique_ptr<ScopedRuntimeDir> m_runtimeDir;
    GpuDevice m_device;
};

void TestPhase2Gpu::initTestCase()
{
    m_runtimeDir = std::make_unique<ScopedRuntimeDir>();
    QVERIFY(m_runtimeDir->isValid());
    QCOMPARE(QGuiApplication::platformName(), QStringLiteral("phosphor"));
    QVERIFY2(m_device.initVulkan(/*enableValidation=*/true), qPrintable(m_device.lastError()));
    QVERIFY(m_device.isVulkan());
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase2Gpu::cleanupTestCase()
{
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    m_device.shutdown();
    m_runtimeDir.reset();
}

void TestPhase2Gpu::qpaPluginAndScreenSync()
{
    auto* qpa = PhosphorPlatformIntegration::instance();
    QVERIFY(qpa != nullptr);

    // Declare ObserverWiring before Compositor so teardown never accesses out-of-scope wiring.
    ObserverWiring wiring{nullptr};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"QPA-OUT-A", 1920, 1080, 60000, 0, 0, 1.0});
    specs.push_back(OutputSpec{"QPA-OUT-B", 2560, 1440, 144000, 1920, 0, 2.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    bool foundA = false;
    bool foundB = false;
    for (QScreen* s : QGuiApplication::screens()) {
        if (s->name() == QStringLiteral("QPA-OUT-A")) {
            foundA = true;
            QCOMPARE(s->geometry(), QRect(0, 0, 1920, 1080));
            QCOMPARE(s->devicePixelRatio(), 1.0);
        } else if (s->name() == QStringLiteral("QPA-OUT-B")) {
            foundB = true;
            QCOMPARE(s->geometry(), QRect(1920, 0, 1280, 720));
            QCOMPARE(s->devicePixelRatio(), 2.0);
            QVERIFY(std::abs(s->refreshRate() - 144.0) < 0.5);
        }
    }
    QVERIFY(foundA);
    QVERIFY(foundB);

    comp.shutdown();
}

void TestPhase2Gpu::shmClientPixelReadbackAndAlphaBlend()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 128, 128, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });

    const std::string sockName = comp.display().socketName();
    std::atomic<bool> running{true};
    std::atomic<bool> clientOk{false};
    std::atomic<int> redReleased{0};
    std::atomic<int> blueReleased{0};
    std::atomic<bool> committed{false};
    std::atomic<bool> rendered{false};

    std::thread clientThread([&]() {
        TestClient client;
        if (!client.connectAndBind(sockName.c_str())) {
            running.store(false, std::memory_order_release);
            return;
        }

        ClientWindow wRed;
        ClientWindow wBlue;
        wRed.create(client);
        wBlue.create(client);
        wl_display_roundtrip(client.display);

        ShmBufferClient redBuf;
        ShmBufferClient blueBuf;
        if (!redBuf.create(client.shm, 64, 64, WL_SHM_FORMAT_XRGB8888)
            || !blueBuf.create(client.shm, 64, 64, WL_SHM_FORMAT_ARGB8888)) {
            wBlue.destroy();
            wRed.destroy();
            blueBuf.destroy();
            redBuf.destroy();
            client.disconnect();
            running.store(false, std::memory_order_release);
            return;
        }
        redBuf.fill(0x00FF0000u);
        blueBuf.fill(0x80000080u);

        wl_surface_attach(wRed.surface, redBuf.buffer, 0, 0);
        wl_surface_damage_buffer(wRed.surface, 0, 0, 64, 64);
        wl_surface_commit(wRed.surface);

        wl_surface_attach(wBlue.surface, blueBuf.buffer, 0, 0);
        wl_surface_damage_buffer(wBlue.surface, 0, 0, 64, 64);
        wl_surface_commit(wBlue.surface);

        wl_display_roundtrip(client.display);
        committed.store(true, std::memory_order_release);

        while (!rendered.load(std::memory_order_acquire)) {
            usleep(1000);
        }
        wl_display_roundtrip(client.display);
        redReleased.store(redBuf.releasedCount, std::memory_order_release);
        blueReleased.store(blueBuf.releasedCount, std::memory_order_release);
        clientOk.store(wRed.configured && wBlue.configured, std::memory_order_release);

        wBlue.destroy();
        wRed.destroy();
        blueBuf.destroy();
        redBuf.destroy();
        client.disconnect();
        running.store(false, std::memory_order_release);
    });

    const auto joinGuard = qScopeGuard([&]() {
        rendered.store(true, std::memory_order_release);
        pumpServerWhile(comp, running);
        if (clientThread.joinable()) {
            clientThread.join();
        }
    });

    while (running.load(std::memory_order_acquire) && !committed.load(std::memory_order_acquire)) {
        comp.display().dispatchPending(2);
    }
    QVERIFY(committed.load(std::memory_order_acquire));
    comp.display().dispatchPending(0);
    comp.applyCommits();

    QCOMPARE(comp.stackingOrder().size(), std::size_t{2});
    const ViewId vRed = comp.stackingOrder()[0];
    const ViewId vBlue = comp.stackingOrder()[1];
    comp.scene().setGeometry(comp.views().hot(vRed)->viewRootNode, RectI{16, 16, 64, 64});
    comp.scene().setGeometry(comp.views().hot(vBlue)->viewRootNode, RectI{48, 16, 64, 64});
    comp.damageAllOutputs();

    const std::uint32_t renderedCount = renderer.renderFrame(comp, 16, /*forceRenderAll=*/true);
    QCOMPARE(renderedCount, std::uint32_t{1});

    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    QCOMPARE(img.size(), QSize(128, 128));

    verifyPixelNear(img, 4, 4, 0, 0, 0, 255);
    verifyPixelNear(img, 24, 32, 255, 0, 0, 255);
    verifyPixelNear(img, 64, 32, 127, 0, 128, 255, 3);
    verifyPixelNear(img, 96, 32, 0, 0, 128, 255, 3);

    rendered.store(true, std::memory_order_release);
    pumpServerWhile(comp, running);
    clientThread.join();

    QVERIFY(clientOk.load());
    QCOMPARE(redReleased.load(), 1);
    QCOMPARE(blueReleased.load(), 1);
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});

    comp.shutdown();
    renderer.shutdown();
}

void TestPhase2Gpu::destroyedReleasedShmBufferOpaqueRegionAndIntMaxDamage()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 128, 128, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });

    const std::string sockName = comp.display().socketName();
    std::atomic<bool> running{true};
    std::atomic<int> step{0};
    std::atomic<int> doneStep{0};
    std::atomic<int> buf1ReleaseCountAfterUncommittedReattach{-1};

    std::thread clientThread([&]() {
        TestClient client;
        if (!client.connectAndBind(sockName.c_str())) {
            running.store(false, std::memory_order_release);
            return;
        }

        // Window 1: XRGB8888 red whose wl_buffer is destroyed right after wl_buffer.release.
        // Window 2: ARGB8888 with alpha=0 bytes but marked opaque via wl_surface_set_opaque_region,
        //           plus scale=2 and INT32_MAX damage to verify 64-bit damage scaling.
        // Window 3: tests uncommitted attach(buf1) -> attach(buf2)+commit does not double-release buf1.
        ClientWindow wDestroyed;
        ClientWindow wOpaqueArgb;
        ClientWindow wDoubleRel;
        wDestroyed.create(client);
        wOpaqueArgb.create(client);
        wDoubleRel.create(client);
        wl_display_roundtrip(client.display);

        ShmBufferClient destroyedBuf;
        ShmBufferClient opaqueArgbBuf;
        ShmBufferClient relBuf1;
        ShmBufferClient relBuf2;
        if (!destroyedBuf.create(client.shm, 40, 40, WL_SHM_FORMAT_XRGB8888)
            || !opaqueArgbBuf.create(client.shm, 80, 80, WL_SHM_FORMAT_ARGB8888)
            || !relBuf1.create(client.shm, 32, 32, WL_SHM_FORMAT_XRGB8888)
            || !relBuf2.create(client.shm, 32, 32, WL_SHM_FORMAT_XRGB8888)) {
            wDoubleRel.destroy();
            wOpaqueArgb.destroy();
            wDestroyed.destroy();
            relBuf2.destroy();
            relBuf1.destroy();
            opaqueArgbBuf.destroy();
            destroyedBuf.destroy();
            client.disconnect();
            running.store(false, std::memory_order_release);
            return;
        }

        destroyedBuf.fill(0x00FF0000u); // XRGB8888 red with zero X byte
        opaqueArgbBuf.fill(0x0000FF00u); // ARGB8888 green with alpha=0 byte, marked opaque by region
        relBuf1.fill(0xFF0000FFu);
        relBuf2.fill(0xFFFFFFFFu);

        wl_surface_attach(wDestroyed.surface, destroyedBuf.buffer, 0, 0);
        wl_surface_damage_buffer(wDestroyed.surface, 0, 0, 40, 40);
        wl_surface_commit(wDestroyed.surface);

        wl_region* opaqueReg = wl_compositor_create_region(client.compositor);
        wl_region_add(opaqueReg, 0, 0, 40, 40);
        wl_surface_set_opaque_region(wOpaqueArgb.surface, opaqueReg);
        wl_region_destroy(opaqueReg);
        wl_surface_set_buffer_scale(wOpaqueArgb.surface, 2);
        wl_surface_attach(wOpaqueArgb.surface, opaqueArgbBuf.buffer, 0, 0);
        wl_surface_damage(wOpaqueArgb.surface, 0, 0, std::numeric_limits<std::int32_t>::max(),
                          std::numeric_limits<std::int32_t>::max());
        wl_surface_commit(wOpaqueArgb.surface);

        // Commit relBuf1 TWICE before any render so self-reattach before upload
        // is verified not to emit a premature or duplicate wl_buffer.release.
        wl_surface_attach(wDoubleRel.surface, relBuf1.buffer, 0, 0);
        wl_surface_damage_buffer(wDoubleRel.surface, 0, 0, 32, 32);
        wl_surface_commit(wDoubleRel.surface);
        wl_surface_attach(wDoubleRel.surface, relBuf1.buffer, 0, 0);
        wl_surface_damage_buffer(wDoubleRel.surface, 0, 0, 32, 32);
        wl_surface_commit(wDoubleRel.surface);

        wl_display_roundtrip(client.display);
        doneStep.store(1, std::memory_order_release);

        // Step 2: after initial render + release, destroy destroyedBuf's wl_buffer while keeping
        // wDestroyed mapped, update opaqueArgbBuf with INT32_MAX damage, and do an uncommitted
        // attach(relBuf1) followed by attach(relBuf2)+commit.
        while (step.load(std::memory_order_acquire) < 2) {
            usleep(500);
        }
        wl_display_roundtrip(client.display);
        destroyedBuf.destroyBufferOnly();

        // Mutate opaqueArgbBuf to bright cyan (alpha=0) and send INT32_MAX surface damage at scale=2.
        opaqueArgbBuf.fill(0x0000FFFFu);
        wl_surface_attach(wOpaqueArgb.surface, opaqueArgbBuf.buffer, 0, 0);
        wl_surface_damage(wOpaqueArgb.surface, 0, 0, std::numeric_limits<std::int32_t>::max(),
                          std::numeric_limits<std::int32_t>::max());
        wl_surface_commit(wOpaqueArgb.surface);

        // Uncommitted re-attach of already-released relBuf1, then replace with relBuf2 and commit.
        wl_surface_attach(wDoubleRel.surface, relBuf1.buffer, 0, 0);
        wl_surface_attach(wDoubleRel.surface, relBuf2.buffer, 0, 0);
        wl_surface_damage_buffer(wDoubleRel.surface, 0, 0, 32, 32);
        wl_surface_commit(wDoubleRel.surface);
        wl_display_roundtrip(client.display);
        buf1ReleaseCountAfterUncommittedReattach.store(relBuf1.releasedCount, std::memory_order_release);
        doneStep.store(2, std::memory_order_release);

        while (step.load(std::memory_order_acquire) < 3) {
            usleep(500);
        }

        wDoubleRel.destroy();
        wOpaqueArgb.destroy();
        wDestroyed.destroy();
        relBuf2.destroy();
        relBuf1.destroy();
        opaqueArgbBuf.destroy();
        destroyedBuf.destroy();
        client.disconnect();
        running.store(false, std::memory_order_release);
    });

    const auto joinGuard = qScopeGuard([&]() {
        step.store(3, std::memory_order_release);
        pumpServerWhile(comp, running);
        if (clientThread.joinable()) {
            clientThread.join();
        }
    });

    while (running.load(std::memory_order_acquire) && doneStep.load(std::memory_order_acquire) < 1) {
        comp.display().dispatchPending(2);
    }
    QVERIFY(doneStep.load(std::memory_order_acquire) >= 1);
    comp.display().dispatchPending(0);
    comp.applyCommits();
    QCOMPARE(comp.stackingOrder().size(), std::size_t{3});

    comp.scene().setGeometry(comp.views().hot(comp.stackingOrder()[0])->viewRootNode, RectI{0, 0, 40, 40});
    comp.scene().setGeometry(comp.views().hot(comp.stackingOrder()[1])->viewRootNode, RectI{50, 0, 40, 40});
    comp.scene().setGeometry(comp.views().hot(comp.stackingOrder()[2])->viewRootNode, RectI{0, 60, 32, 32});

    QCOMPARE(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});

    QImage img1;
    QVERIFY(renderer.captureOutput(comp, outId, img1));
    verifyPixelNear(img1, 20, 20, 255, 0, 0, 255);
    // Opaque ARGB8888 with alpha=0 bytes must output alpha=255 (IgnoreAlpha forced on BLEND_MODE_NONE).
    verifyPixelNear(img1, 70, 20, 0, 255, 0, 255);

    step.store(2, std::memory_order_release);
    while (running.load(std::memory_order_acquire) && doneStep.load(std::memory_order_acquire) < 2) {
        comp.display().dispatchPending(2);
    }
    QVERIFY(doneStep.load(std::memory_order_acquire) >= 2);
    comp.display().dispatchPending(0);
    QCOMPARE(renderer.renderFrame(comp, 32, /*forceRenderAll=*/true), std::uint32_t{1});

    QImage img2;
    QVERIFY(renderer.captureOutput(comp, outId, img2));
    // Destroyed XRGB8888 wl_buffer must keep SwizzleRB + IgnoreAlpha cached on the surface.
    verifyPixelNear(img2, 20, 20, 255, 0, 0, 255);
    // Scale=2 INT32_MAX damage must upload cyan with forced alpha=255.
    verifyPixelNear(img2, 70, 20, 0, 255, 255, 255);
    // Uncommitted re-attach of already-released buffer must NOT emit a second wl_buffer.release.
    QCOMPARE(buf1ReleaseCountAfterUncommittedReattach.load(), 1);

    step.store(3, std::memory_order_release);
    pumpServerWhile(comp, running);
    clientThread.join();

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    comp.shutdown();
    renderer.shutdown();
}

void TestPhase2Gpu::allEightWaylandBufferTransforms()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 64, 64, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });

    enum ColorId {
        Red = 0,
        Green = 1,
        Blue = 2,
        Yellow = 3
    };
    constexpr std::uint32_t kArgb[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFF00u};
    constexpr std::array<int, 3> kRgb[4] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}};

    struct ExpectedQuads
    {
        ColorId tl, tr, bl, br;
    };
    // Wayland protocol spec (wl_surface.set_buffer_transform):
    // The compositor applies the inverse transform from surface coords to buffer coords:
    //   0 NORMAL:       (u, v)         -> TL=R, TR=G, BL=B, BR=Y
    //   1 90 (CCW):     (v, 1-u)       -> TL=B, TR=R, BL=Y, BR=G
    //   2 180:          (1-u, 1-v)     -> TL=Y, TR=B, BL=G, BR=R
    //   3 270 (CCW):    (1-v, u)       -> TL=G, TR=Y, BL=R, BR=B
    //   4 FLIPPED:      (1-u, v)       -> TL=G, TR=R, BL=Y, BR=B
    //   5 FLIPPED_90:   (v, u)         -> TL=R, TR=B, BL=G, BR=Y
    //   6 FLIPPED_180:  (u, 1-v)       -> TL=B, TR=Y, BL=R, BR=G
    //   7 FLIPPED_270:  (1-v, 1-u)     -> TL=Y, TR=G, BL=B, BR=R
    constexpr ExpectedQuads kExpected[8] = {
        {Red, Green, Blue, Yellow}, {Blue, Red, Yellow, Green}, {Yellow, Blue, Green, Red}, {Green, Yellow, Red, Blue},
        {Green, Red, Yellow, Blue}, {Red, Blue, Green, Yellow}, {Blue, Yellow, Red, Green}, {Yellow, Green, Blue, Red},
    };

    const std::string sockName = comp.display().socketName();
    std::atomic<bool> running{true};
    std::atomic<int> requestedTransform{-1};
    std::atomic<int> appliedTransform{-1};

    std::thread clientThread([&]() {
        TestClient client;
        if (!client.connectAndBind(sockName.c_str())) {
            running.store(false, std::memory_order_release);
            return;
        }

        ClientWindow win;
        win.create(client);
        wl_display_roundtrip(client.display);

        ShmBufferClient buf;
        if (!buf.create(client.shm, 64, 64, WL_SHM_FORMAT_XRGB8888)) {
            win.destroy();
            client.disconnect();
            running.store(false, std::memory_order_release);
            return;
        }
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 64; ++x) {
                const int q = (y < 32 ? 0 : 2) + (x < 32 ? 0 : 1);
                buf.pixels[y * 64 + x] = kArgb[q];
            }
        }

        for (int t = 0; t < 8; ++t) {
            while (requestedTransform.load(std::memory_order_acquire) < t) {
                usleep(500);
            }
            if (requestedTransform.load(std::memory_order_acquire) >= 8) {
                break;
            }
            wl_surface_set_buffer_transform(win.surface, t);
            wl_surface_attach(win.surface, buf.buffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 0, 0, 64, 64);
            wl_surface_commit(win.surface);
            wl_display_roundtrip(client.display);
            appliedTransform.store(t, std::memory_order_release);
        }

        while (requestedTransform.load(std::memory_order_acquire) < 8) {
            usleep(500);
        }

        win.destroy();
        buf.destroy();
        client.disconnect();
        running.store(false, std::memory_order_release);
    });

    const auto joinGuard = qScopeGuard([&]() {
        requestedTransform.store(8, std::memory_order_release);
        pumpServerWhile(comp, running);
        if (clientThread.joinable()) {
            clientThread.join();
        }
    });

    for (int t = 0; t < 8; ++t) {
        requestedTransform.store(t, std::memory_order_release);
        while (running.load(std::memory_order_acquire) && appliedTransform.load(std::memory_order_acquire) != t) {
            comp.display().dispatchPending(2);
        }
        QCOMPARE(appliedTransform.load(std::memory_order_acquire), t);
        comp.display().dispatchPending(0);
        renderer.renderFrame(comp, static_cast<std::uint32_t>((t + 1) * 16), /*forceRenderAll=*/true);

        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        const auto& exp = kExpected[t];
        verifyPixelNear(img, 16, 16, kRgb[exp.tl][0], kRgb[exp.tl][1], kRgb[exp.tl][2], 255);
        verifyPixelNear(img, 48, 16, kRgb[exp.tr][0], kRgb[exp.tr][1], kRgb[exp.tr][2], 255);
        verifyPixelNear(img, 16, 48, kRgb[exp.bl][0], kRgb[exp.bl][1], kRgb[exp.bl][2], 255);
        verifyPixelNear(img, 48, 48, kRgb[exp.br][0], kRgb[exp.br][1], kRgb[exp.br][2], 255);
    }

    requestedTransform.store(8, std::memory_order_release);
    pumpServerWhile(comp, running);
    clientThread.join();

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    comp.shutdown();
    renderer.shutdown();
}

void TestPhase2Gpu::partialRedrawIdenticalToFullRedraw()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});
    comp.setBackgroundColor({0.1f, 0.15f, 0.2f, 1.0f});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 160, 120, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });

    const std::string sockName = comp.display().socketName();
    std::atomic<bool> running{true};
    std::atomic<int> step{0};
    std::atomic<int> doneStep{0};

    std::thread clientThread([&]() {
        TestClient client;
        if (!client.connectAndBind(sockName.c_str())) {
            running.store(false, std::memory_order_release);
            return;
        }

        ClientWindow win;
        win.create(client);
        wl_display_roundtrip(client.display);

        ShmBufferClient buf;
        if (!buf.create(client.shm, 100, 80, WL_SHM_FORMAT_XRGB8888)) {
            win.destroy();
            client.disconnect();
            running.store(false, std::memory_order_release);
            return;
        }
        buf.fill(0xFF204060u);
        wl_surface_attach(win.surface, buf.buffer, 0, 0);
        wl_surface_damage_buffer(win.surface, 0, 0, 100, 80);
        wl_surface_commit(win.surface);
        wl_display_roundtrip(client.display);
        doneStep.store(1, std::memory_order_release);

        while (step.load(std::memory_order_acquire) < 2) {
            usleep(500);
        }
        if (step.load(std::memory_order_acquire) < 4) {
            for (int y = 20; y < 40; ++y) {
                for (int x = 30; x < 50; ++x) {
                    buf.pixels[y * 100 + x] = 0xFFFF8000u;
                }
            }
            wl_surface_attach(win.surface, buf.buffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 30, 20, 20, 20);
            wl_surface_commit(win.surface);
            wl_display_roundtrip(client.display);
            doneStep.store(2, std::memory_order_release);
        }

        while (step.load(std::memory_order_acquire) < 3) {
            usleep(500);
        }
        if (step.load(std::memory_order_acquire) < 4) {
            for (int y = 50; y < 66; ++y) {
                for (int x = 60; x < 76; ++x) {
                    buf.pixels[y * 100 + x] = 0xFF00E040u;
                }
            }
            wl_surface_attach(win.surface, buf.buffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 60, 50, 16, 16);
            wl_surface_commit(win.surface);
            wl_display_roundtrip(client.display);
            doneStep.store(3, std::memory_order_release);
        }

        while (step.load(std::memory_order_acquire) < 4) {
            usleep(500);
        }

        win.destroy();
        buf.destroy();
        client.disconnect();
        running.store(false, std::memory_order_release);
    });

    const auto joinGuard = qScopeGuard([&]() {
        step.store(4, std::memory_order_release);
        pumpServerWhile(comp, running);
        if (clientThread.joinable()) {
            clientThread.join();
        }
    });

    while (running.load(std::memory_order_acquire) && doneStep.load(std::memory_order_acquire) < 1) {
        comp.display().dispatchPending(2);
    }
    QVERIFY(doneStep.load(std::memory_order_acquire) >= 1);
    comp.display().dispatchPending(0);
    comp.applyCommits();
    QVERIFY(!comp.stackingOrder().empty());
    comp.scene().setGeometry(comp.views().hot(comp.stackingOrder()[0])->viewRootNode, RectI{20, 15, 100, 80});
    // Add a translucent overlay rect so overlapping partial damage rects also exercise no double-blending.
    const NodeId overlay = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(overlay, RectI{40, 30, 70, 50});
    comp.scene().setColor(overlay, {0.25f, 0.0f, 0.25f, 0.5f});
    comp.scene().setOpaque(overlay, false);

    const auto waitForGpuReady = [&]() {
        if (QRhi* const rhi = m_device.rhi()) {
            rhi->finish();
        }
        (void)m_device.pollCompletedFrameSerial();
    };

    for (int i = 0; i < 3; ++i) {
        renderer.renderFrame(comp, static_cast<std::uint32_t>((i + 1) * 16), /*forceRenderAll=*/true);
    }
    waitForGpuReady();

    step.store(2, std::memory_order_release);
    while (running.load(std::memory_order_acquire) && doneStep.load(std::memory_order_acquire) < 2) {
        comp.display().dispatchPending(2);
    }
    QVERIFY(doneStep.load(std::memory_order_acquire) >= 2);
    comp.display().dispatchPending(0);
    // Add an extra overlapping damage rect on top of the translucent overlay to verify pairwise-disjoint scissor.
    comp.damageGlobalRect(RectI{45, 35, 30, 30});
    QCOMPARE(renderer.renderFrame(comp, 64, /*forceRenderAll=*/false), std::uint32_t{1});
    waitForGpuReady();

    step.store(3, std::memory_order_release);
    while (running.load(std::memory_order_acquire) && doneStep.load(std::memory_order_acquire) < 3) {
        comp.display().dispatchPending(2);
    }
    QVERIFY(doneStep.load(std::memory_order_acquire) >= 3);
    comp.display().dispatchPending(0);
    QCOMPARE(renderer.renderFrame(comp, 80, /*forceRenderAll=*/false), std::uint32_t{1});
    waitForGpuReady();

    QImage partialImg;
    QVERIFY(renderer.captureOutput(comp, outId, partialImg));

    comp.setDebugRenderMode(DebugRenderMode::DamageRerender);
    QCOMPARE(renderer.renderFrame(comp, 96, /*forceRenderAll=*/false), std::uint32_t{1});
    waitForGpuReady();

    QImage fullImg;
    QVERIFY(renderer.captureOutput(comp, outId, fullImg));

    QCOMPARE(partialImg.size(), fullImg.size());
    QCOMPARE(partialImg.format(), fullImg.format());
    QCOMPARE(partialImg, fullImg);

    comp.setDebugRenderMode(DebugRenderMode::None);
    comp.damageAllOutputs();
    (void)renderer.renderFrame(comp, 112, /*forceRenderAll=*/false);
    waitForGpuReady();
    const std::uint64_t skippedBefore = renderer.stats().outputsSkippedNoDamage;
    QCOMPARE(renderer.renderFrame(comp, 128, /*forceRenderAll=*/false), std::uint32_t{0});
    QCOMPARE(renderer.stats().outputsSkippedNoDamage, skippedBefore + 1);

    step.store(4, std::memory_order_release);
    pumpServerWhile(comp, running);
    clientThread.join();

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    comp.shutdown();
    renderer.shutdown();
}

void TestPhase2Gpu::softwareCursorDebugModesAndClearCulling()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 128, 128, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });

    const NodeId bgRect = comp.scene().createNode(NodeKind::Rect, comp.scene().root());
    comp.scene().setGeometry(bgRect, RectI{0, 0, 128, 128});
    comp.scene().setColor(bgRect, {0.0f, 0.8f, 0.0f, 1.0f});
    comp.scene().setOpaque(bgRect, true);

    SoftwareCursorState cursor;
    cursor.logicalX = 40;
    cursor.logicalY = 50;
    cursor.width = 16;
    cursor.height = 16;
    cursor.fallbackColor = {1.0f, 1.0f, 1.0f, 1.0f};
    cursor.visible = true;
    comp.setSoftwareCursor(cursor);

    renderer.resetStats();
    QCOMPARE(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(renderer.stats().backgroundClearsSubmitted, std::uint64_t{0});
    QCOMPARE(renderer.stats().backgroundClearsCulled, std::uint64_t{1});

    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    verifyPixelNear(img, 10, 10, 0, 204, 0, 255, 2);
    verifyPixelNear(img, 48, 58, 255, 255, 255, 255, 2);

    comp.setDebugRenderMode(DebugRenderMode::DamageHighlight);
    comp.damageAllOutputs();
    QCOMPARE(renderer.renderFrame(comp, 32, /*forceRenderAll=*/false), std::uint32_t{1});
    QImage highlighted;
    QVERIFY(renderer.captureOutput(comp, outId, highlighted));
    QCOMPARE(highlighted.format(), QImage::Format_RGBA8888_Premultiplied);
    QVERIFY(highlighted.width() > 10 && highlighted.height() > 10);
    const uchar* px = highlighted.constScanLine(10) + 10 * 4;
    QVERIFY2(px[0] > 80, "Expected red tint from damage=highlight debug overlay");

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    comp.shutdown();
    renderer.shutdown();
}

void TestPhase2Gpu::cursorShapeSpritesAndBuiltInArrowFallback()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 160, 120, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-gpu-cursor-shape"));
    renderer.attachCompositor(comp);
    auto compositorCleanup = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
        renderer.shutdown();
    });

    // Pin cursor size to 24 and disable on-disk XCursor lookup to test the built-in arrow fallback.
    CursorConfig baseCurCfg;
    baseCurCfg.size = 24;
    baseCurCfg.sizeExplicit = true;
    comp.setCursorConfig(baseCurCfg);
    comp.cursorThemeCache().setSearchPathsOverride({});

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });
    QVERIFY(outId.isValid());

    const QString sockName = QString::fromStdString(comp.display().socketName());
    std::atomic<bool> stopServer{false};
    std::thread serverThread([&]() {
        while (!stopServer.load(std::memory_order_acquire)) {
            wl_event_loop_dispatch(comp.display().eventLoop(), 5);
            comp.applyCommits();
            comp.display().flushClients();
        }
    });
    auto stopServerGuard = qScopeGuard([&]() {
        stopServer.store(true, std::memory_order_release);
        if (serverThread.joinable()) {
            serverThread.join();
        }
    });

    TestClient client;
    wl_surface* surf = nullptr;
    xdg_surface* xsurf = nullptr;
    xdg_toplevel* xtop = nullptr;
    ShmBufferClient winBuf;
    wl_surface* curSurf = nullptr;
    ShmBufferClient curBuf;

    auto pumpBoth = [&]() {
        if (!client.display) {
            return;
        }
        for (int i = 0; i < 8; ++i) {
            wl_display_flush(client.display);
            wl_display_dispatch_pending(client.display);
            wl_event_loop_dispatch(comp.display().eventLoop(), 5);
            comp.applyCommits();
            comp.display().flushClients();
            if (wl_display_prepare_read(client.display) == 0) {
                wl_display_flush(client.display);
                struct pollfd pfd{};
                pfd.fd = wl_display_get_fd(client.display);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 10) > 0 && (pfd.revents & POLLIN) != 0) {
                    (void)wl_display_read_events(client.display);
                } else {
                    wl_display_cancel_read(client.display);
                }
                wl_display_dispatch_pending(client.display);
            } else {
                wl_display_dispatch_pending(client.display);
            }
        }
    };

    auto clientCleanup = qScopeGuard([&]() {
        stopServer.store(true, std::memory_order_release);
        if (serverThread.joinable()) {
            serverThread.join();
        }
        if (curSurf) {
            wl_surface_destroy(curSurf);
            curSurf = nullptr;
        }
        curBuf.destroy();
        if (xtop) {
            xdg_toplevel_destroy(xtop);
            xtop = nullptr;
        }
        if (xsurf) {
            xdg_surface_destroy(xsurf);
            xsurf = nullptr;
        }
        if (surf) {
            wl_surface_destroy(surf);
            surf = nullptr;
        }
        winBuf.destroy();
        if (client.cursorShapeDev) {
            wp_cursor_shape_device_v1_destroy(client.cursorShapeDev);
            client.cursorShapeDev = nullptr;
        }
        if (client.cursorShapeMgr) {
            wp_cursor_shape_manager_v1_destroy(client.cursorShapeMgr);
            client.cursorShapeMgr = nullptr;
        }
        if (client.pointer) {
            if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(client.pointer)) >= WL_POINTER_RELEASE_SINCE_VERSION) {
                wl_pointer_release(client.pointer);
            } else {
                wl_pointer_destroy(client.pointer);
            }
            client.pointer = nullptr;
        }
        if (client.seat) {
            if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(client.seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
                wl_seat_release(client.seat);
            } else {
                wl_seat_destroy(client.seat);
            }
            client.seat = nullptr;
        }
        if (client.xdgWmBase) {
            xdg_wm_base_destroy(client.xdgWmBase);
            client.xdgWmBase = nullptr;
        }
        if (client.shm) {
            wl_shm_destroy(client.shm);
            client.shm = nullptr;
        }
        if (client.compositor) {
            wl_compositor_destroy(client.compositor);
            client.compositor = nullptr;
        }
        if (client.registry) {
            wl_registry_destroy(client.registry);
            client.registry = nullptr;
        }
        pumpBoth();
        if (client.display) {
            wl_display_disconnect(client.display);
            client.display = nullptr;
        }
    });

    QVERIFY(client.connectAndBind(sockName.toUtf8().constData()));
    // Second roundtrip so seat capabilities (wl_pointer) arrive.
    wl_display_roundtrip(client.display);
    QVERIFY(client.pointer != nullptr);
    QVERIFY(client.cursorShapeMgr != nullptr);
    client.cursorShapeDev = wp_cursor_shape_manager_v1_get_pointer(client.cursorShapeMgr, client.pointer);
    QVERIFY(client.cursorShapeDev != nullptr);

    // Map a dark blue-green 160x120 client surface filling the output.
    surf = wl_compositor_create_surface(client.compositor);
    xsurf = xdg_wm_base_get_xdg_surface(client.xdgWmBase, surf);
    xtop = xdg_surface_get_toplevel(xsurf);
    bool configured = false;
    static constexpr xdg_surface_listener kXsurfL = {
        .configure =
            [](void* d, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
                *static_cast<bool*>(d) = true;
            },
    };
    xdg_surface_add_listener(xsurf, &kXsurfL, &configured);
    wl_surface_commit(surf);
    wl_display_roundtrip(client.display);
    QVERIFY(configured);

    QVERIFY(winBuf.create(client.shm, 160, 120, WL_SHM_FORMAT_XRGB8888));
    winBuf.fill(0xFF104030u); // R=0x10, G=0x40, B=0x30
    wl_surface_attach(surf, winBuf.buffer, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, 160, 120);
    wl_surface_commit(surf);
    wl_display_roundtrip(client.display);

    stopServer.store(true, std::memory_order_release);
    serverThread.join();

    // Position the mapped view at (0, 0) and move the pointer onto it at (80, 60).
    QCOMPARE(comp.views().size(), std::size_t{1});
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{0, 0, 160, 120}));
    comp.injectPointerMotionAbsolute(10, 80.0, 60.0);
    comp.display().flushClients();

    pumpBoth();
    QVERIFY(client.pointerEnterSerial != 0);

    // 1. Client sets wp_cursor_shape_v1 DEFAULT -> must emit DrawOpKind::CursorSprite and render a crisp arrow.
    wp_cursor_shape_device_v1_set_shape(client.cursorShapeDev, client.pointerEnterSerial,
                                        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    pumpBoth();

    const SoftwareCursorState swDefault = comp.softwareCursor();
    QVERIFY(swDefault.visible);
    QVERIFY(!swDefault.surface.isValid());
    QCOMPARE(swDefault.shape, static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT));
    QCOMPARE(swDefault.width, 24);
    QCOMPARE(swDefault.height, 24);
    QVERIFY(swDefault.hotspotX > 0 && swDefault.hotspotY > 0);

    // Verify FramePlan emits DrawOpKind::CursorSprite (never SolidRect).
    {
        OutputFramePlan plan(comp.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 160, 120});
        buildOutputFramePlan(comp, outId, fullDmg, swDefault, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), plan);
        bool sawCursorSprite = false;
        for (const QuadDrawItem& item : plan.draws) {
            if (item.isSoftwareCursor) {
                QCOMPARE(item.op, DrawOpKind::CursorSprite);
                QCOMPARE(item.cursorShape, static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT));
                sawCursorSprite = true;
            }
        }
        QVERIFY(sawCursorSprite);
    }

    QVERIFY(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true) >= 1u);
    QImage arrowFrame;
    QVERIFY(renderer.captureOutput(comp, outId, arrowFrame));

    const int bx = swDefault.logicalX - swDefault.hotspotX;
    const int by = swDefault.logicalY - swDefault.hotspotY;
    // Transparent cursor corners must preserve the exact underlying client background (#104030).
    verifyPixelNear(arrowFrame, bx, by, 0x10, 0x40, 0x30, 255, 2);
    verifyPixelNear(arrowFrame, bx + swDefault.width - 1, by, 0x10, 0x40, 0x30, 255, 2);
    verifyPixelNear(arrowFrame, bx, by + swDefault.height - 1, 0x10, 0x40, 0x30, 255, 2);
    verifyPixelNear(arrowFrame, bx + swDefault.width - 1, by + swDefault.height - 1, 0x10, 0x40, 0x30, 255, 2);

    // Cursor bounding box must contain crisp white interior pixels, dark outline pixels, and background pixels.
    int arrowWhitePx = 0;
    int arrowOutlinePx = 0;
    int arrowBgPx = 0;
    for (int y = by; y < by + swDefault.height; ++y) {
        const uchar* row = arrowFrame.constScanLine(y);
        for (int x = bx; x < bx + swDefault.width; ++x) {
            const uchar* px = row + x * 4;
            if (px[0] >= 240 && px[1] >= 240 && px[2] >= 240) {
                ++arrowWhitePx;
            } else if (px[0] <= 40 && px[1] <= 45 && px[2] <= 50 && (std::abs(int(px[1]) - 0x40) > 15)) {
                ++arrowOutlinePx;
            } else if (std::abs(int(px[0]) - 0x10) <= 2 && std::abs(int(px[1]) - 0x40) <= 2
                       && std::abs(int(px[2]) - 0x30) <= 2) {
                ++arrowBgPx;
            }
        }
    }
    QVERIFY2(arrowWhitePx >= 40, qPrintable(QStringLiteral("arrowWhitePx=%1").arg(arrowWhitePx)));
    QVERIFY2(arrowOutlinePx >= 25, qPrintable(QStringLiteral("arrowOutlinePx=%1").arg(arrowOutlinePx)));
    QVERIFY2(arrowBgPx >= 200, qPrintable(QStringLiteral("arrowBgPx=%1").arg(arrowBgPx)));

    // 2. ImageCaptureHooks::captureCursorRgba returns the resolved non-square arrow sprite (transparent corners + white
    // interior).
    {
        const ImageCaptureHooks hooks = comp.imageCaptureHooks();
        QVERIFY(hooks.captureCursorRgba != nullptr);
        std::vector<std::uint8_t> cap(
            static_cast<std::size_t>(swDefault.width) * static_cast<std::size_t>(swDefault.height) * 4u, 0xAAu);
        QVERIFY(hooks.captureCursorRgba(hooks.userData, cap.data(), swDefault.width, swDefault.height,
                                        swDefault.width * 4));
        QCOMPARE(cap[3], std::uint8_t{0}); // top-left corner transparent
        int capWhite = 0;
        int capTransparent = 0;
        for (std::size_t i = 0; i < cap.size(); i += 4u) {
            if (cap[i + 3u] == 0u) {
                ++capTransparent;
            } else if (cap[i + 0u] >= 240u && cap[i + 1u] >= 240u && cap[i + 2u] >= 240u && cap[i + 3u] == 255u) {
                ++capWhite;
            }
        }
        QVERIFY(capTransparent > 200);
        QVERIFY(capWhite >= 40);
    }

    // 2b. ForceSoftware cursor capture honors paintCursors=false without leaking the software cursor.
    {
        CursorConfig forceSwCfg = baseCurCfg;
        forceSwCfg.hardwarePolicy = HardwareCursorPolicy::ForceSoftware;
        comp.setCursorConfig(forceSwCfg);
        QVERIFY(comp.isCursorEffectivelySoftwareForced(outId));
        QVERIFY(renderer.renderFrame(comp, 24, /*forceRenderAll=*/true) >= 1u);

        const ImageCaptureHooks hooks = comp.imageCaptureHooks();
        QVERIFY(hooks.captureOutputRgba != nullptr);
        std::vector<std::uint8_t> noCursorRgba(160u * 120u * 4u, 0u);
        QVERIFY(hooks.captureOutputRgba(hooks.userData, outId, /*paintCursors=*/false, noCursorRgba.data(), 160, 120,
                                        160 * 4));
        for (int y = by; y < by + swDefault.height; ++y) {
            for (int x = bx; x < bx + swDefault.width; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * 160u + static_cast<std::size_t>(x)) * 4u;
                QVERIFY2(std::abs(int(noCursorRgba[off + 0u]) - 0x10) <= 2
                             && std::abs(int(noCursorRgba[off + 1u]) - 0x40) <= 2
                             && std::abs(int(noCursorRgba[off + 2u]) - 0x30) <= 2,
                         qPrintable(QStringLiteral("Leaked cursor pixel at (%1,%2): rgb=(%3,%4,%5)")
                                        .arg(x)
                                        .arg(y)
                                        .arg(noCursorRgba[off + 0u])
                                        .arg(noCursorRgba[off + 1u])
                                        .arg(noCursorRgba[off + 2u])));
            }
        }

        std::vector<std::uint8_t> withCursorRgba(160u * 120u * 4u, 0u);
        QVERIFY(hooks.captureOutputRgba(hooks.userData, outId, /*paintCursors=*/true, withCursorRgba.data(), 160, 120,
                                        160 * 4));
        int capArrowWhite = 0;
        for (int y = by; y < by + swDefault.height; ++y) {
            for (int x = bx; x < bx + swDefault.width; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * 160u + static_cast<std::size_t>(x)) * 4u;
                if (withCursorRgba[off + 0u] >= 240u && withCursorRgba[off + 1u] >= 240u
                    && withCursorRgba[off + 2u] >= 240u) {
                    ++capArrowWhite;
                }
            }
        }
        QVERIFY(capArrowWhite >= 40);
        comp.setCursorConfig(baseCurCfg);
    }

    // 3. Switching wp_cursor_shape_v1 to TEXT renders a different cursor sprite (I-beam).
    wp_cursor_shape_device_v1_set_shape(client.cursorShapeDev, client.pointerEnterSerial,
                                        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    pumpBoth();
    QCOMPARE(comp.softwareCursor().shape, static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT));
    QVERIFY(renderer.renderFrame(comp, 32, /*forceRenderAll=*/false) >= 1u);
    QImage textFrame;
    QVERIFY(renderer.captureOutput(comp, outId, textFrame));
    QVERIFY(textFrame != arrowFrame);

    // 4. Synthetic XCursor theme on disk overrides the built-in fallback for POINTER shape.
    QTemporaryDir syntheticIcons;
    QVERIFY(syntheticIcons.isValid());
    const QString cursorsDir = syntheticIcons.path() + QStringLiteral("/default/cursors");
    QVERIFY(QDir().mkpath(cursorsDir));
    {
        auto appendLe32 = [](std::vector<std::uint8_t>& buf, std::uint32_t v) {
            buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
            buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
            buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
        };
        std::vector<std::uint8_t> xc;
        xc.insert(xc.end(), {'X', 'c', 'u', 'r'});
        appendLe32(xc, 16u);
        appendLe32(xc, 0x00010000u);
        appendLe32(xc, 1u);
        appendLe32(xc, 0xFFFD0002u);
        appendLe32(xc, 24u);
        appendLe32(xc, 28u);
        appendLe32(xc, 36u);
        appendLe32(xc, 0xFFFD0002u);
        appendLe32(xc, 24u);
        appendLe32(xc, 1u);
        appendLe32(xc, 24u);
        appendLe32(xc, 24u);
        appendLe32(xc, 4u);
        appendLe32(xc, 4u);
        appendLe32(xc, 0u);
        for (int y = 0; y < 24; ++y) {
            for (int x = 0; x < 24; ++x) {
                const bool inside = (x >= 4 && x < 16 && y >= 4 && y < 16);
                appendLe32(xc, inside ? 0xFF00E0F0u : 0x00000000u); // opaque cyan center, transparent border
            }
        }
        QFile f(cursorsDir + QStringLiteral("/pointer"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(reinterpret_cast<const char*>(xc.data()), static_cast<qint64>(xc.size()));
    }
    comp.cursorThemeCache().setSearchPathsOverride({syntheticIcons.path().toStdString()});
    wp_cursor_shape_device_v1_set_shape(client.cursorShapeDev, client.pointerEnterSerial,
                                        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    pumpBoth();
    QVERIFY(renderer.renderFrame(comp, 48, /*forceRenderAll=*/false) >= 1u);
    QImage xcurFrame;
    QVERIFY(renderer.captureOutput(comp, outId, xcurFrame));
    // Hotspot is (4,4) at pointer (80,60), so the box starts at (76,56).
    // Center (84,64) is cyan and corner (76,56) shows the background.
    verifyPixelNear(xcurFrame, 76, 56, 0x10, 0x40, 0x30, 255, 2);
    verifyPixelNear(xcurFrame, 84, 64, 0x00, 0xE0, 0xF0, 255, 2);

    // 5. Client wl_pointer.set_cursor custom surface always takes priority over compositor shape cursor.
    curSurf = wl_compositor_create_surface(client.compositor);
    QVERIFY(curBuf.create(client.shm, 16, 16, WL_SHM_FORMAT_ARGB8888));
    curBuf.fill(0xFFFF00FFu); // opaque magenta
    wl_pointer_set_cursor(client.pointer, client.pointerEnterSerial, curSurf, 0, 0);
    wl_surface_attach(curSurf, curBuf.buffer, 0, 0);
    wl_surface_damage_buffer(curSurf, 0, 0, 16, 16);
    wl_surface_commit(curSurf);
    pumpBoth();
    QVERIFY(comp.softwareCursor().surface.isValid());
    QCOMPARE(comp.softwareCursor().shape, 0u);
    QVERIFY(renderer.renderFrame(comp, 64, /*forceRenderAll=*/false) >= 1u);
    QImage customFrame;
    QVERIFY(renderer.captureOutput(comp, outId, customFrame));
    verifyPixelNear(customFrame, 88, 68, 255, 0, 255, 255, 2);

    // 6. Offscreen screencopy with paintCursors=true paints CursorSprite even when hardware cursor is active.
    {
        class FakeHwCursorBackend final : public IBackend
        {
        public:
            [[nodiscard]] std::string_view name() const noexcept override
            {
                return "fake-hwcursor";
            }
            [[nodiscard]] bool start(Compositor&) override
            {
                return true;
            }
            void stop(Compositor&) override
            {
            }
            [[nodiscard]] bool supportsHardwareCursor() const noexcept override
            {
                return true;
            }
            [[nodiscard]] bool usesHardwareCursor(OutputId) const noexcept override
            {
                return true;
            }
        };

        Renderer hwRenderer;
        QVERIFY(hwRenderer.init(&m_device));
        ObserverWiring hwWiring{&hwRenderer};
        Compositor hwComp;
        hwComp.setObserver(CompositorObserver{&hwWiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved,
                                              &wireSurfaceDestroyed});
        QVERIFY(hwComp.init(std::make_unique<FakeHwCursorBackend>(), "phosphor-gpu-hwcur-capture"));
        hwRenderer.attachCompositor(hwComp);
        auto hwCleanup = qScopeGuard([&]() {
            hwRenderer.detachCompositor(hwComp);
            hwComp.shutdown();
            hwRenderer.shutdown();
        });

        hwComp.setCursorConfig(baseCurCfg);
        hwComp.cursorThemeCache().setSearchPathsOverride({});
        OutputSpec hwSpec{"HW-1", 128, 96, 60000, 0, 0, 1.0};
        const OutputId hwOutId = hwComp.addOutput(hwSpec);
        QVERIFY(hwOutId.isValid());
        hwComp.setBackgroundColor({0.06f, 0.25f, 0.19f, 1.0f});
        hwComp.injectPointerMotionAbsolute(10, 64.0, 48.0);
        hwComp.input().cursorState().shape = static_cast<std::uint32_t>(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        hwComp.notifyCursorChanged(/*ensureVisible=*/true);

        // Normal live frame plan omits software cursor because hardware cursor is active.
        {
            OutputFramePlan livePlan(hwComp.frameArena().resource());
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{0, 0, 128, 96});
            buildOutputFramePlan(hwComp, hwOutId, fullDmg, hwComp.softwareCursor(), DebugRenderMode::None,
                                 hwComp.backgroundColor(), hwComp.frameArena(), livePlan);
            bool sawSwCursor = false;
            for (const QuadDrawItem& item : livePlan.draws) {
                if (item.isSoftwareCursor) {
                    sawSwCursor = true;
                }
            }
            QVERIFY(!sawSwCursor);
        }

        // Offscreen capture frame plan emits DrawOpKind::CursorSprite despite active hardware cursor.
        {
            OutputFramePlan capPlan(hwComp.frameArena().resource());
            capPlan.isOffscreenCapture = true;
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{0, 0, 128, 96});
            buildOutputFramePlan(hwComp, hwOutId, fullDmg, hwComp.softwareCursor(), DebugRenderMode::None,
                                 hwComp.backgroundColor(), hwComp.frameArena(), capPlan);
            bool sawSprite = false;
            for (const QuadDrawItem& item : capPlan.draws) {
                if (item.isSoftwareCursor && item.op == DrawOpKind::CursorSprite) {
                    sawSprite = true;
                }
            }
            QVERIFY(sawSprite);
        }

        // End-to-end captureOutputRgba(paintCursors=true) renders the arrow cursor onto the offscreen image.
        QVERIFY(hwRenderer.renderFrame(hwComp, 16, /*forceRenderAll=*/true) >= 1u);
        const ImageCaptureHooks hwHooks = hwComp.imageCaptureHooks();
        QVERIFY(hwHooks.captureOutputRgba != nullptr);
        std::vector<std::uint8_t> capPixels(128u * 96u * 4u, 0u);
        QVERIFY(hwHooks.captureOutputRgba(hwHooks.userData, hwOutId, /*paintCursors=*/true, capPixels.data(), 128, 96,
                                          128 * 4));
        int hwCapWhite = 0;
        for (std::size_t i = 0; i < capPixels.size(); i += 4u) {
            if (capPixels[i + 0u] >= 240u && capPixels[i + 1u] >= 240u && capPixels[i + 2u] >= 240u) {
                ++hwCapWhite;
            }
        }
        QVERIFY(hwCapWhite >= 40);
    }

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase2Gpu::offscreenPassFrameGraphAndPoolClear()
{
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));

    ObserverWiring wiring{&renderer};
    Compositor comp;
    comp.setObserver(
        CompositorObserver{&wiring, &wireOutputAdded, &wireOutputUpdated, &wireOutputRemoved, &wireSurfaceDestroyed});

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"HEADLESS-1", 96, 96, 60000, 0, 0, 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));

    OutputId outId;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        outId = id;
    });

    // Frame 1: fill the entire 48x48 pooled offscreen target with solid red.
    {
        FramePlan plan(comp.frameArena().resource());
        plan.offscreenPasses.emplace_back(comp.frameArena().resource());
        auto& off = plan.offscreenPasses.back();
        off.targetId = 42;
        off.pixelWidth = 48;
        off.pixelHeight = 48;
        off.clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
        QuadDrawItem offQuad;
        offQuad.op = DrawOpKind::SolidRect;
        offQuad.dstPixels = RectI{0, 0, 48, 48};
        offQuad.colorRgba = {1.0f, 0.0f, 0.0f, 1.0f};
        offQuad.opaque = true;
        off.draws.push_back(offQuad);

        plan.outputPasses.emplace_back(comp.frameArena().resource());
        auto& out = plan.outputPasses.back();
        out.output = outId;
        out.pixelWidth = 96;
        out.pixelHeight = 96;
        out.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};
        out.renderDamagePx.add(RectI{0, 0, 96, 96});
        out.clearDamagePx.add(RectI{0, 0, 96, 96});
        out.needsBackgroundClear = true;

        QuadDrawItem compositeOff;
        compositeOff.op = DrawOpKind::OffscreenTexture;
        compositeOff.offscreenTargetId = 42;
        compositeOff.dstPixels = RectI{24, 24, 48, 48};
        compositeOff.opaque = true;
        out.draws.push_back(compositeOff);

        QVERIFY(renderer.executeFramePlan(comp, plan, 16'000'000ULL));
    }

    // Frame 2: reuse the same 48x48 pooled target with blue clearColor and only a 16x16 green quad.
    // Uncovered offscreen pixels must clear cleanly to blue (not leak frame 1's red!).
    comp.frameArena().reset();
    {
        FramePlan plan(comp.frameArena().resource());
        plan.offscreenPasses.emplace_back(comp.frameArena().resource());
        auto& off = plan.offscreenPasses.back();
        off.targetId = 42;
        off.pixelWidth = 48;
        off.pixelHeight = 48;
        off.clearColor = {0.0f, 0.0f, 1.0f, 1.0f};
        QuadDrawItem offQuad;
        offQuad.op = DrawOpKind::SolidRect;
        offQuad.dstPixels = RectI{0, 0, 16, 16};
        offQuad.colorRgba = {0.0f, 1.0f, 0.0f, 1.0f};
        offQuad.opaque = true;
        off.draws.push_back(offQuad);

        plan.outputPasses.emplace_back(comp.frameArena().resource());
        auto& out = plan.outputPasses.back();
        out.output = outId;
        out.pixelWidth = 96;
        out.pixelHeight = 96;
        out.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};
        out.renderDamagePx.add(RectI{0, 0, 96, 96});
        out.clearDamagePx.add(RectI{0, 0, 96, 96});
        out.needsBackgroundClear = true;

        QuadDrawItem compositeOff;
        compositeOff.op = DrawOpKind::OffscreenTexture;
        compositeOff.offscreenTargetId = 42;
        compositeOff.dstPixels = RectI{24, 24, 48, 48};
        compositeOff.opaque = true;
        out.draws.push_back(compositeOff);

        QVERIFY(renderer.executeFramePlan(comp, plan, 32'000'000ULL));
    }

    QImage img;
    QVERIFY(renderer.captureOutput(comp, outId, img));
    verifyPixelNear(img, 8, 8, 0, 0, 0, 255);
    // Inside the 16x16 green quad at (24..40, 24..40): green.
    verifyPixelNear(img, 32, 32, 0, 255, 0, 255, 2);
    // Outside the 16x16 quad inside the 48x48 offscreen target at (56, 56): cleared blue (NOT stale red).
    verifyPixelNear(img, 56, 56, 0, 0, 255, 255, 2);

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    comp.shutdown();
    renderer.shutdown();
}

void TestPhase2Gpu::fenceGatedDeferredDestroyAndFrameCompletion()
{
    m_device.resetValidationErrorCount();
    QRhi* const rhi = m_device.rhi();
    QVERIFY(rhi != nullptr);

    // Verify DeferredDestroyQueue::collectCompleted frees only resources retired
    // on or before the GPU-completed frame serial.
    DeferredDestroyQueue queue;
    std::unique_ptr<QRhiBuffer> b1(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, 16));
    std::unique_ptr<QRhiBuffer> b2(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, 16));
    QVERIFY(b1->create());
    QVERIFY(b2->create());
    queue.enqueue(std::move(b1), 10);
    queue.enqueue(std::move(b2), 12);
    QCOMPARE(queue.pendingCount(), std::size_t{2});
    queue.collectCompleted(9);
    QCOMPARE(queue.pendingCount(), std::size_t{2});
    queue.collectCompleted(10);
    QCOMPARE(queue.pendingCount(), std::size_t{1});
    queue.collectCompleted(11);
    QCOMPARE(queue.pendingCount(), std::size_t{1});
    queue.collectCompleted(12);
    QCOMPARE(queue.pendingCount(), std::size_t{0});

    // Verify GpuDevice render-done fence submission advances completedGpuFrameSerial
    // without blocking and keeps validation error count at zero.
    const std::uint64_t baseSerial = m_device.completedGpuFrameSerial() + 1;
    QVERIFY(m_device.canStartNextFrame());
    QVERIFY(m_device.submitFrameDoneFence(baseSerial));
    QVERIFY(m_device.submitFrameDoneFence(baseSerial + 1));

    // Wait briefly via rhi->finish() in test, then verify non-blocking poll retires both fences.
    rhi->finish();
    const std::uint64_t completed = m_device.pollCompletedFrameSerial();
    QVERIFY(completed >= baseSerial + 1);
    QCOMPARE(m_device.inFlightFrameCount(), std::uint64_t{0});
    QVERIFY(m_device.canStartNextFrame());
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase2Gpu::ipcTestModeAndPhosphorctl()
{
    auto stopProcess = [](QProcess& proc) {
        if (proc.state() != QProcess::NotRunning) {
            proc.terminate();
            if (!proc.waitForFinished(ProcessLimits::kAnswerMs)) {
                proc.kill();
                proc.waitForFinished(2000);
            }
        }
    };

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), m_runtimeDir->path());
    env.remove(QStringLiteral("WAYLAND_DISPLAY"));
    env.remove(QStringLiteral("PHOSPHOR_SOCKET"));
    env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    env.remove(QStringLiteral("PHOSPHOR_VULKAN_VALIDATION"));

    auto runCtl = [&](const QStringList& args, QByteArray& outStdout) -> int {
        QProcess ctl;
        ctl.setProcessEnvironment(env);
        ctl.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH), ProcessLimits::withCallLimit(args));
        if (!ctl.waitForFinished(ProcessLimits::kCtlMs)) {
            ctl.kill();
            return -1;
        }
        outStdout = ctl.readAllStandardOutput();
        return ctl.exitCode();
    };
    // The list subcommand has a fixed limit of 2 seconds.
    auto listTargets = [&](const QString& socket, QByteArray& outStdout) {
        return QTest::qWaitFor(
            [&]() {
                return runCtl({QStringLiteral("--socket"), socket, QStringLiteral("list")}, outStdout) == 0;
            },
            ProcessLimits::kAnswerMs);
    };

    // 1. Start phosphor WITH --test-mode and verify phosphorctl list / test.dump / test.capture.
    {
        QProcess compositorProc;
        const auto procGuard = qScopeGuard([&]() {
            stopProcess(compositorProc);
        });
        compositorProc.setProcessEnvironment(env);
        compositorProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                             {QStringLiteral("--test-mode"), QStringLiteral("--output"), QStringLiteral("160x120"),
                              QStringLiteral("--print-socket"), QStringLiteral("--print-ipc-socket")});
        QVERIFY2(compositorProc.waitForStarted(ProcessLimits::kAnswerMs), qPrintable(compositorProc.errorString()));

        const QStringList lines = readCompleteStdoutLines(compositorProc, 2, ProcessLimits::kAnswerMs);
        QVERIFY2(lines.size() >= 2,
                 qPrintable(QStringLiteral("stderr: ") + QString::fromUtf8(compositorProc.readAllStandardError())));
        const QString ipcSock = lines[1];
        QVERIFY(!ipcSock.isEmpty());

        QByteArray listOut;
        QVERIFY(listTargets(ipcSock, listOut));
        QVERIFY2(listOut.contains("test"), listOut.constData());

        QByteArray dumpOut;
        QCOMPARE(
            runCtl({QStringLiteral("--socket"), ipcSock, QStringLiteral("call"), QStringLiteral("test.dump")}, dumpOut),
            0);
        const QJsonDocument dumpDoc = QJsonDocument::fromJson(dumpOut);
        QVERIFY2(dumpDoc.isObject(), dumpOut.constData());
        QCOMPARE(dumpDoc.object().value(QStringLiteral("validationErrors")).toInt(-1), 0);
        // --test-mode gives capture and dump only. It must not load the Vulkan validation layers.
        QVERIFY(dumpDoc.object().contains(QStringLiteral("validationRequested")));
        QCOMPARE(dumpDoc.object().value(QStringLiteral("validationRequested")).toBool(true), false);
        QCOMPARE(dumpDoc.object().value(QStringLiteral("validation")).toBool(true), false);

        const QString pngPath = m_runtimeDir->path() + QStringLiteral("/capture.png");
        QByteArray capOut;
        const int capRc = runCtl({QStringLiteral("--socket"), ipcSock, QStringLiteral("call"),
                                  QStringLiteral("test.capture"), QStringLiteral("--arg"), QStringLiteral("output="),
                                  QStringLiteral("--arg"), QStringLiteral("pngPath=") + pngPath},
                                 capOut);
        QVERIFY2(capRc == 0,
                 qPrintable(QStringLiteral("test.capture rc=%1 out=%2 compositorState=%3 stderr=%4")
                                .arg(capRc)
                                .arg(QString::fromUtf8(capOut))
                                .arg(static_cast<int>(compositorProc.state()))
                                .arg(QString::fromUtf8(compositorProc.readAllStandardError()))));
        QImage capturedPng(pngPath);
        QVERIFY2(!capturedPng.isNull(), qPrintable(QStringLiteral("Failed to load PNG: ") + QString::fromUtf8(capOut)));
        QCOMPARE(capturedPng.size(), QSize(160, 120));
    }

    // 1b. --vulkan-validation and PHOSPHOR_VULKAN_VALIDATION=1 each load the validation layers.
    for (const bool useFlag : {true, false}) {
        QProcess validatedProc;
        const auto procGuard = qScopeGuard([&]() {
            stopProcess(validatedProc);
        });
        QProcessEnvironment validatedEnv = env;
        QStringList validatedArgs{QStringLiteral("--test-mode"), QStringLiteral("--output"), QStringLiteral("64x64"),
                                  QStringLiteral("--print-socket"), QStringLiteral("--print-ipc-socket")};
        if (useFlag) {
            validatedArgs.append(QStringLiteral("--vulkan-validation"));
        } else {
            validatedEnv.insert(QStringLiteral("PHOSPHOR_VULKAN_VALIDATION"), QStringLiteral("1"));
        }
        validatedProc.setProcessEnvironment(validatedEnv);
        validatedProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH), validatedArgs);
        QVERIFY2(validatedProc.waitForStarted(ProcessLimits::kAnswerMs), qPrintable(validatedProc.errorString()));
        const QStringList lines = readCompleteStdoutLines(validatedProc, 2, ProcessLimits::kAnswerMs);
        QVERIFY2(lines.size() >= 2,
                 qPrintable(QStringLiteral("stderr: ") + QString::fromUtf8(validatedProc.readAllStandardError())));
        QByteArray dumpOut;
        QCOMPARE(runCtl({QStringLiteral("--socket"), lines[1], QStringLiteral("call"), QStringLiteral("test.dump")},
                        dumpOut),
                 0);
        const QJsonObject dumpObj = QJsonDocument::fromJson(dumpOut).object();
        // The request is what the switch controls. The layers load only on a machine that has them.
        QCOMPARE(dumpObj.value(QStringLiteral("validationRequested")).toBool(false), true);
        QCOMPARE(dumpObj.value(QStringLiteral("validationErrors")).toInt(-1), 0);
    }

    // 2. Start phosphor WITHOUT --test-mode and verify "test" target is NOT registered.
    {
        QProcess normalProc;
        const auto procGuard = qScopeGuard([&]() {
            stopProcess(normalProc);
        });
        normalProc.setProcessEnvironment(env);
        normalProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                         {QStringLiteral("--output"), QStringLiteral("64x64"), QStringLiteral("--print-socket"),
                          QStringLiteral("--print-ipc-socket")});
        QVERIFY(normalProc.waitForStarted(ProcessLimits::kAnswerMs));

        const QStringList normalLines = readCompleteStdoutLines(normalProc, 2, ProcessLimits::kAnswerMs);
        QVERIFY(normalLines.size() >= 2);
        QByteArray normalListOut;
        QVERIFY(listTargets(normalLines[1], normalListOut));
        QVERIFY2(!normalListOut.contains("test"), normalListOut.constData());
    }
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase2Gpu tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase2_gpu.moc"
