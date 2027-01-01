// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/PointerTrailController.h>
#include <gpu/Renderer.h>

#include <PhosphorSurface/DecorationProfile.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QTemporaryDir>
#include <QtPlugin>
#include <QtTest>

#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
#include "pointer-warp-v1-client-protocol.h"
#endif

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

constexpr std::uint32_t kBtnLeft = 272u;

/// Headless backend with simulated hardware cursor support to verify Layer::Above cursor toggling.
class HwCursorTestBackend final : public IBackend
{
public:
    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "hwcursor-test";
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

    void hardwareCursorLimits(std::uint32_t& maxWidth, std::uint32_t& maxHeight) const noexcept override
    {
        maxWidth = 64;
        maxHeight = 64;
    }

    [[nodiscard]] bool usesHardwareCursor(OutputId output) const noexcept override
    {
        const auto it = m_hwCursorActive.find(output);
        return it != m_hwCursorActive.end() && it->second;
    }

    bool updateHardwareCursor(OutputId output, const SoftwareCursorState& cursor, const std::uint8_t* /*rgbaPixels*/,
                              std::int32_t width, std::int32_t height, std::int32_t /*stride*/,
                              std::uint64_t /*contentSerial*/) noexcept override
    {
        const bool active = cursor.visible && width > 0 && height > 0;
        m_hwCursorActive[output] = active;
        ++updateCalls;
        return active;
    }

    std::uint64_t updateCalls = 0;

private:
    std::unordered_map<OutputId, bool> m_hwCursorActive;
};

int createMemfd(std::size_t size)
{
    const int fd = memfd_create("phosphor-pointer-test-shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct TestShmSurface
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
    wp_pointer_warp_v1* warpMgr = nullptr;
#endif
    xdg_wm_base* wmBase = nullptr;
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    std::uint8_t* data = nullptr;
    std::size_t byteSize = 0;
    int fd = -1;
    std::uint32_t lastEnterSerial = 0;
    wl_surface* cursorSurface = nullptr;
    wl_shm_pool* cursorPool = nullptr;
    wl_buffer* cursorBuffer = nullptr;
    std::uint8_t* cursorData = nullptr;
    std::size_t cursorByteSize = 0;
    int cursorFd = -1;
    int cursorBufferReleaseCount = 0;

    static void onCursorBufferRelease(void* ud, wl_buffer*)
    {
        auto* self = static_cast<TestShmSurface*>(ud);
        ++self->cursorBufferReleaseCount;
    }

    static void onPointerEnter(void* ud, wl_pointer*, std::uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t)
    {
        auto* self = static_cast<TestShmSurface*>(ud);
        self->lastEnterSerial = serial;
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
    static void onPointerAxisRelativeDirection(void*, wl_pointer*, std::uint32_t, std::uint32_t)
    {
    }

    static void onSeatCapabilities(void* ud, wl_seat* s, std::uint32_t caps)
    {
        auto* self = static_cast<TestShmSurface*>(ud);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && !self->pointer) {
            self->pointer = wl_seat_get_pointer(s);
            static const wl_pointer_listener kPtrListener = []() {
                wl_pointer_listener l{};
                l.enter = &TestShmSurface::onPointerEnter;
                l.leave = &TestShmSurface::onPointerLeave;
                l.motion = &TestShmSurface::onPointerMotion;
                l.button = &TestShmSurface::onPointerButton;
                l.axis = &TestShmSurface::onPointerAxis;
                l.frame = &TestShmSurface::onPointerFrame;
                l.axis_source = &TestShmSurface::onPointerAxisSource;
                l.axis_stop = &TestShmSurface::onPointerAxisStop;
                l.axis_discrete = &TestShmSurface::onPointerAxisDiscrete;
                l.axis_value120 = &TestShmSurface::onPointerAxisValue120;
                l.axis_relative_direction = &TestShmSurface::onPointerAxisRelativeDirection;
                return l;
            }();
            wl_pointer_add_listener(self->pointer, &kPtrListener, self);
        }
    }
    static void onSeatName(void*, wl_seat*, const char*)
    {
    }

    static void onWmBasePing(void*, xdg_wm_base* base, std::uint32_t serial)
    {
        xdg_wm_base_pong(base, serial);
    }

    static void onXdgConfigure(void*, xdg_surface* xs, std::uint32_t serial)
    {
        xdg_surface_ack_configure(xs, serial);
    }

    static void onToplevelConfigure(void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*)
    {
    }
    static void onToplevelClose(void*, xdg_toplevel*)
    {
    }

    static void onRegistryGlobal(void* ud, wl_registry* reg, std::uint32_t name, const char* iface,
                                 std::uint32_t version)
    {
        auto* self = static_cast<TestShmSurface*>(ud);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1u));
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            self->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 7u)));
            static constexpr wl_seat_listener kSeatListener{&TestShmSurface::onSeatCapabilities,
                                                            &TestShmSurface::onSeatName};
            wl_seat_add_listener(self->seat, &kSeatListener, self);
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 2u)));
            static constexpr xdg_wm_base_listener kWmListener{&TestShmSurface::onWmBasePing};
            xdg_wm_base_add_listener(self->wmBase, &kWmListener, self);
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
        } else if (std::strcmp(iface, wp_pointer_warp_v1_interface.name) == 0) {
            self->warpMgr = static_cast<wp_pointer_warp_v1*>(
                wl_registry_bind(reg, name, &wp_pointer_warp_v1_interface, std::min(version, 1u)));
#endif
        }
    }

    static void onRegistryRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    void pump(Compositor& comp, int steps = 12)
    {
        if (!display) {
            return;
        }
        wl_display_flush(display);
        for (int i = 0; i < steps; ++i) {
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

    bool create(const std::string& socketName, Compositor& comp, std::int32_t w, std::int32_t h,
                std::uint32_t argbPixel, bool asToplevel = false, std::uint32_t shmFormat = WL_SHM_FORMAT_ARGB8888)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        static const wl_registry_listener kRegListener = {&TestShmSurface::onRegistryGlobal,
                                                          &TestShmSurface::onRegistryRemove};
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegListener, this);

        for (int i = 0; i < 16 && (!compositor || !shm || (asToplevel && !wmBase)); ++i) {
            pump(comp, 1);
        }
        if (!compositor || !shm || (asToplevel && !wmBase)) {
            return false;
        }

        const std::int32_t stride = w * 4;
        byteSize = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = createMemfd(byteSize);
        if (fd < 0) {
            return false;
        }
        void* mem = mmap(nullptr, byteSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            return false;
        }
        data = static_cast<std::uint8_t*>(mem);
        auto* px = reinterpret_cast<std::uint32_t*>(data);
        for (std::int32_t i = 0; i < w * h; ++i) {
            px[i] = argbPixel;
        }

        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(byteSize));
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, shmFormat);
        surface = wl_compositor_create_surface(compositor);
        if (asToplevel) {
            xdgSurface = xdg_wm_base_get_xdg_surface(wmBase, surface);
            static constexpr xdg_surface_listener kXsl{&TestShmSurface::onXdgConfigure};
            xdg_surface_add_listener(xdgSurface, &kXsl, this);
            toplevel = xdg_surface_get_toplevel(xdgSurface);
            static constexpr xdg_toplevel_listener kXtl{&TestShmSurface::onToplevelConfigure,
                                                        &TestShmSurface::onToplevelClose, nullptr, nullptr};
            xdg_toplevel_add_listener(toplevel, &kXtl, this);
            wl_surface_commit(surface);
            pump(comp, 8);
        }
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        pump(comp, 8);
        return true;
    }

    bool setPointerCursor(Compositor& comp, std::int32_t w, std::int32_t h, std::uint32_t argbPixel)
    {
        if (!pointer || lastEnterSerial == 0 || !compositor || !shm) {
            return false;
        }
        const std::int32_t stride = w * 4;
        cursorByteSize = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        cursorFd = createMemfd(cursorByteSize);
        if (cursorFd < 0) {
            return false;
        }
        void* mem = mmap(nullptr, cursorByteSize, PROT_READ | PROT_WRITE, MAP_SHARED, cursorFd, 0);
        if (mem == MAP_FAILED) {
            return false;
        }
        cursorData = static_cast<std::uint8_t*>(mem);
        auto* px = reinterpret_cast<std::uint32_t*>(cursorData);
        for (std::int32_t i = 0; i < w * h; ++i) {
            px[i] = argbPixel;
        }
        cursorPool = wl_shm_create_pool(shm, cursorFd, static_cast<std::int32_t>(cursorByteSize));
        cursorBuffer = wl_shm_pool_create_buffer(cursorPool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        static constexpr wl_buffer_listener kBufListener{&TestShmSurface::onCursorBufferRelease};
        wl_buffer_add_listener(cursorBuffer, &kBufListener, this);
        cursorSurface = wl_compositor_create_surface(compositor);
        wl_surface_attach(cursorSurface, cursorBuffer, 0, 0);
        wl_surface_damage_buffer(cursorSurface, 0, 0, w, h);
        wl_surface_commit(cursorSurface);
        wl_pointer_set_cursor(pointer, lastEnterSerial, cursorSurface, 0, 0);
        pump(comp, 8);
        return true;
    }

    void destroy()
    {
        if (cursorSurface) {
            wl_surface_destroy(cursorSurface);
            cursorSurface = nullptr;
        }
        if (cursorBuffer) {
            wl_buffer_destroy(cursorBuffer);
            cursorBuffer = nullptr;
        }
        if (cursorPool) {
            wl_shm_pool_destroy(cursorPool);
            cursorPool = nullptr;
        }
        if (cursorData && cursorByteSize > 0) {
            munmap(cursorData, cursorByteSize);
            cursorData = nullptr;
        }
        if (cursorFd >= 0) {
            close(cursorFd);
            cursorFd = -1;
        }
#ifdef PHOSPHOR_HAVE_WP_POINTER_WARP
        if (warpMgr) {
            wp_pointer_warp_v1_destroy(warpMgr);
            warpMgr = nullptr;
        }
#endif
        if (pointer) {
            wl_pointer_destroy(pointer);
            pointer = nullptr;
        }
        if (seat) {
            wl_seat_destroy(seat);
            seat = nullptr;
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
        if (data && byteSize > 0) {
            munmap(data, byteSize);
            data = nullptr;
        }
        if (fd >= 0) {
            close(fd);
            fd = -1;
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

    ~TestShmSurface()
    {
        destroy();
    }
};

struct PointerTestEnv
{
    QTemporaryDir runtimeDir;
    QByteArray prevRuntimeDir;
    bool hadRuntimeDir = false;
    bool runtimeDirSwapped = false;
    GpuDevice device;
    Compositor compositor;
    Renderer renderer;
    PointerTrailController controller;
    OutputId outputId;
    HwCursorTestBackend* hwBackend = nullptr;
    bool ok = false;

    bool init(std::int32_t w = 640, std::int32_t h = 480, double scale = 1.0, bool useHwCursorBackend = false,
              const QString& packsDir = QString::fromUtf8(PHOSPHOR_POINTER_PACKS_DIR))
    {
        if (!runtimeDir.isValid()) {
            return false;
        }
        hadRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        if (hadRuntimeDir) {
            prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        }
        qputenv("XDG_RUNTIME_DIR", runtimeDir.path().toUtf8());
        runtimeDirSwapped = true;
        if (!device.initVulkan()) {
            return false;
        }
        OutputSpec spec;
        spec.name = "HEADLESS-PTR-1";
        spec.width = w;
        spec.height = h;
        spec.scale = scale;
        spec.hdrCapable = true;
        spec.x = 0;
        spec.y = 0;

        std::unique_ptr<IBackend> backend;
        HeadlessBackend* headlessPtr = nullptr;
        if (useHwCursorBackend) {
            auto hw = std::make_unique<HwCursorTestBackend>();
            hwBackend = hw.get();
            backend = std::move(hw);
        } else {
            auto hb = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
            headlessPtr = hb.get();
            backend = std::move(hb);
        }
        if (!compositor.init(std::move(backend))) {
            return false;
        }
        compositor.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});

        if (headlessPtr && !headlessPtr->createdOutputs().empty()) {
            outputId = headlessPtr->createdOutputs().front();
        } else {
            outputId = compositor.addOutput(spec);
        }
        if (!outputId.isValid()) {
            return false;
        }

        if (!renderer.init(&device)) {
            return false;
        }
        renderer.attachCompositor(compositor);
        renderer.onOutputAdded(outputId, w, h);

        controller.attach(compositor, renderer);
        controller.addPackSearchPath(packsDir);

        SoftwareCursorState cur;
        cur.logicalX = 80;
        cur.logicalY = 80;
        cur.hotspotX = 0;
        cur.hotspotY = 0;
        cur.width = 16;
        cur.height = 16;
        cur.fallbackColor = {0.2f, 0.2f, 0.2f, 1.0f};
        cur.visible = true;
        compositor.setSoftwareCursor(cur);

        ok = true;
        return true;
    }

    ~PointerTestEnv()
    {
        controller.detach();
        renderer.detachCompositor(compositor);
        renderer.shutdown();
        compositor.shutdown();
        device.shutdown();
        if (runtimeDirSwapped) {
            if (hadRuntimeDir) {
                qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
            } else {
                qunsetenv("XDG_RUNTIME_DIR");
            }
        }
    }
};

bool waitForAllReady(AsyncShaderBaker& baker, int timeoutMs = 15000)
{
    return baker.waitForIdle(std::chrono::milliseconds(timeoutMs));
}

bool isPackBakedReady(AsyncShaderBaker& baker, std::uint64_t progId)
{
    const auto prog = baker.lookup(progId);
    return prog.has_value() && prog->state == ShaderBakeState::Ready;
}

std::uint32_t renderDrivenFrame(PointerTestEnv& env, std::uint32_t timestampMs, bool forceRenderAll = false)
{
    if (env.device.rhi()) {
        env.device.rhi()->finish();
    }
    return env.renderer.renderFrame(env.compositor, timestampMs, forceRenderAll);
}

PhosphorSurfaceShaders::DecorationProfile makeSinglePackProfile(const QString& packId, const QVariantMap& params = {})
{
    PhosphorSurfaceShaders::DecorationProfile prof;
    prof.chain = QStringList{packId};
    if (!params.isEmpty()) {
        QVariantMap allParams;
        allParams.insert(packId, params);
        prof.parameters = allParams;
    }
    return prof;
}

int countBrightPixelsInRect(const QImage& img, const QRect& rect, int minChannelThreshold = 20)
{
    const QRect clipped = rect.intersected(img.rect());
    int count = 0;
    for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
        for (int x = clipped.left(); x <= clipped.right(); ++x) {
            const QRgb p = img.pixel(x, y);
            if (qRed(p) >= minChannelThreshold || qGreen(p) >= minChannelThreshold || qBlue(p) >= minChannelThreshold) {
                ++count;
            }
        }
    }
    return count;
}

int countMagentaPixelsInRect(const QImage& img, const QRect& rect)
{
    const QRect clipped = rect.intersected(img.rect());
    int count = 0;
    for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
        for (int x = clipped.left(); x <= clipped.right(); ++x) {
            const QRgb p = img.pixel(x, y);
            if (qRed(p) >= 40 && qBlue(p) >= 40 && qRed(p) > qGreen(p) + 20 && qBlue(p) > qGreen(p) + 20) {
                ++count;
            }
        }
    }
    return count;
}

/// Writes the packs "flat" and "flat-multipass" to @p dir. Each draws the GLSL color @p color around the pointer.
bool writeFlatPacks(const QString& dir, const QString& color, const QByteArray& functions = {})
{
    const auto write = [](const QString& path, const QByteArray& content) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(content) == content.size();
    };
    const QByteArray value = color.toUtf8();
    const QByteArray start = "#version 450\n#include <pointer_uniforms.glsl>\n";
    if (!QFile::link(QString::fromUtf8(PHOSPHOR_POINTER_PACKS_DIR) + QStringLiteral("/shared"),
                     dir + QStringLiteral("/shared"))) {
        return false;
    }
    for (const bool multipass : {false, true}) {
        const QByteArray id = multipass ? "flat-multipass" : "flat";
        const QString pack = dir + QLatin1Char('/') + QString::fromUtf8(id);
        const QByteArray buffers = multipass ? R"("multipass": true, "bufferShaders": ["buffer.frag"],)" : "";
        const QByteArray metadata = R"({"id": ")" + id + R"(", "name": "Flat", "description": "One color.",
            "author": "Test", "version": "1.0", "category": "Test", "fragmentShader": "effect.frag",
            "needsCursor": true, )"
            + buffers
            + R"("layer": "above", "reach": 60, "trailSeconds": 5.0, "trailWindowSeconds": 0.5, "parameters": []})";
        const QByteArray effect = multipass
            ? "#include <pointer_multipass.glsl>\nvec4 pPointer(vec2 uv) { return texture(iChannel0, uv); }\n"
            : functions + "vec4 pPointer(vec2 uv) { return " + value + "; }\n";
        if (!QDir().mkpath(pack) || !write(pack + QStringLiteral("/metadata.json"), metadata)
            || !write(pack + QStringLiteral("/effect.frag"), effect)
            || (multipass
                && !write(pack + QStringLiteral("/buffer.frag"),
                          start + "layout(location = 0) out vec4 fragColor;\nvoid main() { fragColor = " + value
                              + "; }\n"))) {
            return false;
        }
    }
    return true;
}

} // namespace

class Phase12PointerPacksTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testBakeAll17PointerPacksOffMainThread()
    {
        PointerTestEnv env;
        if (!env.init()) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const QStringList ids = env.controller.availablePackIds();
        QCOMPARE(ids.size(), 17);

        const int queued = env.controller.requestBakeAllPacks();
        QCOMPARE(queued, 17);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker(), 30000));

        QCOMPARE(env.renderer.shaderBaker().mainThreadBakeCount(), 0ULL);

        for (const QString& id : ids) {
            const std::uint64_t progId = env.controller.requestBakePack(id);
            QVERIFY2(progId != 0, qPrintable(QStringLiteral("Missing program id for pack %1").arg(id)));
            const auto prog = env.renderer.shaderBaker().lookup(progId);
            QVERIFY2(prog.has_value(), qPrintable(QStringLiteral("Missing bake record for pack %1").arg(id)));
            QVERIFY2(prog->state == ShaderBakeState::Ready,
                     qPrintable(QStringLiteral("Pack %1 failed bake: %2").arg(id, prog->error)));
            QVERIFY(prog->vertexShader.isValid());
            QVERIFY(prog->fragmentShader.isValid());
        }
    }

    void aPackDrawsTheColorThatItNames_data()
    {
        QTest::addColumn<QString>("pack");
        QTest::addColumn<bool>("hdr");
        QTest::addColumn<QColor>("color");
        for (const QString& pack : {QStringLiteral("flat"), QStringLiteral("flat-multipass")}) {
            for (const bool hdr : {false, true}) {
                const char* const output = hdr ? "HDR" : "SDR";
                QTest::addRow("%s, gray on %s", qPrintable(pack), output) << pack << hdr << QColor(128, 128, 128);
                QTest::addRow("%s, orange on %s", qPrintable(pack), output) << pack << hdr << QColor(224, 128, 32);
            }
        }
    }

    void aPackDrawsTheColorThatItNames()
    {
        QFETCH(const QString, pack);
        QFETCH(const bool, hdr);
        QFETCH(const QColor, color);
        QTemporaryDir packs;
        QVERIFY(packs.isValid()
                && writeFlatPacks(
                    packs.path(),
                    QStringLiteral("vec4(%1, %2, %3, 1.0)").arg(color.redF()).arg(color.greenF()).arg(color.blueF())));
        PointerTestEnv env;
        if (!env.init(640, 480, 1.0, false, packs.path())) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }
        QVERIFY(env.compositor.setOutputHdr(env.outputId, hdr));
        const std::uint64_t program = env.controller.requestBakePack(pack);
        QVERIFY(program != 0 && waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), program));

        // The background has the same color first, so it shows what the output gets for this color.
        const auto shown = [&](std::uint32_t time) {
            QImage image;
            renderDrivenFrame(env, time, /*forceRenderAll=*/true);
            return env.renderer.captureOutput(env.compositor, env.outputId, image) ? image.pixelColor(300, 180)
                                                                                   : QColor();
        };
        env.compositor.setBackgroundColor({color.redF(), color.greenF(), color.blueF(), 1.0f});
        const QColor wanted = shown(50);
        env.compositor.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
        QCOMPARE(shown(60), QColor(0, 0, 0));

        env.controller.setPointerChain(makeSinglePackProfile(pack));
        env.compositor.injectPointerMotionAbsolute(100, 280.0, 200.0);
        env.compositor.injectPointerMotionAbsolute(116, 320.0, 200.0);
        const QColor drawn = shown(132);
        QVERIFY(env.controller.augmentedDrawCount() >= 1ULL);
        QVERIFY2(std::abs(drawn.red() - wanted.red()) <= 2 && std::abs(drawn.green() - wanted.green()) <= 2
                     && std::abs(drawn.blue() - wanted.blue()) <= 2,
                 qPrintable(QStringLiteral("drawn %1, wanted %2").arg(drawn.name(), wanted.name())));
    }

    void aPackKeepsTheColorsOfAnHdrCursor_data()
    {
        QTest::addColumn<bool>("hdr");
        QTest::newRow("SDR") << false;
        QTest::newRow("HDR") << true;
    }

    void aPackKeepsTheColorsOfAnHdrCursor()
    {
        QFETCH(const bool, hdr);
        QTemporaryDir packs;
        QVERIFY(
            packs.isValid()
            && writeFlatPacks(packs.path(), QStringLiteral("cursorColor()"),
                              QByteArrayLiteral("vec4 cursorColor() {\n"
                                                "    vec4 c = phosphorNoteContent(texture(uCursorSprite, vec2(0.5)));\n"
                                                "    return premulAccumulated(c.rgb, c.a);\n"
                                                "}\n")));
        PointerTestEnv env;
        if (!env.init(640, 480, 1.0, false, packs.path())) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }
        QVERIFY(env.compositor.setOutputHdr(env.outputId, hdr));
        const std::uint64_t program = env.controller.requestBakePack(QStringLiteral("flat"));
        QVERIFY(program != 0 && waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), program));
        TestShmSurface client;
        QVERIFY(client.create(env.compositor.display().socketName(), env.compositor, 640, 480, 0xFF000000u,
                              /*asToplevel=*/true));
        env.compositor.injectPointerMotionAbsolute(80, 280.0, 200.0);
        client.pump(env.compositor, 8);
        // An orange that is brighter than the white of SDR.
        QVERIFY(client.setPointerCursor(env.compositor, 20, 20, 0xFFB08860u));
        SurfaceHot* const cursor = env.compositor.surfaces().hot(env.compositor.softwareCursor().surface);
        QVERIFY(cursor != nullptr);
        cursor->committed.hasColorDescription = true;
        cursor->committed.colorDescription = makeHdrPqImageDescription(1000.0f, 400.0f, 0.005f, 203.0f);
        const auto shown = [&](std::uint32_t time, int x, int y) {
            QImage image;
            renderDrivenFrame(env, time, /*forceRenderAll=*/true);
            return env.renderer.captureOutput(env.compositor, env.outputId, image) ? image.pixelColor(x, y) : QColor();
        };
        const QColor wanted = shown(90, 290, 210);
        QVERIFY(wanted != QColor(0, 0, 0));
        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("flat")));
        env.compositor.injectPointerMotionAbsolute(100, 280.0, 200.0);
        env.compositor.injectPointerMotionAbsolute(116, 320.0, 200.0);
        const QColor drawn = shown(132, 300, 180);
        QVERIFY(env.controller.augmentedDrawCount() >= 1ULL);
        QVERIFY2(std::abs(drawn.red() - wanted.red()) <= 2 && std::abs(drawn.green() - wanted.green()) <= 2
                     && std::abs(drawn.blue() - wanted.blue()) <= 2,
                 qPrintable(QStringLiteral("drawn %1, wanted %2").arg(drawn.name(), wanted.name())));
    }

    void testCometMotionTrailDamageInflationAndZeroCostIdle()
    {
        PointerTestEnv env;
        if (!env.init(640, 480)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("comet"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));

        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("comet")));

        // Initial frame with no motion must remain idle with zero pointer draws.
        renderDrivenFrame(env, 100, /*forceRenderAll=*/true);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);
        QCOMPARE(env.controller.augmentedDrawCount(), 0ULL);

        // Sweep the pointer horizontally across y = 200 to build a visible comet stroke.
        std::uint32_t t = 100;
        for (int step = 0; step < 10; ++step) {
            t += 16;
            env.compositor.injectPointerMotionAbsolute(t, 120.0 + step * 24.0, 200.0);
        }

        QVERIFY(renderDrivenFrame(env, t + 16) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QVERIFY(env.compositor.hasActivePointerTrail(env.outputId));
        QVERIFY(env.controller.augmentedDrawCount() >= 1ULL);

        const QRectF dmgPx = env.controller.lastDamagePxOnOutput(env.outputId);
        QVERIFY(!dmgPx.isEmpty());
        // Inflated damage around the stroke must stay bounded below the full 640x480 output.
        QVERIFY(dmgPx.height() < 420.0);

        QImage activeImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, activeImg));
        // Sample strictly behind the cursor tip (x = 336, y = 200) along the stroke.
        const int trailPixels = countBrightPixelsInRect(activeImg, QRect(140, 180, 170, 40), 25);
        QVERIFY2(trailPixels >= 40,
                 qPrintable(QStringLiteral("Expected visible comet trail pixels, got %1").arg(trailPixels)));

        // Advance well past comet's 0.8s trailSeconds so one cleanup frame clears the trail.
        const std::uint64_t drawsBeforeIdle = env.controller.augmentedDrawCount();
        QVERIFY(renderDrivenFrame(env, t + 2500) >= 1U);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);
        QCOMPARE(env.compositor.hasActivePointerTrail(env.outputId), false);
        QCOMPARE(env.controller.augmentedDrawCount(), drawsBeforeIdle);

        QImage clearedImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, clearedImg));
        const int leftoverPixels = countBrightPixelsInRect(clearedImg, QRect(140, 180, 170, 40), 25);
        QCOMPARE(leftoverPixels, 0);

        // Subsequent idle frame emits zero damage and skips GPU rendering completely.
        const std::uint64_t skippedBefore = env.renderer.stats().outputsSkippedNoDamage;
        const std::uint32_t rendered = renderDrivenFrame(env, t + 2600);
        QCOMPARE(rendered, 0U);
        QVERIFY(env.renderer.stats().outputsSkippedNoDamage > skippedBefore);
        QCOMPARE(env.controller.augmentedDrawCount(), drawsBeforeIdle);
    }

    void testClickRippleAboveLayerAndSoftwareCursorToggle()
    {
        PointerTestEnv env;
        if (!env.init(640, 480, 1.0, /*useHwCursorBackend=*/true)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("click-ripple"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));

        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("click-ripple")));

        // Verify hardware cursor stays enabled while idle.
        renderDrivenFrame(env, 100, /*forceRenderAll=*/true);
        QVERIFY(env.hwBackend->usesHardwareCursor(env.outputId));
        QCOMPARE(env.compositor.isPointerForcingSoftwareCursor(env.outputId), false);

        // Move to (320, 240) and click left button.
        env.compositor.injectPointerMotionAbsolute(120, 320.0, 240.0);
        env.compositor.injectPointerButton(140, kBtnLeft, true);
        env.compositor.injectPointerButton(160, kBtnLeft, false);

        // Render during the expanding ripple (80 ms after press).
        QVERIFY(renderDrivenFrame(env, 220) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QVERIFY(env.compositor.isPointerForcingSoftwareCursor(env.outputId));
        QCOMPARE(env.hwBackend->usesHardwareCursor(env.outputId), false);

        // Verify software cursor precedes the Above PointerTrailPass in OutputFramePlan draws.
        OutputFramePlan inspectPlan(env.compositor.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(env.compositor, env.outputId, fullDmg, env.compositor.softwareCursor(),
                             DebugRenderMode::None, env.compositor.backgroundColor(), env.compositor.frameArena(),
                             inspectPlan);
        env.controller.augmentOutputPlan(env.compositor, inspectPlan);

        int cursorIdx = -1;
        int pointerIdx = -1;
        for (std::size_t i = 0; i < inspectPlan.draws.size(); ++i) {
            if (inspectPlan.draws[i].isSoftwareCursor) {
                cursorIdx = static_cast<int>(i);
            } else if (inspectPlan.draws[i].op == DrawOpKind::PointerTrailPass) {
                pointerIdx = static_cast<int>(i);
            }
        }
        QVERIFY(cursorIdx >= 0);
        QVERIFY(pointerIdx > cursorIdx);

        // Verify visible ripple ring pixels around the click center outside the 16x16 cursor box.
        QImage rippleImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, rippleImg));
        const int ringPixels = countBrightPixelsInRect(rippleImg, QRect(220, 140, 200, 90), 20);
        QVERIFY2(ringPixels >= 20,
                 qPrintable(QStringLiteral("Expected visible click-ripple ring pixels, got %1").arg(ringPixels)));

        // Advance past the 0.9s trailSeconds so hardware cursor engages again cleanly.
        renderDrivenFrame(env, 2500);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);
        QCOMPARE(env.compositor.isPointerForcingSoftwareCursor(env.outputId), false);
        QVERIFY(env.hwBackend->usesHardwareCursor(env.outputId));
    }

    void testEchoCursorSpriteBinding11AndBelowLayerOrder()
    {
        PointerTestEnv env;
        if (!env.init(640, 480, 1.0, /*useHwCursorBackend=*/true)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("echo"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));

        // Map a dark Wayland toplevel window and set a real 20x20 opaque magenta (#FFFF00FF) wl_pointer cursor sprite.
        TestShmSurface cursorClient;
        QVERIFY(cursorClient.create(env.compositor.display().socketName(), env.compositor, 640, 480, 0xFF000000u,
                                    /*asToplevel=*/true));
        env.compositor.injectPointerMotionAbsolute(80, 100.0, 220.0);
        cursorClient.pump(env.compositor, 8);
        QVERIFY(cursorClient.lastEnterSerial != 0);

        // Configure echo BEFORE committing the cursor while idle on a hardware-cursor backend.
        QVariantMap echoParams;
        echoParams.insert(QStringLiteral("tint"), 0.0);
        echoParams.insert(QStringLiteral("glow"), 0.0);
        echoParams.insert(QStringLiteral("opacity"), 1.0);
        echoParams.insert(QStringLiteral("echoes"), 8.0);
        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("echo"), echoParams));

        QVERIFY(cursorClient.setPointerCursor(env.compositor, 20, 20, 0xFFFF00FFu));
        const SurfaceId cursorSurfId = env.compositor.softwareCursor().surface;
        QVERIFY(cursorSurfId.isValid());

        // Render an idle frame first. Renderer must eagerly upload the SHM cursor texture and release wl_buffer.
        renderDrivenFrame(env, 100, /*forceRenderAll=*/false);
        cursorClient.pump(env.compositor, 8);
        QVERIFY(env.compositor.pointerNeedsCursorSprite());
        QVERIFY(env.hwBackend->usesHardwareCursor(env.outputId));
        QVERIFY(cursorClient.cursorBufferReleaseCount >= 1);

        std::uint32_t t = 100;
        for (int step = 0; step < 10; ++step) {
            t += 20;
            env.compositor.injectPointerMotionAbsolute(t, 100.0 + step * 24.0, 220.0);
        }

        QVERIFY(renderDrivenFrame(env, t + 16) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QVERIFY(env.compositor.pointerNeedsCursorSprite());

        // Verify PointerTrailPass precedes software cursor in OutputFramePlan draws when software cursor is active.
        env.compositor.setPointerForceSoftwareCursor(env.outputId, true);
        OutputFramePlan inspectPlan(env.compositor.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(env.compositor, env.outputId, fullDmg, env.compositor.softwareCursor(),
                             DebugRenderMode::None, env.compositor.backgroundColor(), env.compositor.frameArena(),
                             inspectPlan);
        env.controller.augmentOutputPlan(env.compositor, inspectPlan);
        env.compositor.setPointerForceSoftwareCursor(env.outputId, false);

        int cursorIdx = -1;
        int pointerIdx = -1;
        bool boundSpriteSurface = false;
        for (std::size_t i = 0; i < inspectPlan.draws.size(); ++i) {
            if (inspectPlan.draws[i].isSoftwareCursor) {
                cursorIdx = static_cast<int>(i);
            } else if (inspectPlan.draws[i].op == DrawOpKind::PointerTrailPass) {
                pointerIdx = static_cast<int>(i);
                boundSpriteSurface = (inspectPlan.draws[i].surface == cursorSurfId);
            }
        }
        QVERIFY(pointerIdx >= 0);
        QVERIFY(cursorIdx > pointerIdx);
        QVERIFY(boundSpriteSurface);

        // Verify magenta cursor sprite echoes appear strictly behind the current cursor at x = 316.
        QImage img;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, img));
        const int magentaEchoPixels = countMagentaPixelsInRect(img, QRect(105, 220, 195, 22));
        QVERIFY2(magentaEchoPixels >= 40,
                 qPrintable(QStringLiteral("Expected magenta uCursorSprite echoes, got %1").arg(magentaEchoPixels)));
    }

    void testEchoCursorShapeSpriteBinding11()
    {
        PointerTestEnv env;
        if (!env.init(640, 480, 1.0, /*useHwCursorBackend=*/true)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("echo"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));

        // Pin built-in arrow fallback cursor with no client wl_surface.
        CursorConfig curCfg;
        curCfg.size = 24;
        curCfg.sizeExplicit = true;
        env.compositor.setCursorConfig(curCfg);
        env.compositor.cursorThemeCache().setSearchPathsOverride({});

        QVariantMap echoParams;
        echoParams.insert(QStringLiteral("tint"), 0.0);
        echoParams.insert(QStringLiteral("glow"), 0.0);
        echoParams.insert(QStringLiteral("opacity"), 1.0);
        echoParams.insert(QStringLiteral("echoes"), 8.0);
        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("echo"), echoParams));

        env.compositor.injectPointerMotionAbsolute(80, 100.0, 220.0);
        env.compositor.input().cursorState().hasSurface = false;
        env.compositor.input().cursorState().surface = SurfaceId{};
        env.compositor.input().cursorState().shape = 1u;
        env.compositor.notifyCursorChanged(/*ensureVisible=*/true);
        QVERIFY(!env.compositor.softwareCursor().surface.isValid());
        QCOMPARE(env.compositor.softwareCursor().shape, 1u);

        renderDrivenFrame(env, 100, /*forceRenderAll=*/true);
        std::uint32_t t = 100;
        for (int step = 0; step < 10; ++step) {
            t += 20;
            env.compositor.injectPointerMotionAbsolute(t, 100.0 + step * 24.0, 220.0);
        }
        QVERIFY(renderDrivenFrame(env, t + 16) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QVERIFY(env.compositor.pointerNeedsCursorSprite());

        // Verify PointerTrailPass binds cursorShape=1 (no client surface) and sets hasSprite=true.
        OutputFramePlan inspectPlan(env.compositor.frameArena().resource());
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 640, 480});
        buildOutputFramePlan(env.compositor, env.outputId, fullDmg, env.compositor.softwareCursor(),
                             DebugRenderMode::None, env.compositor.backgroundColor(), env.compositor.frameArena(),
                             inspectPlan);
        env.controller.augmentOutputPlan(env.compositor, inspectPlan);

        bool foundTrail = false;
        for (const QuadDrawItem& item : inspectPlan.draws) {
            if (item.op == DrawOpKind::PointerTrailPass) {
                foundTrail = true;
                QVERIFY(!item.surface.isValid());
                QCOMPARE(item.cursorShape, 1u);
                QVERIFY(item.customShaderIndex >= 0);
                QVERIFY(static_cast<std::size_t>(item.customShaderIndex) < inspectPlan.customShaderDraws.size());
                const std::int32_t ptIdx =
                    inspectPlan.customShaderDraws[static_cast<std::size_t>(item.customShaderIndex)].pointerTrailIndex;
                QVERIFY(ptIdx >= 0);
                QVERIFY(static_cast<std::size_t>(ptIdx) < inspectPlan.pointerTrailDraws.size());
                QVERIFY(inspectPlan.pointerTrailDraws[static_cast<std::size_t>(ptIdx)].hasSprite);
            }
        }
        QVERIFY(foundTrail);

        // Verify bright white arrow cursor echoes render behind the moving pointer.
        QImage img;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, img));
        const int brightEchoPixels = countBrightPixelsInRect(img, QRect(105, 210, 195, 36), 80);
        QVERIFY2(
            brightEchoPixels >= 40,
            qPrintable(QStringLiteral("Expected bright shape uCursorSprite echoes, got %1").arg(brightEchoPixels)));
    }

    void testAfterglowMultipassFeedbackAndCleanReset()
    {
        PointerTestEnv env;
        if (!env.init(640, 480)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("afterglow"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        const auto prog = env.renderer.shaderBaker().lookup(progId);
        QVERIFY(prog.has_value());
        QCOMPARE(prog->state, ShaderBakeState::Ready);
        QCOMPARE(prog->bufferShaders.size(), 1);

        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("afterglow")));

        // Render multiple frames across a stroke so afterglow's half-res ping-pong buffer accumulates glow.
        std::uint32_t t = 100;
        for (int step = 0; step < 8; ++step) {
            t += 16;
            env.compositor.injectPointerMotionAbsolute(t, 100.0 + step * 25.0, 140.0);
            QVERIFY(renderDrivenFrame(env, t) >= 1U);
        }

        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QVERIFY(env.renderer.customShaders().multipassInstanceCount() >= 1U);

        QImage glowImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, glowImg));
        // Sample strictly behind the cursor at x = 275 with threshold above cursor RGB (51).
        const int glowPixels = countBrightPixelsInRect(glowImg, QRect(100, 120, 160, 40), 60);
        QVERIFY2(glowPixels >= 40,
                 qPrintable(QStringLiteral("Expected accumulated afterglow pixels, got %1").arg(glowPixels)));

        // Let the burst expire completely so the ping-pong ShaderPass instance retires and clears.
        t += 2000;
        QVERIFY(renderDrivenFrame(env, t) >= 1U);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);
        QCOMPARE(env.renderer.customShaders().multipassInstanceCount(), 0U);

        // Start a fresh stroke at bottom-right so the old top-left stroke does not reappear.
        for (int step = 0; step < 4; ++step) {
            t += 16;
            env.compositor.injectPointerMotionAbsolute(t, 440.0 + step * 18.0, 380.0);
            QVERIFY(renderDrivenFrame(env, t) >= 1U);
        }
        QImage secondBurstImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, secondBurstImg));
        QCOMPARE(countBrightPixelsInRect(secondBurstImg, QRect(100, 120, 160, 40), 25), 0);
        // Sample strictly behind the cursor at x = 494 (x = 430..489) with threshold above cursor RGB (51).
        const int secondPixels = countBrightPixelsInRect(secondBurstImg, QRect(430, 360, 60, 40), 60);
        QVERIFY2(secondPixels >= 15,
                 qPrintable(QStringLiteral("Expected second-burst afterglow pixels, got %1").arg(secondPixels)));
    }

    void testSuppressWhileFullscreenAndAccessibilityZoom()
    {
        PointerTestEnv env;
        if (!env.init(640, 480, 1.0, /*useHwCursorBackend=*/true)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("comet"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));

        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("comet")));

        // Map an opaque fullscreen view on the output via real xdg_toplevel.
        TestShmSurface fsClient;
        QVERIFY(fsClient.create(env.compositor.display().socketName(), env.compositor, 640, 480, 0xFF101010u,
                                /*asToplevel=*/true, WL_SHM_FORMAT_XRGB8888));
        ViewId fsView;
        env.compositor.views().forEach([&](ViewId vid, const ViewHot& vh, const ViewCold&) {
            if (vh.mapped) {
                fsView = vid;
            }
        });
        QVERIFY(fsView.isValid());
        QVERIFY(env.compositor.setViewFullscreen(fsView, true, /*forceConfigure=*/false, env.outputId));
        fsClient.pump(env.compositor, 4);
        QVERIFY(env.compositor.outputHasFullscreenView(env.outputId));

        // With suppressWhileFullscreen enabled by default, pointer motion emits zero pointer draws.
        std::uint32_t t = 100;
        for (int step = 0; step < 6; ++step) {
            t += 16;
            env.compositor.injectPointerMotionAbsolute(t, 120.0 + step * 25.0, 240.0);
        }
        env.renderer.renderFrame(env.compositor, t + 16, /*forceRenderAll=*/true);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);
        QCOMPARE(env.compositor.hasActivePointerTrail(env.outputId), false);
        QVERIFY(env.controller.isSuppressedOnOutput(env.outputId));
        QVERIFY(env.controller.suppressedFrameCount() >= 1ULL);
        QCOMPARE(env.controller.augmentedDrawCount(), 0ULL);
        QVERIFY(env.hwBackend->usesHardwareCursor(env.outputId));
        // While suppressed, evaluateOutputDirectScanout still sees a single fullscreen surface candidate.
        const DirectScanoutPlan suppressedScanout = env.compositor.evaluateOutputDirectScanout(env.outputId);
        QCOMPARE(suppressedScanout.status, DirectScanoutStatus::Candidate);

        // Disabling suppression immediately resumes pointer trail rendering and blocks direct scanout while live.
        PointerTrailController::PerformancePolicy policy = env.controller.performancePolicy();
        policy.suppressWhileFullscreen = false;
        env.controller.setPerformancePolicy(policy);
        env.renderer.renderFrame(env.compositor, t + 32, /*forceRenderAll=*/true);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QVERIFY(env.compositor.hasActivePointerTrail(env.outputId));
        QVERIFY(env.controller.augmentedDrawCount() >= 1ULL);
        const DirectScanoutPlan activeScanout = env.compositor.evaluateOutputDirectScanout(env.outputId);
        QCOMPARE(activeScanout.status, DirectScanoutStatus::Ineligible);

        // Enable 2x accessibility zoom centered on the pointer and verify zoomed trail renders cleanly.
        env.compositor.setZoomFollowPointer(true);
        env.compositor.setZoomTrackingMode(ZoomTrackingMode::Centered);
        env.compositor.setZoomFactor(2.0f);
        for (int step = 0; step < 6; ++step) {
            t += 16;
            env.compositor.injectPointerMotionAbsolute(t, 260.0 + step * 20.0, 240.0);
        }
        env.renderer.renderFrame(env.compositor, t + 16, /*forceRenderAll=*/true);
        QImage zoomedImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, zoomedImg));
        // Background is #101010 (16) and zoomed cursor sits at x = 320..351. Sample strictly behind at x = 120..299.
        const int zoomedTrailPixels = countBrightPixelsInRect(zoomedImg, QRect(120, 180, 180, 120), 70);
        QVERIFY2(zoomedTrailPixels >= 30,
                 qPrintable(QStringLiteral("Expected zoomed comet trail pixels, got %1").arg(zoomedTrailPixels)));
    }

    void testHiddenCursorDropAndOutputCrossingAndEpochStability()
    {
        PointerTestEnv env;
        if (!env.init(640, 480)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        // Add a second side-by-side output at x = 640..1280.
        OutputSpec rightSpec;
        rightSpec.name = "HEADLESS-PTR-2";
        rightSpec.width = 640;
        rightSpec.height = 480;
        rightSpec.scale = 1.0;
        rightSpec.x = 640;
        rightSpec.y = 0;
        const OutputId rightOut = env.compositor.addOutput(rightSpec);
        QVERIFY(rightOut.isValid());
        env.renderer.onOutputAdded(rightOut, 640, 480);

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("comet"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));
        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("comet")));

        // Verify mismatched host pointer epoch (+500000 ms offset) and timeMs = 0 keep trails live.
        renderDrivenFrame(env, 900000, /*forceRenderAll=*/true);
        env.compositor.injectPointerMotionAbsolute(0, 460.0, 220.0);
        std::uint32_t hostInputT = 12000;
        for (int step = 0; step < 6; ++step) {
            hostInputT += 16;
            env.compositor.injectPointerMotionAbsolute(hostInputT, 480.0 + step * 24.0, 220.0);
        }
        // Frame timestamp 0 (such as captureOutput) must not rewind the monotonic frame clock.
        QVERIFY(renderDrivenFrame(env, 0) >= 1U);
        QVERIFY(renderDrivenFrame(env, 900112) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QCOMPARE(env.controller.isLiveOnOutput(rightOut), false);

        // Cross onto the right output so rightOut becomes live cleanly without bridging coordinates.
        for (int step = 0; step < 6; ++step) {
            hostInputT += 16;
            env.compositor.injectPointerMotionAbsolute(hostInputT, 660.0 + step * 24.0, 220.0);
        }
        QVERIFY(renderDrivenFrame(env, 900208) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(rightOut));

        QImage rightImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, rightOut, rightImg));
        // Cursor sits at local x = 140..155 on rightOut. Sample strictly behind at x = 20..135 above cursor RGB (51).
        const int rightTrailPixels = countBrightPixelsInRect(rightImg, QRect(20, 200, 116, 40), 60);
        QVERIFY2(rightTrailPixels >= 30,
                 qPrintable(QStringLiteral("Expected right-output comet trail pixels, got %1").arg(rightTrailPixels)));

        // Hide the cursor so active trails clear immediately and motion emits zero draws.
        SoftwareCursorState hidden = env.compositor.softwareCursor();
        hidden.visible = false;
        env.compositor.setSoftwareCursor(hidden);

        const std::uint64_t drawsBeforeHide = env.controller.augmentedDrawCount();
        hostInputT += 16;
        env.compositor.injectPointerMotionAbsolute(hostInputT, 820.0, 220.0);
        QVERIFY(renderDrivenFrame(env, 900240) >= 1U);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);
        QCOMPARE(env.controller.isLiveOnOutput(rightOut), false);
        QCOMPARE(env.controller.augmentedDrawCount(), drawsBeforeHide);

        QImage clearedRight;
        QVERIFY(env.renderer.captureOutput(env.compositor, rightOut, clearedRight));
        QCOMPARE(countBrightPixelsInRect(clearedRight, QRect(20, 200, 160, 40), 25), 0);
    }

    void testPointerWarpBreaksStrokeHistory()
    {
#ifndef PHOSPHOR_HAVE_WP_POINTER_WARP
        QSKIP("pointer-warp-v1 XML not available in wayland-protocols");
#else
        PointerTestEnv env;
        if (!env.init(640, 480)) {
            QSKIP("Vulkan/QRhi unavailable in test environment");
        }

        const std::uint64_t progId = env.controller.requestBakePack(QStringLiteral("comet"));
        QVERIFY(progId != 0);
        QVERIFY(waitForAllReady(env.renderer.shaderBaker()));
        QVERIFY(isPackBakedReady(env.renderer.shaderBaker(), progId));
        env.controller.setPointerChain(makeSinglePackProfile(QStringLiteral("comet")));

        // Map a dark toplevel covering the output so the client receives pointer focus and can warp.
        TestShmSurface clientWin;
        QVERIFY(clientWin.create(env.compositor.display().socketName(), env.compositor, 640, 480, 0xFF000000u,
                                 /*asToplevel=*/true));
        QVERIFY(clientWin.warpMgr != nullptr);
        const std::vector<ViewId> views = env.compositor.views().ids();
        QCOMPARE(views.size(), std::size_t{1});
        env.compositor.setViewGeometry(views[0], RectI{0, 0, 640, 480});

        renderDrivenFrame(env, 100, /*forceRenderAll=*/true);

        // Sweep horizontally across y = 200 to build an active comet stroke.
        std::uint32_t t = 100;
        for (int step = 0; step < 10; ++step) {
            t += 16;
            env.compositor.injectPointerMotionAbsolute(t, 120.0 + step * 24.0, 200.0);
        }
        env.compositor.injectPointerFrame();
        clientWin.pump(env.compositor);
        QVERIFY(clientWin.lastEnterSerial != 0);

        QVERIFY(renderDrivenFrame(env, t + 16) >= 1U);
        QVERIFY(env.controller.isLiveOnOutput(env.outputId));
        QImage preWarpImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, preWarpImg));
        QVERIFY(countBrightPixelsInRect(preWarpImg, QRect(140, 180, 170, 40), 25) >= 40);

        // Warp across the output to (560, 400). The controller must break the active stroke immediately.
        wp_pointer_warp_v1_warp_pointer(clientWin.warpMgr, clientWin.surface, clientWin.pointer, wl_fixed_from_int(560),
                                        wl_fixed_from_int(400), clientWin.lastEnterSerial);
        clientWin.pump(env.compositor);
        QCOMPARE(wl_display_get_error(clientWin.display), 0);
        QCOMPARE(env.compositor.input().pointerX(), 560.0);
        QCOMPARE(env.compositor.input().pointerY(), 400.0);
        QCOMPARE(env.controller.isLiveOnOutput(env.outputId), false);

        // Next physical motion arrives 16 ms later only 4 px away. It must start a fresh stroke at (564, 400)
        // with no fake cross-screen trail or damage stretching back to (336, 200).
        t += 32;
        env.compositor.injectPointerMotionAbsolute(t, 564.0, 400.0);
        env.compositor.injectPointerFrame();
        QVERIFY(renderDrivenFrame(env, t + 16) >= 1U);

        const QRectF postWarpDmg = env.controller.lastDamagePxOnOutput(env.outputId);
        QVERIFY(!postWarpDmg.isEmpty());
        QVERIFY2(postWarpDmg.left() > 380.0 && postWarpDmg.top() > 240.0,
                 qPrintable(QStringLiteral("Expected damage localized near warp target (564, 400), got (%1, %2, %3x%4)")
                                .arg(postWarpDmg.x())
                                .arg(postWarpDmg.y())
                                .arg(postWarpDmg.width())
                                .arg(postWarpDmg.height())));

        QImage postWarpImg;
        QVERIFY(env.renderer.captureOutput(env.compositor, env.outputId, postWarpImg));
        const int bridgePixels = countBrightPixelsInRect(postWarpImg, QRect(140, 180, 260, 140), 25);
        QCOMPARE(bridgePixels, 0);
#endif
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase12PointerPacksTest tc;
    return QTest::qExec(&tc, argc, argv);
}
#include "test_phase12_pointer_packs.moc"
