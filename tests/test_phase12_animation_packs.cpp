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

#include "VulkanDmabuf.h"
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
#include "ext-background-effect-v1-client-protocol.h"
#endif
#include "xdg-shell-client-protocol.h"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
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
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    ext_background_effect_manager_v1* backgroundEffects = nullptr;
#endif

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
        } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
            self->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
                wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min<std::uint32_t>(ver, 3)));
        }
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        else if (std::strcmp(iface, ext_background_effect_manager_v1_interface.name) == 0) {
            self->backgroundEffects = static_cast<ext_background_effect_manager_v1*>(
                wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1));
        }
#endif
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
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (backgroundEffects) {
            ext_background_effect_manager_v1_destroy(backgroundEffects);
            backgroundEffects = nullptr;
        }
#endif
        if (dmabuf) {
            zwp_linux_dmabuf_v1_destroy(dmabuf);
            dmabuf = nullptr;
        }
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
    xdg_popup* popup = nullptr;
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

    /// Maps the surface as a popup of @p parent at @p at.
    bool createPopup(ShmClient& client, Compositor& comp, const ShmWindow& parent, const RectI& at, std::uint32_t argb)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        static constexpr xdg_surface_listener xsListener{&ShmWindow::onXdgConfigure};
        xdg_surface_add_listener(xdgSurface, &xsListener, this);
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.wmBase);
        xdg_positioner_set_size(positioner, at.width, at.height);
        xdg_positioner_set_anchor_rect(positioner, at.x, at.y, 1, 1);
        xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        popup = xdg_surface_get_popup(xdgSurface, parent.xdgSurface, positioner);
        xdg_positioner_destroy(positioner);
        wl_surface_commit(surface);
        client.pump(comp);
        return show(client, comp, at.width, at.height, argb);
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
        if (popup) {
            xdg_popup_destroy(popup);
            popup = nullptr;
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
    /// The output has the logical size kWidth x kHeight at each @p scale.
    bool init(bool hdr, const QStringList& packs, bool twoOutputs = false, double scale = 1.0)
    {
        const auto widthPx = static_cast<std::int32_t>(std::lround(kWidth * scale));
        const auto heightPx = static_cast<std::int32_t>(std::lround(kHeight * scale));
        OutputSpec spec = makeOutputSpec(widthPx, heightPx, scale);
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
            renderer.onOutputAdded(id, widthPx, heightPx);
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
        if (!motion.applyStripBatchDelta({out}, 60.0, /*verticalAxis=*/false, RectI{0, 0, kWidth, kHeight})) {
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

/// How the desktop moves while a window has an animation of its own.
enum class DesktopMove {
    None,
    Strip,
    ScrolledStrip, ///< The layout has the window at its new place already, and the strip starts at the old one.
    ParkedStrip, ///< The layout has the window out of view already, and the strip still shows it.
    ParkedTwice, ///< As ParkedStrip, and the strip scrolls on while the window is out of view.
    ReturningStrip, ///< The layout brings the window back into view before the strip stands still.
    Switch,
    Peek,
    Cube,
    Overview3D,
};

/// What is around the window of AnimatedWindow.
enum class WindowLook {
    Plain,
    Decorated, ///< With a title bar, a border and a shadow
    Chain, ///< With a pack that draws into the picture of the window
    Glass, ///< The client blurs what is behind a part of it.
    Chips, ///< With the chips of its tabs
    Frame, ///< With a title bar and a border that no pack draws, and dimmed without the focus
    Subsurface, ///< A part of the window is a subsurface.
    Popup, ///< With an open menu
    Pair, ///< A window that is farther away covers a part of it in the stack.
    GlassPair, ///< As Pair, and the farther window blurs what is behind it.
};

/// What else is different in a row of the test.
struct AnimationCase
{
    double scale = 1.0;
    RectI part{}; ///< The strip is in this part of the output (empty = all of it).
    std::uint64_t runsForMs = 60; ///< How long the animation runs before the desktop moves
    std::uint64_t movesForMs = 40;
};

/// The picture of a desktop with a window in the middle of an animation, and where it shows the desktop.
struct AnimatedDesktop
{
    QImage picture;
    QPoint shift; ///< Of the desktop in the picture
    QRect part; ///< The picture shows the window only in this part.
    QRectF face; ///< The place of the desktop in the picture, when it is a side of the cube or a card
    bool hasShaderOnMesh = false; ///< A shader draws the wobble. The input and the damage of the window follow it.
    QByteArray problem; ///< Why there is no picture
};

/// One window on a PackScene that starts @p animation, and a desktop that starts @p move while that animation runs.
struct AnimatedWindow
{
    PackScene scene;
    SurfaceDecorationController decorations;
    std::array<ShmWindow, 2> windows;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
    ext_background_effect_surface_v1* effect = nullptr;
#endif
    ViewId view;
    WorkspaceId other;
    ViewId farther; ///< The other window of a pair
    OverviewStripPlace stripPlace;
    RectI newCrop{PackScene::kWidth, 0, 90, PackScene::kHeight}; ///< Of a window that goes to the other output
    static constexpr RectI kFrame{60, 60, 90, 60};
    static constexpr RectI kFartherFrame{95, 85, 90, 60};

    ~AnimatedWindow()
    {
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (effect) {
            ext_background_effect_surface_v1_destroy(effect);
        }
#endif
        // A popup goes before its window.
        std::ranges::for_each(windows | std::views::reverse, &ShmWindow::destroy);
        decorations.detach();
    }

    static QString packOf(const QString& animation)
    {
        return animation == QLatin1StringView("pack open") ? QStringLiteral("dissolve")
            : animation == QLatin1StringView("pack morph") ? QStringLiteral("window-morph")
            : animation == QLatin1StringView("pack move")  ? QStringLiteral("wobble")
                                                           : QStringLiteral("none");
    }

    bool open(const QString& animation, WindowLook look, bool isFloating, bool isHdr, double scale)
    {
        const QString pack = packOf(animation);
        if (!scene.init(isHdr, pack == QLatin1StringView("none") ? QStringList{} : QStringList{pack},
                        /*twoOutputs=*/animation == QLatin1StringView("morph to an output"), scale)) {
            return false;
        }
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.3f, 0.35f, 0.4f, 1.0f});
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = look == WindowLook::Chips;
        indicator.style = TabIndicatorStyle::Chips;
        indicator.edge = TabIndicatorEdge::Left;
        comp.setTabIndicatorConfig(indicator);
        if (look == WindowLook::Frame) {
            setPlainServerStyle(comp, 4);
            WindowBehaviorConfig behavior = comp.windowBehaviorConfig();
            behavior.inactiveDimStrength = 0.5f;
            behavior.inactiveDimDurationMs = 0;
            comp.setWindowBehaviorConfig(behavior);
        } else if (look == WindowLook::Decorated) {
            setPlainServerStyle(comp, 4);
            DecorationStyle style = comp.decorationStyle();
            style.shadowEnabled = true;
            style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
            comp.setDecorationStyle(style);
            (void)decorations.requestBakePack(QStringLiteral("border"));
            (void)decorations.requestBakePack(QStringLiteral("shadow"));
        } else if (look == WindowLook::Chain) {
            PhosphorSurfaceShaders::DecorationProfile profile;
            profile.chain = QStringList{QStringLiteral("border"), QStringLiteral("opacity-tint")};
            PhosphorSurfaceShaders::DecorationProfileTree tree;
            tree.setOverride(QStringLiteral("window"), profile);
            decorations.setDecorationTree(tree);
            (void)decorations.requestBakePack(QStringLiteral("border"));
            (void)decorations.requestBakePack(QStringLiteral("opacity-tint"));
        }
        if (!scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000))) {
            return false;
        }
        EffectsConfig cfg = comp.effectsConfig();
        cfg.blurEnabled = look == WindowLook::Glass || look == WindowLook::Chips || look == WindowLook::GlassPair;
        cfg.blurRadiusPx = 4;
        cfg.blurStrength = 1.0f;
        cfg.blurBrightness = 1.6f; // The desktop has one color, so this shows where the blur is.
        comp.setEffectsConfig(cfg);
        std::uint32_t alpha = look == WindowLook::Glass ? 0x60u : 0xFFu;
        const auto paint = [&alpha](std::int32_t x, std::int32_t y) -> std::uint32_t {
            const auto part = [alpha](std::int32_t value) {
                return static_cast<std::uint32_t>(value) * alpha / 255u;
            };
            const bool isOdd = (x / 10 + y / 10) % 2 != 0;
            return alpha << 24u | part(isOdd ? 230 : 40 + x) << 16u | part(60 + 2 * y) << 8u | part(isOdd ? 30 : 180);
        };
        std::array<ViewId, 2> views;
        const bool isPair = look == WindowLook::Pair || look == WindowLook::GlassPair;
        const std::size_t count = look == WindowLook::Chips || isPair ? 2 : 1;
        for (std::size_t i = 0; i < count; ++i) {
            alpha = look == WindowLook::GlassPair && i == 1 ? 0x60u : alpha;
            if (!windows[i].createAndMap(scene.client, comp, kFrame.width, kFrame.height, 0xFF808080u)
                || !windows[i].commitPainted(scene.client, comp, kFrame.width, kFrame.height,
                                             RectI{0, 0, kFrame.width, kFrame.height}, paint)) {
                return false;
            }
            views[i] = comp.stackingOrder().back();
            comp.setViewFloating(views[i], isFloating);
            comp.setViewServerDecorations(views[i], look == WindowLook::Decorated || look == WindowLook::Frame);
            if (isPair && alpha == 0xFFu) {
                wl_region* const region = wl_compositor_create_region(scene.client.compositor);
                wl_region_add(region, 0, 0, kFrame.width, kFrame.height);
                wl_surface_set_opaque_region(windows[i].surface, region);
                wl_region_destroy(region);
                wl_surface_commit(windows[i].surface);
                scene.client.pump(comp);
            }
            if (!comp.setViewGeometry(views[i], isPair && i == 1 ? kFartherFrame : kFrame, false, true, true)) {
                return false;
            }
        }
        view = views[isPair ? 0 : count - 1];
        farther = isPair ? views[1] : ViewId{};
        if (look == WindowLook::Popup
            && !windows[1].createPopup(scene.client, comp, windows[0], RectI{20, 15, 40, 30}, 0xFF20C060u)) {
            return false;
        }
        if (look == WindowLook::Subsurface
            && !windows[1].createSubsurface(scene.client, comp, windows[0], 40, 30, 0xFF20C060u)) {
            return false;
        }
        if (look == WindowLook::Chips) {
            const TabGroupId group = comp.createTabGroup(views[0]);
            if (!comp.addViewToTabGroup(group, view) || !comp.activateTabInGroup(group, view)) {
                return false;
            }
        }
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (look == WindowLook::Glass || look == WindowLook::GlassPair) {
            wl_surface* const surface = windows[look == WindowLook::GlassPair ? 1 : 0].surface;
            effect = ext_background_effect_manager_v1_get_background_effect(scene.client.backgroundEffects, surface);
            wl_region* const region = wl_compositor_create_region(scene.client.compositor);
            wl_region_add(region, 10, 10, 50, 40);
            ext_background_effect_surface_v1_set_blur_region(effect, region);
            wl_region_destroy(region);
            wl_surface_commit(surface);
        }
#endif
        scene.client.pump(comp);
        comp.focusView(ViewId{});
        for (int i = 0; i < 4; ++i) {
            if (scene.picture().isNull()) {
                return false;
            }
        }
        return true;
    }

    /// Starts the animation. It runs for a second.
    bool animate(const QString& animation)
    {
        Compositor& comp = scene.comp;
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 1000;
        cfg.layoutTransitionMs = 1000;
        cfg.workspaceSwitchMs = 400;
        cfg.wobblyEnabled = animation == QLatin1StringView("wobble") || animation == QLatin1StringView("pack move");
        comp.setEffectsConfig(cfg);
        const QString pack = packOf(animation);
        for (const QString& path :
             {PhosphorAnimation::ProfilePaths::WindowOpen, PhosphorAnimation::ProfilePaths::WindowMove,
              PhosphorAnimation::ProfilePaths::ScrollingView, PhosphorAnimation::ProfilePaths::DesktopPeek,
              PhosphorAnimation::ProfilePaths::DesktopSwitch}) {
            assignPack(scene.motion, path, QStringLiteral("none"));
        }
        assignMorphPack(scene.motion, animation == QLatin1StringView("pack morph") ? pack : QStringLiteral("none"));
        if (animation == QLatin1StringView("pack open")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, pack);
        } else if (animation == QLatin1StringView("pack move")) {
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMove, pack);
        }
        scene.controller.syncCompositorFlags();
        if (animation == QLatin1StringView("none")) {
            return true;
        }
        if (animation == QLatin1StringView("open") || animation == QLatin1StringView("pack open")) {
            comp.startViewTransform2D(view, 0.5f, 0.5f, 0.3f, 1000);
            return comp.activeTransform2DForView(view) != nullptr;
        }
        if (animation == QLatin1StringView("morph") || animation == QLatin1StringView("pack morph")) {
            return comp.setViewGeometry(view, RectI{80, 50, 110, 80}, false)
                && comp.activeLayoutCrossfadeForView(view) != nullptr;
        }
        if (animation == QLatin1StringView("morph to an output") || animation == QLatin1StringView("crop")) {
            const bool isLeaving = animation == QLatin1StringView("morph to an output");
            newCrop = isLeaving ? newCrop : RectI{100, 0, 140, PackScene::kHeight};
            comp.setPlacementObserver(PlacementObserver{
                .userData = &newCrop,
                .viewCrop =
                    [](void* crop, ViewId) {
                        return *static_cast<const RectI*>(crop);
                    },
            });
            const bool isSet =
                !isLeaving || comp.setViewGeometry(view, RectI{PackScene::kWidth + 20, 50, 90, 60}, false);
            comp.applyCommits();
            return isSet && comp.viewCrop(view) == newCrop
                && isLeaving == (comp.activeLayoutCrossfadeForView(view) != nullptr);
        }
        if (animation == QLatin1StringView("morph away")) {
            return comp.setViewGeometry(view, RectI{PackScene::kWidth + 20, 50, 90, 60}, false)
                && comp.activeLayoutCrossfadeForView(view) != nullptr;
        }
        if (animation == QLatin1StringView("tilted morph")
            && !comp.setViewGeometry(view, RectI{80, 50, 110, 80}, false)) {
            return false;
        }
        if (animation == QLatin1StringView("tilt") || animation == QLatin1StringView("tilted morph")) {
            Transform3DState tilt;
            tilt.view = view;
            tilt.active = true;
            tilt.rotateYDeg = 35.0f;
            tilt.rotateXDeg = 15.0f;
            tilt.cameraDistancePx = 300.0f;
            comp.setViewTransform3D(view, tilt);
            if (farther.isValid()) {
                tilt.view = farther;
                tilt.translateZ = -60.0f;
                comp.setViewTransform3D(farther, tilt);
            }
            return comp.activeTransform3DForView(view) != nullptr;
        }
        comp.setHeldMoveAnimationEnabled(true);
        comp.beginHeldMove(view, 105.0, 70.0);
        for (int step = 1; step <= 3; ++step) {
            advanceSim(comp, scene.simNs, 8);
            const RectI moved = kFrame.translated(8 * step, 5 * step);
            if (!comp.setViewGeometry(view, moved, false, true, true)) {
                return false;
            }
            comp.updateHeldMove(view, moved, 105.0 + 8 * step, 70.0 + 5 * step);
        }
        return comp.activeWobblyForView(view) != nullptr;
    }

    /// The strip has the window at @p at from now on.
    void putInStrip(const OverviewStripPlace& at)
    {
        stripPlace = at;
        scene.comp.setStripPlace(view, {.id = {.output = scene.out, .part = at.part}});
        scene.comp.setPlacementObserver(PlacementObserver{
            .userData = &stripPlace,
            .stripPlaces =
                [](void* place, OutputId, std::vector<OverviewStripPlace>& out) {
                    out.push_back(*static_cast<const OverviewStripPlace*>(place));
                },
        });
    }

    /// The layout moves the strip by @p dx and puts the window at @p place, as the placement does it.
    bool scroll(const StripId& strip, const RectI& part, std::int32_t dx, const RectI& place)
    {
        Compositor& comp = scene.comp;
        scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
        const RectI area = part.isEmpty() ? RectI{0, 0, PackScene::kWidth, PackScene::kHeight} : part;
        stripPlace.x += dx;
        if (!scene.motion.applyStripBatchDelta(strip, -dx, /*verticalAxis=*/false, area, part)) {
            return false;
        }
        comp.scrollStrip(strip, dx, 0);
        comp.setMorphTargetSize(view, place, /*followsResize=*/false);
        LayoutTransactionEntry entry;
        entry.view = view;
        entry.strip = strip;
        entry.scrolled = comp.views().hot(view)->strip.scrolled;
        comp.takeStripPlace(entry);
        comp.applyTransactionViewGeometry(view, place, /*cropLateClient=*/false);
        return true;
    }

    /// Lets the animation run for a while, and the desktop moves in the last part of it.
    AnimatedDesktop run(const QString& animation, WindowLook look, bool isFloating, bool isHdr, DesktopMove move,
                        const AnimationCase& with)
    {
        const auto fail = [](const char* problem) {
            return AnimatedDesktop{.picture = {},
                                   .shift = {},
                                   .part = {},
                                   .face = {},
                                   .hasShaderOnMesh = false,
                                   .problem = problem};
        };
        if (!open(animation, look, isFloating, isHdr, with.scale)) {
            return fail("no window");
        }
        Compositor& comp = scene.comp;
        const QImage still = scene.picture();
        if (!animate(animation)) {
            return fail("no animation");
        }
        advanceSim(comp, scene.simNs, with.runsForMs);
        if (look != WindowLook::Subsurface) { // That look has the first frame of its animation on the moving desktop.
            (void)scene.picture();
        }
        const bool isScroll = move == DesktopMove::ScrolledStrip || move == DesktopMove::ParkedStrip
            || move == DesktopMove::ParkedTwice || move == DesktopMove::ReturningStrip;
        const bool isStrip = isScroll || move == DesktopMove::Strip;
        const StripId strip{.output = scene.out, .part = with.part.isEmpty() ? 0u : 1u};
        std::int32_t scrolled = 0;
        constexpr std::uint64_t kBetweenScrolls = 8;
        std::uint64_t sinceScroll = 0;
        if (isStrip && (isScroll || !with.part.isEmpty())) {
            const RectI frame = comp.viewFrameGeometry(view);
            putInStrip({.view = view, .x = frame.x, .y = frame.y, .area = with.part, .part = strip.part});
        }
        if (isScroll) {
            constexpr std::int32_t kScroll = -60;
            const RectI before = comp.views().hot(view)->geometry;
            const RectI parked{5, 5000, before.width, before.height};
            const bool isVisible = move == DesktopMove::ScrolledStrip;
            if (!scroll(strip, with.part, kScroll, isVisible ? before.translated(kScroll, 0) : parked)) {
                return fail("no scroll");
            }
            scrolled = kScroll;
            if (move == DesktopMove::ParkedTwice || move == DesktopMove::ReturningStrip) {
                advanceSim(comp, scene.simNs, kBetweenScrolls);
                (void)scene.picture();
                sinceScroll = kBetweenScrolls;
                const bool returns = move == DesktopMove::ReturningStrip;
                if (!scroll(strip, with.part, returns ? -kScroll : kScroll, returns ? before : parked)) {
                    return fail("no second scroll");
                }
                scrolled = returns ? 0 : 2 * kScroll;
            }
        }
        if (move == DesktopMove::Switch) {
            other = comp.createWorkspace("other");
            if (!comp.activateWorkspace(other) || !comp.isWorkspaceStreamActive()) {
                return fail("no switch");
            }
        } else if (move == DesktopMove::Strip && with.scale != 1.0) {
            // A whole number of pixels, so that the edges are at the same part of a pixel in both pictures
            comp.setOutputStripScrollState(
                scene.out,
                StripScrollState{.output = scene.out, .workAreaLogical = {}, .offsetLogicalPx = 24.0, .active = true});
        } else if (move == DesktopMove::Strip) {
            scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
            if (!scene.motion.applyStripBatchDelta(strip, 60.0, /*verticalAxis=*/false,
                                                   RectI{0, 0, PackScene::kWidth, PackScene::kHeight}, with.part)) {
                return fail("no scroll");
            }
        }
        advanceSim(comp, scene.simNs, with.movesForMs - sinceScroll);
        if (isStrip) {
            (void)scene.motion.advanceStripAnimations(comp, scene.simNs);
        } else if (move == DesktopMove::Peek) {
            comp.setDesktopPeek(true);
        } else if (move == DesktopMove::Cube) {
            comp.setWorkspaceCube(true);
        } else if (move == DesktopMove::Overview3D) {
            comp.setWorkspaceOverview3D(true);
        }
        if (look == WindowLook::Frame) {
            // An update of the decoration can put the content above the old picture, with the dimming between the two.
            const SurfaceHot* const content = comp.surfaces().hot(comp.views().hot(view)->surface);
            comp.scene().raiseToTop(content->containerNode);
        }
        AnimatedDesktop result;
        result.picture = scene.picture();
        const bool isRunning = with.runsForMs + with.movesForMs < 1000;
        if (move == DesktopMove::None && animation != QLatin1StringView("none") && isRunning
            && exactDifference(result.picture, still, 20).isEmpty()) {
            return fail("the animation changes nothing");
        }
        const WobblyMesh* const mesh = comp.activeWobblyForView(view);
        result.hasShaderOnMesh = mesh && mesh->shaderOutputs != 0;
        const RectI whole{0, 0, PackScene::kWidth, PackScene::kHeight};
        if (isStrip) {
            const StripScrollState* const shown = comp.activeStripScroll(strip);
            if (!shown || std::lround(shown->offsetLogicalPx) == 0) {
                return fail("the strip stands still");
            }
            const long offset = std::lround(shown->offsetLogicalPx) + scrolled;
            result.shift.setX(isFloating ? 0 : static_cast<int>(std::lround(offset * with.scale)));
            if (!isFloating) {
                result.part = QRect(with.part.x, with.part.y, with.part.width, with.part.height);
            }
        } else if (move == DesktopMove::Switch) {
            std::vector<WorkspaceStreamTile> tiles;
            comp.workspaceStream().computeSwitchSlideLayout(whole, tiles);
            if (tiles.empty() || tiles.front().dstRect.x == 0) {
                return fail("the workspace stands still");
            }
            result.shift.setX(tiles.front().dstRect.x);
        } else if (move == DesktopMove::Cube || move == DesktopMove::Overview3D) {
            std::vector<WorkspaceCubeFace> faces;
            const std::vector<WorkspaceId> workspaces = comp.workspacesForOutput(scene.out);
            const WorkspaceId active = comp.activeWorkspaceForOutput(scene.out);
            if (move == DesktopMove::Cube) {
                comp.workspaceStream().computeCubeFaces(workspaces, active, whole, faces);
            } else {
                comp.workspaceStream().computeOverview3DFaces(workspaces, active, whole, faces);
            }
            if (faces.size() != 1) {
                return fail("not one workspace");
            }
            const Transform3DState& transform = faces.front().transform;
            QPointF first;
            QPointF last;
            if (!transform.projectPoint(whole, 0.0, 0.0, first.rx(), first.ry())
                || !transform.projectPoint(whole, whole.width, whole.height, last.rx(), last.ry())) {
                return fail("the workspace is not in the picture");
            }
            result.face = QRectF(first, last);
        }
        if (scene.gpu.validationErrorCount() != 0) {
            return fail("a validation error");
        }
        return result;
    }
};

/// The first pixel of the window in @p moving that @p still does not have at the same place of the desktop.
[[nodiscard]] QByteArray differenceOfDesktops(const AnimatedDesktop& moving, const AnimatedDesktop& still)
{
    if (!moving.problem.isEmpty() || !still.problem.isEmpty()) {
        return moving.problem + still.problem;
    }
    if (moving.hasShaderOnMesh != still.hasShaderOnMesh) {
        return QByteArrayLiteral("the compositor does not know who draws the wobble");
    }
    const QImage& now = moving.picture;
    const QImage& rest = still.picture;
    if (now.isNull() || now.size() != rest.size()) {
        return QByteArrayLiteral("no picture");
    }
    if (moving.face.isEmpty()) {
        // Only the places that both pictures show. No window is at the corner.
        QImage expected = now;
        for (int y = 0; y < now.height(); ++y) {
            for (int x = 0; x < now.width(); ++x) {
                const QPoint at = QPoint(x, y) - moving.shift;
                if (!moving.part.isNull() && !moving.part.contains(x, y)) {
                    expected.setPixelColor(x, y, rest.pixelColor(0, 0));
                } else if (rest.rect().contains(at)) {
                    expected.setPixelColor(x, y, rest.pixelColor(at));
                }
            }
        }
        return exactDifference(now, expected, 3);
    }
    // The desktop is smaller, so each pixel is between those around its place.
    constexpr int kCorner = 9; // A card has round corners.
    const auto differs = [&](int x, int y) {
        const double restX = (x + 0.5 - moving.face.x()) * rest.width() / moving.face.width();
        const double restY = (y + 0.5 - moving.face.y()) * rest.height() / moving.face.height();
        const QRect around =
            QRect(static_cast<int>(restX) - 2, static_cast<int>(restY) - 2, 5, 5).intersected(rest.rect());
        const QColor seen = now.pixelColor(x, y);
        for (const auto channel : {&QColor::red, &QColor::green, &QColor::blue}) {
            int low = 255;
            int high = 0;
            for (int ry = around.top(); ry <= around.bottom(); ++ry) {
                for (int rx = around.left(); rx <= around.right(); ++rx) {
                    const int value = (rest.pixelColor(rx, ry).*channel)();
                    low = std::min(low, value);
                    high = std::max(high, value);
                }
            }
            const int value = (seen.*channel)();
            if (value < low - 8 || value > high + 8) {
                return true;
            }
        }
        return false;
    };
    // The picture of a card has fewer pixels than the desktop, so an edge or a thin line can be one of them off.
    const int size = moving.face.width() < rest.width() * 0.8 ? 3 : 1;
    const QRect inner = moving.face.toAlignedRect().adjusted(kCorner, kCorner, -kCorner, -kCorner);
    for (int y = inner.top(); y + size - 1 <= inner.bottom(); ++y) {
        for (int x = inner.left(); x + size - 1 <= inner.right(); ++x) {
            bool isDifferent = true;
            for (int i = 0; isDifferent && i < size * size; ++i) {
                isDifferent = differs(x + i % size, y + i / size);
            }
            if (isDifferent) {
                return QByteArray::number(x) + ", " + QByteArray::number(y) + ": not as on the desktop at rest";
            }
        }
    }
    return {};
}

} // namespace

class Phase12AnimationPacksTest : public QObject
{
    Q_OBJECT

private:
    /// The rows of aWindowKeepsItsAnimation() for the ways in @p moves that a desktop moves.
    static void addAnimationRows(std::initializer_list<DesktopMove> moves)
    {
        QTest::addColumn<QString>("animation");
        QTest::addColumn<WindowLook>("look");
        QTest::addColumn<bool>("isFloating");
        QTest::addColumn<bool>("isHdr");
        QTest::addColumn<DesktopMove>("move");
        QTest::addColumn<AnimationCase>("with");
        const auto add = [moves](const char* animation, WindowLook look, bool isFloating, bool isHdr, DesktopMove move,
                                 const AnimationCase& with = {}, const char* detail = "") {
            if (!std::ranges::contains(moves, move)) {
                return;
            }
            static constexpr std::array kMoves{"still",        "strip",           "scrolled strip", "parked strip",
                                               "parked twice", "returning strip", "switch",         "peek",
                                               "cube",         "3D overview"};
            static constexpr std::array kLooks{"plain", "decorated",  "chain", "glass", "chips",
                                               "frame", "subsurface", "popup", "pair",  "glass pair"};
            QTest::addRow("%s, %s, %s%s%s%s", animation, kMoves[static_cast<std::size_t>(move)],
                          kLooks[static_cast<std::size_t>(look)], isFloating ? ", floating" : "", isHdr ? ", HDR" : "",
                          detail)
                << QString::fromLatin1(animation) << look << isFloating << isHdr << move << with;
        };
        for (const char* const animation :
             {"none", "open", "morph", "tilt", "wobble", "pack open", "pack morph", "pack move"}) {
            for (const DesktopMove move : {DesktopMove::Strip, DesktopMove::Switch}) {
                add(animation, WindowLook::Plain, false, false, move);
                add(animation, WindowLook::Decorated, false, false, move);
            }
            for (const DesktopMove move : {DesktopMove::Peek, DesktopMove::Cube, DesktopMove::Overview3D}) {
                add(animation, WindowLook::Decorated, false, false, move);
            }
            add(animation, WindowLook::Chain, false, false, DesktopMove::Strip);
            add(animation, WindowLook::Decorated, true, false, DesktopMove::Strip);
            add(animation, WindowLook::Plain, false, true, DesktopMove::Strip);
            add(animation, WindowLook::Decorated, false, true, DesktopMove::Switch);
        }
        for (const char* const animation :
             {"none", "open", "morph", "tilt", "wobble", "pack open", "pack morph", "pack move"}) {
            add(animation, WindowLook::Glass, false, false, DesktopMove::Strip);
            add(animation, WindowLook::Glass, true, false, DesktopMove::Strip);
            add(animation, WindowLook::Glass, false, true, DesktopMove::Switch);
        }
        for (const DesktopMove move : {DesktopMove::Strip, DesktopMove::Switch}) {
            add("tilt", WindowLook::Pair, false, false, move);
            add("tilt", WindowLook::GlassPair, false, false, move);
            add("tilted morph", WindowLook::Plain, false, false, move);
            add("morph away", WindowLook::Plain, false, false, move);
            add("morph", WindowLook::Frame, false, false, move);
            add("morph", WindowLook::Popup, false, false, move);
            add("open", WindowLook::Popup, false, false, move);
            add("wobble", WindowLook::Subsurface, false, false, move);
            add("pack move", WindowLook::Subsurface, false, false, move);
        }
        for (const char* const animation : {"none", "open", "tilt", "pack open"}) {
            add(animation, WindowLook::Plain, false, false, DesktopMove::ParkedStrip);
            add(animation, WindowLook::Decorated, false, false, DesktopMove::ParkedStrip);
        }
        for (const DesktopMove move : {DesktopMove::Switch, DesktopMove::Peek, DesktopMove::Cube}) {
            add("tilt", WindowLook::GlassPair, true, false, move); // The blur of a floating window is live.
            add("morph", WindowLook::Glass, true, false, move);
        }
        // The place in the strip stays the same for a morph that the scroll finds at any part of its way.
        for (const char* const animation : {"morph", "pack morph"}) {
            for (const DesktopMove move : {DesktopMove::ScrolledStrip, DesktopMove::ParkedStrip,
                                           DesktopMove::ParkedTwice, DesktopMove::ReturningStrip}) {
                add(animation, WindowLook::Plain, false, false, move, {.runsForMs = 1, .movesForMs = 16}, ", start");
                add(animation, WindowLook::Plain, false, false, move, {.runsForMs = 400}, ", middle");
                add(animation, WindowLook::Plain, false, false, move, {.runsForMs = 940, .movesForMs = 80}, ", end");
                add(animation, WindowLook::Decorated, false, false, move, {.runsForMs = 400}, ", middle");
            }
            add(animation, WindowLook::Chain, false, false, DesktopMove::ParkedStrip);
            add(animation, WindowLook::Glass, false, false, DesktopMove::ParkedStrip);
            add(animation, WindowLook::Plain, false, true, DesktopMove::ParkedStrip);
        }
        add("morph", WindowLook::Chips, false, false, DesktopMove::ParkedStrip);
        for (const char* const animation :
             {"none", "open", "morph", "tilt", "wobble", "pack open", "pack morph", "pack move"}) {
            for (const DesktopMove move : {DesktopMove::Strip, DesktopMove::Peek}) {
                add(animation, WindowLook::Plain, false, false, move, {.scale = 1.25}, ", scale 1.25");
                add(animation, WindowLook::Decorated, false, false, move, {.scale = 1.25}, ", scale 1.25");
            }
            add(animation, WindowLook::Glass, false, false, DesktopMove::Strip, {.scale = 1.25}, ", scale 1.25");
            const AnimationCase inPart{.part = RectI{0, 0, 140, PackScene::kHeight}};
            add(animation, WindowLook::Plain, false, false, DesktopMove::Strip, inPart, ", part");
            add(animation, WindowLook::Decorated, false, false, DesktopMove::Strip, inPart, ", part");
            add(animation, WindowLook::Glass, false, false, DesktopMove::Strip, inPart, ", part");
            add(animation, WindowLook::Decorated, false, false, DesktopMove::ParkedStrip, inPart, ", part");
        }
        add("morph to an output", WindowLook::Chips, false, false, DesktopMove::Peek, {.runsForMs = 200}, "");
        add("morph to an output", WindowLook::Plain, false, false, DesktopMove::Peek, {.runsForMs = 200}, "");
        add("crop", WindowLook::Chips, false, false, DesktopMove::Peek);
        for (const char* const animation : {"none", "morph"}) {
            // The chips are outside the part.
            add(animation, WindowLook::Chips, false, false, DesktopMove::Strip,
                {.part = RectI{150, 0, 90, PackScene::kHeight}}, ", part");
        }
        add("none", WindowLook::Chips, false, false, DesktopMove::Strip);
        add("morph", WindowLook::Chips, false, false, DesktopMove::Strip);
        add("morph", WindowLook::Chips, false, false, DesktopMove::Switch);
    }

    /// The same moment of an animation looks the same on a desktop that moves and on one that stands still.
    static void aWindowKeepsItsAnimation()
    {
        QFETCH(const QString, animation);
        QFETCH(const WindowLook, look);
        QFETCH(const bool, isFloating);
        QFETCH(const bool, isHdr);
        QFETCH(const DesktopMove, move);
        QFETCH(const AnimationCase, with);
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (look == WindowLook::Glass || look == WindowLook::GlassPair) {
            QSKIP("Built without ext-background-effect-v1");
        }
#endif
        std::array<AnimatedDesktop, 2> desktops;
        for (const std::size_t i : {0u, 1u}) {
            AnimatedWindow window;
            if (!window.scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
                QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + window.scene.gpu.lastError()));
            }
            desktops[i] = window.run(animation, look, isFloating, isHdr, i == 0 ? DesktopMove::None : move, with);
        }
        const QByteArray difference = differenceOfDesktops(desktops[1], desktops[0]);
        if (!difference.isEmpty() && qEnvironmentVariableIsSet("PHOSPHOR_TEST_PICTURES")) {
            const QString base = qEnvironmentVariable("PHOSPHOR_TEST_PICTURES") + QLatin1Char('/')
                + QString::fromLatin1(QTest::currentDataTag()).replace(QLatin1Char(' '), QLatin1Char('-'));
            desktops[0].picture.save(base + QStringLiteral("-still.png"));
            desktops[1].picture.save(base + QStringLiteral("-moving.png"));
        }
        QVERIFY2(difference.isEmpty(), difference.constData());
    }

private Q_SLOTS:
    // Three functions, because the entries of CTest run them side by side.
    void aWindowKeepsItsAnimationOnAMovingStrip_data()
    {
        addAnimationRows({DesktopMove::Strip});
    }

    void aWindowKeepsItsAnimationOnAMovingStrip()
    {
        aWindowKeepsItsAnimation();
    }

    void aWindowKeepsItsAnimationWhenTheLayoutMovesIt_data()
    {
        addAnimationRows({DesktopMove::ScrolledStrip, DesktopMove::ParkedStrip, DesktopMove::ParkedTwice,
                          DesktopMove::ReturningStrip});
    }

    void aWindowKeepsItsAnimationWhenTheLayoutMovesIt()
    {
        aWindowKeepsItsAnimation();
    }

    void aWindowKeepsItsAnimationOnAMovingDesktop_data()
    {
        addAnimationRows({DesktopMove::Switch, DesktopMove::Peek, DesktopMove::Cube, DesktopMove::Overview3D});
    }

    void aWindowKeepsItsAnimationOnAMovingDesktop()
    {
        aWindowKeepsItsAnimation();
    }

    /// The stack of a column can be higher than the output. The strip then has no place to show the window at.
    void aMorphOfAWindowThatTheStackPushesOutStaysWithTheStrip()
    {
        AnimatedWindow window;
        if (!window.scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + window.scene.gpu.lastError()));
        }
        Compositor& comp = window.scene.comp;
        QVERIFY(window.open(QStringLiteral("morph"), WindowLook::Plain, false, false, 1.0));
        QVERIFY(window.animate(QStringLiteral("morph")));
        advanceSim(comp, window.scene.simNs, 400);
        const RectI geometry = comp.views().hot(window.view)->geometry;
        window.putInStrip({.view = window.view, .x = geometry.x, .y = geometry.y, .overflows = true});
        const RectI before = comp.activeLayoutCrossfadeForView(window.view)->interpolatedRect();
        QVERIFY(window.scroll({.output = window.scene.out}, {}, -60, RectI{5, 5000, geometry.width, geometry.height}));
        advanceSim(comp, window.scene.simNs, 0);
        QCOMPARE(comp.activeLayoutCrossfadeForView(window.view)->interpolatedRect(), before.translated(-60, 0));
    }

    /// A morph that replaces one whose target still glides starts where the strip shows the window.
    void aMorphReplacesThatOfAParkedWindowAtItsPlaceInTheStrip()
    {
        AnimatedWindow window;
        if (!window.scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + window.scene.gpu.lastError()));
        }
        Compositor& comp = window.scene.comp;
        QVERIFY(window.open(QStringLiteral("morph"), WindowLook::Plain, false, false, 1.0));
        QVERIFY(window.animate(QStringLiteral("morph")));
        advanceSim(comp, window.scene.simNs, 900);
        const RectI geometry = comp.views().hot(window.view)->geometry;
        // The layout also moves the window by 20 in the strip, so its target glides there.
        window.putInStrip({.view = window.view, .x = geometry.x, .y = geometry.y + 20});
        const RectI parked{5, 5000, geometry.width, geometry.height};
        QVERIFY(window.scroll({.output = window.scene.out}, {}, -60, parked));
        advanceSim(comp, window.scene.simNs, 0);
        advanceSim(comp, window.scene.simNs, 150);
        const LayoutCrossfadeState* const first = comp.activeLayoutCrossfadeForView(window.view);
        QVERIFY(first && first->pathDone && first->gliding);
        const RectI shown =
            first->interpolatedRect().translated(window.stripPlace.x - parked.x, window.stripPlace.y - parked.y);
        QVERIFY(shown.y > geometry.y && shown.y < geometry.y + 20);
        QVERIFY(comp.setViewGeometry(window.view, geometry, /*interactive=*/false));
        const LayoutCrossfadeState* const second = comp.activeLayoutCrossfadeForView(window.view);
        QVERIFY(second && !second->pathDone);
        QCOMPARE(second->fromRect, shown);
        QCOMPARE(second->toRect, geometry);
    }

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
            FramePlan framePlan(comp.frameArena().resource());
            controller.augmentOutputPlan(comp, framePlan, plan);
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
            FramePlan framePlan(comp.frameArena().resource());
            controller.augmentOutputPlan(comp, framePlan, plan);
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
            FramePlan framePlan(comp.frameArena().resource());
            controller.augmentOutputPlan(comp, framePlan, plan);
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
            FramePlan framePlan(comp.frameArena().resource());
            controller.augmentOutputPlan(comp, framePlan, plan);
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
        FramePlan framePlan(comp.frameArena().resource());
        controller.augmentOutputPlan(comp, framePlan, plan);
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
            FramePlan framePlan(comp.frameArena().resource());
            controller.augmentOutputPlan(comp, framePlan, plan);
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
            FramePlan framePlan(comp.frameArena().resource());
            controller.augmentOutputPlan(comp, framePlan, plan);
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

    void aDecorationStaysWhileTheDesktopMoves_data()
    {
        QTest::addColumn<bool>("hdr");
        QTest::addColumn<double>("scale");
        QTest::addColumn<QString>("look");
        QTest::addColumn<QString>("motion");
        for (const auto& [hdr, scale] : {std::pair(false, 1.0), {true, 1.0}, {false, 1.5}, {false, 2.0}}) {
            for (const char* const look : {"chain", "style", "glass", "chips", "client blur", "client blur, chain",
                                           "client blur, style", "client blur, glass"}) {
                for (const char* const motion :
                     {"leave", "arrive", "peek", "strip", "parked strip", "floating strip"}) {
                    // The glass is above the other window, and a strip has one window.
                    if (QLatin1StringView(look).endsWith(QLatin1StringView("blur, glass"))
                        && QLatin1StringView(motion).endsWith(QLatin1StringView("strip"))) {
                        continue;
                    }
                    QTest::addRow("%s, %s, %s at %.1f", motion, look, hdr ? "HDR" : "SDR", scale)
                        << hdr << scale << QString::fromLatin1(look) << QString::fromLatin1(motion);
                }
            }
        }
    }

    /// The windows in the picture of a desktop look as they do at rest.
    void aDecorationStaysWhileTheDesktopMoves()
    {
        QFETCH(const bool, hdr);
        QFETCH(const double, scale);
        QFETCH(const QString, look);
        QFETCH(const QString, motion);
        const bool isStyle = look.endsWith(QLatin1StringView("style"));
        const bool isClientBlur = look.startsWith(QLatin1StringView("client blur"));
        const bool isBelowGlass = look == QLatin1StringView("client blur, glass");
        const bool isChips = look == QLatin1StringView("chips");
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (isClientBlur) {
            QSKIP("Built without ext-background-effect-v1");
        }
#endif
        const bool isStrip = motion.endsWith(QLatin1StringView("strip"));
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(hdr, {}, /*twoOutputs=*/false, scale));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        // A wallpaper that is the same at each x, so the glass of a strip stays the same when it moves.
        const NodeId root = comp.scene().root();
        const NodeId wallpaper = comp.scene().createNode(NodeKind::Rect, comp.scene().hot(root)->firstChild);
        QVERIFY(comp.scene().setGeometry(wallpaper, RectI{0, 70, PackScene::kWidth, 24}));
        QVERIFY(comp.scene().setColor(wallpaper, {0.9f, 0.3f, 0.1f, 1.0f}));
        SurfaceDecorationController decorations;
        std::array<ShmWindow, 2> windows;
        OverviewStripPlace stripPlace;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        std::vector<ext_background_effect_surface_v1*> effects;
#endif
        const auto cleanup = qScopeGuard([&] {
            comp.setPlacementObserver(PlacementObserver{});
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
            for (ext_background_effect_surface_v1* const effect : effects) {
                ext_background_effect_surface_v1_destroy(effect);
            }
#endif
            for (ShmWindow& win : windows) {
                win.destroy();
            }
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        if (isClientBlur || isChips) {
            EffectsConfig blur = comp.effectsConfig();
            blur.blurEnabled = true;
            blur.blurRadiusPx = 12;
            blur.blurStrength = 1.0f;
            comp.setEffectsConfig(blur);
            TabIndicatorConfig indicator = comp.tabIndicatorConfig();
            indicator.enabled = true;
            indicator.style = TabIndicatorStyle::Chips;
            indicator.edge = TabIndicatorEdge::Left;
            comp.setTabIndicatorConfig(indicator);
        }
        if (isStyle) {
            setPlainServerStyle(comp, 4);
            DecorationStyle style = comp.decorationStyle();
            style.shadowEnabled = true;
            style.shadowColor = {0.0f, 0.0f, 0.0f, 1.0f};
            comp.setDecorationStyle(style);
        } else if (look != QLatin1StringView("client blur") && !isChips) {
            PhosphorSurfaceShaders::DecorationProfile profile;
            profile.chain = look.endsWith(QLatin1StringView("glass"))
                ? QStringList{QStringLiteral("blur")}
                : QStringList{QStringLiteral("border"), QStringLiteral("glow")};
            PhosphorSurfaceShaders::DecorationProfileTree tree;
            tree.setOverride(isBelowGlass ? QStringLiteral("window.floating") : QStringLiteral("window"), profile);
            decorations.setDecorationTree(tree);
        }
        for (const char* const id : {"border", "shadow", "glow", "blur"}) {
            (void)decorations.requestBakePack(QString::fromLatin1(id));
        }
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));

        const WorkspaceId here = comp.activeWorkspace();
        const WorkspaceId other = comp.createWorkspace("other");
        QVERIFY(other.isValid());
        // A tiled window, and a floating one above it. A strip has one of them.
        const std::array<RectI, 2> places{RectI{50, 40, 90, 80}, RectI{100, 64, 90, 60}};
        std::vector<ViewId> views;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            // The chips belong to a group of both.
            const bool isFloatingMotion = motion.startsWith(QLatin1StringView("floating"));
            const bool isFloating = isChips ? isFloatingMotion : i == 1;
            if (isStrip && !isChips && isFloating != isFloatingMotion) {
                continue;
            }
            const RectI& place = places[isFloating ? 1 : 0];
            QVERIFY(windows[i].createAndMap(scene.client, comp, place.width, place.height,
                                            isStyle && !isClientBlur ? 0xFF8090A0u : 0x50203050u));
            const auto& ids = comp.views().ids();
            const ViewId view = *std::ranges::find_if(ids, [&](ViewId id) {
                return !std::ranges::contains(views, id);
            });
            views.push_back(view);
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
            if (isClientBlur && !(isBelowGlass && isFloating)) {
                // Two parts, and the right of the window below them has no blur. The blur is there before the title
                // bar.
                ext_background_effect_surface_v1* const effect = ext_background_effect_manager_v1_get_background_effect(
                    scene.client.backgroundEffects, windows[i].surface);
                wl_region* const region = wl_compositor_create_region(scene.client.compositor);
                wl_region_add(region, 0, 0, 40, place.height);
                wl_region_add(region, 40, 0, 30, 40);
                ext_background_effect_surface_v1_set_blur_region(effect, region);
                wl_region_destroy(region);
                wl_surface_commit(windows[i].surface);
                scene.client.pump(comp);
                effects.push_back(effect);
                QVERIFY(comp.views().hot(view)->blurNode.isValid());
            }
#endif
            comp.setViewServerDecorations(view, isStyle);
            comp.setViewFloating(view, isFloating);
            QVERIFY(comp.setViewGeometry(view, place, false, true, true));
        }
        RectI glassChip;
        if (isChips) {
            const TabGroupId group = comp.createTabGroup(views[0]);
            QVERIFY(comp.addViewToTabGroup(group, views[1]) && comp.activateTabInGroup(group, views[0]));
            scene.client.pump(comp);
            RectI bar;
            std::vector<RectI> segments;
            QVERIFY(comp.computeTabIndicatorLayout(group, bar, segments));
            QCOMPARE(segments.size(), std::size_t{2});
            glassChip = segments[1];
        }
        comp.focusView(ViewId{});
        QImage rest;
        for (int i = 0; i < 4; ++i) {
            rest = scene.picture();
        }
        // At the edge of the lower window is its border, or the blurred wallpaper in its glass. Else the test shows
        // nothing.
        const RectI& lower = places[motion.startsWith(QLatin1StringView("floating")) ? 1 : 0];
        const bool showsWallpaper = look == QLatin1StringView("glass") || isClientBlur;
        const QPoint at = isChips
            ? (QPointF(glassChip.x + glassChip.width / 2.0, glassChip.y + glassChip.height / 2.0) * scale).toPoint()
            : (QPointF(lower.x
                           + (isStyle              ? -3
                                  : showsWallpaper ? 10
                                                   : 1),
                       showsWallpaper ? 82 : 110)
               * scale)
                  .toPoint();
        const QColor bare = rest.pixelColor(4, at.y());
        QVERIFY2(!isSameColor(rest.pixelColor(at), bare, 10), describe(rest.pixelColor(at), bare).constData());

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.workspaceSwitchMs = 1000;
        comp.setEffectsConfig(cfg);
        double shift = 0.0;
        const bool isFloatingStrip = motion == QLatin1StringView("floating strip");
        if (motion == QLatin1StringView("parked strip")) {
            // The layout takes the column out of view, and the strip still shows it on its way.
            const RectI parked{5, 5000, places[0].width, places[0].height};
            const RectI frame = comp.viewFrameGeometry(views.front());
            stripPlace = {.view = views.front(), .x = frame.x, .y = frame.y};
            comp.applyTransactionViewGeometry(views.front(), parked, /*cropLateClient=*/false);
            comp.setPlacementObserver(PlacementObserver{
                .userData = &stripPlace,
                .stripPlaces =
                    [](void* place, OutputId, std::vector<OverviewStripPlace>& out) {
                        out.push_back(*static_cast<const OverviewStripPlace*>(place));
                    },
            });
        }
        if (motion == QLatin1StringView("leave")) {
            QVERIFY(comp.activateWorkspace(other));
            QVERIFY(comp.isWorkspaceStreamActive());
        } else if (motion == QLatin1StringView("arrive")) {
            QVERIFY(comp.activateWorkspace(other));
            for (int i = 0; i < 20; ++i) {
                advanceSim(comp, scene.simNs, 100);
            }
            QVERIFY(!comp.isWorkspaceStreamActive());
            QVERIFY(comp.activateWorkspace(here));
            advanceSim(comp, scene.simNs, 999);
            QVERIFY(comp.isWorkspaceStreamActive());
        } else if (motion == QLatin1StringView("peek")) {
            comp.setDesktopPeek(true);
            QVERIFY(comp.isDesktopPeekActive());
        } else {
            scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
            QVERIFY(scene.motion.applyStripBatchDelta({scene.out}, 60.0, /*verticalAxis=*/false));
            scene.simNs += 32'000'000ULL;
            comp.setClockOverrideNs(scene.simNs);
            QVERIFY(scene.motion.advanceStripAnimations(comp, scene.simNs));
            const StripScrollState* const strip = comp.activeStripScrollForOutput(scene.out);
            QVERIFY(strip != nullptr);
            shift = isFloatingStrip ? 0.0 : std::lround(strip->offsetLogicalPx) * scale;
            QVERIFY(isFloatingStrip || std::abs(shift) > 8);
        }
        // The second frame has the cached picture of a chain.
        const QImage firstPicture = scene.picture();
        const std::uint64_t cacheHits = decorations.staticCompositeCacheHits();
        const std::array<QImage, 2> pictures{firstPicture, scene.picture()};
        QVERIFY(look != QLatin1StringView("chain") || decorations.staticCompositeCacheHits() > cacheHits);
        if (motion == QLatin1StringView("arrive")) {
            // The switch gives a window the focus, so it looks as it does afterwards.
            for (int i = 0; i < 20; ++i) {
                advanceSim(comp, scene.simNs, 100);
            }
            QVERIFY(!comp.isWorkspaceStreamActive());
            rest = scene.picture();
        }
        for (const QImage& now : pictures) {
            QCOMPARE(now.size(), rest.size());
            QImage expected = rest;
            for (int y = 0; y < expected.height(); ++y) {
                for (int x = 0; x < expected.width(); ++x) {
                    // Far from the window, each column has the wallpaper only.
                    const int from = x - static_cast<int>(std::floor(shift));
                    expected.setPixelColor(x, y, rest.pixelColor(from >= 0 && from < rest.width() ? from : 0, y));
                }
            }
            // A strip between two pixels draws each window on the nearest ones.
            const QByteArray difference =
                shift == std::floor(shift) ? exactDifference(now, expected, 3) : differenceBetween(now, expected, 3);
            QVERIFY2(difference.isEmpty(), difference.constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The first glass is on the workspace that the switch brings, so the switch makes the blurred backdrop.
    void theGlassOfASwitchShowsTheColorOfTheDesktop()
    {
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
        profile.chain = QStringList{QStringLiteral("blur")};
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window"), profile);
        decorations.setDecorationTree(tree);
        (void)decorations.requestBakePack(QStringLiteral("blur"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = false;
        comp.setEffectsConfig(cfg);
        const WorkspaceId here = comp.activeWorkspace();
        const WorkspaceId other = comp.createWorkspace("other");
        QVERIFY(comp.activateWorkspace(other));
        QVERIFY(win.createAndMap(scene.client, comp, 140, 90, 0x10101010u));
        const ViewId view = comp.views().ids().front();
        comp.setViewFloating(view, false);
        QVERIFY(comp.setViewGeometry(view, RectI{50, 30, 140, 90}, false, true, true));
        QVERIFY(comp.activateWorkspace(here));
        (void)scene.picture();

        cfg.animationsEnabled = true;
        cfg.workspaceSwitchMs = 1000;
        comp.setEffectsConfig(cfg);
        QVERIFY(comp.activateWorkspace(other));
        advanceSim(comp, scene.simNs, 500);
        QVERIFY(comp.isWorkspaceStreamActive());
        (void)scene.picture();
        for (int i = 0; i < 20; ++i) {
            advanceSim(comp, scene.simNs, 100);
        }
        QVERIFY(!comp.isWorkspaceStreamActive());
        const QColor after = scene.shown(120, 75);
        // Another color makes the backdrop again, and the first color once more.
        comp.setBackgroundColor({0.1f, 0.1f, 0.1f, 1.0f});
        (void)scene.picture();
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        const QColor fresh = scene.shown(120, 75);
        QVERIFY2(isSameColor(after, fresh, 2), describe(after, fresh).constData());
        QVERIFY2(after.green() > 120, describe(after, fresh).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// A window on all workspaces is in two pictures of one frame, which the 3D overview makes smaller.
    void aStickyWindowIsDecoratedInEachPicture_data()
    {
        QTest::addColumn<bool>("isCube");
        QTest::newRow("cube") << true;
        QTest::newRow("3D overview") << false;
    }

    void aStickyWindowIsDecoratedInEachPicture()
    {
        QFETCH(const bool, isCube);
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
        profile.parameters = QVariantMap{{QStringLiteral("border"),
                                          QVariantMap{{QStringLiteral("borderWidth"), 8},
                                                      {QStringLiteral("useSystemAccent"), false},
                                                      {QStringLiteral("activeColor"), QStringLiteral("#ff00ff00")},
                                                      {QStringLiteral("inactiveColor"), QStringLiteral("#ff00ff00")}}}};
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window"), profile);
        decorations.setDecorationTree(tree);
        for (const char* const id : {"border", "glow"}) {
            (void)decorations.requestBakePack(QString::fromLatin1(id));
        }
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        // A cube of four sides shows two of them.
        for (const char* const name : {"2", "3", "4"}) {
            QVERIFY(comp.createWorkspace(name).isValid());
        }
        QVERIFY(win.createAndMap(scene.client, comp, 140, 90, 0xFF8090A0u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{50, 30, 140, 90}, false, true, true));
        QVERIFY(comp.setViewSticky(view, true));
        (void)scene.picture();

        if (isCube) {
            comp.setWorkspaceCube(true);
            comp.rotateWorkspaceCubeBy(45.0f, 0.0f);
            advanceSim(comp, scene.simNs, 5000);
        } else {
            comp.setWorkspaceOverview3D(true);
        }
        const QImage first = scene.picture();
        // The green border is on the left and on the right.
        std::array<int, 2> green{0, 0};
        for (int y = 0; y < first.height(); ++y) {
            for (int x = 0; x < first.width(); ++x) {
                const QColor color = first.pixelColor(x, y);
                if (color.green() > 120 && color.red() < 40 && color.blue() < 40) {
                    ++green[x < first.width() / 2 ? 0 : 1];
                }
            }
        }
        QVERIFY2(green[0] > 60 && green[1] > 60,
                 qPrintable(QStringLiteral("%1 and %2 pixels").arg(green[0]).arg(green[1])));
        // In the second frame, the cube has the cached picture of the chain. The small pictures have no cache.
        const std::uint64_t cacheHits = decorations.staticCompositeCacheHits();
        const QByteArray difference = exactDifference(scene.picture(), first, 1);
        QCOMPARE(decorations.staticCompositeCacheHits() > cacheHits, isCube);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void theBlurOfAClientIsInASmallPicture_data()
    {
        QTest::addColumn<bool>("isCube");
        QTest::addColumn<bool>("isFloating");
        QTest::newRow("cube, tiled") << true << false;
        QTest::newRow("cube, floating") << true << true;
        QTest::newRow("3D overview, tiled") << false << false;
        QTest::newRow("3D overview, floating") << false << true;
    }

    /// The window blurs the stripes behind it, also on the sides of the cube and in the pictures of the 3D overview.
    void theBlurOfAClientIsInASmallPicture()
    {
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        QSKIP("Built without ext-background-effect-v1");
#else
        QFETCH(const bool, isCube);
        QFETCH(const bool, isFloating);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.5f, 0.5f, 0.5f, 1.0f});
        const NodeId background = comp.scene().hot(comp.scene().root())->firstChild;
        for (int y = 50; y < 100; y += 8) {
            const NodeId stripe = comp.scene().createNode(NodeKind::Rect, background);
            QVERIFY(comp.scene().setGeometry(stripe, RectI{70, y, 100, 4}));
            QVERIFY(comp.scene().setColor(stripe, {1.0f, 1.0f, 1.0f, 1.0f}));
        }
        EffectsConfig cfg = comp.effectsConfig();
        cfg.blurEnabled = true;
        cfg.blurRadiusPx = 12;
        cfg.blurStrength = 1.0f;
        comp.setEffectsConfig(cfg);
        for (const char* const name : {"2", "3", "4"}) {
            QVERIFY(comp.createWorkspace(name).isValid());
        }
        ShmWindow win;
        ext_background_effect_surface_v1* effect = nullptr;
        const auto cleanup = qScopeGuard([&] {
            if (effect) {
                ext_background_effect_surface_v1_destroy(effect);
            }
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 140, 90, 0x20101010u));
        const ViewId view = comp.views().ids().front();
        comp.setViewFloating(view, isFloating);
        QVERIFY(comp.setViewGeometry(view, RectI{50, 30, 140, 90}, false, true, true));
        QVERIFY(comp.setViewSticky(view, true));
        effect = ext_background_effect_manager_v1_get_background_effect(scene.client.backgroundEffects, win.surface);
        const auto setBlur = [&](bool isBlurred) {
            wl_region* const region = wl_compositor_create_region(scene.client.compositor);
            if (isBlurred) {
                wl_region_add(region, 0, 0, 140, 90);
            }
            ext_background_effect_surface_v1_set_blur_region(effect, region);
            wl_region_destroy(region);
            wl_surface_commit(win.surface);
            scene.client.pump(comp);
        };
        // The stripes are the only sharp edges behind the window.
        const auto stripes = [&] {
            (void)scene.picture();
            const QImage image = scene.picture();
            std::int64_t sum = 0;
            for (int y = 1; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    sum += std::abs(image.pixelColor(x, y).green() - image.pixelColor(x, y - 1).green());
                }
            }
            return sum;
        };
        // No frame comes before this one, so the small pictures need a blurred backdrop that is not there yet.
        setBlur(true);
        if (isCube) {
            comp.setWorkspaceCube(true);
            comp.rotateWorkspaceCubeBy(45.0f, 0.0f);
            advanceSim(comp, scene.simNs, 5000);
        } else {
            comp.setWorkspaceOverview3D(true);
        }
        const std::int64_t blurred = stripes();
        setBlur(false);
        const std::int64_t sharp = stripes();
        QVERIFY2(blurred * 3 < sharp * 2,
                 qPrintable(QStringLiteral("%1 with blur, %2 without").arg(blurred).arg(sharp)));
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
#endif
    }

    /// A blur behind glass does not bring another part of the desktop into the glass.
    void aBlurBelowGlassShowsNoOtherPlace_data()
    {
        QTest::addColumn<bool>("isChips");
        QTest::addColumn<bool>("isMoving");
        for (const bool isMoving : {false, true}) {
            const char* const when = isMoving ? "in a switch" : "at rest";
            QTest::addRow("client blur %s", when) << false << isMoving;
            QTest::addRow("chips %s", when) << true << isMoving;
        }
    }

    void aBlurBelowGlassShowsNoOtherPlace()
    {
        QFETCH(const bool, isChips);
        QFETCH(const bool, isMoving);
#ifndef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
        if (!isChips) {
            QSKIP("Built without ext-background-effect-v1");
        }
#endif
        RectI glass{50, 60, 60, 60};
        // The right of the desktop, far from the windows, is dark in the first picture and bright in the second one.
        std::array<QImage, 2> pictures;
        for (const std::size_t isBright : {0u, 1u}) {
            PackScene scene;
            if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
                QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
            }
            QVERIFY(scene.init(false, {}));
            Compositor& comp = scene.comp;
            comp.setBackgroundColor({0.1f, 0.1f, 0.1f, 1.0f});
            const NodeId side =
                comp.scene().createNode(NodeKind::Rect, comp.scene().hot(comp.scene().root())->firstChild);
            QVERIFY(comp.scene().setGeometry(side, RectI{180, 0, 60, PackScene::kHeight}));
            const float light = isBright ? 1.0f : 0.1f;
            QVERIFY(comp.scene().setColor(side, {light, light, light, 1.0f}));
            EffectsConfig cfg = comp.effectsConfig();
            cfg.blurEnabled = true;
            cfg.blurRadiusPx = 6;
            cfg.blurStrength = 1.0f;
            comp.setEffectsConfig(cfg);
            TabIndicatorConfig indicator = comp.tabIndicatorConfig();
            indicator.enabled = true;
            indicator.style = TabIndicatorStyle::Chips;
            indicator.edge = TabIndicatorEdge::Left;
            comp.setTabIndicatorConfig(indicator);
            SurfaceDecorationController decorations;
            std::array<ShmWindow, 3> windows;
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
            ext_background_effect_surface_v1* effect = nullptr;
#endif
            const auto cleanup = qScopeGuard([&] {
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
                if (effect) {
                    ext_background_effect_surface_v1_destroy(effect);
                }
#endif
                std::ranges::for_each(windows, &ShmWindow::destroy);
                decorations.detach();
            });
            decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR),
                                          PhosphorFsLoader::LiveReload::Off);
            decorations.attach(comp, scene.renderer);
            PhosphorSurfaceShaders::DecorationProfile profile;
            profile.chain = QStringList{QStringLiteral("blur")};
            PhosphorSurfaceShaders::DecorationProfileTree tree;
            tree.setOverride(QStringLiteral("window.floating"), profile);
            decorations.setDecorationTree(tree);
            (void)decorations.requestBakePack(QStringLiteral("blur"));
            QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
            const WorkspaceId other = comp.createWorkspace("other");
            QVERIFY(other.isValid());

            const RectI tiled{40, 20, 90, 120};
            std::array<ViewId, 3> views;
            const auto open = [&](std::size_t i, const RectI& place) {
                if (!windows[i].createAndMap(scene.client, comp, place.width, place.height, 0x20101010u)) {
                    return false;
                }
                views[i] = comp.stackingOrder().back();
                comp.setViewFloating(views[i], i == 2);
                return comp.setViewGeometry(views[i], place, false, true, true);
            };
            QVERIFY(!isChips || open(0, tiled));
            QVERIFY(open(1, tiled));
            if (isChips) {
                const TabGroupId group = comp.createTabGroup(views[0]);
                QVERIFY(comp.addViewToTabGroup(group, views[1]));
                scene.client.pump(comp);
                RectI bar;
                std::vector<RectI> segments;
                QVERIFY(comp.computeTabIndicatorLayout(group, bar, segments));
                // The chips are at the right of the glass. A blur that takes the glass for the whole desktop shows the
                // bright side there.
                glass = RectI{bar.right() - 58, bar.y - 10, 60, std::max(60, bar.height + 20)};
            }
            // It opens last, so it is above the chips.
            QVERIFY(open(2, glass));
#ifdef PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT
            if (!isChips) {
                effect = ext_background_effect_manager_v1_get_background_effect(scene.client.backgroundEffects,
                                                                                windows[1].surface);
                wl_region* const region = wl_compositor_create_region(scene.client.compositor);
                wl_region_add(region, 0, 0, tiled.width, tiled.height);
                ext_background_effect_surface_v1_set_blur_region(effect, region);
                wl_region_destroy(region);
                wl_surface_commit(windows[1].surface);
                scene.client.pump(comp);
            }
#endif
            comp.focusView(ViewId{});
            for (int i = 0; i < 4; ++i) {
                pictures[isBright] = scene.picture();
            }
            if (isMoving) {
                // Not before: a window that opens is not in the picture at once.
                cfg = comp.effectsConfig();
                cfg.animationsEnabled = true;
                cfg.workspaceSwitchMs = 1000;
                comp.setEffectsConfig(cfg);
                QVERIFY(comp.activateWorkspace(other));
                QVERIFY(comp.isWorkspaceStreamActive());
                (void)scene.picture();
                pictures[isBright] = scene.picture();
            }
            QCOMPARE(pictures[isBright].pixelColor(210, 80).green() > 200, isBright == 1);
            // The pack makes the glass lighter than the desktop.
            const QColor edge = pictures[isBright].pixelColor(glass.x + 6, glass.bottom() - 6);
            QVERIFY2(!isSameColor(edge, pictures[isBright].pixelColor(4, 4), 6),
                     describe(edge, pictures[isBright].pixelColor(4, 4)).constData());
            QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
        }
        for (int y = glass.y; y < glass.bottom(); ++y) {
            for (int x = glass.x; x < glass.right(); ++x) {
                const QColor dark = pictures[0].pixelColor(x, y);
                const QColor bright = pictures[1].pixelColor(x, y);
                QVERIFY2(isSameColor(bright, dark, 2), describe(bright, dark).constData());
            }
        }
    }

    /// The window of the workspace that goes away keeps its moving border.
    void anAnimatedDecorationRunsInASwitch()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {}));
        Compositor& comp = scene.comp;
        SurfaceDecorationController decorations;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        PhosphorSurfaceShaders::DecorationProfile profile;
        profile.chain = QStringList{QStringLiteral("border-rgb")};
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window"), profile);
        decorations.setDecorationTree(tree);
        (void)decorations.requestBakePack(QStringLiteral("border-rgb"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(win.createAndMap(scene.client, comp, 140, 90, 0xFF8090A0u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{50, 30, 140, 90}, false, true, true));
        const auto secondsIn100Ms = [&] {
            const double before = decorations.viewTimeSeconds(view);
            advanceSim(comp, scene.simNs, 100);
            (void)scene.picture();
            return decorations.viewTimeSeconds(view) - before;
        };
        (void)scene.picture();
        QCOMPARE_GT(secondsIn100Ms(), 0.09);

        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.workspaceSwitchMs = 1000;
        comp.setEffectsConfig(cfg);
        QVERIFY(comp.activateWorkspace(comp.createWorkspace("other")));
        QCOMPARE_GT(secondsIn100Ms(), 0.09);
        QVERIFY(comp.isWorkspaceStreamActive());
        for (int i = 0; i < 20; ++i) {
            advanceSim(comp, scene.simNs, 100);
        }
        QVERIFY(!comp.isWorkspaceStreamActive());
        (void)scene.picture();
        QCOMPARE(secondsIn100Ms(), 0.0);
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

    void anAnimationThatReplacesAnotherStartsFromTheScreen_data()
    {
        QTest::addColumn<QString>("running");
        QTest::addColumn<QString>("next");
        QTest::addColumn<bool>("isDecorated");
        QTest::addColumn<double>("scale");
        QTest::addColumn<bool>("isHdr");
        for (const char* const running : {"tab", "morph", "stretch", "no pack", "open"}) {
            for (const char* const next : {"tab", "tab back", "close", "minimize"}) {
                if (qstrcmp(next, "tab back") == 0 && qstrcmp(running, "tab") != 0) {
                    continue;
                }
                for (const bool isDecorated : {false, true}) {
                    for (const double scale : {1.0, 1.5}) {
                        for (const bool isHdr : {false, true}) {
                            QTest::addRow("%s, %s, %s, %.1f, %s", running, next, isDecorated ? "decorated" : "plain",
                                          scale, isHdr ? "HDR" : "SDR")
                                << QString::fromLatin1(running) << QString::fromLatin1(next) << isDecorated << scale
                                << isHdr;
                        }
                    }
                }
            }
        }
    }

    /// The first frame of the new animation shows what the last frame of the old one showed.
    void anAnimationThatReplacesAnotherStartsFromTheScreen()
    {
        QFETCH(const QString, running);
        QFETCH(const QString, next);
        QFETCH(const bool, isDecorated);
        QFETCH(const double, scale);
        QFETCH(const bool, isHdr);
        namespace Paths = PhosphorAnimation::ProfilePaths;
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(isHdr,
                           {QStringLiteral("tab-fade"), QStringLiteral("window-morph"), QStringLiteral("stretch"),
                            QStringLiteral("popin"), QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        comp.setBackgroundColor({0.8f, 0.8f, 0.8f, 1.0f});
        SurfaceDecorationController decorations;
        std::array<ShmWindow, 3> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR), PhosphorFsLoader::LiveReload::Off);
        decorations.attach(comp, scene.renderer);
        QVERIFY(comp.setOutputScale(scene.out, scale));
        setPlainServerStyle(comp, 2);
        (void)decorations.requestBakePack(QStringLiteral("border"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        TabIndicatorConfig indicator = comp.tabIndicatorConfig();
        indicator.enabled = false;
        comp.setTabIndicatorConfig(indicator);
        const std::array colors{0xFF102040u, 0xFF90A060u, 0xFF803020u};
        std::vector<ViewId> views;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 48, 36, colors[i]));
            for (const ViewId view : comp.views().ids()) {
                if (!std::ranges::contains(views, view)) {
                    views.push_back(view);
                }
            }
            comp.setViewServerDecorations(views.back(), isDecorated);
            QVERIFY(comp.setViewGeometry(views.back(), RectI{12, 36, 48, 36}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(views[0]);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[1]) && comp.addViewToTabGroup(group, views[2])
                && comp.activateTabInGroup(group, views[0]));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, Paths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        assignMorphPack(scene.motion,
                        running == QLatin1StringView("stretch")       ? QStringLiteral("stretch")
                            : running == QLatin1StringView("no pack") ? QStringLiteral("none")
                                                                      : QStringLiteral("window-morph"));
        assignPack(scene.motion, Paths::WindowOpen, QStringLiteral("popin"));
        assignPack(scene.motion, Paths::WindowClose, QStringLiteral("fade"));
        assignPack(scene.motion, Paths::WindowMinimize, QStringLiteral("none"));
        scene.controller.syncCompositorFlags();

        ViewId view = views[0];
        if (running == QLatin1StringView("tab")) {
            QVERIFY(comp.activateTabInGroup(group, views[1]));
            view = views[1];
        } else if (running == QLatin1StringView("open")) {
            comp.startViewTransform2D(view, 0.8f, 0.8f, 0.0f, 1000);
        } else {
            QVERIFY(comp.setViewGeometry(view, RectI{80, 40, 48, 36}, false));
            QVERIFY(comp.activeLayoutCrossfadeForView(view));
        }
        advanceSim(comp, scene.simNs, 250);
        const QImage before = scene.picture();
        QVERIFY(!before.isNull());
        if (next == QLatin1StringView("tab")) {
            QVERIFY(comp.activateTabInGroup(group, views[2]));
            QCOMPARE(comp.activeTabSwitches().size(), std::size_t{1});
        } else if (next == QLatin1StringView("tab back")) {
            QVERIFY(comp.activateTabInGroup(group, views[0]));
            QCOMPARE(comp.activeTabSwitches().size(), std::size_t{1});
        } else if (next == QLatin1StringView("close")) {
            QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        } else {
            QVERIFY(comp.setViewMinimized(view, true));
            QVERIFY(!comp.ghosts().empty());
        }
        const QByteArray difference = exactDifference(scene.picture(), before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// Each output shows a part of the window.
    void aCloseInAMorphStartsFromTheScreenOfEachOutput()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade"), QStringLiteral("window-morph")}, /*twoOutputs=*/true));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(win.createAndMap(scene.client, comp, 100, 60, 0xFF102040u));
        const ViewId view = comp.views().ids().front();
        const std::int32_t edge = comp.outputs().hot(scene.out)->logicalGeometry.width;
        QVERIFY(comp.setViewGeometry(view, RectI{edge - 90, 30, 100, 60}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, QStringLiteral("window-morph"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(view, RectI{edge - 20, 50, 100, 60}, false));
        advanceSim(comp, scene.simNs, 300);
        const auto pictures = [&] {
            std::vector<QImage> all;
            if (scene.renderer.renderFrame(comp, ++scene.frameMs, true) != 0) {
                for (const OutputId id : comp.outputs().ids()) {
                    (void)scene.renderer.captureOutput(comp, id, all.emplace_back());
                }
            }
            return all;
        };
        const std::vector<QImage> before = pictures();
        QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
        comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        const std::vector<QImage> after = pictures();
        QCOMPARE(before.size(), std::size_t{2});
        QCOMPARE(after.size(), before.size());
        for (std::size_t i = 0; i < before.size(); ++i) {
            const QByteArray difference = exactDifference(after[i], before[i], 8);
            QVERIFY2(difference.isEmpty(), difference.constData());
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The picture of the closing window is complete, also where another window hides it.
    void aCoveredWindowClosesWithItsWholePicture()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade"), QStringLiteral("window-morph")}));
        Compositor& comp = scene.comp;
        std::array<ShmWindow, 2> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
        });
        QVERIFY(windows[0].createAndMap(scene.client, comp, 60, 40, 0xFF90A060u));
        const ViewId below = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 200, 120, 0xFF102040u));
        const ViewId above = comp.views().ids()[0] == below ? comp.views().ids()[1] : comp.views().ids()[0];
        QVERIFY(comp.setViewGeometry(below, RectI{30, 40, 60, 40}, false, true, true));
        QVERIFY(comp.setViewGeometry(above, RectI{10, 20, 200, 120}, false, true, true));
        comp.raiseView(above);
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, QStringLiteral("window-morph"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(below, RectI{90, 50, 60, 40}, false));
        advanceSim(comp, scene.simNs, 300);
        const RectI shown = comp.shownGeometry(below);
        const int x = shown.x + shown.width / 2;
        const int y = shown.y + shown.height / 2;
        comp.scene().setEnabled(comp.views().hot(above)->viewRootNode, false);
        const QColor visible = scene.shown(x, y);
        comp.scene().setEnabled(comp.views().hot(above)->viewRootNode, true);
        QVERIFY(!isSameColor(scene.shown(x, y), visible, 20));
        QVERIFY(comp.spawnCloseGhostIfEligible(below).isValid());
        comp.scene().setEnabled(comp.views().hot(below)->viewRootNode, false);
        comp.scene().setEnabled(comp.views().hot(above)->viewRootNode, false);
        const QColor closing = scene.shown(x, y);
        QVERIFY2(isSameColor(closing, visible, 6), describe(closing, visible).constData());
    }

    void aCloseStartsWithAllThatTheAnimationShows_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<int>("atMs");
        QTest::addColumn<double>("scale");
        QTest::addColumn<bool>("isHdr");
        struct Case
        {
            const char* pack;
            std::array<int, 2> times;
        };
        for (const Case& test :
             {Case{"fly-in", {250, 600}}, Case{"bounce", {150, 500}}, Case{"broken-glass", {300, 700}},
              Case{"stretch", {300, 800}}, Case{"fold", {300, 700}}, Case{"phosphor-stream", {300, 700}}}) {
            for (const int atMs : test.times) {
                for (const double scale : {1.0, 1.5}) {
                    for (const bool isHdr : {false, true}) {
                        QTest::addRow("%s, %d ms, %.1f, %s", test.pack, atMs, scale, isHdr ? "HDR" : "SDR")
                            << QString::fromLatin1(test.pack) << atMs << scale << isHdr;
                    }
                }
            }
        }
    }

    /// These packs draw far outside the place of the window.
    void aCloseStartsWithAllThatTheAnimationShows()
    {
        QFETCH(const QString, pack);
        QFETCH(const int, atMs);
        QFETCH(const double, scale);
        QFETCH(const bool, isHdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(isHdr, {pack, QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(comp.setOutputScale(scene.out, scale));
        QVERIFY(win.createAndMap(scene.client, comp, 48, 36, 0xFF90A060u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{80, 44, 48, 36}, false, true, true));
        const QImage empty = [&] {
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
            QImage image = scene.picture();
            comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, true);
            return image;
        }();
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        const bool isOpen = pack == QLatin1StringView("fly-in") || pack == QLatin1StringView("bounce")
            || pack == QLatin1StringView("broken-glass");
        assignMorphPack(scene.motion, isOpen ? QStringLiteral("none") : pack);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowOpen, pack);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        if (isOpen) {
            comp.startViewTransform2D(view, 1.0f, 1.0f, 0.0f, 1000);
        } else {
            QVERIFY(comp.setViewGeometry(view, RectI{20, 30, 60, 50}, false));
        }
        advanceSim(comp, scene.simNs, static_cast<std::uint64_t>(atMs));
        const std::uint64_t packDraws = scene.controller.augmentedDrawCount();
        const QImage before = scene.picture();
        QVERIFY(scene.controller.augmentedDrawCount() > packDraws);
        QVERIFY2(!exactDifference(before, empty, 8).isEmpty(), "The pack shows nothing");
        const GhostId ghost = comp.spawnCloseGhostIfEligible(view);
        QVERIFY(ghost.isValid());
        comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        const QByteArray difference = exactDifference(scene.picture(), before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());

        // The next pack gets a picture without a wide empty border.
        QRect visible;
        for (int y = 0; y < before.height(); ++y) {
            for (int x = 0; x < before.width(); ++x) {
                if (before.pixel(x, y) != empty.pixel(x, y)) {
                    visible |= QRect(x, y, 1, 1);
                }
            }
        }
        const RectI canvas = comp.activeGhost(ghost)->canvasRect;
        QVERIFY2(canvas.width * scale <= visible.width() * 1.5 + 40.0 * scale
                     && canvas.height * scale <= visible.height() * 1.5 + 40.0 * scale,
                 qPrintable(QStringLiteral("canvas %1 x %2, visible %3 x %4")
                                .arg(canvas.width)
                                .arg(canvas.height)
                                .arg(visible.width())
                                .arg(visible.height())));
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aCloseInAWobbleStartsFromTheScreen_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<double>("scale");
        for (const char* const pack : {"none", "wobble", "phosphor-vortex"}) {
            for (const double scale : {1.0, 1.5}) {
                QTest::addRow("%s, %.1f", pack, scale) << QString::fromLatin1(pack) << scale;
            }
        }
    }

    void aCloseInAWobbleStartsFromTheScreen()
    {
        QFETCH(const QString, pack);
        QFETCH(const double, scale);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(
            scene.init(false, {QStringLiteral("wobble"), QStringLiteral("phosphor-vortex"), QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(comp.setOutputScale(scene.out, scale));
        QVERIFY(win.createAndMap(scene.client, comp, 60, 40, 0xFF90A060u));
        const ViewId view = comp.views().ids().front();
        comp.setViewFloating(view, true);
        QVERIFY(comp.setViewGeometry(view, RectI{20, 30, 60, 40}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        EffectsConfig config = comp.effectsConfig();
        config.wobblyEnabled = true;
        comp.setEffectsConfig(config);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMove, pack);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        comp.injectPointerMotionAbsolute(10, 25.0, 35.0);
        QVERIFY(comp.beginInteractiveMove(view, BTN_LEFT));
        comp.injectPointerMotionAbsolute(20, 75.0, 55.0);
        advanceSim(comp, scene.simNs, 32);
        QVERIFY(comp.activeWobblyForView(view));
        const QImage before = scene.picture();
        QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
        comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        const QByteArray difference = exactDifference(scene.picture(), before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void glassStaysInAnAnimationThatReplacesAnother_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("isPrivate");
        for (const char* const pack : {"none", "window-morph"}) {
            for (const bool isPrivate : {false, true}) {
                QTest::addRow("%s, %s", pack, isPrivate ? "private" : "public")
                    << QString::fromLatin1(pack) << isPrivate;
            }
        }
    }

    /// The glass of a floating window shows the window behind it, also in the picture of the closing window.
    void glassStaysInAnAnimationThatReplacesAnother()
    {
        QFETCH(const QString, pack);
        QFETCH(const bool, isPrivate);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("fade"), QStringLiteral("window-morph")}));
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
        decorations.setDecorationTree(tree);
        (void)decorations.requestBakePack(QStringLiteral("blur"));
        QVERIFY(scene.renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(20000)));
        QVERIFY(windows[0].createAndMap(scene.client, comp, 110, 120, 0xFF90A060u));
        const ViewId behind = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 80, 60, 0x10101010u));
        const auto& ids = comp.views().ids();
        const ViewId front = ids[0] == behind ? ids[1] : ids[0];
        comp.setViewFloating(behind, false);
        comp.setViewFloating(front, true);
        QVERIFY(comp.setViewGeometry(behind, RectI{20, 20, 110, 120}, false, true, true));
        QVERIFY(comp.setViewGeometry(front, RectI{60, 40, 80, 60}, false, true, true));
        QVERIFY(comp.setViewPrivate(behind, isPrivate));
        for (int i = 0; i < 4; ++i) {
            (void)scene.picture();
        }
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, pack);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(front, RectI{100, 60, 80, 60}, false));
        advanceSim(comp, scene.simNs, 300);
        const QImage before = scene.picture();
        const GhostId ghost = comp.spawnCloseGhostIfEligible(front);
        QVERIFY(ghost.isValid());
        QCOMPARE(comp.activeGhost(ghost)->blockedFromScreencast, isPrivate);
        comp.scene().setEnabled(comp.views().hot(front)->viewRootNode, false);
        const QByteArray difference = exactDifference(scene.picture(), before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The part of the window outside the output comes into view on the way to the icon.
    void aWindowAtTheEdgeKeepsItsHiddenPart()
    {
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
        QVERIFY(win.createAndMap(scene.client, comp, 80, 60, 0xFF90A060u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{-50, 20, 80, 60}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, QStringLiteral("none"));
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowMinimize, QStringLiteral("none"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(view, RectI{-50, 40, 80, 60}, false));
        advanceSim(comp, scene.simNs, 300);
        QVERIFY(comp.setViewMinimized(view, true));
        QCOMPARE(comp.ghosts().size(), std::size_t{1});
        advanceSim(comp, scene.simNs, 400);
        const RectI shown = comp.shownGeometry(view);
        QVERIFY2(shown.x >= 0 && shown.width > 8, qPrintable(QStringLiteral("x %1").arg(shown.x)));
        const int y = shown.y + shown.height / 2;
        const QColor left = scene.shown(shown.x + 3, y);
        const QColor right = scene.shown(shown.x + shown.width - 4, y);
        QVERIFY2(isSameColor(left, right, 6), describe(left, right).constData());
        QVERIFY(!isSameColor(left, scene.shown(200, 10), 20));
    }

    void aMirroredWindowClosesWithItsOpacity_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::newRow("no pack") << QStringLiteral("none");
        QTest::newRow("window-morph") << QStringLiteral("window-morph");
    }

    /// Two outputs at the same place both draw the window.
    void aMirroredWindowClosesWithItsOpacity()
    {
        QFETCH(const QString, pack);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("window-morph"), QStringLiteral("fade")}, /*twoOutputs=*/true));
        Compositor& comp = scene.comp;
        ShmWindow win;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
        });
        QVERIFY(comp.setOutputMirror(comp.outputs().ids()[1], comp.outputs().ids()[0]));
        QVERIFY(win.createAndMap(scene.client, comp, 60, 40, 0xFF90A060u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{20, 30, 60, 40}, false, true, true));
        comp.setViewOpacity(view, 0.5f);
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, pack);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(view, RectI{80, 50, 60, 40}, false));
        advanceSim(comp, scene.simNs, 300);
        const QImage before = scene.picture();
        QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
        comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        const QByteArray difference = exactDifference(scene.picture(), before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());
    }

    void aCroppedWindowClosesOnTheOutputThatItLeaves_data()
    {
        aMirroredWindowClosesWithItsOpacity_data();
    }

    /// A tile of a strip goes to another output. Its crop there does not count on the first one.
    void aCroppedWindowClosesOnTheOutputThatItLeaves()
    {
        QFETCH(const QString, pack);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("window-morph"), QStringLiteral("fade")}, /*twoOutputs=*/true));
        Compositor& comp = scene.comp;
        ShmWindow win;
        RectI crop{0, 0, PackScene::kWidth, PackScene::kHeight};
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            comp.setPlacementObserver({});
        });
        QVERIFY(win.createAndMap(scene.client, comp, 80, 60, 0xFF90A060u));
        const ViewId view = comp.views().ids().front();
        comp.setViewFloating(view, false);
        comp.setPlacementObserver(PlacementObserver{
            .userData = &crop,
            .viewCrop =
                [](void* data, ViewId) {
                    return *static_cast<const RectI*>(data);
                },
        });
        QVERIFY(comp.setViewGeometry(view, RectI{150, 40, 80, 60}, false, true, true));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, pack);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        crop = RectI{PackScene::kWidth, 0, PackScene::kWidth, PackScene::kHeight};
        QVERIFY(comp.setViewGeometry(view, RectI{PackScene::kWidth + 20, 40, 80, 60}, false));
        comp.applyCommits();
        QCOMPARE(comp.viewCrop(view), crop);
        QVERIFY(comp.views().hot(view)->output != scene.out);
        advanceSim(comp, scene.simNs, 200);
        const QImage before = scene.picture();
        const QColor bare = before.pixelColor(10, 10);
        const RectI shown = comp.shownGeometry(view);
        QVERIFY(shown.x < PackScene::kWidth - 10);
        QVERIFY(!isSameColor(before.pixelColor(shown.x + 5, shown.y + 20), bare, 20));
        const GhostId ghost = comp.spawnCloseGhostIfEligible(view);
        QVERIFY(ghost.isValid());
        comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        const QByteArray difference = exactDifference(scene.picture(), before, 8);
        QVERIFY2(difference.isEmpty(), difference.constData());

        // The next new output can get the bit of the first one.
        const std::uint32_t bit = comp.outputs().hot(scene.out)->bitIndex;
        QVERIFY(comp.activeGhost(ghost)->isUncroppedOn(bit));
        scene.renderer.onOutputRemoved(scene.out);
        QVERIFY(comp.removeOutput(scene.out));
        QVERIFY(comp.activeGhost(ghost));
        QVERIFY(!comp.activeGhost(ghost)->isUncroppedOn(bit));
    }

    void aNewBufferIsInThePictureOfTheClosingWindow_data()
    {
        QTest::addColumn<bool>("isDmabuf");
        QTest::newRow("shm") << false;
        QTest::newRow("dma-buf") << true;
    }

    /// The client shows a new buffer after the last frame of the morph.
    void aNewBufferIsInThePictureOfTheClosingWindow()
    {
        QFETCH(const bool, isDmabuf);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/!isDmabuf)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        if (isDmabuf && (!scene.gpu.canImportDmabuf() || !scene.gpu.canExportDmabuf())) {
            QSKIP("The device has no dma-buf");
        }
        QVERIFY(scene.init(false, {QStringLiteral("window-morph"), QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        ShmWindow win;
        std::array<VulkanDmabuf, 2> buffers;
        const auto cleanup = qScopeGuard([&] {
            win.destroy();
            for (VulkanDmabuf& buffer : buffers) {
                buffer.reset();
            }
        });
        QVERIFY(win.createAndMap(scene.client, comp, 80, 60, 0xFF90A060u));
        const ViewId view = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(view, RectI{20, 40, 80, 60}, false, true, true));
        const auto commit = [&](std::size_t index, std::uint32_t color) {
            if (!isDmabuf) {
                return win.commitPainted(scene.client, comp, 80, 60, RectI{0, 0, 80, 60}, [color](int, int) {
                    return color;
                });
            }
            VulkanDmabuf& buffer = buffers[index];
            if (!buffer.create(scene.gpu, 80, 60, DRM_FORMAT_ARGB8888, color)
                || !buffer.importToWayland(scene.client.dmabuf)) {
                return false;
            }
            wl_surface_attach(win.surface, buffer.wlBuffer, 0, 0);
            wl_surface_damage_buffer(win.surface, 0, 0, 80, 60);
            wl_surface_commit(win.surface);
            scene.client.pump(comp);
            return true;
        };
        QVERIFY(commit(0, 0xFF90A060u));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, QStringLiteral("window-morph"));
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::WindowClose, QStringLiteral("fade"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(view, RectI{120, 50, 80, 60}, false));
        advanceSim(comp, scene.simNs, 900);
        const RectI shown = comp.shownGeometry(view);
        const int x = shown.x + shown.width / 2;
        const int y = shown.y + shown.height / 2;
        const QColor first = scene.shown(x, y);
        QVERIFY2(isSameColor(first, QColor(0x90, 0xA0, 0x60), 40),
                 describe(first, QColor(0x90, 0xA0, 0x60)).constData());
        QVERIFY(commit(1, 0xFF2030D0u));
        QVERIFY(comp.activeLayoutCrossfadeForView(view));
        QVERIFY(comp.spawnCloseGhostIfEligible(view).isValid());
        comp.scene().setEnabled(comp.views().hot(view)->viewRootNode, false);
        const QColor second = scene.shown(x, y);
        QVERIFY2(isSameColor(second, QColor(0x20, 0x30, 0xD0), 40),
                 describe(second, QColor(0x20, 0x30, 0xD0)).constData());
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// A tab pack draws the whole picture as its card, so an empty edge would be a gap between two cards.
    void thePictureOfATabInAMorphHasNoEmptyEdge()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("window-morph"), QStringLiteral("tab-slide")}));
        Compositor& comp = scene.comp;
        std::array<ShmWindow, 2> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
        });
        QVERIFY(windows[0].createAndMap(scene.client, comp, 60, 40, 0xFF90A060u));
        const ViewId first = comp.views().ids().front();
        QVERIFY(windows[1].createAndMap(scene.client, comp, 60, 40, 0xFF803020u));
        const ViewId second = comp.views().ids()[0] == first ? comp.views().ids()[1] : comp.views().ids()[0];
        for (const ViewId view : {first, second}) {
            QVERIFY(comp.setViewGeometry(view, RectI{30, 40, 60, 40}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(first);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, second) && comp.activateTabInGroup(group, first));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignMorphPack(scene.motion, QStringLiteral("window-morph"));
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-slide"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.setViewGeometry(first, RectI{100, 60, 60, 40}, false));
        advanceSim(comp, scene.simNs, 300);
        (void)scene.picture();
        const RectI shown = comp.shownGeometry(first);
        QVERIFY(comp.activateTabInGroup(group, second));
        QCOMPARE(comp.activeTabSwitches().size(), std::size_t{1});
        const RectI canvas = comp.activeTabSwitches().front().oldCanvas.roundedOut();
        QVERIFY2(shown.outset(1).intersected(canvas) == canvas,
                 qPrintable(QStringLiteral("window %1, %2, %3 x %4, picture %5, %6, %7 x %8")
                                .arg(shown.x)
                                .arg(shown.y)
                                .arg(shown.width)
                                .arg(shown.height)
                                .arg(canvas.x)
                                .arg(canvas.y)
                                .arg(canvas.width)
                                .arg(canvas.height)));
    }

    /// A window without draws gives no picture of what is behind it.
    void aHiddenTabDoesNotShowTheWindowBehindIt()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("tab-fade")}));
        Compositor& comp = scene.comp;
        std::array<ShmWindow, 4> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
        });
        const std::array colors{0xFF2030D0u, 0xFF90A060u, 0xFF90A060u, 0xFF90A060u};
        std::vector<ViewId> views;
        for (std::size_t i = 0; i < windows.size(); ++i) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 60, 40, colors[i]));
            for (const ViewId view : comp.views().ids()) {
                if (!std::ranges::contains(views, view)) {
                    views.push_back(view);
                }
            }
            comp.setViewFloating(views.back(), i != 0);
            QVERIFY(comp.setViewGeometry(views.back(), RectI{30, 40, 60, 40}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(views[1]);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[2]) && comp.addViewToTabGroup(group, views[3])
                && comp.activateTabInGroup(group, views[1]));
        (void)scene.picture();
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.activateTabInGroup(group, views[2]));
        advanceSim(comp, scene.simNs, 250);
        comp.scene().setEnabled(comp.views().hot(views[2])->viewRootNode, false);
        QVERIFY(comp.activateTabInGroup(group, views[3]));
        const QColor start = scene.shown(60, 60);
        QVERIFY2(isSameColor(start, QColor(0x90, 0xA0, 0x60), 20),
                 describe(start, QColor(0x90, 0xA0, 0x60)).constData());
    }

    /// The picture of a tab can show the private tab that it replaces. It then stays private.
    void aPictureWithAPrivateTabStaysPrivate()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(false, {QStringLiteral("tab-fade"), QStringLiteral("fade")}));
        Compositor& comp = scene.comp;
        std::array<ShmWindow, 3> windows;
        const auto cleanup = qScopeGuard([&] {
            for (ShmWindow& win : windows) {
                win.destroy();
            }
        });
        std::vector<ViewId> views;
        for (ShmWindow& win : windows) {
            QVERIFY(win.createAndMap(scene.client, comp, 60, 40, 0xFF102040u));
            for (const ViewId view : comp.views().ids()) {
                if (!std::ranges::contains(views, view)) {
                    views.push_back(view);
                }
            }
            QVERIFY(comp.setViewGeometry(views.back(), RectI{30, 40, 60, 40}, false, true, true));
        }
        const TabGroupId group = comp.createTabGroup(views[0]);
        QVERIFY(group.isValid() && comp.addViewToTabGroup(group, views[1]) && comp.addViewToTabGroup(group, views[2])
                && comp.activateTabInGroup(group, views[0]));
        QVERIFY(comp.setViewPrivate(views[0], true));
        enableAnimations(comp, 1000, 1000);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingTabSwitch, QStringLiteral("tab-fade"));
        scene.controller.syncCompositorFlags();
        QVERIFY(comp.activateTabInGroup(group, views[1]));
        advanceSim(comp, scene.simNs, 250);
        QVERIFY(comp.activateTabInGroup(group, views[2]));
        QCOMPARE(comp.activeTabSwitches().size(), std::size_t{1});
        QVERIFY(comp.activeTabSwitches().front().blockedFromScreencast);
        QVERIFY(comp.hasBlockedTabSwitch());
        advanceSim(comp, scene.simNs, 250);
        const GhostId ghost = comp.spawnCloseGhostIfEligible(views[2]);
        QVERIFY(ghost.isValid());
        QVERIFY(comp.activeGhost(ghost)->blockedFromScreencast);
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

    /// The pack of a strip changes only the part of the output that scrolls.
    void aStripPackStaysInItsPart()
    {
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(/*hdr=*/false, {QStringLiteral("strip-carousel")}));
        Compositor& comp = scene.comp;
        std::array<ShmWindow, 2> windows;
        const auto cleanup = qScopeGuard([&] {
            std::ranges::for_each(windows, &ShmWindow::destroy);
        });
        for (const std::size_t i : {0u, 1u}) {
            QVERIFY(windows[i].createAndMap(scene.client, comp, 80, 80, 0xFF808080u));
            const RectI frame{20 + static_cast<std::int32_t>(i) * 120, 40, 80, 80};
            QVERIFY(comp.setViewGeometry(comp.stackingOrder().back(), frame, false, true, true));
        }
        const QImage rest = scene.picture();
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingView, QStringLiteral("strip-carousel"));
        scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
        const std::array<RectI, 2> parts{RectI{0, 0, 120, PackScene::kHeight}, RectI{120, 0, 120, PackScene::kHeight}};
        const auto changesIn = [&](const QImage& now, const RectI& part) {
            int changed = 0;
            for (int y = part.y; y < part.bottom(); ++y) {
                for (int x = part.x; x < part.right(); ++x) {
                    changed += isSameColor(now.pixelColor(x, y), rest.pixelColor(x, y), 2) ? 0 : 1;
                }
            }
            return changed;
        };
        const auto nextPicture = [&] {
            scene.simNs += 32'000'000ULL;
            comp.setClockOverrideNs(scene.simNs);
            return scene.picture();
        };
        // No layout tells the places of the windows here, so only the pack changes the picture.
        QVERIFY(scene.motion.applyStripBatchDelta({.output = scene.out, .part = 1}, 900.0, /*verticalAxis=*/false,
                                                  parts[0], parts[0]));
        // The pack shows the speed, which grows over the first frames.
        (void)nextPicture();
        (void)nextPicture();
        std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        QImage now = nextPicture();
        QCOMPARE(scene.controller.augmentedDrawCount(), drawsBefore + 1);
        QCOMPARE_GT(changesIn(now, parts[0]), 0);
        QCOMPARE(changesIn(now, parts[1]), 0);

        // The other part starts later, and the strip of the first one goes on.
        QVERIFY(scene.motion.applyStripBatchDelta({.output = scene.out, .part = 2}, -900.0, /*verticalAxis=*/true,
                                                  parts[1], parts[1]));
        (void)nextPicture();
        (void)nextPicture();
        drawsBefore = scene.controller.augmentedDrawCount();
        now = nextPicture();
        QCOMPARE(scene.controller.augmentedDrawCount(), drawsBefore + 2);
        QVERIFY(scene.motion.stripOffset({.output = scene.out, .part = 1}) != 0.0);
        QCOMPARE_GT(changesIn(now, parts[0]), 0);
        QCOMPARE_GT(changesIn(now, parts[1]), 0);
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
    }

    void aStripPackShowsNoWindowOfTheNextPart_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("isHdr");
        for (const QString& pack :
             {QStringLiteral("strip-motion-blur"), QStringLiteral("strip-chromatic"), QStringLiteral("strip-jelly"),
              QStringLiteral("strip-carousel"), QStringLiteral("phosphor-gate")}) {
            QTest::addRow("%s on SDR", qPrintable(pack)) << pack << false;
            QTest::addRow("%s on HDR", qPrintable(pack)) << pack << true;
        }
    }

    /// A pack reads the pixels around each one, and it does not find those of the next part.
    void aStripPackShowsNoWindowOfTheNextPart()
    {
        QFETCH(const QString, pack);
        QFETCH(const bool, isHdr);
        const RectI part{0, 0, 120, PackScene::kHeight};
        std::array<QImage, 2> pictures;
        for (const std::size_t isBright : {0u, 1u}) {
            PackScene scene;
            if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
                QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
            }
            QVERIFY(scene.init(isHdr, {pack}));
            Compositor& comp = scene.comp;
            std::array<ShmWindow, 2> windows;
            const auto cleanup = qScopeGuard([&] {
                std::ranges::for_each(windows, &ShmWindow::destroy);
            });
            // The windows meet at the edge of the part.
            for (const std::size_t i : {0u, 1u}) {
                const std::uint32_t color = i == 0 ? 0xFF808080u : isBright ? 0xFFFFFFFFu : 0xFF000000u;
                QVERIFY(windows[i].createAndMap(scene.client, comp, 80, 80, color));
                QVERIFY(comp.setViewGeometry(comp.stackingOrder().back(),
                                             RectI{40 + static_cast<std::int32_t>(i) * 80, 40, 80, 80}, false, true,
                                             true));
            }
            const QImage rest = scene.picture();
            EffectsConfig cfg = comp.effectsConfig();
            cfg.animationsEnabled = true;
            comp.setEffectsConfig(cfg);
            assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingView, pack);
            scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
            QVERIFY(scene.motion.applyStripBatchDelta({.output = scene.out, .part = 1}, 900.0, /*verticalAxis=*/false,
                                                      part, part));
            const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
            for (int i = 0; i < 3; ++i) {
                scene.simNs += 32'000'000ULL;
                comp.setClockOverrideNs(scene.simNs);
                pictures[isBright] = scene.picture();
            }
            QCOMPARE(scene.controller.augmentedDrawCount(), drawsBefore + 3);
            QVERIFY(!pictures[isBright].isNull());
            int changed = 0;
            for (int y = 0; y < part.height; ++y) {
                for (int x = 0; x < part.width; ++x) {
                    changed += isSameColor(pictures[isBright].pixelColor(x, y), rest.pixelColor(x, y), 2) ? 0 : 1;
                }
            }
            QVERIFY2(changed > 0, "the pack does nothing");
            QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
        }
        for (int y = 0; y < part.height; ++y) {
            for (int x = 0; x < part.width; ++x) {
                const QColor dark = pictures[0].pixelColor(x, y);
                const QColor bright = pictures[1].pixelColor(x, y);
                QVERIFY2(isSameColor(bright, dark, 1), describe(bright, dark).constData());
            }
        }
    }

    void aStripPackLeavesTheWallpaperOfAPartStill_data()
    {
        aStripPackShowsNoWindowOfTheNextPart_data();
    }

    /// A pack moves the windows of a part, and the wallpaper between them stays.
    void aStripPackLeavesTheWallpaperOfAPartStill()
    {
        QFETCH(const QString, pack);
        QFETCH(const bool, isHdr);
        PackScene scene;
        if (!scene.gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + scene.gpu.lastError()));
        }
        QVERIFY(scene.init(isHdr, {pack}));
        Compositor& comp = scene.comp;
        // Stripes show each movement along the strip.
        for (std::int32_t x = 0; x < PackScene::kWidth; x += 12) {
            const NodeId stripe =
                comp.scene().createNode(NodeKind::Rect, comp.scene().hot(comp.scene().root())->firstChild);
            QVERIFY(comp.scene().setGeometry(stripe, RectI{x, 0, 6, PackScene::kHeight}));
            QVERIFY(comp.scene().setColor(stripe, {0.8f, 0.6f, 0.2f, 1.0f}));
        }
        ShmWindow window;
        const auto cleanup = qScopeGuard([&] {
            window.destroy();
        });
        QVERIFY(window.createAndMap(scene.client, comp, 60, 50, 0xFF808080u));
        QVERIFY(comp.setViewGeometry(comp.stackingOrder().back(), RectI{30, 10, 60, 50}, false, true, true));
        const QImage rest = scene.picture();
        QVERIFY(!isSameColor(rest.pixelColor(3, 120), rest.pixelColor(9, 120), 40));
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        comp.setEffectsConfig(cfg);
        assignPack(scene.motion, PhosphorAnimation::ProfilePaths::ScrollingView, pack);
        scene.motion.tickOutputClock(scene.out, scene.simNs, 60.0);
        const RectI part{0, 0, 120, PackScene::kHeight};
        QVERIFY(scene.motion.applyStripBatchDelta({.output = scene.out, .part = 1}, 900.0, /*verticalAxis=*/false, part,
                                                  part));
        QImage now;
        const std::uint64_t drawsBefore = scene.controller.augmentedDrawCount();
        for (int i = 0; i < 3; ++i) {
            scene.simNs += 32'000'000ULL;
            comp.setClockOverrideNs(scene.simNs);
            now = scene.picture();
        }
        QCOMPARE(scene.controller.augmentedDrawCount(), drawsBefore + 3);
        // The window is far above these rows.
        for (int y = 110; y < PackScene::kHeight; ++y) {
            for (int x = 0; x < PackScene::kWidth; ++x) {
                QVERIFY2(isSameColor(now.pixelColor(x, y), rest.pixelColor(x, y), 1),
                         describe(now.pixelColor(x, y), rest.pixelColor(x, y)).constData());
            }
        }
        QCOMPARE(scene.gpu.validationErrorCount(), std::uint64_t{0});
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
        QVERIFY(scene.motion.applyStripBatchDelta({scene.out}, 120.0, /*verticalAxis=*/false,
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
        QVERIFY(motion.applyStripBatchDelta({outId}, 120.0, /*verticalAxis=*/false, RectI{0, 0, 240, 160}));
        QVERIFY(motion.hasActiveStripAnimations());
        // Mid-flight retarget with PreserveVelocity.
        QVERIFY(motion.applyStripBatchDelta({outId}, 60.0, /*verticalAxis=*/false, RectI{0, 0, 240, 160}));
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
        motion.applyStripImmediateDelta({outId}, 10.0, /*verticalAxis=*/false, RectI{0, 0, 240, 160});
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
