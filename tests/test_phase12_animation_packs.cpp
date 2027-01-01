// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/Effects.h>
#include <core/FramePlan.h>
#include <gpu/AnimationPackController.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <gpu/SurfaceDecorationController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorAnimation/ProfilePaths.h>
#include <PhosphorAnimation/ShaderProfile.h>

#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>
#include <QtTest>

#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

struct ScopedTestEnv
{
    QTemporaryDir dir;
    QByteArray prevRuntime;
    bool hadRuntime = false;

    ScopedTestEnv()
    {
        hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        if (hadRuntime) {
            prevRuntime = qgetenv("XDG_RUNTIME_DIR");
        }
        if (dir.isValid()) {
            qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        }
    }

    ~ScopedTestEnv()
    {
        if (hadRuntime) {
            qputenv("XDG_RUNTIME_DIR", prevRuntime);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h, double scale = 1.0)
{
    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = w;
    spec.height = h;
    spec.refreshMilliHz = 60000;
    spec.scale = scale;
    spec.hasExplicitScale = scale != 1.0;
    return spec;
}

int createShmFile(std::size_t bytes)
{
    char tmpl[] = "/tmp/phosphor-p12-anim-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    ::unlink(tmpl);
    if (::ftruncate(fd, static_cast<off_t>(bytes)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

struct ShmClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* self = static_cast<ShmClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase = static_cast<xdg_wm_base*>(
                wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min<std::uint32_t>(ver, 2)));
        }
    }

    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    static void onPing(void*, xdg_wm_base* base, std::uint32_t serial)
    {
        xdg_wm_base_pong(base, serial);
    }

    bool connectTo(Compositor& comp)
    {
        display = wl_display_connect(comp.display().socketName().c_str());
        if (!display) {
            return false;
        }
        static constexpr wl_registry_listener regListener{&ShmClient::onGlobal, &ShmClient::onGlobalRemove};
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &regListener, this);
        pump(comp);
        if (wmBase) {
            static constexpr xdg_wm_base_listener wmListener{&ShmClient::onPing};
            xdg_wm_base_add_listener(wmBase, &wmListener, this);
        }
        return compositor && shm && wmBase;
    }

    void pump(Compositor& comp)
    {
        if (!display) {
            return;
        }
        wl_display_flush(display);
        for (int i = 0; i < 12; ++i) {
            comp.display().dispatchPending(0);
            comp.applyCommits();
            wl_display_flush(display);
            if (wl_display_prepare_read(display) == 0) {
                pollfd pfd{wl_display_get_fd(display), POLLIN, 0};
                if (::poll(&pfd, 1, 2) > 0) {
                    wl_display_read_events(display);
                } else {
                    wl_display_cancel_read(display);
                }
            }
            wl_display_dispatch_pending(display);
        }
        comp.display().dispatchPending(0);
        comp.applyCommits();
    }

    void disconnect()
    {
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

struct ShmWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    void* mapped = nullptr;
    std::size_t mappedBytes = 0;
    std::uint32_t lastSerial = 0;

    static void onXdgConfigure(void* data, xdg_surface* xs, std::uint32_t serial)
    {
        auto* self = static_cast<ShmWindow*>(data);
        self->lastSerial = serial;
        xdg_surface_ack_configure(xs, serial);
    }

    static void onToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
    {
    }
    static void onToplevelClose(void*, xdg_toplevel*)
    {
    }

    bool createAndMap(ShmClient& client, Compositor& comp, std::int32_t w, std::int32_t h, std::uint32_t argb,
                      const RectI& windowGeometry = RectI{})
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        static constexpr xdg_surface_listener xsListener{&ShmWindow::onXdgConfigure};
        static constexpr xdg_toplevel_listener tlListener{&ShmWindow::onToplevelConfigure, &ShmWindow::onToplevelClose,
                                                          nullptr, nullptr};
        xdg_surface_add_listener(xdgSurface, &xsListener, this);
        xdg_toplevel_add_listener(toplevel, &tlListener, this);
        wl_surface_commit(surface);
        client.pump(comp);

        const std::size_t stride = static_cast<std::size_t>(w) * 4u;
        mappedBytes = stride * static_cast<std::size_t>(h);
        const int fd = createShmFile(mappedBytes);
        if (fd < 0) {
            return false;
        }
        mapped = ::mmap(nullptr, mappedBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            mapped = nullptr;
            ::close(fd);
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(mapped);
        const std::size_t count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        for (std::size_t i = 0; i < count; ++i) {
            px[i] = argb;
        }
        pool = wl_shm_create_pool(client.shm, fd, static_cast<std::int32_t>(mappedBytes));
        ::close(fd);
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, static_cast<std::int32_t>(stride), WL_SHM_FORMAT_ARGB8888);
        if (!windowGeometry.isEmpty()) {
            xdg_surface_set_window_geometry(xdgSurface, windowGeometry.x, windowGeometry.y, windowGeometry.width,
                                            windowGeometry.height);
        }
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        client.pump(comp);
        return true;
    }

    /// Attaches a new buffer of @p w x @p h that @p paint colors pixel by pixel, sets the window geometry to
    /// @p windowGeometry, and commits.
    template<typename Paint>
    bool commitPainted(ShmClient& client, Compositor& comp, std::int32_t w, std::int32_t h, const RectI& windowGeometry,
                       Paint paint, std::uint32_t format = WL_SHM_FORMAT_ARGB8888)
    {
        const std::size_t stride = static_cast<std::size_t>(w) * 4u;
        const std::size_t bytes = stride * static_cast<std::size_t>(h);
        const int fd = createShmFile(bytes);
        if (fd < 0) {
            return false;
        }
        void* const px = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (px == MAP_FAILED) {
            ::close(fd);
            return false;
        }
        auto* const pixels = static_cast<std::uint32_t*>(px);
        for (std::int32_t y = 0; y < h; ++y) {
            for (std::int32_t x = 0; x < w; ++x) {
                pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                    paint(x, y);
            }
        }
        ::munmap(px, bytes);
        wl_shm_pool* const extraPool = wl_shm_create_pool(client.shm, fd, static_cast<std::int32_t>(bytes));
        ::close(fd);
        wl_buffer* const extraBuffer =
            wl_shm_pool_create_buffer(extraPool, 0, w, h, static_cast<std::int32_t>(stride), format);
        extraPools.push_back(extraPool);
        extraBuffers.push_back(extraBuffer);
        xdg_surface_set_window_geometry(xdgSurface, windowGeometry.x, windowGeometry.y, windowGeometry.width,
                                        windowGeometry.height);
        wl_surface_attach(surface, extraBuffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        client.pump(comp);
        return true;
    }

    std::vector<wl_shm_pool*> extraPools;
    std::vector<wl_buffer*> extraBuffers;

    void destroy()
    {
        for (wl_buffer* const b : extraBuffers) {
            wl_buffer_destroy(b);
        }
        extraBuffers.clear();
        for (wl_shm_pool* const p : extraPools) {
            wl_shm_pool_destroy(p);
        }
        extraPools.clear();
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
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (mapped) {
            ::munmap(mapped, mappedBytes);
            mapped = nullptr;
            mappedBytes = 0;
        }
    }
};

void assignPack(MotionRuntime& motion, const QString& eventPath, const QString& packId)
{
    PhosphorAnimationShaders::ShaderProfile sp;
    sp.effectId = packId;
    motion.shaderProfileTree().setOverride(eventPath, sp);
}

void clearPack(MotionRuntime& motion, const QString& eventPath)
{
    motion.shaderProfileTree().clearOverride(eventPath);
}

void advanceSim(Compositor& comp, std::uint64_t& simNs, std::uint64_t deltaMs)
{
    simNs += deltaMs * 1'000'000ULL;
    comp.setClockOverrideNs(simNs);
    (void)comp.advanceEffects(simNs);
}

/// A desktop with the bundled animation packs on one output that can show HDR.
struct PackScene
{
    static constexpr std::int32_t kWidth = 240;
    static constexpr std::int32_t kHeight = 160;

    ScopedTestEnv env;
    Compositor comp;
    GpuDevice gpu;
    Renderer renderer;
    MotionRuntime motion;
    AnimationPackController controller;
    ShmClient client;
    OutputId out;
    std::uint64_t simNs = 1'000'000'000ULL;
    std::uint32_t frameMs = 0;
    bool attached = false;

    ~PackScene()
    {
        client.disconnect();
        if (attached) {
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
        }
        comp.shutdown();
        gpu.shutdown();
    }

    /// The GPU must be ready. @p packs are ready to draw afterwards.
    bool init(bool hdr, const QStringList& packs, bool twoOutputs = false)
    {
        OutputSpec spec = makeOutputSpec(kWidth, kHeight);
        spec.hdrCapable = true;
        std::vector<OutputSpec> specs{spec};
        if (twoOutputs) {
            spec.name = "HEADLESS-2";
            spec.x = kWidth;
            spec.hasExplicitPosition = true;
            specs.push_back(spec);
        }
        if (!comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "phosphor-p12-pack-scene")
            || !renderer.init(&gpu)) {
            return false;
        }
        out = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        comp.setClockOverrideNs(simNs);
        renderer.attachCompositor(comp);
        for (const OutputId id : comp.outputs().ids()) {
            renderer.onOutputAdded(id, kWidth, kHeight);
        }
        motion.attachCompositor(comp);
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);
        attached = true;
        for (const QString& pack : packs) {
            if (controller.requestBakePack(pack) == 0) {
                return false;
            }
        }
        return renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)) && comp.setOutputHdr(out, hdr)
            && client.connectTo(comp);
    }

    /// The pixel at @p x, @p y in the values that the output gets, after a frame.
    QColor shown(int x, int y)
    {
        return renderer.renderFrame(comp, ++frameMs, true) != 0 ? pixel(out, x, y) : QColor();
    }

    /// The pixel at @p x, @p y of the last frame of @p output.
    QColor pixel(OutputId output, int x, int y)
    {
        QImage image;
        return renderer.captureOutput(comp, output, image) ? image.pixelColor(x, y) : QColor();
    }

    /// Starts @p event for @p view, which @p pack draws. The view must look the same as at rest in the next frame.
    bool start(const QString& event, const QString& pack, ViewId view)
    {
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 200;
        cfg.layoutTransitionMs = 200;
        cfg.workspaceSwitchMs = 200;
        comp.setEffectsConfig(cfg);
        if (event == QLatin1StringView("focus")) {
            assignPack(motion, PhosphorAnimation::ProfilePaths::WindowFocus, pack);
            controller.syncCompositorFlags();
            comp.focusView(view);
            advanceSim(comp, simNs, 199);
            return comp.activeTransform2DForView(view) != nullptr;
        }
        if (event == QLatin1StringView("close")) {
            assignPack(motion, PhosphorAnimation::ProfilePaths::WindowClose, pack);
            controller.syncCompositorFlags();
            const bool hasGhost = comp.spawnCloseGhostIfEligible(view).isValid();
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
            return hasGhost;
        }
        if (event == QLatin1StringView("morph")) {
            for (const QString& path :
                 {PhosphorAnimation::ProfilePaths::WindowPlaceIn, PhosphorAnimation::ProfilePaths::WindowPlaceOut,
                  PhosphorAnimation::ProfilePaths::WindowLayoutSwitch}) {
                assignPack(motion, path, pack);
            }
            controller.syncCompositorFlags();
            RectI taller = comp.views().hot(view)->geometry;
            taller.y -= 10;
            taller.height += 20;
            if (!comp.setViewGeometry(view, taller, false)) {
                return false;
            }
            advanceSim(comp, simNs, 60);
            return comp.activeLayoutCrossfadeForView(view) != nullptr;
        }
        if (event == QLatin1StringView("peek")) {
            assignPack(motion, PhosphorAnimation::ProfilePaths::DesktopPeek, pack);
            comp.setDesktopPeek(true);
            advanceSim(comp, simNs, 1);
            return comp.isDesktopPeekActive();
        }
        assignPack(motion, PhosphorAnimation::ProfilePaths::ScrollingView, pack);
        comp.setViewFloating(view, false);
        motion.tickOutputClock(out, simNs, 60.0);
        if (!motion.applyStripBatchDelta(out, 60.0, /*verticalAxis=*/false, RectI{0, 0, kWidth, kHeight})) {
            return false;
        }
        simNs += 32'000'000ULL;
        comp.setClockOverrideNs(simNs);
        return motion.advanceStripAnimations(comp, simNs);
    }
};

/// From now on, all windows of @p comp hold PQ colors.
void makeWindowsHdr(Compositor& comp)
{
    for (const SurfaceId id : comp.surfaces().ids()) {
        comp.surfaces().hot(id)->committed.hasColorDescription = true;
        comp.surfaces().hot(id)->committed.colorDescription =
            makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
    }
}

[[nodiscard]] bool isSameColor(const QColor& a, const QColor& b, int tolerance)
{
    return a.isValid() && b.isValid() && std::abs(a.red() - b.red()) <= tolerance
        && std::abs(a.green() - b.green()) <= tolerance && std::abs(a.blue() - b.blue()) <= tolerance;
}

[[nodiscard]] QByteArray describe(const QColor& now, const QColor& rest)
{
    return QStringLiteral("drawn by the pack %1 %2 %3, at rest %4 %5 %6")
        .arg(now.red())
        .arg(now.green())
        .arg(now.blue())
        .arg(rest.red())
        .arg(rest.green())
        .arg(rest.blue())
        .toUtf8();
}

} // namespace

class Phase12AnimationPacksTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void allNinetyFourBundledAnimationPacksBakeOffMainThread()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-bake94"));
        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        MotionRuntime motion;
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);
        auto cleanup = qScopeGuard([&]() {
            controller.detach();
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        const QStringList ids = controller.availablePackIds();
        QVERIFY2(ids.size() >= 94,
                 qPrintable(QStringLiteral("Expected >= 94 animation packs, found %1").arg(ids.size())));

        // Verify class compatibility (positive and negative) across all pack families.
        QVERIFY(AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("dissolve")),
                                                              QLatin1StringView("appearance")));
        QVERIFY(AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("dissolve")),
                                                              QLatin1StringView("geometry")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("dissolve")),
                                                               QLatin1StringView("desktop")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("dissolve")),
                                                               QLatin1StringView("move")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("dissolve")),
                                                               QLatin1StringView("strip")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("dissolve")),
                                                               QLatin1StringView("tab")));
        QVERIFY(AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("genie")),
                                                              QLatin1StringView("appearance")));
        QVERIFY(AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("phosphor-siphon")), QLatin1StringView("appearance")));
        QVERIFY(AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("window-morph")), QLatin1StringView("geometry")));
        QVERIFY(AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("flow")),
                                                              QLatin1StringView("geometry")));
        QVERIFY(AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("wobble")),
                                                              QLatin1StringView("move")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("wobble")),
                                                               QLatin1StringView("appearance")));
        QVERIFY(AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("phosphor-vortex")), QLatin1StringView("move")));
        QVERIFY(AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("desktop-wipe")), QLatin1StringView("desktop")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("desktop-wipe")), QLatin1StringView("appearance")));
        QVERIFY(AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("strip-motion-blur")), QLatin1StringView("strip")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(
            controller.registry().effect(QStringLiteral("strip-motion-blur")), QLatin1StringView("appearance")));
        QVERIFY(AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("tab-wipe")),
                                                              QLatin1StringView("tab")));
        QVERIFY(!AnimationPackController::effectAppliesToClass(controller.registry().effect(QStringLiteral("tab-wipe")),
                                                               QLatin1StringView("desktop")));

        // Bake ALL 94 packs off the main thread on the Vulkan/QRhi UBO branch (no PHOSPHOR_KWIN).
        const int queued = controller.requestBakeAllPacks();
        QCOMPARE(queued, ids.size());
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(60000)));
        QCOMPARE(renderer.shaderBaker().mainThreadBakeCount(), std::uint64_t{0});

        QStringList failedPacks;
        for (const QString& id : ids) {
            const std::uint64_t progId = controller.requestBakePack(id);
            const auto prog = renderer.shaderBaker().lookup(progId);
            if (!prog.has_value() || prog->state != ShaderBakeState::Ready || !prog->vertexShader.isValid()
                || !prog->fragmentShader.isValid()) {
                failedPacks.append(id + QStringLiteral(": ")
                                   + (prog.has_value() ? prog->error : QStringLiteral("missing")));
            }
        }
        QVERIFY2(failedPacks.isEmpty(),
                 qPrintable(QStringLiteral("Failed to bake %1 packs:\n%2")
                                .arg(failedPacks.size())
                                .arg(failedPacks.join(QLatin1Char('\n')))));
    }

    void appearancePacksUniversalGenieSiphonAndFocus()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-appear"));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 320, 240);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 120, 80, 0xFFFF9010u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{40, 30, 120, 80}, false, true, true));

        // Prebake universal (dissolve, broken-glass) + genie + phosphor-siphon.
        for (const QString& id : {QStringLiteral("dissolve"), QStringLiteral("broken-glass"), QStringLiteral("genie"),
                                  QStringLiteral("phosphor-siphon")}) {
            QVERIFY(controller.requestBakePack(id) != 0);
        }
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QCOMPARE(renderer.shaderBaker().mainThreadBakeCount(), std::uint64_t{0});

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 200;
        comp.setEffectsConfig(cfg);

        // Verify "none" disables focus tracking cleanly via syncCompositorFlags().
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowFocus, QStringLiteral("none"));
        controller.syncCompositorFlags();
        comp.focusView(ViewId{});
        comp.focusView(vid);
        QVERIFY(comp.activeTransform2DForView(vid) == nullptr);

        // 1. Focus reveal leg wired from ShaderProfileTree -> Compositor::focusView().
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowFocus, QStringLiteral("dissolve"));
        controller.syncCompositorFlags();
        comp.focusView(ViewId{});
        comp.focusView(vid);
        const Transform2DState* focusTr = comp.activeTransform2DForView(vid);
        QVERIFY(focusTr != nullptr);
        QCOMPARE(focusTr->kind, TransformAnimationKind::Focus);
        advanceSim(comp, simNs, 100);
        const std::uint64_t drawsBeforeFocus = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeFocus);
        QImage focusImg;
        QVERIFY(renderer.captureOutput(comp, outId, focusImg));
        const QColor focusPx = focusImg.pixelColor(100, 70);
        QVERIFY2(focusPx.red() > 80,
                 qPrintable(QStringLiteral("Expected orange focus reveal pixel, got r=%1").arg(focusPx.red())));
        // The next frames of the same animation draw the pack again and translate its parameters no
        // more: the translation builds a QVariantMap, and it ran for each animated draw of each frame.
        const std::uint64_t translations = controller.paramTranslationCount();
        QVERIFY(translations >= 1);
        const std::uint64_t drawsMidFocus = controller.augmentedDrawCount();
        for (std::uint32_t frame = 0; frame < 3; ++frame) {
            advanceSim(comp, simNs, 16);
            QCOMPARE(renderer.renderFrame(comp, 17 + frame, true), std::uint32_t{1});
        }
        QVERIFY(controller.augmentedDrawCount() >= drawsMidFocus + 3);
        QCOMPARE(controller.paramTranslationCount(), translations);
        advanceSim(comp, simNs, 400);

        // 2. Minimize with genie (40x40 geometryGrid + iIconRect + unclipped funnel on partial-damage frames).
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowMinimize, QStringLiteral("genie"));
        QVERIFY(comp.setViewIconGeometry(vid, RectI{220, 224, 48, 16}));
        QVERIFY(comp.setViewMinimized(vid, true));
        advanceSim(comp, simNs, 90);
        const std::uint64_t drawsBeforeGenie = controller.augmentedDrawCount();
        // Use forceRenderAll=false to verify surface-extent damage expansion prevents scissor clipping.
        QCOMPARE(renderer.renderFrame(comp, 32, false), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeGenie);
        QImage genieImg;
        QVERIFY(renderer.captureOutput(comp, outId, genieImg));
        // Verify deformed orange pixels appear outside the original window rect [40..160, 30..110] toward iIconRect.
        int genieOutsideOriginal = 0;
        for (int y = 114; y < genieImg.height(); y += 3) {
            for (int x = 40; x < genieImg.width(); x += 3) {
                const QColor c = genieImg.pixelColor(x, y);
                if (c.red() > 140 && c.green() > 60 && c.blue() < 80) {
                    ++genieOutsideOriginal;
                }
            }
        }
        QVERIFY2(genieOutsideOriginal >= 10,
                 qPrintable(QStringLiteral("Expected unclipped genie funnel pixels below window, got %1")
                                .arg(genieOutsideOriginal)));
        advanceSim(comp, simNs, 400);

        // 3. Unminimize must map to WindowMinimize (genie) and emit CustomShaderQuad even on frame 0 (opacity 0).
        QVERIFY(comp.setViewMinimized(vid, false));
        const Transform2DState* unminTr = comp.activeTransform2DForView(vid);
        QVERIFY(unminTr != nullptr);
        QCOMPARE(unminTr->kind, TransformAnimationKind::Unminimize);
        QVERIFY(unminTr->legSeed > 0.0f);
        const std::uint64_t drawsBeforeUnminF0 = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 40, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeUnminF0);
        advanceSim(comp, simNs, 400);
        QCOMPARE(renderer.renderFrame(comp, 48, true), std::uint32_t{1});

        // 4. Minimize with phosphor-siphon, then close ghost with broken-glass (uTexture1 shards).
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowMinimize, QStringLiteral("phosphor-siphon"));
        QVERIFY(comp.setViewMinimized(vid, true));
        advanceSim(comp, simNs, 80);
        const std::uint64_t drawsBeforeSiphon = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 64, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeSiphon);
        advanceSim(comp, simNs, 400);
        QVERIFY(comp.setViewMinimized(vid, false));
        advanceSim(comp, simNs, 400);
        QCOMPARE(renderer.renderFrame(comp, 80, true), std::uint32_t{1});

        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("broken-glass"));
        const GhostId ghost = comp.spawnCloseGhostIfEligible(vid);
        QVERIFY(ghost.isValid());
        const GhostHot* gh = comp.activeGhost(ghost);
        QVERIFY(gh != nullptr && gh->legSeed > 0.0f);
        advanceSim(comp, simNs, 60);
        const std::uint64_t drawsBeforeGlass = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 96, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeGlass);
        QVERIFY(renderer.userTextureCache().entryCount() >= 1u);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void geometryMorphPacksAndNoMorphDuringInteractiveResize()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-morph"));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 320, 240);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        ShmWindow siblingWin;
        auto cleanup = qScopeGuard([&]() {
            siblingWin.destroy();
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 100, 80, 0xFF20D840u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 80, 100, 80}, false, true, true));

        // Add an undamaged blue sibling window on the bottom-left corner to verify partial-damage
        // surface-extent rebuilds preserve other windows on the output instead of clearing them away.
        QVERIFY(siblingWin.createAndMap(client, comp, 60, 40, 0xFF1040F0u));
        ViewId siblingVid;
        for (const ViewId id : comp.views().ids()) {
            if (id != vid) {
                siblingVid = id;
                break;
            }
        }
        QVERIFY(siblingVid.isValid());
        QVERIFY(comp.setViewGeometry(siblingVid, RectI{10, 185, 60, 40}, false, true, true));
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});

        for (const QString& id : {QStringLiteral("window-morph"), QStringLiteral("flow")}) {
            QVERIFY(controller.requestBakePack(id) != 0);
        }
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 240;
        comp.setEffectsConfig(cfg);

        // 1. Default window-morph (no explicit override needed -> resolves to window-morph).
        clearPack(motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch);
        QVERIFY(comp.setViewGeometry(vid, RectI{180, 80, 100, 80}, false, true, false));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        // Frame 0 (progress == 0.0f) on partial damage must emit CustomShaderQuad and preserve siblingWin.
        const std::uint64_t drawsBeforeMorphF0 = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 24, false), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeMorphF0);
        QImage morphF0Img;
        QVERIFY(renderer.captureOutput(comp, outId, morphF0Img));
        const QColor siblingF0Px = morphF0Img.pixelColor(40, 205);
        QVERIFY2(
            siblingF0Px.blue() > 180,
            qPrintable(
                QStringLiteral("Expected undamaged blue sibling window on frame 0, got b=%1").arg(siblingF0Px.blue())));

        advanceSim(comp, simNs, 90);
        const std::uint64_t drawsBeforeMorphMid = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 32, false), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeMorphMid);
        QImage morphImg;
        QVERIFY(renderer.captureOutput(comp, outId, morphImg));
        // Scan strictly inside the midpoint gap x in [125, 175) outside both oldRect [20, 120) and newRect [180, 280).
        int greenGap = 0;
        for (int y = 90; y < 150; y += 4) {
            for (int x = 125; x < 175; x += 4) {
                const QColor c = morphImg.pixelColor(x, y);
                if (c.green() > 160 && c.red() < 80) {
                    ++greenGap;
                }
            }
        }
        QVERIFY2(
            greenGap >= 15,
            qPrintable(QStringLiteral("Expected green window-morph pixels in midpoint gap, got %1").arg(greenGap)));
        const QColor siblingMidPx = morphImg.pixelColor(40, 205);
        QVERIFY2(siblingMidPx.blue() > 180,
                 qPrintable(QStringLiteral("Expected undamaged blue sibling window during morph, got b=%1")
                                .arg(siblingMidPx.blue())));
        advanceSim(comp, simNs, 400);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        // Teardown frame on partial damage must also keep the undamaged sibling window intact.
        QCOMPARE(renderer.renderFrame(comp, 40, false), std::uint32_t{1});
        QImage teardownImg;
        QVERIFY(renderer.captureOutput(comp, outId, teardownImg));
        const QColor siblingTeardownPx = teardownImg.pixelColor(40, 205);
        QVERIFY2(siblingTeardownPx.blue() > 180,
                 qPrintable(QStringLiteral("Expected undamaged blue sibling window on teardown, got b=%1")
                                .arg(siblingTeardownPx.blue())));

        // 2. Explicit flow pack on WindowPlaceIn (40x40 geometryGrid + uOldWindow snapshot).
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowPlaceIn, QStringLiteral("flow"));
        QVERIFY(comp.setViewGeometry(vid, RectI{30, 40, 100, 80}, false, true, true));
        comp.startGeometryMorph(vid, RectI{180, 80, 100, 80}, RectI{30, 40, 100, 80}, LayoutCrossfadeKind::PlaceIn);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        advanceSim(comp, simNs, 100);
        const std::uint64_t drawsBeforeFlow = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 48, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeFlow);
        advanceSim(comp, simNs, 400);

        // 3. Interactive edge-drag resize must NEVER trigger a geometry morph.
        QVERIFY(comp.beginInteractiveResize(vid, 2 /*right edge*/));
        comp.startGeometryMorph(vid, RectI{30, 40, 100, 80}, RectI{30, 40, 160, 80}, LayoutCrossfadeKind::LayoutSwitch);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        comp.endInteractiveGrab(false);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    // The buffer of the last frame with a surface-extent pack holds pixels of the pack anywhere on the output. When the
    // pack ends, that buffer must get full damage, or those pixels come back with it.
    void endOfSurfaceExtentPackDamagesEveryBuffer()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-pack-end"));
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        for (const OutputId id : comp.outputs().ids()) {
            renderer.onOutputAdded(id, 320, 240);
        }

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 100, 80, 0xFF20D840u));
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 80, 100, 80}, false, true, true));
        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(controller.requestBakePack(QStringLiteral("stretch")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        // Each buffer of the output gets a frame, so that the ring knows them all.
        for (std::uint32_t frame = 0; frame < 4; ++frame) {
            QCOMPARE(renderer.renderFrame(comp, 1 + frame, true), std::uint32_t{1});
        }

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 240;
        comp.setEffectsConfig(cfg);
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, QStringLiteral("stretch"));
        QVERIFY(comp.setViewGeometry(vid, RectI{180, 80, 100, 80}, false, true, false));
        const std::uint64_t drawsBefore = controller.augmentedDrawCount();
        // The frame itself steps the effects, as on a real output. A step before the frame leaves the scene dirty, and
        // the compositor then damages every output, which hides a buffer that has too little damage.
        const auto advanceClock = [&](std::uint64_t deltaMs) {
            simNs += deltaMs * 1'000'000ULL;
            comp.setClockOverrideNs(simNs);
        };
        for (std::uint32_t frame = 0; frame < 4; ++frame) {
            advanceClock(16);
            // The renderer defers a frame that nothing forces while the GPU is busy.
            QTRY_VERIFY(gpu.canStartNextFrame());
            QCOMPARE(renderer.renderFrame(comp, 16 + frame, false), std::uint32_t{1});
        }
        QVERIFY(controller.augmentedDrawCount() > drawsBefore);

        // Only the buffer of the frame that was presented last has no damage.
        const OutputDamageRing* const ring = comp.outputDamageRing(outId);
        QVERIFY(ring != nullptr);
        std::uint64_t lastPackBuffer = 0;
        for (std::uint64_t key = 1; key <= 16; ++key) {
            OutputDamageRing::DamageList damage;
            ring->acquireBufferDamage(key, damage);
            if (damage.isEmpty()) {
                QCOMPARE(lastPackBuffer, std::uint64_t{0});
                lastPackBuffer = key;
            }
        }
        QVERIFY(lastPackBuffer != 0);

        advanceClock(400);
        const std::uint64_t packDraws = controller.augmentedDrawCount();
        QTRY_VERIFY(gpu.canStartNextFrame());
        QCOMPARE(renderer.renderFrame(comp, 32, false), std::uint32_t{1});
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        QCOMPARE(controller.augmentedDrawCount(), packDraws);
        OutputDamageRing::DamageList damage;
        ring->acquireBufferDamage(lastPackBuffer, damage);
        QVERIFY(damage.coversRect(RectI{0, 0, 320, 240}));
        // The repaint happens one time and does not keep the output busy.
        QVERIFY(!ring->hasCurrentDamage());
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    // A pack has a curve of its own and blends the old picture with it. When the target changes in the middle, the pack
    // must draw the same frame as before, and then the end of its path glides to the new target.
    void aNewTargetDoesNotMakeAPackJump()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-pack-target"));
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        for (const OutputId id : comp.outputs().ids()) {
            renderer.onOutputAdded(id, 320, 240);
        }

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 120, 100, 0xFF20D840u, RectI{10, 10, 100, 80}));
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 80, 100, 80}, false, true, true));
        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(controller.requestBakePack(QStringLiteral("fold")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        QCOMPARE(renderer.renderFrame(comp, 1, true), std::uint32_t{1});
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 240;
        comp.setEffectsConfig(cfg);
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, QStringLiteral("fold"));
        const auto packDraw = [&]() -> std::optional<CustomShaderDrawData> {
            OutputDamageRing::DamageList full;
            full.add(RectI{0, 0, 320, 240});
            OutputFramePlan plan(comp.frameArena().resource());
            buildOutputFramePlan(comp, outId, full, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), comp.frameArena(), plan);
            controller.augmentOutputPlan(comp, plan);
            return plan.customShaderDraws.size() == 1 ? std::optional(plan.customShaderDraws.front()) : std::nullopt;
        };
        QVERIFY(comp.setViewGeometry(vid, RectI{180, 80, 100, 80}, false, true, false));
        for (const RectI& target : {RectI{20, 20, 200, 160}, RectI{200, 150, 100, 80}}) {
            advanceSim(comp, simNs, 60);
            const std::optional<CustomShaderDrawData> before = packDraw();
            QVERIFY(before.has_value());
            QVERIFY(before->time > 0.0f);
            QVERIFY(comp.setViewGeometry(vid, target, false, true, false));
            advanceSim(comp, simNs, 0);
            const std::optional<CustomShaderDrawData> after = packDraw();
            QVERIFY(after.has_value());
            QCOMPARE(after->time, before->time);
            QCOMPARE(after->fromRect, before->fromRect);
            QCOMPARE(after->toRect, before->toRect);
            // The quad and the window in it stay too. A pack places the window from the end of the path.
            QCOMPARE(after->surfaceScreenPos, before->surfaceScreenPos);
            QCOMPARE(after->anchorSize, before->anchorSize);
            QCOMPARE(after->anchorRectInTexture, before->anchorRectInTexture);
            QCOMPARE(after->windowClipTransform, before->windowClipTransform);
            QCOMPARE(after->surfaceScreenPos[0], after->toRect[0]);
            QCOMPARE(after->anchorSize[0], after->toRect[2]);
            QCOMPARE(after->userTextureHandles[3], before->userTextureHandles[3]);
            QCOMPARE(comp.activeLayoutCrossfadeForView(vid)->toRect, target);
        }
        // A crop hides what is outside the frame. The pack shows only the frame, so its window does not change.
        advanceSim(comp, simNs, 16);
        {
            const std::optional<CustomShaderDrawData> before = packDraw();
            comp.cropViewUntilLayoutCompletes(vid);
            const std::optional<CustomShaderDrawData> after = packDraw();
            QVERIFY(before.has_value() && after.has_value());
            QCOMPARE(after->anchorRectInTexture, before->anchorRectInTexture);
        }
        std::array<float, 4> end{};
        for (int i = 0; i < 200 && comp.activeLayoutCrossfadeForView(vid); ++i) {
            if (const std::optional<CustomShaderDrawData> draw = packDraw()) {
                end = draw->toRect;
            }
            advanceSim(comp, simNs, 8);
        }
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        QCOMPARE_LE(std::abs(end[0] - 200.0f), 4.0f);
        QCOMPARE_LE(std::abs(end[1] - 150.0f), 4.0f);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    // A client that is late for a larger size goes to its own size at the end. The part of the frame that it did not
    // draw is empty. It does not show the last pixels of the window as streaks.
    void aPackLeavesThePartEmptyThatALateClientDidNotDraw()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-pack-late"));
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        for (const OutputId id : comp.outputs().ids()) {
            renderer.onOutputAdded(id, 320, 240);
        }

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 100, 80, 0xFF20D840u));
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 80, 100, 80}, false, true, true));
        const OutputId outId = comp.outputs().ids().front();
        QVERIFY(controller.requestBakePack(QStringLiteral("window-morph")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        QCOMPARE(renderer.renderFrame(comp, 1, true), std::uint32_t{1});
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 240;
        comp.setEffectsConfig(cfg);
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, QStringLiteral("window-morph"));
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 20, 280, 200}, false, true, false));
        const LayoutCrossfadeState* cf = comp.activeLayoutCrossfadeForView(vid);
        for (int i = 0; i < 200 && cf && cf->liveShareX > 0.6; ++i) {
            advanceSim(comp, simNs, 4);
            cf = comp.activeLayoutCrossfadeForView(vid);
        }
        QVERIFY(cf != nullptr);
        const RectI shown = cf->interpolatedRect();
        const double share = cf->liveShareX;
        // The old picture is on the live one.
        {
            OutputDamageRing::DamageList full;
            full.add(RectI{0, 0, 320, 240});
            OutputFramePlan plan(comp.frameArena().resource());
            buildOutputFramePlan(comp, outId, full, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), comp.frameArena(), plan);
            controller.augmentOutputPlan(comp, plan);
            QCOMPARE(plan.customShaderDraws.size(), std::size_t{1});
            const CustomShaderDrawData& draw = plan.customShaderDraws.front();
            QCOMPARE_LE(std::abs(draw.oldAnchorRectInTexture[2] - draw.anchorRectInTexture[2]), 0.001f);
            QVERIFY(draw.anchorRectInTexture[2] > 1.5f);
        }
        QTRY_VERIFY(gpu.canStartNextFrame());
        QCOMPARE(renderer.renderFrame(comp, 100, true), std::uint32_t{1});
        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        const QColor inside = img.pixelColor(shown.x + 10, shown.y + 10);
        const QColor outside =
            img.pixelColor(shown.x + static_cast<int>(shown.width * (share + 1.0) / 2.0), shown.y + 10);
        QVERIFY2(inside.green() > 160 && inside.red() < 80, qPrintable(inside.name()));
        QVERIFY2(outside.green() < 100, qPrintable(outside.name()));
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    // A window that hangs over the edge of its output morphs to a place inside the output. The next output still shows
    // a part of the morph, and must draw it with the pack too, not with the plain snapshot.
    void geometryMorphPackDrawsOnTheOutputThatTheWindowLeaves()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        OutputSpec next = makeOutputSpec(320, 240);
        next.name = "HEADLESS-2";
        next.x = 320;
        next.hasExplicitPosition = true;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240), next}),
                          "phosphor-p12-morph-leaves"));
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        for (const OutputId id : comp.outputs().ids()) {
            renderer.onOutputAdded(id, 320, 240);
        }

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 100, 80, 0xFF20D840u));
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{270, 80, 100, 80}, false, true, true));
        QCOMPARE(comp.outputs().size(), std::size_t{2});
        OutputId nextOut;
        for (const OutputId id : comp.outputs().ids()) {
            if (comp.outputs().hot(id)->logicalGeometry.x == 320) {
                nextOut = id;
            }
        }
        QVERIFY(nextOut.isValid());
        QVERIFY(controller.requestBakePack(QStringLiteral("window-morph")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{2});

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 2000;
        comp.setEffectsConfig(cfg);
        QVERIFY(comp.setViewGeometry(vid, RectI{200, 80, 100, 80}, false, true, false));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        advanceSim(comp, simNs, 16);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().right64() > 340);

        {
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{320, 0, 320, 240});
            OutputFramePlan plan(comp.frameArena().resource());
            buildOutputFramePlan(comp, nextOut, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), comp.frameArena(), plan);
            controller.augmentOutputPlan(comp, plan);
            QCOMPARE(plan.customShaderDraws.size(), std::size_t{1});
            QVERIFY(std::ranges::none_of(plan.draws, [](const QuadDrawItem& item) {
                return item.op == DrawOpKind::ExternalTexture;
            }));
        }
        QTRY_VERIFY(gpu.canStartNextFrame());
        QCOMPARE(renderer.renderFrame(comp, 24, false), std::uint32_t{2});
        QImage img;
        QVERIFY(renderer.captureOutput(comp, nextOut, img));
        const QColor px = img.pixelColor(8, 120);
        QVERIFY2(px.green() > 160 && px.red() < 80,
                 qPrintable(QStringLiteral("Expected the green window on the next output, got %1").arg(px.name())));

        // The pack can draw outside the rect of the window, so it stays on the output after that rect left it.
        for (int i = 0; i < 120 && comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().right64() > 320; ++i) {
            advanceSim(comp, simNs, 16);
            QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        }
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->interpolatedRect().right64() <= 320);
        {
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{320, 0, 320, 240});
            OutputFramePlan plan(comp.frameArena().resource());
            buildOutputFramePlan(comp, nextOut, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), comp.frameArena(), plan);
            controller.augmentOutputPlan(comp, plan);
            QCOMPARE(plan.customShaderDraws.size(), std::size_t{1});
        }
        QTRY_VERIFY(gpu.canStartNextFrame());
        QCOMPARE(renderer.renderFrame(comp, 700, false), std::uint32_t{2});
        // The end of the morph repaints that output too. The step is in the frame, as on a real output.
        simNs += 3'000'000'000ULL;
        comp.setClockOverrideNs(simNs);
        QTRY_VERIFY(gpu.canStartNextFrame());
        QCOMPARE(renderer.renderFrame(comp, 3700, false), std::uint32_t{2});
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) == nullptr);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    // A window with client-side shadows sets its window geometry inside its buffer. A pack that draws the surface
    // covers the whole surface, and its anchor is the frame inside the surface texture.
    void geometryMorphPackCoversClientShadows()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-morph-shadows"));
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 320, 240);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        // Shadows of a different size on each side.
        constexpr std::int32_t kLeft = 8;
        constexpr std::int32_t kTop = 4;
        constexpr std::int32_t kRight = 12;
        constexpr std::int32_t kBottom = 16;
        constexpr std::int32_t kFrameW = 100;
        constexpr std::int32_t kFrameH = 80;
        constexpr std::int32_t kSurfaceW = kLeft + kFrameW + kRight;
        constexpr std::int32_t kSurfaceH = kTop + kFrameH + kBottom;
        QVERIFY(client.connectTo(comp));
        QVERIFY(
            win.createAndMap(client, comp, kSurfaceW, kSurfaceH, 0xFF20D840u, RectI{kLeft, kTop, kFrameW, kFrameH}));
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{20, 80, kFrameW, kFrameH}, false, true, true));
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});

        QVERIFY(controller.requestBakePack(QStringLiteral("window-morph")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 240;
        comp.setEffectsConfig(cfg);
        clearPack(motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch);
        QVERIFY(comp.setViewGeometry(vid, RectI{180, 80, kFrameW, kFrameH}, false, true, false));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        advanceSim(comp, simNs, 90);

        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 320, 240});
        OutputFramePlan plan(comp.frameArena().resource());
        buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             comp.frameArena(), plan);
        controller.augmentOutputPlan(comp, plan);
        QCOMPARE(plan.customShaderDraws.size(), std::size_t{1});
        const CustomShaderDrawData& cd = plan.customShaderDraws.front();
        const std::array<float, 4> expected{static_cast<float>(kLeft) / kSurfaceW, static_cast<float>(kTop) / kSurfaceH,
                                            static_cast<float>(kFrameW) / kSurfaceW,
                                            static_cast<float>(kFrameH) / kSurfaceH};
        for (std::size_t i = 0; i < expected.size(); ++i) {
            QVERIFY2(std::abs(cd.anchorRectInTexture[i] - expected[i]) < 1e-5f,
                     qPrintable(QStringLiteral("anchorRectInTexture[%1] is %2, expected %3")
                                    .arg(i)
                                    .arg(cd.anchorRectInTexture[i])
                                    .arg(expected[i])));
        }
        QCOMPARE(cd.anchorSize[0], static_cast<float>(kFrameW));
        QCOMPARE(cd.anchorSize[1], static_cast<float>(kFrameH));
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void geometryMorphOldContentLandsWhereItWas_data()
    {
        QTest::addColumn<double>("scale");
        QTest::newRow("scale 1") << 1.0;
        QTest::newRow("scale 1.5") << 1.5;
    }

    // A client with shadows drops them in the buffer that it commits after the morph starts, as a GTK window does
    // when it tiles. The live texture then has no shadow margin, but the old-content snapshot still has one. The
    // old content must land where it was: its own frame, not its shadow, fills the old frame at the start.
    void geometryMorphOldContentLandsWhereItWas()
    {
        QFETCH(double, scale);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        const auto outW = static_cast<std::int32_t>(std::lround(320 * scale));
        const auto outH = static_cast<std::int32_t>(std::lround(240 * scale));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(outW, outH, scale)}),
                          "phosphor-p12-morph-old-anchor"));
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, outW, outH);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        // A wide shadow on the left: a sample through the live anchor would read the shadow inside the old frame.
        constexpr std::int32_t kLeft = 30;
        constexpr std::int32_t kTop = 10;
        constexpr std::int32_t kRight = 6;
        constexpr std::int32_t kBottom = 14;
        constexpr std::int32_t kFrameW = 100;
        constexpr std::int32_t kFrameH = 80;
        constexpr std::uint32_t kShadow = 0xFF2020D0u; // blue
        constexpr std::uint32_t kOldFrame = 0xFF20D840u; // green
        constexpr std::uint32_t kNewFrame = 0xFFD02020u; // red
        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, kLeft + kFrameW + kRight, kTop + kFrameH + kBottom, kShadow,
                                 RectI{kLeft, kTop, kFrameW, kFrameH}));
        QVERIFY(win.commitPainted(client, comp, kLeft + kFrameW + kRight, kTop + kFrameH + kBottom,
                                  RectI{kLeft, kTop, kFrameW, kFrameH}, [](std::int32_t x, std::int32_t y) {
                                      const bool inFrame =
                                          x >= kLeft && x < kLeft + kFrameW && y >= kTop && y < kTop + kFrameH;
                                      return inFrame ? kOldFrame : kShadow;
                                  }));
        const ViewId vid = comp.views().ids().front();
        const RectI oldFrame{40, 60, kFrameW, kFrameH};
        QVERIFY(comp.setViewGeometry(vid, oldFrame, false, true, true));
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});

        QVERIFY(controller.requestBakePack(QStringLiteral("stretch")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 2000;
        comp.setEffectsConfig(cfg);
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, QStringLiteral("stretch"));
        // The view tiles one pixel to the right.
        QVERIFY(comp.setViewGeometry(vid, RectI{oldFrame.x + 1, oldFrame.y, kFrameW, kFrameH}, false, true, false));
        QVERIFY(comp.activeLayoutCrossfadeForView(vid) != nullptr);
        QVERIFY(comp.activeLayoutCrossfadeForView(vid)->snapshotTextureId != 0);
        // The tiled client draws no shadow.
        QVERIFY(win.commitPainted(client, comp, kFrameW, kFrameH, RectI{0, 0, kFrameW, kFrameH},
                                  [](std::int32_t, std::int32_t) {
                                      return kNewFrame;
                                  }));

        // The draw places the old card inside the canvas of its snapshot, and the live card inside the live texture.
        {
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{0, 0, 320, 240});
            OutputFramePlan plan(comp.frameArena().resource());
            buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), comp.frameArena(), plan);
            controller.augmentOutputPlan(comp, plan);
            QCOMPARE(plan.customShaderDraws.size(), std::size_t{1});
            const CustomShaderDrawData& cd = plan.customShaderDraws.front();
            constexpr float kCanvasW = kLeft + kFrameW + kRight;
            constexpr float kCanvasH = kTop + kFrameH + kBottom;
            const std::array<float, 4> expectedOld{kLeft / kCanvasW, kTop / kCanvasH, kFrameW / kCanvasW,
                                                   kFrameH / kCanvasH};
            for (std::size_t i = 0; i < expectedOld.size(); ++i) {
                QVERIFY(std::abs(cd.oldAnchorRectInTexture[i] - expectedOld[i]) < 1e-5f);
            }
            QCOMPARE(cd.anchorRectInTexture, (std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f}));
        }

        const std::uint64_t drawsBefore = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 24, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBefore);
        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        const RectI frame = comp.views().hot(vid)->geometry;
        // Columns just inside the left edge of the frame, where the left shadow would land. The old content shows
        // its frame (green, fading to the red new frame), never the blue shadow.
        int shadowPixels = 0;
        int framePixels = 0;
        for (std::int32_t ly = frame.y + 10; ly < frame.y + frame.height - 10; ly += 6) {
            for (std::int32_t lx = frame.x + 3; lx < frame.x + 20; lx += 4) {
                const QColor c = img.pixelColor(static_cast<int>(std::lround(lx * scale)),
                                                static_cast<int>(std::lround(ly * scale)));
                if (c.blue() > 150 && c.green() < 100) {
                    ++shadowPixels;
                } else if (c.green() > 120 || c.red() > 120) {
                    ++framePixels;
                }
            }
        }
        QVERIFY2(
            shadowPixels == 0 && framePixels > 0,
            qPrintable(
                QStringLiteral("old frame shows %1 shadow and %2 frame pixels").arg(shadowPixels).arg(framePixels)));
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void tabSwitchOldContentLandsWhereItWas_data()
    {
        QTest::addColumn<double>("scale");
        QTest::newRow("scale 1") << 1.0;
        QTest::newRow("scale 1.5") << 1.5;
    }

    // The outgoing tab has client shadows and the arriving tab has none. The snapshot of the outgoing tab keeps its
    // shadow margin, so its frame, not its shadow, must fill the frame at the start of the switch.
    void tabSwitchOldContentLandsWhereItWas()
    {
        QFETCH(double, scale);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        const auto outW = static_cast<std::int32_t>(std::lround(320 * scale));
        const auto outH = static_cast<std::int32_t>(std::lround(240 * scale));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(outW, outH, scale)}),
                          "phosphor-p12-tab-old-anchor"));
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, outW, outH);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow outgoing;
        ShmWindow incoming;
        auto cleanup = qScopeGuard([&]() {
            incoming.destroy();
            outgoing.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        constexpr std::int32_t kLeft = 30;
        constexpr std::int32_t kTop = 10;
        constexpr std::int32_t kRight = 6;
        constexpr std::int32_t kBottom = 14;
        constexpr std::int32_t kFrameW = 100;
        constexpr std::int32_t kFrameH = 80;
        constexpr std::uint32_t kShadow = 0xFF2020D0u; // blue
        constexpr std::uint32_t kOldFrame = 0xFF20D840u; // green
        constexpr std::uint32_t kNewFrame = 0xFFD02020u; // red
        QVERIFY(client.connectTo(comp));
        QVERIFY(outgoing.createAndMap(client, comp, kLeft + kFrameW + kRight, kTop + kFrameH + kBottom, kShadow,
                                      RectI{kLeft, kTop, kFrameW, kFrameH}));
        QVERIFY(outgoing.commitPainted(client, comp, kLeft + kFrameW + kRight, kTop + kFrameH + kBottom,
                                       RectI{kLeft, kTop, kFrameW, kFrameH}, [](std::int32_t x, std::int32_t y) {
                                           const bool inFrame =
                                               x >= kLeft && x < kLeft + kFrameW && y >= kTop && y < kTop + kFrameH;
                                           return inFrame ? kOldFrame : kShadow;
                                       }));
        const ViewId outgoingView = comp.views().ids().front();
        QVERIFY(incoming.createAndMap(client, comp, kFrameW, kFrameH, kNewFrame));
        ViewId incomingView;
        for (const ViewId id : comp.views().ids()) {
            if (id != outgoingView) {
                incomingView = id;
            }
        }
        QVERIFY(incomingView.isValid());
        const RectI frame{40, 60, kFrameW, kFrameH};
        QVERIFY(comp.setViewGeometry(outgoingView, frame, false, true, true));
        QVERIFY(comp.setViewGeometry(incomingView, frame, false, true, true));
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});

        QVERIFY(controller.requestBakePack(QStringLiteral("tab-fade")) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 2000;
        comp.setEffectsConfig(cfg);
        assignPack(motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false; // It would take a part of the frame.
        comp.setTabIndicatorConfig(indicator);
        const TabGroupId gid = comp.createTabGroup(outgoingView);
        QVERIFY(gid.isValid());
        QVERIFY(comp.addViewToTabGroup(gid, incomingView));
        QVERIFY(comp.activateTabInGroup(gid, outgoingView));
        QCOMPARE(renderer.renderFrame(comp, 24, true), std::uint32_t{1});
        advanceSim(comp, simNs, 3000);
        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});

        QVERIFY(comp.activateTabInGroup(gid, incomingView));
        const TabSwitchState* const ts = comp.activeTabSwitchForView(incomingView);
        QVERIFY(ts != nullptr);
        QVERIFY(ts->oldSnapshotTextureId != 0);
        const RectI liveFrame = comp.views().hot(incomingView)->geometry;
        {
            OutputDamageRing::DamageList fullDmg;
            fullDmg.add(RectI{0, 0, 320, 240});
            OutputFramePlan plan(comp.frameArena().resource());
            buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), comp.frameArena(), plan);
            controller.augmentOutputPlan(comp, plan);
            QCOMPARE(plan.customShaderDraws.size(), std::size_t{1});
            const CustomShaderDrawData& cd = plan.customShaderDraws.front();
            constexpr float kCanvasW = kLeft + kFrameW + kRight;
            constexpr float kCanvasH = kTop + kFrameH + kBottom;
            const std::array<float, 4> expectedOld{kLeft / kCanvasW, kTop / kCanvasH, kFrameW / kCanvasW,
                                                   kFrameH / kCanvasH};
            for (std::size_t i = 0; i < expectedOld.size(); ++i) {
                QVERIFY(std::abs(cd.oldAnchorRectInTexture[i] - expectedOld[i]) < 1e-5f);
            }
        }

        QCOMPARE(renderer.renderFrame(comp, 40, true), std::uint32_t{1});
        QImage img;
        QVERIFY(renderer.captureOutput(comp, outId, img));
        int shadowPixels = 0;
        int framePixels = 0;
        for (std::int32_t ly = liveFrame.y + 10; ly < liveFrame.y + liveFrame.height - 10; ly += 6) {
            for (std::int32_t lx = liveFrame.x + 3; lx < liveFrame.x + 20; lx += 4) {
                const QColor c = img.pixelColor(static_cast<int>(std::lround(lx * scale)),
                                                static_cast<int>(std::lround(ly * scale)));
                if (c.blue() > 150 && c.green() < 100) {
                    ++shadowPixels;
                } else if (c.green() > 120 || c.red() > 120) {
                    ++framePixels;
                }
            }
        }
        QVERIFY2(
            shadowPixels == 0 && framePixels > 0,
            qPrintable(
                QStringLiteral("outgoing tab shows %1 shadow and %2 frame pixels").arg(shadowPixels).arg(framePixels)));
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void heldMovePacksWobbleAndPhosphorVortexWithRegrab()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(320, 240)}),
                          "phosphor-p12-move"));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 320, 240);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow win;
        auto cleanup = qScopeGuard([&]() {
            win.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(win.createAndMap(client, comp, 100, 80, 0xFF30A8FFu));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{60, 60, 100, 80}, false, true, true));

        for (const QString& id : {QStringLiteral("wobble"), QStringLiteral("phosphor-vortex")}) {
            QVERIFY(controller.requestBakePack(id) != 0);
        }
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));

        // Verify "none" disables held-move tracking via syncCompositorFlags().
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowMove, QStringLiteral("none"));
        controller.syncCompositorFlags();
        comp.beginHeldMove(vid, 110.0, 100.0);
        QVERIFY(comp.activeHeldMoveForView(vid) == nullptr);

        // 1. Wobble held drag (40x40 grid + iMoveMesh[16]).
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowMove, QStringLiteral("wobble"));
        controller.syncCompositorFlags();
        comp.beginHeldMove(vid, 110.0, 100.0);
        simNs += 4'000'000ULL;
        comp.setClockOverrideNs(simNs);
        comp.updateHeldMove(vid, RectI{90, 70, 100, 80}, 140.0, 110.0);
        simNs += 4'000'000ULL;
        comp.setClockOverrideNs(simNs);
        comp.updateHeldMove(vid, RectI{120, 80, 100, 80}, 170.0, 120.0);
        advanceSim(comp, simNs, 32);
        QVERIFY(comp.activeHeldMoveForView(vid) != nullptr);
        QVERIFY(comp.activeWobblyForView(vid) != nullptr && comp.activeWobblyForView(vid)->grabbed);
        const std::uint64_t drawsBeforeWobble = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeWobble);

        // 2. Phosphor-vortex: grab ramp 0->1, release ramp 1->0, smooth mid-release regrab, clean settle.
        assignPack(motion, PhosphorAnimation::ProfilePaths::WindowMove, QStringLiteral("phosphor-vortex"));
        for (int i = 1; i <= 15; ++i) {
            advanceSim(comp, simNs, 16);
        }
        const HeldMoveState* hmHeld = comp.activeHeldMoveForView(vid);
        QVERIFY(hmHeld != nullptr);
        QVERIFY(hmHeld->progress > 0.9f);
        const std::uint64_t drawsBeforeVortex = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeVortex);

        // Release halfway, then regrab -> progress resumes smoothly and WobblyMesh re-grabs cleanly.
        comp.endHeldMove(vid);
        QVERIFY(comp.activeWobblyForView(vid) != nullptr && !comp.activeWobblyForView(vid)->grabbed);
        for (int i = 1; i <= 5; ++i) {
            advanceSim(comp, simNs, 16);
        }
        const HeldMoveState* hmMidRelease = comp.activeHeldMoveForView(vid);
        QVERIFY(hmMidRelease != nullptr);
        const float midVal = hmMidRelease->progress;
        QVERIFY(midVal > 0.1f && midVal < 0.95f);

        comp.beginHeldMove(vid, 170.0, 120.0);
        const HeldMoveState* hmRegrab = comp.activeHeldMoveForView(vid);
        QVERIFY(hmRegrab != nullptr);
        QVERIFY(hmRegrab->progress >= midVal - 0.01f);
        QVERIFY(comp.activeWobblyForView(vid) != nullptr && comp.activeWobblyForView(vid)->grabbed);

        // Final release must settle both WobblyMesh and HeldMoveState to completion.
        comp.endHeldMove(vid);
        for (int i = 0; i < 120 && comp.activeHeldMoveForView(vid) != nullptr; ++i) {
            advanceSim(comp, simNs, 16);
        }
        QVERIFY(comp.activeHeldMoveForView(vid) == nullptr);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void desktopSwitchAndPeekTransitions()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(240, 160)}),
                          "phosphor-p12-desktop"));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);
        const WorkspaceId ws1 = comp.activeWorkspace();
        const WorkspaceId ws2 = comp.createWorkspace("ws2");
        QVERIFY(ws1.isValid() && ws2.isValid());

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 240, 160);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow winRed;
        ShmWindow winBlue;
        auto cleanup = qScopeGuard([&]() {
            winRed.destroy();
            winBlue.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(winRed.createAndMap(client, comp, 240, 160, 0xFFE82020u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vRed = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vRed, RectI{0, 0, 240, 160}, false, true, true));

        QVERIFY(comp.activateWorkspace(ws2));
        QVERIFY(winBlue.createAndMap(client, comp, 240, 160, 0xFF2040F0u));
        ViewId vBlue;
        for (const ViewId id : comp.views().ids()) {
            if (id != vRed) {
                vBlue = id;
                break;
            }
        }
        QVERIFY(vBlue.isValid());
        QVERIFY(comp.setViewGeometry(vBlue, RectI{0, 0, 240, 160}, false, true, true));
        QVERIFY(comp.activateWorkspace(ws1));

        for (const QString& id : {QStringLiteral("desktop-wipe"), QStringLiteral("desktop-fade")}) {
            QVERIFY(controller.requestBakePack(id) != 0);
        }
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.workspaceSwitchMs = 240;
        comp.setEffectsConfig(cfg);

        // 1. desktop.switch (desktop-wipe): uFromDesktop (red WS1) -> uToDesktop (blue WS2), including frame 0.
        assignPack(motion, PhosphorAnimation::ProfilePaths::DesktopSwitch, QStringLiteral("desktop-wipe"));
        QVERIFY(comp.activateWorkspace(ws2));
        QVERIFY(comp.isWorkspaceStreamActive());
        const std::uint64_t drawsBeforeSwitchF0 = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 8, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeSwitchF0);

        advanceSim(comp, simNs, 90);
        const std::uint64_t drawsBeforeSwitchMid = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeSwitchMid);
        QImage switchImg;
        QVERIFY(renderer.captureOutput(comp, outId, switchImg));
        const QColor sideA = switchImg.pixelColor(20, 80);
        const QColor sideB = switchImg.pixelColor(220, 80);
        QVERIFY2((sideA.red() > 150 && sideB.blue() > 150) || (sideA.blue() > 150 && sideB.red() > 150),
                 qPrintable(QStringLiteral("Expected red/blue desktop-wipe split, got A=(%1,%2,%3) B=(%4,%5,%6)")
                                .arg(sideA.red())
                                .arg(sideA.green())
                                .arg(sideA.blue())
                                .arg(sideB.red())
                                .arg(sideB.green())
                                .arg(sideB.blue())));
        advanceSim(comp, simNs, 400);
        QVERIFY(!comp.isWorkspaceStreamActive());

        // 2. desktop.peek (desktop-fade): hide 0->1, mid-flight reversal preserves progress, then hold and restore.
        assignPack(motion, PhosphorAnimation::ProfilePaths::DesktopPeek, QStringLiteral("desktop-fade"));
        comp.setDesktopPeek(true);
        QVERIFY(comp.isDesktopPeekActive());
        advanceSim(comp, simNs, 80);
        const float midPeekProgress = comp.desktopPeekState().progress;
        QVERIFY(midPeekProgress > 0.1f && midPeekProgress < 0.95f);
        const std::uint64_t drawsBeforePeek = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforePeek);

        // Mid-flight reversal must preserve current progress without popping to 1.0.
        comp.setDesktopPeek(false);
        QVERIFY(std::abs(comp.desktopPeekState().progress - midPeekProgress) < 0.02f);
        comp.setDesktopPeek(true);
        QVERIFY(std::abs(comp.desktopPeekState().progress - midPeekProgress) < 0.02f);

        advanceSim(comp, simNs, 400);
        QVERIFY(comp.desktopPeekState().showingBareDesktop);
        QCOMPARE(renderer.renderFrame(comp, 48, true), std::uint32_t{1});
        QImage bareImg;
        QVERIFY(renderer.captureOutput(comp, outId, bareImg));
        const QColor barePx = bareImg.pixelColor(120, 80);
        QVERIFY2(
            barePx.blue() < 80,
            qPrintable(QStringLiteral("Expected bare dark desktop during peek hold, got b=%1").arg(barePx.blue())));

        // Show windows again (1->0 over unswapped endpoints).
        comp.setDesktopPeek(false);
        advanceSim(comp, simNs, 400);
        QVERIFY(!comp.isDesktopPeekActive());
        QCOMPARE(renderer.renderFrame(comp, 64, true), std::uint32_t{1});
        QImage restoredImg;
        QVERIFY(renderer.captureOutput(comp, outId, restoredImg));
        QVERIFY(restoredImg.pixelColor(120, 80).blue() > 170);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aPackKeepsTheColorsOfAWindow_data()
    {
        QTest::addColumn<bool>("hdr");
        QTest::addColumn<quint32>("argb");
        for (const bool hdr : {false, true}) {
            const char* const output = hdr ? "HDR" : "SDR";
            QTest::addRow("red on %s", output) << hdr << 0xFFFF0000u;
            QTest::addRow("orange on %s", output) << hdr << 0xFFE08020u;
            QTest::addRow("gray on %s", output) << hdr << 0xFF808080u;
            QTest::addRow("white on %s", output) << hdr << 0xFFFFFFFFu;
        }
    }

    void aPackKeepsTheColorsOfAWindow()
    {
        QFETCH(const bool, hdr);
        QFETCH(const quint32, argb);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 120, 80, argb));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{60, 40, 120, 80}, false, true, true));
        comp.focusView(ViewId{});
        const QColor rest = scene.shown(120, 80);

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 200;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowFocus, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        comp.focusView(view);
        // At the end of the fade the window is opaque, and the pack still draws it.
        advanceSim(comp, scene.simNs, 199);
        QVERIFY(comp.activeTransform2DForView(view) != nullptr);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(120, 80);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 2), describe(now, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aPackKeepsTheColorsOfAnHdrWindow_data()
    {
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("hdr");
        QTest::addColumn<bool>("isP3");
        QTest::addColumn<int>("pictures"); // The conversions for the pack. A saved window needs none.
        for (const char* const output : {"SDR", "HDR", "HDR with Display P3"}) {
            const bool isP3 = QLatin1StringView(output) == QLatin1StringView("HDR with Display P3");
            const bool hdr = isP3 || QLatin1StringView(output) == QLatin1StringView("HDR");
            QTest::addRow("focus on %s", output)
                << QStringLiteral("focus") << QStringLiteral("fade") << hdr << isP3 << 1;
            QTest::addRow("close on %s", output)
                << QStringLiteral("close") << QStringLiteral("fade") << hdr << isP3 << 0;
            QTest::addRow("morph on %s", output)
                << QStringLiteral("morph") << QStringLiteral("window-morph") << hdr << isP3 << 1;
            QTest::addRow("peek on %s", output)
                << QStringLiteral("peek") << QStringLiteral("desktop-fade") << hdr << isP3 << (hdr ? 2 : 0);
            QTest::addRow("strip on %s", output)
                << QStringLiteral("strip") << QStringLiteral("strip-motion-blur") << hdr << isP3 << (hdr ? 2 : 0);
        }
    }

    void aPackKeepsTheColorsOfAnHdrWindow()
    {
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        QFETCH(const bool, hdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, {pack}));
        Compositor& comp = scene.comp;
        QFETCH(const bool, isP3);
        if (isP3) {
            ColorImageDescription& color = comp.outputs().hot(scene.out)->colorDescription;
            color.primaries = ColorPrimaries::DisplayP3;
            color.primariesCoords = namedPrimariesCoords(ColorPrimaries::DisplayP3);
        }
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        // An orange that is brighter than the white of SDR.
        QVERIFY(win.createAndMap(scene.client, comp, 600, 120, 0xFFB08860u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{-180, 20, 600, 120}, false, true, true));
        makeWindowsHdr(comp);
        comp.focusView(ViewId{});
        const QColor rest = scene.shown(120, 80);

        QVERIFY(scene.start(event, pack, view));
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const std::uint64_t picturesBefore = scene.renderer.stats().packPictures;
        const QColor now = scene.shown(120, 80);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 3), describe(now, rest).constData());
        QFETCH(const int, pictures);
        QCOMPARE(scene.renderer.stats().packPictures - picturesBefore, static_cast<std::uint64_t>(pictures));
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aDecorationStaysInAnAnimation_data()
    {
        QTest::addColumn<bool>("hdr");
        QTest::addColumn<bool>("isStyle"); // The title bar and the border of the compositor, or a chain of packs
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        for (const bool hdr : {false, true}) {
            for (const bool isStyle : {false, true}) {
                const auto add = [&](const char* event, const char* pack) {
                    QTest::addRow("%s with %s, %s, %s", event, pack, isStyle ? "style" : "chain", hdr ? "HDR" : "SDR")
                        << hdr << isStyle << QString::fromLatin1(event) << QString::fromLatin1(pack);
                };
                add("focus", "fade");
                add("open", "fade");
                add("open", "none");
                add("move", "wobble");
                add("close", "fade");
                add("tab", "tab-fade");
                add("tab", "none");
                add("morph", "window-morph");
                add("morph", "none");
            }
        }
    }

    void aDecorationStaysInAnAnimation()
    {
        QFETCH(const bool, hdr);
        QFETCH(const bool, isStyle);
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        const bool hasPack = pack != QLatin1StringView("none");
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, hasPack ? QStringList{pack} : QStringList{}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        std::array<ShmWindow, 2> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        if (isStyle) {
            DecorationStyle style = comp.decorationStyle();
            style.enabled = true;
            style.titleBarHeight = 24;
            style.borderWidth = 4;
            style.inactiveBorderWidth = 4;
            style.activeBorderColor = {0.0f, 1.0f, 1.0f, 1.0f};
            style.shadowEnabled = true;
            style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
            comp.setDecorationStyle(style);
            comp.setDecorationMode(DecorationMode::ServerSide);
        } else {
            PhosphorSurfaceShaders::DecorationProfile profile;
            profile.chain = QStringList{QStringLiteral("border"), QStringLiteral("glow")};
            profile.parameters =
                QVariantMap{{QStringLiteral("border"),
                             QVariantMap{{QStringLiteral("borderWidth"), 6},
                                         {QStringLiteral("useSystemAccent"), false},
                                         {QStringLiteral("activeColor"), QStringLiteral("#ffe02020")},
                                         {QStringLiteral("inactiveColor"), QStringLiteral("#ffe02020")}}},
                            {QStringLiteral("glow"),
                             QVariantMap{{QStringLiteral("glowStrength"), 2.0},
                                         {QStringLiteral("glowColor"), QStringLiteral("#ff20e040")}}}};
            PhosphorSurfaceShaders::DecorationProfileTree tree;
            tree.setOverride(QStringLiteral("window"), profile);
            decorations.setDecorationTree(tree);
        }
        for (const char* const id : {"border", "shadow", "glow"}) {
            (void)decorations.requestBakePack(QString::fromLatin1(id));
        }
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);

        const bool isTab = event == QLatin1StringView("tab");
        const RectI place{60, 60, 120, 70};
        for (std::size_t i = 0; i < (isTab ? 2u : 1u); ++i) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 120, 70, 0xFF8090A0u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        for (const ViewId view : views) {
            comp.setViewServerDecorations(view, isStyle);
            QVERIFY(comp.setViewGeometry(view, place, false, true, true));
        }
        const ViewId view = views.back();
        comp.focusView(isTab ? view : ViewId{});
        scene.shown(0, 0);

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        // The left border, the glow or the shadow beside it, the window, and the title bar or the top border.
        const std::array<QPoint, 4> points{QPoint(isStyle ? 59 : 62, 95), QPoint(isStyle ? 54 : 58, 95),
                                           QPoint(120, 95), QPoint(90, isStyle ? 50 : 62)};
        const auto colorsAt = [&] {
            std::array<QColor, 4> result;
            QImage image;
            if (scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0
                && scene.renderer.captureOutput(comp, scene.out, image)) {
                std::ranges::transform(points, result.begin(), [&](const QPoint& at) {
                    return image.pixelColor(at);
                });
            }
            return result;
        };
        std::array<QColor, 4> closing;
        if (event == QLatin1StringView("focus")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowFocus, pack);
            scene.controller.syncCompositorFlags();
            comp.focusView(view);
            advanceSim(comp, scene.simNs, 998);
        } else if (event == QLatin1StringView("open")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, pack);
            comp.startViewTransform2D(view, 0.5f, 0.5f, 0.0f, 1000);
            advanceSim(comp, scene.simNs, 998);
        } else if (event == QLatin1StringView("move")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMove, pack);
            scene.controller.syncCompositorFlags();
            comp.beginHeldMove(view, 120, 90);
            advanceSim(comp, scene.simNs, 16);
            QVERIFY(comp.activeHeldMoveForView(view) != nullptr);
        } else if (event == QLatin1StringView("close")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, pack);
            closing = colorsAt();
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        } else if (isTab) {
            const TabGroupId group = comp.createTabGroup(views[0]);
            QVERIFY(group.isValid() && comp.addViewToTabGroup(group, view) && comp.activateTabInGroup(group, views[0]));
            comp.focusView(views[0]);
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, pack);
            QVERIFY(comp.activateTabInGroup(group, view));
            advanceSim(comp, scene.simNs, 998);
            QVERIFY(comp.activeTabSwitchForView(view) != nullptr);
        } else {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, pack);
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowPlaceIn, pack);
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowPlaceOut, pack);
            RectI taller = place;
            taller.height += 20;
            QVERIFY(comp.setViewGeometry(view, taller, false));
            advanceSim(comp, scene.simNs, 300);
            QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const std::array<QColor, 4> now = colorsAt();
        QCOMPARE(scene.controller.augmentedDrawCount() > drawsBefore, hasPack);
        if (event == QLatin1StringView("move")) {
            comp.endHeldMove(view);
        }
        for (int i = 0; i < 40; ++i) {
            advanceSim(comp, scene.simNs, 100);
        }
        QVERIFY(!comp.activeTransform2DForView(view) && !comp.activeHeldMoveForView(view)
                && !comp.activeTabSwitchForView(view) && !comp.activeLayoutCrossfadeForView(view));
        const std::array<QColor, 4> rest = closing[0].isValid() ? closing : colorsAt();
        // Beside the window, the glow or the shadow must be visible. Else the point tests nothing.
        const QColor bare = scene.pixel(scene.out, 2, 2);
        QVERIFY2(!isSameColor(rest[1], bare, hdr ? 5 : 8), describe(rest[1], bare).constData());
        for (std::size_t i = 0; i < points.size(); ++i) {
            const QByteArray text = QByteArray::number(points[i].x()) + ", " + QByteArray::number(points[i].y()) + ": "
                + describe(now[i], rest[i]);
            QVERIFY2(isSameColor(now[i], rest[i], hdr ? 2 : 4), text.constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aTabPackKeepsTheColorsOfAnHdrWindow_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("hdr");
        for (const QString& pack :
             {QStringLiteral("tab-fade"), QStringLiteral("phosphor-iris"), QStringLiteral("phosphor-transfer")}) {
            QTest::addRow("%s on SDR", qPrintable(pack)) << pack << false;
            QTest::addRow("%s on HDR", qPrintable(pack)) << pack << true;
        }
    }

    void aTabPackKeepsTheColorsOfAnHdrWindow()
    {
        QFETCH(const QString, pack);
        QFETCH(const bool, hdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, {pack}));
        Compositor& comp = scene.comp;
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        std::array<ShmWindow, 2> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
        });
        for (ShmWindow& win : windows) {
            QVERIFY(win.createAndMap(scene.client, comp, 180, 120, 0xFFB08860u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        QCOMPARE(views.size(), std::size_t{2});
        for (const ViewId view : views) {
            QVERIFY(comp.setViewGeometry(view, RectI{30, 20, 180, 120}, false, true, true));
        }
        makeWindowsHdr(comp);
        const TabGroupId group = comp.createTabGroup(views[0]);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[1]) && comp.activateTabInGroup(group, views[0]));
        const QColor rest = scene.shown(120, 80);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, pack);
        QVERIFY(comp.activateTabInGroup(group, views[1]));
        // The effect has passed the middle of the tab, and the pack still draws it.
        advanceSim(comp, scene.simNs, 700);
        QVERIFY(comp.activeTabSwitchForView(views[1]) != nullptr);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(120, 80);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 3), describe(now, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aPackBlendsATranslucentWindowAsTheDesktopDoes_data()
    {
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("hdr");
        for (const bool hdr : {false, true}) {
            const char* const output = hdr ? "HDR" : "SDR";
            QTest::addRow("peek on %s", output) << QStringLiteral("peek") << QStringLiteral("desktop-fade") << hdr;
            QTest::addRow("strip on %s", output)
                << QStringLiteral("strip") << QStringLiteral("strip-motion-blur") << hdr;
        }
    }

    void aPackBlendsATranslucentWindowAsTheDesktopDoes()
    {
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        QFETCH(const bool, hdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, {pack}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.9f, 0.7f, 0.5f, 1.0f});
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 600, 120, 0x80000020u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{-180, 20, 600, 120}, false, true, true));
        const QColor rest = scene.shown(120, 80);
        QVERIFY(scene.start(event, pack, view));
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(120, 80);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 2), describe(now, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aPackKeepsTheColorsOnEachOfTwoOutputs_data()
    {
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("isSecondHdr");
        for (const bool isSecondHdr : {false, true}) {
            const char* const second = isSecondHdr ? "a brighter HDR output" : "an SDR output";
            QTest::addRow("focus with %s", second) << QStringLiteral("focus") << QStringLiteral("fade") << isSecondHdr;
            QTest::addRow("close with %s", second) << QStringLiteral("close") << QStringLiteral("fade") << isSecondHdr;
            QTest::addRow("close without a pack with %s", second)
                << QStringLiteral("close") << QString() << isSecondHdr;
            QTest::addRow("morph with %s", second)
                << QStringLiteral("morph") << QStringLiteral("window-morph") << isSecondHdr;
            QTest::addRow("morph without a pack with %s", second)
                << QStringLiteral("morph") << QString() << isSecondHdr;
        }
    }

    void aPackKeepsTheColorsOnEachOfTwoOutputs()
    {
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        QFETCH(const bool, isSecondHdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(/*hdr=*/true, pack.isEmpty() ? QStringList{} : QStringList{pack}, /*twoOutputs=*/true));
        Compositor& comp = scene.comp;
        const OutputId second = comp.outputs().ids().back();
        QVERIFY(second != scene.out);
        QVERIFY(comp.setOutputHdr(second, isSecondHdr));
        if (isSecondHdr) {
            QVERIFY(comp.setOutputSdrBrightness(second, 400.0f));
        }
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        // The window covers both outputs.
        QVERIFY(win.createAndMap(scene.client, comp, 600, 120, 0xFFB08860u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{-60, 20, 600, 120}, false, true, true));
        makeWindowsHdr(comp);
        comp.focusView(ViewId{});
        const std::array<QColor, 2> rest{scene.shown(120, 80), scene.pixel(second, 120, 80)};
        QVERIFY(!isSameColor(rest[0], rest[1], 3));
        QVERIFY(scene.start(event, pack, view));
        const std::array<QColor, 2> now{scene.shown(120, 80), scene.pixel(second, 120, 80)};
        for (const std::size_t i : {0u, 1u}) {
            QVERIFY2(isSameColor(now[i], rest[i], 3), describe(now[i], rest[i]).constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aGlowStopsAtThePeakOfTheOutput_data()
    {
        QTest::addColumn<QByteArray>("alpha");
        QTest::newRow("opaque") << QByteArray("1.0");
        QTest::newRow("translucent") << QByteArray("0.4");
        QTest::newRow("only light") << QByteArray("0.0");
    }

    void aGlowStopsAtThePeakOfTheOutput()
    {
        QFETCH(const QByteArray, alpha);
        QTemporaryDir packs;
        QVERIFY(packs.isValid());
        const auto write = [&](const QString& name, const QByteArray& text) {
            QFile file(packs.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
        };
        // The same glow, with and without a limit of its own.
        std::array<QColor, 2> shown;
        const std::array<QByteArray, 2> glows{
            "vec3(0.5, 9.0, 9.0)", "vec3(0.5, vec2(" + alpha + " + phosphorEncodeLight(iOutputPeak - " + alpha + ")))"};
        for (const std::size_t i : {0u, 1u}) {
            const QString pack = QStringLiteral("glow-%1").arg(i);
            QVERIFY(QDir(packs.path()).mkpath(pack));
            QVERIFY(
                write(pack + QStringLiteral("/metadata.json"),
                      "{\"id\": \"" + pack.toUtf8() + "\", \"name\": \"Glow\", \"fragmentShader\": \"effect.frag\"}"));
            QVERIFY(write(pack + QStringLiteral("/effect.frag"),
                          "vec4 pIn(vec2 uv, float t) { return vec4(" + glows[i] + ", " + alpha
                              + "); }\nvec4 pOut(vec2 uv, float t) { return pIn(uv, t); }\n"));
            PackScene scene;
            if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
                QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
            }
            QVERIFY(scene.init(/*hdr=*/true, {}));
            scene.controller.addPackSearchPath(packs.path(), PhosphorFsLoader::LiveReload::Off);
            QVERIFY(scene.controller.requestBakePack(pack) != 0);
            QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
            ShmWindow win;
            const auto cleanup = qScopeGuard([&] {
                win.destroy();
            });
            QVERIFY(win.createAndMap(scene.client, scene.comp, 200, 120, 0xFF808080u));
            const ViewId view = scene.comp.views().ids().front();
            QVERIFY(scene.comp.setViewGeometry(view, RectI{20, 20, 200, 120}, false, true, true));
            scene.comp.focusView(ViewId{});
            QVERIFY(scene.start(QStringLiteral("focus"), pack, view));
            const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
            shown[i] = scene.shown(120, 80);
            QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
            QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
        }
        QVERIFY2(isSameColor(shown[0], shown[1], 2), describe(shown[0], shown[1]).constData());
        QVERIFY2(shown[0].red() + 10 < shown[0].green(), describe(shown[0], shown[1]).constData());
    }

    void aPackShowsAWindowWithoutAlpha()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(/*hdr=*/false, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 120, 80, 0xFFE08020u));
        // The byte that the format does not use is 0.
        QVERIFY(win.commitPainted(
            scene.client, comp, 120, 80, RectI{0, 0, 120, 80},
            [](std::int32_t, std::int32_t) {
                return 0x00E08020u;
            },
            WL_SHM_FORMAT_XRGB8888));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{60, 40, 120, 80}, false, true, true));
        comp.focusView(ViewId{});
        const QColor rest = scene.shown(120, 80);
        QVERIFY(isSameColor(rest, QColor(0xE0, 0x80, 0x20), 1));
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 200;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowFocus, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        comp.focusView(view);
        advanceSim(comp, scene.simNs, 199);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(120, 80);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 2), describe(now, rest).constData());
    }

    void aStripPackKeepsTheColorsOfTheDesktop_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("hdr");
        for (const QString& pack :
             {QStringLiteral("strip-motion-blur"), QStringLiteral("strip-chromatic"), QStringLiteral("strip-jelly"),
              QStringLiteral("strip-carousel"), QStringLiteral("phosphor-gate")}) {
            QTest::addRow("%s on SDR", qPrintable(pack)) << pack << false;
            QTest::addRow("%s on HDR", qPrintable(pack)) << pack << true;
        }
    }

    void aStripPackKeepsTheColorsOfTheDesktop()
    {
        QFETCH(const QString, pack);
        QFETCH(const bool, hdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, {pack}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({224.0f / 255.0f, 128.0f / 255.0f, 32.0f / 255.0f, 1.0f});
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 120, 80, 0xFF808080u));
        QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{60, 60, 120, 80}, false, true, true));
        const QColor rest = scene.shown(4, 4);

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingView, pack);
        scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
        QVERIFY(scene.motion.applyStripBatchDelta(scene.out, 120.0, /*verticalAxis=*/false,
                                                  RectI{0, 40, PackScene::kWidth, PackScene::kHeight - 40}));
        scene.simNs += 32'000'000ULL;
        comp.setClockOverrideNs(scene.simNs);
        QVERIFY(scene.motion.advanceStripAnimations(comp, scene.simNs));
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(4, 4);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 2), describe(now, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void scrollingStripSamplerAnimatorAndTabSwitchPacks()
    {
        // 1. StripMotionSampler pure math: smoothing, batch-jump compensation, gap refusal, settle fade.
        StripMotionSampler sampler;
        QCOMPARE(sampler.sampleLive(100.0, 1000), 0.0);
        const double v1 = sampler.sampleLive(140.0, 1020);
        QVERIFY(v1 > 100.0);
        // Batch jump compensation keeps velocity continuous instead of spiking.
        sampler.compensateBatchJump(500.0);
        const double v2 = sampler.sampleLive(660.0, 1040);
        QVERIFY(v2 > 0.0 && v2 < 4000.0);
        // Gap > 100 ms refuses velocity update and time leap.
        const std::int64_t accumBeforeGap = sampler.timeAccumMs;
        const double vGap = sampler.sampleLive(1200.0, 1300);
        QCOMPARE(sampler.timeAccumMs, accumBeforeGap);
        QCOMPARE(vGap, v2);
        QVERIFY(sampler.holdsAfterSettle(1350));
        const double fadeStart = sampler.sampleSettleFade(1350);
        QCOMPARE(fadeStart, vGap);
        const double fadeMid = sampler.sampleSettleFade(1395);
        QVERIFY(fadeMid > 0.0 && fadeMid < vGap);
        QCOMPARE(sampler.sampleSettleFade(1600), 0.0);

        // 2. GPU scrolling.view (strip-motion-blur) + scrolling.tabSwitch (tab-wipe).
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(240, 160)}),
                          "phosphor-p12-strip-tab"));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId outId = comp.outputs().ids().front();
        comp.setDecorationMode(DecorationMode::ClientSide);
        std::uint64_t simNs = 1'000'000'000ULL;
        comp.setClockOverrideNs(simNs);

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        renderer.onOutputAdded(outId, 240, 160);

        MotionRuntime motion;
        motion.attachCompositor(comp);
        AnimationPackController controller;
        controller.addPackSearchPath(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        controller.attach(comp, renderer, motion);

        ShmClient client;
        ShmWindow winA;
        ShmWindow winB;
        auto cleanup = qScopeGuard([&]() {
            winA.destroy();
            winB.destroy();
            client.disconnect();
            controller.detach();
            motion.detachCompositor(comp);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });

        QVERIFY(client.connectTo(comp));
        QVERIFY(winA.createAndMap(client, comp, 180, 120, 0xFFE82020u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vA = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vA, RectI{30, 20, 180, 120}, false, true, true));

        QVERIFY(winB.createAndMap(client, comp, 180, 120, 0xFF10E0E8u));
        ViewId vB;
        for (const ViewId id : comp.views().ids()) {
            if (id != vA) {
                vB = id;
                break;
            }
        }
        QVERIFY(vB.isValid());
        QVERIFY(comp.setViewGeometry(vB, RectI{30, 20, 180, 120}, false, true, true));

        for (const QString& id :
             {QStringLiteral("strip-motion-blur"), QStringLiteral("strip-chromatic"), QStringLiteral("tab-wipe")}) {
            QVERIFY(controller.requestBakePack(id) != 0);
        }
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));

        // Set a bright green background so uBelow preservation under strip-chromatic is verifiable.
        comp.setBackgroundColor({0.05f, 0.70f, 0.15f, 1.0f});

        // 2a. Scrolling strip view pass via MotionRuntime::applyStripBatchDelta (strip-motion-blur + strip-chromatic).
        assignPack(motion, PhosphorAnimation::ProfilePaths::ScrollingView, QStringLiteral("strip-motion-blur"));
        simNs = 2'000'000'000ULL;
        comp.setClockOverrideNs(simNs);
        motion.tickOutputClock(outId, simNs, 60.0);
        QVERIFY(motion.applyStripBatchDelta(outId, 120.0, /*verticalAxis=*/false, RectI{0, 0, 240, 160}));
        QVERIFY(motion.hasActiveStripAnimations());
        // Mid-flight retarget with PreserveVelocity.
        QVERIFY(motion.applyStripBatchDelta(outId, 60.0, /*verticalAxis=*/false, RectI{0, 0, 240, 160}));
        simNs += 32'000'000ULL;
        comp.setClockOverrideNs(simNs);
        QVERIFY(motion.advanceStripAnimations(comp, simNs));
        QVERIFY(comp.activeStripScrollForOutput(outId) != nullptr);
        const std::uint64_t drawsBeforeStripBlur = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeStripBlur);

        // Verify strip-chromatic preserves uBelow green wallpaper in gaps instead of blacking it out.
        assignPack(motion, PhosphorAnimation::ProfilePaths::ScrollingView, QStringLiteral("strip-chromatic"));
        const std::uint64_t drawsBeforeStripChroma = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 24, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeStripChroma);
        QImage stripImg;
        QVERIFY(renderer.captureOutput(comp, outId, stripImg));
        const QColor gapBelowPx = stripImg.pixelColor(4, 4);
        QVERIFY2(gapBelowPx.green() > 140,
                 qPrintable(
                     QStringLiteral("Expected green uBelow backdrop in strip gap, got g=%1").arg(gapBelowPx.green())));

        // applyStripImmediateDelta must cancel active strip animation and clear compositor state on next advance.
        motion.applyStripImmediateDelta(outId, 10.0, /*verticalAxis=*/false, RectI{0, 0, 240, 160});
        QVERIFY(!motion.hasActiveStripAnimations());
        simNs += 16'000'000ULL;
        comp.setClockOverrideNs(simNs);
        QVERIFY(!motion.advanceStripAnimations(comp, simNs));
        QVERIFY(comp.activeStripScrollForOutput(outId) == nullptr);

        // 2b. Scrolling tabSwitch (tab-wipe): red outgoing tab -> cyan arriving tab.
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 200;
        comp.setEffectsConfig(cfg);
        assignPack(motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-wipe"));

        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false; // It would take a part of the frame.
        comp.setTabIndicatorConfig(indicator);
        const TabGroupId gid = comp.createTabGroup(vA);
        QVERIFY(gid.isValid());
        QVERIFY(comp.addViewToTabGroup(gid, vB));
        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});

        simNs += 100'000'000ULL;
        comp.setClockOverrideNs(simNs);
        QVERIFY(comp.activateTabInGroup(gid, vB));
        QVERIFY(comp.activeTabSwitchForView(vB) != nullptr);
        advanceSim(comp, simNs, 45);
        const std::uint64_t drawsBeforeTab = controller.augmentedDrawCount();
        QCOMPARE(renderer.renderFrame(comp, 48, true), std::uint32_t{1});
        QVERIFY(controller.augmentedDrawCount() > drawsBeforeTab);
        QImage tabImg;
        QVERIFY(renderer.captureOutput(comp, outId, tabImg));
        const QColor leftTab = tabImg.pixelColor(45, 80);
        const QColor rightTab = tabImg.pixelColor(195, 80);
        QVERIFY2((leftTab.red() > 140 && rightTab.blue() > 140) || (leftTab.blue() > 140 && rightTab.red() > 140),
                 qPrintable(QStringLiteral("Expected red/cyan tab-wipe split, got L=(%1,%2,%3) R=(%4,%5,%6)")
                                .arg(leftTab.red())
                                .arg(leftTab.green())
                                .arg(leftTab.blue())
                                .arg(rightTab.red())
                                .arg(rightTab.green())
                                .arg(rightTab.blue())));

        // releaseAllGhostsAndSnapshots() must cancel active tab switches and release their snapshots.
        comp.releaseAllGhostsAndSnapshots();
        QVERIFY(comp.activeTabSwitchForView(vB) == nullptr);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase12AnimationPacksTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_phase12_animation_packs.moc"
