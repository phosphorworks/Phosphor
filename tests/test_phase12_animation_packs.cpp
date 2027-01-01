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
#include <QJsonDocument>
#include <QJsonObject>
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

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <ranges>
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
    wl_subcompositor* subcompositor = nullptr;
    xdg_wm_base* wmBase = nullptr;

    static void onGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* self = static_cast<ShmClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<std::uint32_t>(ver, 4)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, wl_subcompositor_interface.name) == 0) {
            self->subcompositor =
                static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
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

    void disconnect() noexcept
    {
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
            wmBase = nullptr;
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
            subcompositor = nullptr;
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
    wl_subsurface* subsurface = nullptr;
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
        return show(client, comp, w, h, argb, windowGeometry);
    }

    /// Maps the surface as a part of @p parent, at its top left corner.
    bool createSubsurface(ShmClient& client, Compositor& comp, ShmWindow& parent, std::int32_t w, std::int32_t h,
                          std::uint32_t argb)
    {
        surface = wl_compositor_create_surface(client.compositor);
        subsurface = wl_subcompositor_get_subsurface(client.subcompositor, surface, parent.surface);
        wl_subsurface_set_desync(subsurface);
        const bool isShown = show(client, comp, w, h, argb);
        wl_surface_commit(parent.surface);
        client.pump(comp);
        return isShown;
    }

    bool show(ShmClient& client, Compositor& comp, std::int32_t w, std::int32_t h, std::uint32_t argb,
              const RectI& windowGeometry = RectI{})
    {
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

    void destroy() noexcept
    {
        if (subsurface) {
            wl_subsurface_destroy(subsurface);
            subsurface = nullptr;
        }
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

void assignMorphPack(MotionRuntime& motion, const QString& packId)
{
    for (const QString& path :
         {PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, PhosphorAnimation::ProfilePaths::WindowPlaceIn,
          PhosphorAnimation::ProfilePaths::WindowPlaceOut}) {
        assignPack(motion, path, packId);
    }
}

/// Square windows with a title bar of 24 and a border of @p border, without a shadow.
void setPlainServerStyle(Compositor& comp, int border)
{
    DecorationStyle style = comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 24;
    style.borderWidth = border;
    style.inactiveBorderWidth = border;
    style.activeBorderColor = {0.0f, 1.0f, 1.0f, 1.0f};
    style.inactiveBorderColor = style.activeBorderColor;
    style.shadowEnabled = false;
    comp.setDecorationStyle(style);
    comp.setDecorationMode(DecorationMode::ServerSide);
}

void enableAnimations(Compositor& comp, std::uint32_t windowMs, std::uint32_t layoutMs)
{
    EffectsConfig cfg = comp.effectsConfig();
    cfg.animationsEnabled = true;
    cfg.windowAnimMs = windowMs;
    cfg.layoutTransitionMs = layoutMs;
    comp.setEffectsConfig(cfg);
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

    /// The output after a frame.
    QImage picture()
    {
        QImage image;
        return renderer.renderFrame(comp, ++frameMs, true) != 0 && renderer.captureOutput(comp, out, image) ? image
                                                                                                            : QImage();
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
            assignMorphPack(motion, pack);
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

/// The largest difference of a pixel between the two pictures, with its place, when it is more than @p tolerance.
[[nodiscard]] QByteArray exactDifference(const QImage& now, const QImage& rest, int tolerance)
{
    if (now.isNull() || now.size() != rest.size()) {
        return QByteArrayLiteral("no picture");
    }
    int worst = tolerance;
    QByteArray result;
    for (int y = 0; y < now.height(); ++y) {
        for (int x = 0; x < now.width(); ++x) {
            const QColor a = now.pixelColor(x, y);
            const QColor b = rest.pixelColor(x, y);
            const int off =
                std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()), std::abs(a.blue() - b.blue())});
            if (off > worst) {
                worst = off;
                result = QByteArray::number(x) + ", " + QByteArray::number(y) + ": " + describe(a, b);
            }
        }
    }
    return result;
}

/// The first pixel of @p now that is not between the pixels around it in @p rest. An edge can move by less than one
/// pixel. Empty when the pictures are the same.
[[nodiscard]] QByteArray differenceBetween(const QImage& now, const QImage& rest, int tolerance,
                                           const QRect& area = QRect())
{
    if (now.isNull() || now.size() != rest.size()) {
        return QByteArrayLiteral("no picture");
    }
    const QRect inside = now.rect().adjusted(1, 1, -1, -1);
    const QRect part = area.isNull() ? inside : area.intersected(inside);
    for (int y = part.top(); y <= part.bottom(); ++y) {
        for (int x = part.left(); x <= part.right(); ++x) {
            const QColor seen = now.pixelColor(x, y);
            for (const auto channel : {&QColor::red, &QColor::green, &QColor::blue}) {
                int low = 255;
                int high = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int value = (rest.pixelColor(x + dx, y + dy).*channel)();
                        low = std::min(low, value);
                        high = std::max(high, value);
                    }
                }
                const int value = (seen.*channel)();
                if (value < low - tolerance || value > high + tolerance) {
                    return QByteArray::number(x) + ", " + QByteArray::number(y) + ": "
                        + describe(seen, rest.pixelColor(x, y));
                }
            }
        }
    }
    return {};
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
        // A chain of packs, or the decoration of the compositor: with a shadow, without one, and only a title bar.
        QTest::addColumn<QString>("look");
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        QTest::addColumn<int>("atMs"); // How far the animation is, of 1000 ms
        for (const bool hdr : {false, true}) {
            for (const char* const look : {"chain", "style", "flat style", "title bar"}) {
                const auto add = [&](const char* event, const char* pack, int atMs) {
                    QTest::addRow("%s with %s at %d, %s, %s", event, pack, atMs, look, hdr ? "HDR" : "SDR")
                        << hdr << QString::fromLatin1(look) << QString::fromLatin1(event) << QString::fromLatin1(pack)
                        << atMs;
                };
                add("focus", "fade", 998);
                add("open", "fade", 998);
                add("open", "bounce", 998);
                add("open", "none", 998);
                add("open", "genie", 998);
                add("open", "phosphor-siphon", 998);
                add("restore", "genie", 998);
                add("restore", "phosphor-siphon", 998);
                add("minimize", "genie", 0);
                add("minimize", "phosphor-siphon", 0);
                add("move", "wobble", 16);
                add("close", "fade", 0);
                add("close", "bounce", 0);
                add("tab", "tab-fade", 10);
                add("tab", "tab-fade", 998);
                add("tab", "none", 998);
                add("morph", "window-morph", 2);
                add("morph", "window-morph", 300);
                add("morph", "window-morph", 998);
                add("morph", "stretch", 2);
                add("morph", "stretch", 998);
                add("morph", "none", 300);
            }
        }
    }

    void aDecorationStaysInAnAnimation()
    {
        QFETCH(const bool, hdr);
        QFETCH(const QString, look);
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        QFETCH(const int, atMs);
        const bool isStyle = look != QLatin1StringView("chain");
        const int border = look == QLatin1StringView("title bar") ? 0 : 4;
        const bool hasHalo = !isStyle || look == QLatin1StringView("style");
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
            style.borderWidth = border;
            style.inactiveBorderWidth = border;
            style.activeBorderColor = {0.0f, 1.0f, 1.0f, 1.0f};
            style.inactiveBorderColor = style.activeBorderColor;
            style.activeTitleColor = {0.5f, 0.2f, 0.6f, 1.0f};
            style.inactiveTitleColor = style.activeTitleColor;
            style.shadowEnabled = hasHalo;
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
        const bool isMorph = event == QLatin1StringView("morph");
        // The left border, the glow or the shadow beside it, the window, the title bar or the top border, and the top.
        std::vector<QPoint> points{
            QPoint(isStyle ? 59 : 62, 95), QPoint(isStyle ? 54 : 58, 95), QPoint(120, 95),
            QPoint(90, isStyle ? 50 : 62), QPoint(90, isStyle ? 37 : 61), QPoint(90, isStyle ? 34 : 57)};
        // The window-morph pack shows the bottom of the new window at the end.
        if (!isMorph || atMs == 998 || (atMs == 2 && pack != QLatin1StringView("window-morph"))) {
            // The bottom border, and what is below it.
            const int bottom = isMorph && atMs > 300 ? 150 : 130;
            points.emplace_back(90, isStyle ? bottom + 2 : bottom - 3);
            points.emplace_back(90, isStyle ? bottom + 6 : bottom + 2);
        }
        const auto colorsAt = [&] {
            std::vector<QColor> result(points.size());
            QImage image;
            if (scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0
                && scene.renderer.captureOutput(comp, scene.out, image)) {
                std::ranges::transform(points, result.begin(), [&](const QPoint& at) {
                    return image.pixelColor(at);
                });
            }
            return result;
        };
        std::vector<QColor> before = colorsAt();
        if (event == QLatin1StringView("focus")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowFocus, pack);
            scene.controller.syncCompositorFlags();
            comp.focusView(view);
            advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
        } else if (event == QLatin1StringView("open")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, pack);
            comp.startViewTransform2D(view, 0.5f, 0.5f, 0.0f, 1000);
            advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
        } else if (event == QLatin1StringView("move")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMove, pack);
            scene.controller.syncCompositorFlags();
            comp.beginHeldMove(view, 120, 90);
            advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
            QVERIFY(comp.activeHeldMoveForView(view) != nullptr);
        } else if (event == QLatin1StringView("minimize")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, pack);
            QVERIFY(comp.setViewMinimized(view, true));
        } else if (event == QLatin1StringView("restore")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, pack);
            QVERIFY(comp.setViewMinimized(view, true));
            QVERIFY(comp.setViewMinimized(view, false));
            advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
            QVERIFY(comp.activeTransform2DForView(view) != nullptr);
        } else if (event == QLatin1StringView("close")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, pack);
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        } else if (isTab) {
            const TabGroupId group = comp.createTabGroup(views[0]);
            QVERIFY(group.isValid() && comp.addViewToTabGroup(group, view) && comp.activateTabInGroup(group, views[0]));
            comp.focusView(views[0]);
            before = colorsAt();
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, pack);
            QVERIFY(comp.activateTabInGroup(group, view));
            advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
            // Only a pack shows a switch.
            QCOMPARE(comp.activeTabSwitchForView(view) != nullptr, pack != QLatin1StringView("none"));
        } else {
            assignMorphPack(scene.motion, pack);
            RectI taller = place;
            taller.height += 20;
            QVERIFY(comp.setViewGeometry(view, taller, false));
            advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
            QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const std::vector<QColor> now = colorsAt();
        QCOMPARE(scene.controller.augmentedDrawCount() > drawsBefore, hasPack);
        if (event == QLatin1StringView("move")) {
            comp.endHeldMove(view);
        }
        for (int i = 0; i < 40; ++i) {
            advanceSim(comp, scene.simNs, 100);
        }
        QVERIFY(!comp.activeTransform2DForView(view) && !comp.activeHeldMoveForView(view)
                && !comp.activeTabSwitchForView(view) && !comp.activeLayoutCrossfadeForView(view));
        // The start of an animation looks as the window did before, and the rest looks as it does afterwards.
        const std::vector<QColor> rest = atMs < 16 ? before : colorsAt();
        // Beside the window, the glow or the shadow must be visible. Else the point tests nothing.
        const QColor bare = scene.pixel(scene.out, 2, 2);
        QCOMPARE(isSameColor(rest[1], bare, hdr ? 5 : 8), !hasHalo);
        QVERIFY2(!isSameColor(rest[3], rest[2], 20), describe(rest[3], rest[2]).constData());
        for (std::size_t i = 0; i < points.size(); ++i) {
            const QByteArray text = QByteArray::number(points[i].x()) + ", " + QByteArray::number(points[i].y()) + ": "
                + describe(now[i], rest[i]);
            QVERIFY2(isSameColor(now[i], rest[i], hdr ? 2 : 4), text.constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The new window has a shadow, and the old one had none, as when the user restores a maximized window.
    void theOldWindowDoesNotSmearIntoTheShadowOfTheNewOne()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("stretch")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        DecorationStyle style = comp.decorationStyle();
        style.enabled = true;
        style.titleBarHeight = 24;
        style.borderWidth = 0;
        style.inactiveBorderWidth = 0;
        style.shadowEnabled = false;
        comp.setDecorationStyle(style);
        comp.setDecorationMode(DecorationMode::ServerSide);
        (void)decorations.requestBakePack(QStringLiteral("shadow"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 120, 70, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{60, 60, 120, 70}, false, true, true));
        const QColor bare = scene.shown(54, 95);

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        for (const QString& path :
             {PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, PhosphorAnimation::ProfilePaths::WindowPlaceIn,
              PhosphorAnimation::ProfilePaths::WindowPlaceOut}) {
            assignPack(scene.motion, path, QStringLiteral("stretch"));
        }
        QVERIFY(comp.setViewGeometry(view, RectI{60, 60, 120, 90}, false));
        style.shadowEnabled = true;
        comp.setDecorationStyle(style);
        advanceSim(comp, scene.simNs, 2);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(54, 95);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        // The window is dark. The shadow of the new window comes in slowly.
        QVERIFY2(isSameColor(now, bare, 12), describe(now, bare).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aWindowThatGetsWiderStaysInsideItsNewFrame_data()
    {
        QTest::addColumn<int>("border");
        QTest::newRow("border") << 4;
        QTest::newRow("only a title bar") << 0;
    }

    /// The client never draws the new size, so the pack gets its content stretched.
    void aWindowThatGetsWiderStaysInsideItsNewFrame()
    {
        QFETCH(const int, border);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("stretch")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, border);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 80, 70, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{20, 60, 80, 70}, false, true, true));
        const QColor bare = scene.shown(150, 95);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignMorphPack(scene.motion, QStringLiteral("stretch"));
        QVERIFY(comp.setViewGeometry(view, RectI{20, 60, 120, 70}, false));
        advanceSim(comp, scene.simNs, 600);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        QVERIFY(scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QImage image;
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, image));
        for (const int y : {45, 95}) {
            QVERIFY(!isSameColor(image.pixelColor(60, y), bare, 20));
            for (int x = 140 + border + 2; x < image.width(); ++x) {
                QVERIFY2(isSameColor(image.pixelColor(x, y), bare, 4),
                         (QByteArray::number(x) + ", " + QByteArray::number(y) + ": "
                          + describe(image.pixelColor(x, y), bare))
                             .constData());
            }
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aLateClientStaysInsideItsFrameInAnAnimation_data()
    {
        QTest::addColumn<bool>("decorated");
        QTest::addColumn<QString>("event");
        for (const bool decorated : {false, true}) {
            for (const char* const event : {"rest", "open", "close"}) {
                QTest::addRow("%s, %s", event, decorated ? "decorated" : "subsurface")
                    << decorated << QString::fromLatin1(event);
            }
        }
    }

    /// The client is larger than its frame, and the compositor crops it until the client draws the new size.
    void aLateClientStaysInsideItsFrameInAnAnimation()
    {
        QFETCH(const bool, decorated);
        QFETCH(const QString, event);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        ShmWindow child;
        const auto cleanup = qScopeGuard([&] {
            child.destroy();
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        // A border pack cuts off all that is outside the border, so only a window without one can show too much.
        setPlainServerStyle(comp, 0);
        DecorationStyle style = comp.decorationStyle();
        // The picture of the window has room for the shadow, where too much content would show.
        style.shadowEnabled = true;
        style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
        comp.setDecorationStyle(style);
        (void)decorations.requestBakePack(QStringLiteral("shadow"));
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 150, 100, 0xFF102040u));
        QVERIFY(child.createSubsurface(scene.client, comp, win, 40, 30, 0xFFE02020u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, decorated);
        comp.applyTransactionViewGeometry(view, RectI{30, 50, 90, 60}, /*cropLateClient=*/true, 1);
        QVERIFY(comp.views().hot(view)->croppedLateClient);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        if (event == QLatin1StringView("open")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("fade"));
            comp.startViewTransform2D(view, 0.5f, 0.5f, 0.0f, 1000);
            advanceSim(comp, scene.simNs, 998);
        } else if (event == QLatin1StringView("close")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        }
        QVERIFY(scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0);
        QCOMPARE(scene.controller.augmentedDrawCount() > drawsBefore, event != QLatin1StringView("rest"));
        QImage image;
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, image));
        const QColor bare = image.pixelColor(2, 2);
        QVERIFY(isSameColor(image.pixelColor(40, 60), QColor(0xE0, 0x20, 0x20), 4));
        QVERIFY(isSameColor(image.pixelColor(115, 100), QColor(0x10, 0x20, 0x40), 4));
        const QColor content = image.pixelColor(115, 100);
        for (const QPoint at : {QPoint(122, 80), QPoint(140, 80), QPoint(80, 112), QPoint(80, 130), QPoint(140, 130)}) {
            QVERIFY2(decorated ? !isSameColor(image.pixelColor(at), content, 30)
                               : isSameColor(image.pixelColor(at), bare, 4),
                     (QByteArray::number(at.x()) + ", " + QByteArray::number(at.y()) + ": "
                      + describe(image.pixelColor(at), bare))
                         .constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aMorphThatReplacesAnotherOneStartsWhereThatOneIs_data()
    {
        QTest::addColumn<bool>("losesPack");
        QTest::newRow("with its pack") << false;
        QTest::newRow("its pack goes away") << true;
    }

    /// The client never draws the size of the first morph. The second one starts from what the first one shows.
    void aMorphThatReplacesAnotherOneStartsWhereThatOneIs()
    {
        QFETCH(const bool, losesPack);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("stretch")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 80, 50, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 50}, false, true, true));
        (void)scene.shown(0, 0);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignMorphPack(scene.motion, QStringLiteral("stretch"));
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 100}, false));
        advanceSim(comp, scene.simNs, 500);
        // The path glides to a new end. A change after the path, in the middle of the glide, starts a new morph.
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 90}, false));
        advanceSim(comp, scene.simNs, 300);
        advanceSim(comp, scene.simNs, 300);
        const LayoutCrossfadeState* const first = comp.activeLayoutCrossfadeForView(view);
        QVERIFY(first != nullptr && first->pathDone && first->gliding);
        const std::uint64_t firstStart = first->startTimeNs;
        QImage before;
        QVERIFY(scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0);
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, before));
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 100}, false));
        advanceSim(comp, scene.simNs, 2);
        if (losesPack) {
            assignMorphPack(scene.motion, QStringLiteral("none"));
            scene.controller.syncCompositorFlags();
        }
        QImage after;
        QVERIFY(scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0);
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, after));
        const LayoutCrossfadeState* const morph = comp.activeLayoutCrossfadeForView(view);
        QVERIFY(morph != nullptr && morph->startTimeNs != firstStart);
        QVERIFY2(morph->shownShareY < 0.95, QByteArray::number(morph->shownShareY).constData());
        // An edge can move by less than one pixel, so each row is between the rows around it in the picture before.
        for (int y = 1; y < before.height() - 1; ++y) {
            const QColor now = after.pixelColor(60, y);
            const std::array<QColor, 3> around{before.pixelColor(60, y - 1), before.pixelColor(60, y),
                                               before.pixelColor(60, y + 1)};
            for (const auto channel : {&QColor::red, &QColor::green, &QColor::blue}) {
                const auto [low, high] = std::ranges::minmax(around | std::views::transform([&](const QColor& color) {
                                                                 return (color.*channel)();
                                                             }));
                const int value = (now.*channel)();
                QVERIFY2(value >= low - 8 && value <= high + 8,
                         (QByteArray::number(y) + ": " + describe(now, around[1])).constData());
            }
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void anOpaqueRegionCountsInTheDecoratedPicture_data()
    {
        QTest::addColumn<bool>("isLate");
        QTest::newRow("before the first picture") << false;
        QTest::newRow("after it, without a new buffer") << true;
    }

    /// The client says that its surface is opaque, so the alpha in its buffer has no meaning.
    void anOpaqueRegionCountsInTheDecoratedPicture()
    {
        QFETCH(const bool, isLate);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 120, 70, 0x00C02020u));
        const auto makeOpaque = [&] {
            wl_region* const region = wl_compositor_create_region(scene.client.compositor);
            wl_region_add(region, 0, 0, 120, 70);
            wl_surface_set_opaque_region(win.surface, region);
            wl_region_destroy(region);
            wl_surface_commit(win.surface);
            scene.client.pump(comp);
        };
        if (!isLate) {
            makeOpaque();
        }
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{60, 60, 120, 70}, false, true, true));
        const QColor red(0xC0, 0x20, 0x20);
        const QColor rest = scene.shown(120, 95);
        QCOMPARE(isSameColor(rest, red, 4), !isLate);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("fade"));
        comp.startViewTransform2D(view, 0.5f, 0.5f, 0.0f, 1000);
        advanceSim(comp, scene.simNs, 998);
        if (isLate) {
            const QColor early = scene.shown(120, 95);
            QVERIFY2(!isSameColor(early, red, 40), describe(early, red).constData());
            makeOpaque();
        }
        const QColor now = scene.shown(120, 95);
        QVERIFY2(isSameColor(now, red, 4), describe(now, red).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aWindowThatIsMinimizedInItsFadeKeepsItsOpacity_data()
    {
        QTest::addColumn<bool>("isDecorated");
        QTest::newRow("plain") << false;
        QTest::newRow("decorated") << true;
    }

    void aWindowThatIsMinimizedInItsFadeKeepsItsOpacity()
    {
        QFETCH(const bool, isDecorated);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 120, 70, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, isDecorated);
        QVERIFY(comp.setViewGeometry(view, RectI{60, 60, 120, 70}, false, true, true));
        const QColor full = scene.shown(120, 95);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("none"));
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, QStringLiteral("fade"));
        comp.startViewTransform2D(view, 1.0f, 1.0f, 0.0f, 1000);
        advanceSim(comp, scene.simNs, 150);
        const QColor before = scene.shown(120, 95);
        QVERIFY2(!isSameColor(before, full, 20), describe(before, full).constData());
        QVERIFY(comp.setViewMinimized(view, true));
        const QColor after = scene.shown(120, 95);
        QVERIFY2(isSameColor(after, before, 4), describe(after, before).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The glass of a floating window shows a window that fades in behind it only as far as it has faded in.
    void glassShowsTheFadeOfTheWindowBehindIt()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade")}));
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
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        PhosphorSurfaceShaders::DecorationProfile glass;
        glass.chain = QStringList{QStringLiteral("blur")};
        tree.setOverride(QStringLiteral("window.floating"), glass);
        PhosphorSurfaceShaders::DecorationProfile framed;
        framed.chain = QStringList{QStringLiteral("border")};
        tree.setOverride(QStringLiteral("window.tiled"), framed);
        decorations.setDecorationTree(tree);
        (void)decorations.requestBakePack(QStringLiteral("blur"));
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(windows[0].createAndMap(scene.client, comp, 200, 120, 0xFF102040u));
        const ViewId behind = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 80, 60, 0x10101010u));
        const auto& ids = comp.views().ids();
        const ViewId front = ids[0] == behind ? ids[1] : ids[0];
        comp.setViewFloating(behind, false);
        comp.setViewFloating(front, true);
        QVERIFY(comp.setViewGeometry(behind, RectI{20, 20, 200, 120}, false, true, true));
        QVERIFY(comp.setViewGeometry(front, RectI{80, 50, 80, 60}, false, true, true));
        const auto settled = [&] {
            QColor color;
            for (int i = 0; i < 4; ++i) {
                color = scene.shown(120, 80);
            }
            return color;
        };
        const QColor full = settled();
        comp.scene().setEnabled(comp.views().hot(behind)->viewRootNode, false);
        const QColor bare = settled();
        QVERIFY2(!isSameColor(full, bare, 60), describe(full, bare).constData());
        comp.scene().setEnabled(comp.views().hot(behind)->viewRootNode, true);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("fade"));
        comp.startViewTransform2D(behind, 1.0f, 1.0f, 0.0f, 1000);
        advanceSim(comp, scene.simNs, 2);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor start = settled();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        QVERIFY2(isSameColor(start, bare, 12), describe(start, bare).constData());
        advanceSim(comp, scene.simNs, 996);
        const QColor end = settled();
        QVERIFY2(isSameColor(end, full, 4), describe(end, full).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void theMarginOfAWindowStaysInAnAnimation_data()
    {
        QTest::addColumn<bool>("isClientShadow");
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        for (const bool isClientShadow : {false, true}) {
            const auto add = [&](const char* event, const char* pack) {
                QTest::addRow("%s with %s, %s", event, pack, isClientShadow ? "shadow of the client" : "shadow")
                    << isClientShadow << QString::fromLatin1(event) << QString::fromLatin1(pack);
            };
            for (const char* const pack : {"genie", "phosphor-siphon", "fade"}) {
                add("minimize", pack);
                add("restore", pack);
                add("close", pack);
            }
            add("morph", "stretch");
            add("morph", "flow");
        }
    }

    /// The icon is far from the window, and the window has a wide margin. At the start and at the end of an animation,
    /// each pixel is where it is at rest.
    void theMarginOfAWindowStaysInAnAnimation()
    {
        QFETCH(const bool, isClientShadow);
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {pack}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        const RectI place{30, 40, 70, 30};
        if (isClientShadow) {
            // A shadow of a different size on each side.
            const RectI frame{9, 5, place.width, place.height};
            QVERIFY(win.createAndMap(scene.client, comp, 92, 52, 0xFF505050u, frame));
            QVERIFY(win.commitPainted(scene.client, comp, 92, 52, frame, [&](int x, int y) {
                return frame.contains(x, y) ? 0xFF8090A0u : 0xFF503020u;
            }));
        } else {
            setPlainServerStyle(comp, 4);
            DecorationStyle style = comp.decorationStyle();
            style.shadowEnabled = true;
            style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
            comp.setDecorationStyle(style);
            (void)decorations.requestBakePack(QStringLiteral("border"));
            (void)decorations.requestBakePack(QStringLiteral("shadow"));
            QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
            QVERIFY(win.createAndMap(scene.client, comp, place.width, place.height, 0xFF8090A0u));
        }
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, !isClientShadow);
        QVERIFY(comp.setViewGeometry(view, place, false, true, true));
        QVERIFY(comp.setViewIconGeometry(view, RectI{210, 150, 16, 8}));
        comp.focusView(ViewId{});
        (void)scene.picture();
        const QImage rest = scene.picture();
        enableAnimations(comp, 1000, 1000);
        if (event == QLatin1StringView("close")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, pack);
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        } else if (event == QLatin1StringView("morph")) {
            assignMorphPack(scene.motion, pack);
            QVERIFY(comp.setViewGeometry(view, RectI{place.x, place.y, place.width, place.height + 1}, false));
        } else {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, pack);
            QVERIFY(comp.setViewMinimized(view, true));
            if (event == QLatin1StringView("restore")) {
                QVERIFY(comp.setViewMinimized(view, false));
                advanceSim(comp, scene.simNs, 999);
                QVERIFY(comp.activeTransform2DForView(view) != nullptr);
            }
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QImage now = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        const QByteArray difference = differenceBetween(now, rest, 6);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aLateClientEndsAMorphWithoutAJump_data()
    {
        QTest::addColumn<int>("border");
        QTest::newRow("border") << 4;
        QTest::newRow("title bar") << 0;
    }

    /// No pack draws the morph, and the client never draws the new size. The decoration goes back with the content.
    void aLateClientEndsAMorphWithoutAJump()
    {
        QFETCH(const int, border);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, border);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 80, 50, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 50}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, QStringLiteral("none"));
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 110, 100}, false));
        advanceSim(comp, scene.simNs, 999);
        QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        const QImage now = scene.picture();
        for (int i = 0; i < 30; ++i) {
            advanceSim(comp, scene.simNs, 100);
        }
        QVERIFY(comp.activeLayoutCrossfadeForView(view) == nullptr);
        const QByteArray difference = differenceBetween(now, scene.picture(), 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The pack of a tab switch goes away while it runs, and the window changes its size. The client is late for it.
    void aMorphInATabSwitchStartsWhereTheWindowIs()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("stretch"), QStringLiteral("tab-fade")}));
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
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        for (ShmWindow& win : windows) {
            QVERIFY(win.createAndMap(scene.client, comp, 80, 50, 0xFF102040u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        for (const ViewId view : views) {
            comp.setViewServerDecorations(view, true);
            QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 50}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(views[0]);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[1]) && comp.activateTabInGroup(group, views[0]));
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        assignMorphPack(scene.motion, QStringLiteral("stretch"));
        QVERIFY(comp.activateTabInGroup(group, views[1]));
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("none"));
        scene.controller.syncCompositorFlags();
        const QImage before = scene.picture();
        QVERIFY(comp.setViewGeometry(views[1], RectI{30, 40, 80, 100}, false));
        QVERIFY(comp.activeTabSwitchForView(views[1]) != nullptr);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QImage now = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        const QByteArray difference = differenceBetween(now, before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
        // Without a pack nothing shows the old tab, so a switch does not take its picture.
        QVERIFY(comp.activateTabInGroup(group, views[0]));
        QVERIFY(comp.activeTabSwitchForView(views[0]) == nullptr);
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aNewWidthDoesNotMakeTheTitleBarJump_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<int>("width");
        for (const char* const pack : {"stretch", "window-morph"}) {
            QTest::addRow("%s, wider", pack) << QString::fromLatin1(pack) << 220;
            QTest::addRow("%s, narrower", pack) << QString::fromLatin1(pack) << 90;
        }
    }

    /// A window with a title bar gets a new width in the middle of a morph. The title bar glides there with the window.
    void aNewWidthDoesNotMakeTheTitleBarJump()
    {
        QFETCH(const QString, pack);
        QFETCH(const int, width);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {pack}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 80, 50, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{20, 40, 80, 50}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, pack);
        QVERIFY(comp.setViewGeometry(view, RectI{20, 40, 140, 50}, false));
        advanceSim(comp, scene.simNs, 300);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QImage before = scene.picture();
        QVERIFY(comp.setViewGeometry(view, RectI{20, 40, width, 50}, false));
        advanceSim(comp, scene.simNs, 0);
        QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        QCOMPARE(comp.activeLayoutCrossfadeForView(view)->toRect.width, width);
        const QImage after = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() >= drawsBefore + 2);
        const QByteArray difference = differenceBetween(after, before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aTabStartsWhereTheOldOneWas_data()
    {
        QTest::addColumn<double>("scale");
        QTest::addColumn<int>("oldHeight");
        QTest::addColumn<int>("newHeight");
        QTest::addColumn<bool>("oldHasTitleBar");
        QTest::addColumn<bool>("newHasTitleBar");
        for (const double scale : {1.0, 1.25}) {
            QTest::addRow("old tab is short, scale %.2f", scale) << scale << 50 << 100 << true << true;
            QTest::addRow("new tab is short, scale %.2f", scale) << scale << 100 << 50 << true << true;
            QTest::addRow("old tab has no title bar, scale %.2f", scale) << scale << 50 << 100 << false << true;
            QTest::addRow("new tab has no title bar, scale %.2f", scale) << scale << 100 << 50 << true << false;
        }
    }

    /// The two clients do not fill their place equally, or only one has a title bar. At the start of the switch the old
    /// window is where it was, at its size.
    void aTabStartsWhereTheOldOneWas()
    {
        QFETCH(const double, scale);
        QFETCH(const int, oldHeight);
        QFETCH(const int, newHeight);
        QFETCH(const bool, oldHasTitleBar);
        QFETCH(const bool, newHasTitleBar);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("tab-fade")}));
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
        QVERIFY(comp.setOutputScale(scene.out, scale));
        setPlainServerStyle(comp, 4);
        DecorationStyle style = comp.decorationStyle();
        style.shadowEnabled = true;
        style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
        comp.setDecorationStyle(style);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        (void)decorations.requestBakePack(QStringLiteral("shadow"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        QVERIFY(windows[0].createAndMap(scene.client, comp, 80, oldHeight, 0xFF102040u));
        const ViewId oldView = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 80, newHeight, 0xFF90A060u));
        const ViewId newView = comp.views().ids()[0] == oldView ? comp.views().ids()[1] : comp.views().ids()[0];
        comp.setViewServerDecorations(oldView, oldHasTitleBar);
        comp.setViewServerDecorations(newView, newHasTitleBar);
        for (const ViewId view : {oldView, newView}) {
            QVERIFY(comp.setViewGeometry(view, RectI{40, 50, 80, 100}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(oldView);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, newView) && comp.activateTabInGroup(group, oldView));
        (void)scene.picture();
        const QImage before = scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        QVERIFY(comp.activateTabInGroup(group, newView));
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QImage after = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        const QByteArray difference = exactDifference(after, before, 6);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aWindowWithoutAMarginKeepsItsOuterPixels_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<double>("scale");
        QTest::addColumn<bool>("isDecorated");
        QTest::addColumn<RectI>("to");
        for (const char* const pack : {"stretch", "flow", "fold", "ripple-snap", "phosphor-stream", "window-morph",
                                       "genie", "phosphor-siphon"}) {
            for (const double scale : {1.0, 1.25, 1.5}) {
                for (const bool isDecorated : {false, true}) {
                    // At 1.25, the window starts between two pixels. It ends there or on whole pixels.
                    for (const RectI& to : {RectI{101, 40, 72, 44}, RectI{100, 40, 72, 44}}) {
                        if (to.x == 100 && qstrcmp(pack, "window-morph") == 0 && scale != 1.0) {
                            // It shows only the new picture, which is a part of a pixel beside the old place.
                            continue;
                        }
                        QTest::addRow("%s, %s, scale %.2f, to %d", pack, isDecorated ? "border" : "plain", scale, to.x)
                            << QString::fromLatin1(pack) << scale << isDecorated << to;
                    }
                }
            }
        }
    }

    /// The picture of a window without a shadow has no margin. Its outer pixels stay at the start of an animation, also
    /// when its edges are at odd pixels or between two pixels.
    void aWindowWithoutAMarginKeepsItsOuterPixels()
    {
        QFETCH(const QString, pack);
        QFETCH(const double, scale);
        QFETCH(const bool, isDecorated);
        QFETCH(const RectI, to);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {pack}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        QVERIFY(comp.setOutputScale(scene.out, scale));
        if (isDecorated) {
            setPlainServerStyle(comp, scale == 1.5 ? 1 : 4);
            (void)decorations.requestBakePack(QStringLiteral("border"));
            QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        }
        QVERIFY(win.createAndMap(scene.client, comp, 72, 44, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, isDecorated);
        QVERIFY(comp.setViewGeometry(view, RectI{21, 40, 72, 44}, false, true, true));
        (void)scene.picture();
        const QImage before = scene.picture();
        enableAnimations(comp, 1000, 1000);
        if (pack == QLatin1StringView("genie") || pack == QLatin1StringView("phosphor-siphon")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, pack);
            QVERIFY(comp.setViewMinimized(view, true));
        } else {
            assignMorphPack(scene.motion, pack);
            QVERIFY(comp.setViewGeometry(view, to, false));
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QImage after = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        const QByteArray difference = exactDifference(after, before, 6);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The user picks a pack, and the next animation shows it. Nothing else asks for the pack before.
    void theFirstAnimationHasItsPack_data()
    {
        QTest::addColumn<bool>("isFromRule");
        QTest::newRow("profile tree") << false;
        QTest::newRow("window rule") << true;
    }

    void theFirstAnimationHasItsPack()
    {
        QFETCH(const bool, isFromRule);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {}));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 72, 44, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{20, 40, 72, 44}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        if (isFromRule) {
            AnimationPackController::ViewRuleOverrides rule;
            rule.eventOverrides[PhosphorAnimation::ProfilePaths::WindowMovement].effectId = QStringLiteral("stretch");
            scene.controller.setRulePacks({QStringLiteral("stretch")});
            scene.controller.setViewRuleOverrides(view, rule);
        } else {
            assignMorphPack(scene.motion, QStringLiteral("stretch"));
            scene.controller.syncCompositorFlags();
        }
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        const std::size_t baked = scene.renderer.shaderBaker().programCount();
        QVERIFY(comp.setViewGeometry(view, RectI{100, 40, 72, 44}, false));
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        (void)scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        // The animation did not have to ask for its pack.
        QCOMPARE(scene.renderer.shaderBaker().programCount(), baked);
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The registry finds a pack after the profile tree or a window rule named it.
    void aPackThatArrivesLaterIsBaked_data()
    {
        QTest::addColumn<bool>("isFromRule");
        QTest::newRow("profile tree") << false;
        QTest::newRow("window rule") << true;
    }

    void aPackThatArrivesLaterIsBaked()
    {
        QFETCH(const bool, isFromRule);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {}));
        const QString packId = QStringLiteral("late-stretch");
        if (isFromRule) {
            scene.controller.setRulePacks({packId});
        } else {
            assignMorphPack(scene.motion, packId);
            scene.controller.syncCompositorFlags();
        }
        const std::size_t before = scene.renderer.shaderBaker().programCount();
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QDir source(QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR "/stretch"));
        const QDir target(dir.filePath(packId));
        QVERIFY(target.mkpath(QStringLiteral(".")));
        for (const QString& name : source.entryList(QDir::Files)) {
            QVERIFY(QFile::copy(source.filePath(name), target.filePath(name)));
        }
        QFile metadata(target.filePath(QStringLiteral("metadata.json")));
        QVERIFY(metadata.setPermissions(QFile::ReadOwner | QFile::WriteOwner) && metadata.open(QIODevice::ReadOnly));
        QJsonObject json = QJsonDocument::fromJson(metadata.readAll()).object();
        metadata.close();
        json.insert(QLatin1String("id"), packId);
        QVERIFY(metadata.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QVERIFY(metadata.write(QJsonDocument(json).toJson()) > 0);
        metadata.close();
        scene.controller.addPackSearchPath(dir.path(), PhosphorFsLoader::LiveReload::Off);
        QVERIFY(scene.controller.registry().hasEffect(packId));
        QCOMPARE(scene.renderer.shaderBaker().programCount(), before + 1);
    }

    void aCanceledTabSwitchLeavesNothingBehind_data()
    {
        QTest::addColumn<bool>("isOldTabGone");
        QTest::newRow("the new tab has no animations") << false;
        QTest::newRow("the old tab closes") << true;
    }

    /// In the first case nothing else changes on the screen, so only the cancel can bring the window back. In the
    /// second case the close of the old tab damages its area too.
    void aCanceledTabSwitchLeavesNothingBehind()
    {
        QFETCH(const bool, isOldTabGone);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("tab-fade")}));
        Compositor& comp = scene.comp;
        std::array<ShmWindow, 2> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
        });
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        QVERIFY(windows[0].createAndMap(scene.client, comp, 72, 90, 0xFF102040u));
        const ViewId oldView = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 72, 44, 0xFF90A060u));
        const ViewId newView = comp.views().ids()[0] == oldView ? comp.views().ids()[1] : comp.views().ids()[0];
        for (const ViewId view : {oldView, newView}) {
            QVERIFY(comp.setViewGeometry(view, RectI{20, 40, 72, 44}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(newView);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, oldView) && comp.activateTabInGroup(group, newView));
        (void)scene.picture();
        const QImage rest = scene.picture();
        QVERIFY(comp.activateTabInGroup(group, oldView));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        QVERIFY(comp.activateTabInGroup(group, newView));
        advanceSim(comp, scene.simNs, 200);
        const QImage mixed = scene.picture();
        QVERIFY(!exactDifference(mixed, rest, 6).isEmpty());
        QCOMPARE(comp.activeTabSwitches().size(), std::size_t{1});
        const RectI oldCanvas = comp.activeTabSwitches().front().oldCanvas.roundedOut();
        const OutputDamageRing* const ring = comp.outputDamageRing(scene.out);
        QVERIFY(ring && ring->currentDamage().extents().intersected(oldCanvas) != oldCanvas);
        if (isOldTabGone) {
            windows[0].destroy();
            scene.client.pump(comp);
        } else {
            QVERIFY(comp.setViewAnimationsExcluded(newView, true));
        }
        QVERIFY(comp.activeTabSwitches().empty());
        QCOMPARE(ring->currentDamage().extents().intersected(oldCanvas), oldCanvas);
        QImage after;
        // No full repaint here: the frame draws only what the cancel damaged.
        QVERIFY(QTest::qWaitFor([&] {
            return scene.renderer.renderFrame(comp, ++scene.frameMs, false) != 0;
        }));
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, after));
        const QByteArray difference = exactDifference(after, rest, 6);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void twoSlidingTabsLeaveNoGap_data()
    {
        QTest::addColumn<double>("scale");
        QTest::addColumn<int>("border");
        QTest::addColumn<RectI>("place");
        for (const double scale : {1.0, 1.25, 1.5, 1.75}) {
            for (const int border : {0, 1, 3}) {
                // The edges of the two places are rounded in different directions.
                for (const RectI& place : {RectI{23, 41, 60, 44}, RectI{8, 40, 61, 45}}) {
                    QTest::addRow("scale %.2f, border %d, at %d", scale, border, place.x) << scale << border << place;
                }
            }
        }
    }

    void twoSlidingTabsLeaveNoGap()
    {
        QFETCH(const double, scale);
        QFETCH(const int, border);
        QFETCH(const RectI, place);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("tab-slide")}));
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
        QVERIFY(comp.setOutputScale(scene.out, scale));
        if (border > 0) {
            // The border has the color of the window and the title bar is empty, so a slide changes no pixel.
            setPlainServerStyle(comp, border);
            DecorationStyle style = comp.decorationStyle();
            style.titleBarHeight = 0;
            style.cornerRadii = {0, 0, 0, 0};
            style.activeBorderColor = {16.0f / 255.0f, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f};
            style.inactiveBorderColor = style.activeBorderColor;
            comp.setDecorationStyle(style);
            (void)decorations.requestBakePack(QStringLiteral("border"));
            QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        }
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        for (ShmWindow& win : windows) {
            QVERIFY(win.createAndMap(scene.client, comp, place.width, place.height, 0xFF102040u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        for (const ViewId view : views) {
            comp.setViewServerDecorations(view, border > 0);
            QVERIFY(comp.setViewGeometry(view, place, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(views[0]);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[1]) && comp.activateTabInGroup(group, views[0]));
        (void)scene.picture();
        const QImage before = scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-slide"));
        QVERIFY(comp.activateTabInGroup(group, views[1]));
        for (int i = 0; i < 12; ++i) {
            // Both tabs have the same color, so the place of the window looks as it does at rest.
            const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
            const QByteArray difference = exactDifference(scene.picture(), before, 6);
            QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
            QVERIFY2(difference.isEmpty(), difference.constData());
            advanceSim(comp, scene.simNs, 40);
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aWindowThatFadesInKeepsItsOpacityInAnotherAnimation_data()
    {
        QTest::addColumn<bool>("isDecorated");
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        for (const bool isDecorated : {false, true}) {
            for (const auto& [event, pack] :
                 {std::pair("morph", "stretch"), std::pair("move", "wobble"), std::pair("tab", "tab-fade")}) {
                QTest::addRow("%s, %s", event, isDecorated ? "decorated" : "plain")
                    << isDecorated << QString::fromLatin1(event) << QString::fromLatin1(pack);
            }
        }
    }

    /// The window is in the middle of its fade when a pack starts another animation. Its opacity does not jump.
    void aWindowThatFadesInKeepsItsOpacityInAnotherAnimation()
    {
        QFETCH(const bool, isDecorated);
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {pack}));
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
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        const bool isTab = event == QLatin1StringView("tab");
        for (std::size_t i = 0; i < (isTab ? 2u : 1u); ++i) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 120, 70, 0xFF102040u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        for (const ViewId view : views) {
            comp.setViewServerDecorations(view, isDecorated);
            QVERIFY(comp.setViewGeometry(view, RectI{60, 50, 120, 70}, false, true, true));
        }
        const ViewId view = views[0];
        TabGroupId group;
        if (isTab) {
            group = comp.createTabGroup(view);
            QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[1]) && comp.activateTabInGroup(group, view));
        }
        const QColor full = scene.shown(120, 85);
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("none"));
        comp.startViewTransform2D(view, 1.0f, 1.0f, 0.0f, 1000);
        advanceSim(comp, scene.simNs, 150);
        const QColor before = scene.shown(120, 85);
        QVERIFY2(!isSameColor(before, full, 20), describe(before, full).constData());
        if (isTab) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, pack);
            QVERIFY(comp.activateTabInGroup(group, views[1]));
        } else if (event == QLatin1StringView("move")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMove, pack);
            scene.controller.syncCompositorFlags();
            comp.beginHeldMove(view, 120, 85);
        } else {
            assignMorphPack(scene.motion, pack);
            QVERIFY(comp.setViewGeometry(view, RectI{60, 50, 120, 80}, false));
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(120, 85);
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        QVERIFY2(isSameColor(now, before, 5), describe(now, before).constData());
        if (event == QLatin1StringView("move")) {
            comp.endHeldMove(view);
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void glassShowsAScaledWindowAtItsSize_data()
    {
        QTest::addColumn<bool>("isMorph");
        QTest::newRow("open") << false;
        QTest::newRow("size change of a late client") << true;
    }

    /// The glass shows a window in a pack where the animation without a pack shows it.
    void glassShowsAScaledWindowAtItsSize()
    {
        QFETCH(const bool, isMorph);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade"), QStringLiteral("stretch")}));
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
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        PhosphorSurfaceShaders::DecorationProfile glass;
        glass.chain = QStringList{QStringLiteral("blur")};
        glass.parameters =
            QVariantMap{{QStringLiteral("blur"),
                         QVariantMap{{QStringLiteral("blurRadius"), 2}, {QStringLiteral("noiseStrength"), 0.0}}}};
        tree.setOverride(QStringLiteral("window.floating"), glass);
        PhosphorSurfaceShaders::DecorationProfile framed;
        // Only a margin. A border keeps its width without a pack, and a pack scales it with the picture.
        framed.chain = QStringList{QStringLiteral("glow")};
        framed.parameters = QVariantMap{{QStringLiteral("glow"), QVariantMap{{QStringLiteral("glowStrength"), 0.0}}}};
        tree.setOverride(QStringLiteral("window.tiled"), framed);
        decorations.setDecorationTree(tree);
        for (const char* const id : {"blur", "glow"}) {
            (void)decorations.requestBakePack(QString::fromLatin1(id));
        }
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(windows[0].createAndMap(scene.client, comp, 120, 50, 0xFF102040u));
        const ViewId behind = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 220, 140, 0x10101010u));
        const auto& ids = comp.views().ids();
        const ViewId front = ids[0] == behind ? ids[1] : ids[0];
        comp.setViewFloating(behind, false);
        comp.setViewFloating(front, true);
        QVERIFY(comp.setViewGeometry(behind, RectI{50, 30, 120, 50}, false, true, true));
        QVERIFY(comp.setViewGeometry(front, RectI{10, 10, 220, 140}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        const auto assign = [&](bool hasPack) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen,
                       hasPack ? QStringLiteral("fade") : QStringLiteral("none"));
            assignMorphPack(scene.motion, hasPack ? QStringLiteral("stretch") : QStringLiteral("none"));
            scene.controller.syncCompositorFlags();
        };
        assign(true);
        if (isMorph) {
            QVERIFY(comp.setViewGeometry(behind, RectI{50, 30, 120, 100}, false));
            advanceSim(comp, scene.simNs, 999);
        } else {
            comp.startViewTransform2D(behind, 0.3f, 0.3f, 1.0f, 1000);
            advanceSim(comp, scene.simNs, 1);
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        (void)scene.picture();
        const QImage withPack = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        assign(false);
        (void)scene.picture();
        const QImage without = scene.picture();
        const QByteArray difference = differenceBetween(withPack, without, 16, QRect(20, 20, 200, 120));
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aTranslucentMorphKeepsItsOpacityWithoutItsPack_data()
    {
        QTest::addColumn<bool>("isDecorated");
        QTest::newRow("plain") << false;
        QTest::newRow("decorated") << true;
    }

    /// The user takes the pack away in the middle of a morph. The compositor goes on with it.
    void aTranslucentMorphKeepsItsOpacityWithoutItsPack()
    {
        QFETCH(const bool, isDecorated);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("stretch")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 120, 70, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, isDecorated);
        QVERIFY(comp.setViewGeometry(view, RectI{60, 50, 120, 70}, false, true, true));
        QVERIFY(comp.setViewOpacity(view, 0.5f));
        QColor rest;
        for (int i = 0; i < 4; ++i) {
            rest = scene.shown(120, 85);
        }
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignMorphPack(scene.motion, QStringLiteral("stretch"));
        QVERIFY(comp.setViewGeometry(view, RectI{60, 50, 120, 90}, false));
        advanceSim(comp, scene.simNs, 10);
        std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor withPack = scene.shown(120, 85);
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        QVERIFY2(isSameColor(withPack, rest, 4), describe(withPack, rest).constData());
        assignMorphPack(scene.motion, QStringLiteral("none"));
        scene.controller.syncCompositorFlags();
        drawsBefore = scene.controller.augmentedDrawCount();
        const QColor without = scene.shown(120, 85);
        QCOMPARE(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        QVERIFY2(isSameColor(without, rest, 5), describe(without, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// A morph without a pack runs, and the pack of an open draws the window. It shows the client at its own size.
    void anOpenPackDoesNotStretchTheWindowOfAMorph()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        setPlainServerStyle(comp, 4);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 80, 50, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        comp.setViewServerDecorations(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 50}, false, true, true));
        (void)scene.shown(0, 0);
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 4000;
        comp.setEffectsConfig(cfg);
        assignMorphPack(scene.motion, QStringLiteral("none"));
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("fade"));
        QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 80, 100}, false));
        comp.startViewTransform2D(view, 1.0f, 1.0f, 0.0f, 1000);
        advanceSim(comp, scene.simNs, 998);
        QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr && comp.activeTransform2DForView(view) != nullptr);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        QVERIFY(scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0);
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        QImage now;
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, now));
        for (int i = 0; i < 60; ++i) {
            advanceSim(comp, scene.simNs, 100);
        }
        QVERIFY(!comp.activeLayoutCrossfadeForView(view) && !comp.activeTransform2DForView(view));
        QVERIFY(scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0);
        QImage rest;
        QVERIFY(scene.renderer.captureOutput(comp, scene.out, rest));
        for (const int y : {60, 84, 96, 120}) {
            const QColor seen = now.pixelColor(70, y);
            QVERIFY2(isSameColor(seen, rest.pixelColor(70, y), 4),
                     (QByteArray::number(y) + ": " + describe(seen, rest.pixelColor(70, y))).constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aPackStartsAtTheSamePixels_data()
    {
        QTest::addColumn<double>("scale");
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        for (const double scale : {1.0, 1.25}) {
            const auto add = [&](const char* event, const char* pack) {
                QTest::addRow("%s at scale %.2f", event, scale)
                    << scale << QString::fromLatin1(event) << QString::fromLatin1(pack);
            };
            add("close", "fade");
            add("minimize", "fade");
            add("tab", "tab-fade");
            add("morph", "stretch");
        }
    }

    /// Each pixel stays as it is at the start of an animation, also when an edge of the window is between two pixels.
    void aPackStartsAtTheSamePixels()
    {
        QFETCH(const double, scale);
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {pack}));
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
        QVERIFY(comp.setOutputScale(scene.out, scale));
        setPlainServerStyle(comp, 4);
        DecorationStyle style = comp.decorationStyle();
        style.shadowEnabled = true;
        style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
        comp.setDecorationStyle(style);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        (void)decorations.requestBakePack(QStringLiteral("shadow"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        const bool isTab = event == QLatin1StringView("tab");
        for (std::size_t i = 0; i < (isTab ? 2u : 1u); ++i) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 91, 47, 0xFF8090A0u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        for (const ViewId view : views) {
            comp.setViewServerDecorations(view, true);
            QVERIFY(comp.setViewGeometry(view, RectI{43, 47, 91, 47}, false, true, true));
        }
        const ViewId view = views.back();
        TabGroupId group;
        if (isTab) {
            group = comp.createTabGroup(views[0]);
            QVERIFY(group.isValid() && comp.addViewToTabGroup(group, view) && comp.activateTabInGroup(group, views[0]));
        }
        const auto picture = [&] {
            QImage image;
            return scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0
                    && scene.renderer.captureOutput(comp, scene.out, image)
                ? image
                : QImage();
        };
        (void)picture();
        const QImage before = picture();
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        if (event == QLatin1StringView("close")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, pack);
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        } else if (event == QLatin1StringView("minimize")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, pack);
            QVERIFY(comp.setViewMinimized(view, true));
        } else if (isTab) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, pack);
            QVERIFY(comp.activateTabInGroup(group, view));
        } else {
            assignMorphPack(scene.motion, pack);
            QVERIFY(comp.setViewGeometry(view, RectI{43, 47, 91, 48}, false));
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QImage after = picture();
        QVERIFY(scene.controller.augmentedDrawCount() > drawsBefore);
        QVERIFY(!before.isNull() && before.size() == after.size());
        int worst = 0;
        QPoint worstAt;
        for (int y = 0; y < before.height(); ++y) {
            for (int x = 0; x < before.width(); ++x) {
                const QColor a = before.pixelColor(x, y);
                const QColor b = after.pixelColor(x, y);
                const int off = std::max(
                    {std::abs(a.red() - b.red()), std::abs(a.green() - b.green()), std::abs(a.blue() - b.blue())});
                if (off > worst) {
                    worst = off;
                    worstAt = QPoint(x, y);
                }
            }
        }
        QVERIFY2(worst <= 6,
                 (QByteArray::number(worstAt.x()) + ", " + QByteArray::number(worstAt.y()) + ": "
                  + describe(after.pixelColor(worstAt), before.pixelColor(worstAt)))
                     .constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aTranslucentWindowKeepsItsOpacityInAnAnimation_data()
    {
        QTest::addColumn<bool>("isDecorated");
        QTest::addColumn<QString>("event");
        QTest::addColumn<QString>("pack");
        for (const bool isDecorated : {false, true}) {
            const auto add = [&](const char* event, const char* pack) {
                QTest::addRow("%s with %s, %s", event, pack, isDecorated ? "decorated" : "plain")
                    << isDecorated << QString::fromLatin1(event) << QString::fromLatin1(pack);
            };
            add("close", "fade");
            add("minimize", "fade");
            add("tab", "tab-fade");
            add("morph", "stretch");
            add("morph", "none");
        }
    }

    /// The window has an opacity of 0.5, and an animation starts. The window must not change at its start.
    void aTranslucentWindowKeepsItsOpacityInAnAnimation()
    {
        QFETCH(const bool, isDecorated);
        QFETCH(const QString, event);
        QFETCH(const QString, pack);
        const bool hasPack = pack != QLatin1StringView("none");
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, hasPack ? QStringList{pack} : QStringList{}));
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
        if (isDecorated) {
            PhosphorSurfaceShaders::DecorationProfile profile;
            profile.chain = QStringList{QStringLiteral("border"), QStringLiteral("glow")};
            PhosphorSurfaceShaders::DecorationProfileTree tree;
            tree.setOverride(QStringLiteral("window"), profile);
            decorations.setDecorationTree(tree);
            (void)decorations.requestBakePack(QStringLiteral("border"));
            (void)decorations.requestBakePack(QStringLiteral("glow"));
        }
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        const bool isTab = event == QLatin1StringView("tab");
        const RectI place{60, 40, 120, 70};
        for (std::size_t i = 0; i < (isTab ? 2u : 1u); ++i) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 120, 70, 0xFF102040u));
        }
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        for (const ViewId view : views) {
            QVERIFY(comp.setViewGeometry(view, place, false, true, true));
            QVERIFY(comp.setViewOpacity(view, 0.5f));
        }
        const ViewId view = views.back();
        TabGroupId group;
        if (isTab) {
            group = comp.createTabGroup(views[0]);
            QVERIFY(group.isValid() && comp.addViewToTabGroup(group, view) && comp.activateTabInGroup(group, views[0]));
        }
        // The saved picture of the chain is ready after some frames.
        QColor rest;
        for (int i = 0; i < 4; ++i) {
            rest = scene.shown(120, 75);
        }
        const QColor bare = scene.pixel(scene.out, 5, 5);
        QVERIFY2(!isSameColor(rest, bare, 40), describe(rest, bare).constData());

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        if (event == QLatin1StringView("close")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, pack);
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        } else if (event == QLatin1StringView("minimize")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, pack);
            QVERIFY(comp.setViewMinimized(view, true));
        } else if (isTab) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, pack);
            QVERIFY(comp.activateTabInGroup(group, view));
            QVERIFY(comp.activeTabSwitchForView(view) != nullptr);
        } else {
            assignMorphPack(scene.motion, pack);
            RectI taller = place;
            taller.height += 20;
            QVERIFY(comp.setViewGeometry(view, taller, false));
            QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        }
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(120, 75);
        QCOMPARE(scene.controller.augmentedDrawCount() > drawsBefore, hasPack);
        QVERIFY2(isSameColor(now, rest, 4), describe(now, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aSubsurfaceStaysInAnAnimation_data()
    {
        QTest::addColumn<bool>("isFocus");
        QTest::newRow("open") << false;
        // Only the pack changes the window here. An open also has the fade of the compositor.
        QTest::newRow("focus") << true;
    }

    void aSubsurfaceStaysInAnAnimation()
    {
        QFETCH(const bool, isFocus);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        ShmWindow child;
        const auto cleanup = qScopeGuard([&] {
            child.destroy();
            win.destroy();
            decorations.detach();
        });
        decorations.attach(comp, scene.renderer);
        QVERIFY(win.createAndMap(scene.client, comp, 120, 70, 0xFF8090A0u));
        QVERIFY(child.createSubsurface(scene.client, comp, win, 40, 30, 0xFFE02020u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{60, 40, 120, 70}, false, true, true));
        const QColor rest = scene.shown(75, 55);
        QVERIFY2(rest.red() > 180 && rest.green() < 90, describe(rest, rest).constData());

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        comp.setEffectsConfig(cfg);
        if (isFocus) {
            comp.focusView(ViewId{});
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowFocus, QStringLiteral("fade"));
            scene.controller.syncCompositorFlags();
            comp.focusView(view);
        } else {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, QStringLiteral("fade"));
            comp.startViewTransform2D(view, 0.5f, 0.5f, 0.0f, 1000);
        }
        advanceSim(comp, scene.simNs, 2);
        // The subsurface comes in with the window, and not before it.
        const QColor first = scene.shown(75, 55);
        const QColor bare = scene.shown(5, 5);
        QVERIFY2(isSameColor(first, bare, 12), describe(first, bare).constData());
        advanceSim(comp, scene.simNs, 996);
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        const QColor now = scene.shown(75, 55);
        QCOMPARE_GT(scene.controller.augmentedDrawCount(), drawsBefore);
        QVERIFY2(isSameColor(now, rest, 4), describe(now, rest).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// A morph without a pack gives the chain another size in each frame, and the window goes away in the middle of it.
    void aDecoratedMorphLeavesNothingBehind_data()
    {
        QTest::addColumn<int>("frames");
        // The picture is still near the old place of the window, where nothing else causes a repaint.
        QTest::newRow("closed early") << 3;
        QTest::newRow("closed late") << 30;
    }

    void aDecoratedMorphLeavesNothingBehind()
    {
        QFETCH(const int, frames);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        PhosphorSurfaceShaders::DecorationProfile profile;
        profile.chain = QStringList{QStringLiteral("border"), QStringLiteral("glow")};
        profile.parameters = QVariantMap{{QStringLiteral("glow"), QVariantMap{{QStringLiteral("glowStrength"), 2.0}}}};
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window"), profile);
        decorations.setDecorationTree(tree);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        (void)decorations.requestBakePack(QStringLiteral("glow"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 60, 40, 0xFF8090A0u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{20, 20, 60, 40}, false, true, true));
        for (int i = 0; i < 4; ++i) {
            (void)scene.renderer.renderFrame(comp, ++scene.frameMs, false);
        }
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 0;
        cfg.layoutTransitionMs = 1000;
        comp.setEffectsConfig(cfg);
        assignMorphPack(scene.motion, QStringLiteral("none"));
        const std::uint64_t packDraws = scene.controller.augmentedDrawCount();
        QVERIFY(comp.setViewGeometry(view, RectI{60, 50, 140, 90}, false));
        QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);
        // The renderer puts a frame off while the GPU is busy with the ones before.
        const auto draw = [&] {
            return QTest::qWaitFor([&] {
                return scene.renderer.renderFrame(comp, ++scene.frameMs, false) != 0;
            });
        };
        for (int i = 0; i < frames; ++i) {
            advanceSim(comp, scene.simNs, 16);
            QVERIFY(draw());
        }
        // The targets of the last frame take the place of the ones before: the window, two packs, and the crossfade.
        QCOMPARE_LE(scene.renderer.renderTargetPool().size(), std::size_t{6});
        QCOMPARE(scene.controller.augmentedDrawCount(), packDraws);
        QVERIFY(comp.activeLayoutCrossfadeForView(view) != nullptr);

        win.destroy();
        scene.client.pump(comp);
        QVERIFY(comp.views().ids().empty());
        for (int i = 0; i < 6; ++i) {
            // Each buffer of the output comes up again, and none shows a part of the window.
            comp.damageGlobalRect(RectI{0, 0, 1, 1});
            QVERIFY(draw());
            QImage image;
            QVERIFY(scene.renderer.captureOutput(comp, scene.out, image));
            const QColor bare = image.pixelColor(2, 155);
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    QVERIFY2(isSameColor(image.pixelColor(x, y), bare, 2),
                             (QByteArray::number(x) + ", " + QByteArray::number(y) + " in frame "
                              + QByteArray::number(i) + ": " + describe(image.pixelColor(x, y), bare))
                                 .constData());
                }
            }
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
