// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Frame times of the workspace overview with its QML parts: the time to open, to change the selection, to rest and
// to close. A sample is one Renderer::renderFrame() (with the wait for the GPU) and one turn of the Qt event loop.

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <placement/PlacementController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

#include <PhosphorEngineRuntime/SettingsService.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string_view>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

constexpr int kFrameMs = 16;
/// More frames than the longest animation of the overview has.
constexpr int kPhaseFrames = 40;

void outputAdded(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputAdded(id, hot, cold);
    }
    static_cast<Renderer*>(userData)->onOutputAdded(id, hot.pixelWidth, hot.pixelHeight);
}

void outputUpdated(void* userData, OutputId id, const OutputHot& hot, const OutputCold& cold)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputUpdated(id, hot, cold);
    }
    static_cast<Renderer*>(userData)->onOutputUpdated(id, hot.pixelWidth, hot.pixelHeight);
}

void outputRemoved(void* userData, OutputId id)
{
    if (auto* qpa = PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputRemoved(id);
    }
    static_cast<Renderer*>(userData)->onOutputRemoved(id);
}

void surfaceDestroyed(void* userData, SurfaceId id)
{
    static_cast<Renderer*>(userData)->onSurfaceDestroyed(id);
}

/// One client with many windows of a plain color.
class Client
{
public:
    ~Client()
    {
        for (const Window& window : m_windows) {
            wl_buffer_destroy(window.buffer);
            xdg_toplevel_destroy(window.toplevel);
            xdg_surface_destroy(window.xdg);
            wl_surface_destroy(window.surface);
        }
        if (m_wmBase) {
            xdg_wm_base_destroy(m_wmBase);
        }
        if (m_shm) {
            wl_shm_destroy(m_shm);
        }
        if (m_compositor) {
            wl_compositor_destroy(m_compositor);
        }
        if (m_registry) {
            wl_registry_destroy(m_registry);
        }
        if (m_display) {
            wl_display_disconnect(m_display);
        }
    }

    bool connect(Compositor& comp)
    {
        m_display = wl_display_connect(comp.display().socketName().c_str());
        if (!m_display) {
            return false;
        }
        m_registry = wl_display_get_registry(m_display);
        static const wl_registry_listener kListener = {
            .global =
                [](void* data, wl_registry* registry, std::uint32_t name, const char* iface, std::uint32_t version) {
                    auto* self = static_cast<Client*>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        self->m_compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 4u)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        self->m_shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        self->m_wmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 2u)));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(m_registry, &kListener, this);
        pump(comp);
        return m_compositor && m_shm && m_wmBase;
    }

    bool open(Compositor& comp, int width, int height, std::uint32_t argb, const char* title)
    {
        Window& window = m_windows.emplace_back();
        window.surface = wl_compositor_create_surface(m_compositor);
        window.xdg = xdg_wm_base_get_xdg_surface(m_wmBase, window.surface);
        static const xdg_surface_listener kListener = {
            .configure =
                [](void*, xdg_surface* surface, std::uint32_t serial) {
                    xdg_surface_ack_configure(surface, serial);
                },
        };
        xdg_surface_add_listener(window.xdg, &kListener, nullptr);
        window.toplevel = xdg_surface_get_toplevel(window.xdg);
        xdg_toplevel_set_app_id(window.toplevel, "bench");
        xdg_toplevel_set_title(window.toplevel, title);
        window.buffer = createBuffer(width, height, argb);
        wl_surface_commit(window.surface);
        pump(comp);
        if (!window.buffer) {
            return false;
        }
        wl_surface_attach(window.surface, window.buffer, 0, 0);
        wl_surface_damage_buffer(window.surface, 0, 0, width, height);
        wl_surface_commit(window.surface);
        pump(comp);
        return true;
    }

    void pump(Compositor& comp)
    {
        for (int i = 0; i < 6; ++i) {
            wl_display_flush(m_display);
            comp.display().dispatchPending(0);
            comp.applyCommits();
            comp.display().flushClients();
            wl_display_dispatch_pending(m_display);
            if (wl_display_prepare_read(m_display) == 0) {
                pollfd pfd{wl_display_get_fd(m_display), POLLIN, 0};
                if (::poll(&pfd, 1, 0) > 0) {
                    wl_display_read_events(m_display);
                    wl_display_dispatch_pending(m_display);
                } else {
                    wl_display_cancel_read(m_display);
                }
            }
            QCoreApplication::processEvents();
        }
    }

private:
    struct Window
    {
        wl_surface* surface = nullptr;
        xdg_surface* xdg = nullptr;
        xdg_toplevel* toplevel = nullptr;
        wl_buffer* buffer = nullptr;
    };

    wl_buffer* createBuffer(int width, int height, std::uint32_t argb)
    {
        const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        const std::size_t bytes = pixels * sizeof(std::uint32_t);
        const int fd = ::memfd_create("phosphor-bench", MFD_CLOEXEC);
        if (fd < 0) {
            return nullptr;
        }
        const auto closeFd = qScopeGuard([fd] {
            ::close(fd);
        });
        if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
            return nullptr;
        }
        void* const memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (memory == MAP_FAILED) {
            return nullptr;
        }
        std::fill_n(static_cast<std::uint32_t*>(memory), pixels, argb);
        ::munmap(memory, bytes);
        wl_shm_pool* const pool = wl_shm_create_pool(m_shm, fd, static_cast<std::int32_t>(bytes));
        wl_buffer* const buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        return buffer;
    }

    wl_display* m_display = nullptr;
    wl_registry* m_registry = nullptr;
    wl_compositor* m_compositor = nullptr;
    wl_shm* m_shm = nullptr;
    xdg_wm_base* m_wmBase = nullptr;
    // The listeners keep no pointer to a window, but a deque also keeps its elements in place.
    std::deque<Window> m_windows;
};

/// False when the phase has no frame.
bool report(const char* phase, std::vector<double>& samples)
{
    if (samples.empty()) {
        std::printf("overview phase=%s frames=0\n", phase);
        return false;
    }
    std::ranges::sort(samples);
    double sum = 0.0;
    for (const double sample : samples) {
        sum += sample;
    }
    const auto at = [&](double part) {
        const auto rank = static_cast<std::size_t>(std::ceil(static_cast<double>(samples.size()) * part));
        return samples[std::max<std::size_t>(rank, 1) - 1];
    };
    std::printf("overview phase=%s frames=%zu mean_us=%.0f median_us=%.0f p95_us=%.0f max_us=%.0f\n", phase,
                samples.size(), sum / static_cast<double>(samples.size()), at(0.5), at(0.95), samples.back());
    return true;
}

bool run(int workspaces, int windows, int rounds, std::uint32_t stepKey, bool software, bool scroll)
{
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/false, software)) {
        std::fprintf(stderr, "Vulkan init failed: %s\n", qPrintable(gpu.lastError()));
        return false;
    }
    const auto stopGpu = qScopeGuard([&] {
        gpu.shutdown();
    });
    Renderer renderer;
    if (!renderer.init(&gpu)) {
        std::fprintf(stderr, "Renderer init failed\n");
        return false;
    }
    const auto stopRenderer = qScopeGuard([&] {
        renderer.shutdown();
    });

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 2560;
    spec.height = 1440;
    Compositor comp;
    comp.setObserver(CompositorObserver{&renderer, &outputAdded, &outputUpdated, &outputRemoved, &surfaceDestroyed});
    if (!comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}))) {
        std::fprintf(stderr, "Compositor init failed\n");
        return false;
    }
    const auto stopComp = qScopeGuard([&] {
        comp.shutdown();
    });

    PlacementControllerOptions options;
    options.appDirectoryName = QStringLiteral("phosphor-bench-overview");
    options.gpuDevice = &gpu;
    options.renderer = &renderer;
    PlacementController controller(&comp, options);
    if (!controller.start()) {
        std::fprintf(stderr, "Placement init failed\n");
        return false;
    }
    const auto stopController = qScopeGuard([&] {
        controller.stop();
    });
    controller.runtime()->settingsService()->setSetting(QStringLiteral("animationsEnabled"), true);

    std::vector<WorkspaceId> ids = comp.workspaces().ids();
    while (static_cast<int>(ids.size()) < workspaces) {
        ids.push_back(comp.createWorkspace());
    }
    Client client;
    if (!client.connect(comp)) {
        std::fprintf(stderr, "The client cannot connect\n");
        return false;
    }
    for (const WorkspaceId id : ids) {
        comp.activateWorkspace(id);
        for (int i = 0; i < windows; ++i) {
            const auto shade = static_cast<std::uint32_t>(40 * (i + 1));
            if (!client.open(comp, 1200, 660, 0xFF000000u | (shade << 16) | 0x5060u, "Bench window")) {
                return false;
            }
        }
    }
    comp.activateWorkspace(ids.front());
    if (scroll && !comp.setWorkspaceLayoutMode(ids.front(), WorkspaceLayoutMode::Scroll)) {
        std::fprintf(stderr, "The first workspace has no strip\n");
        return false;
    }

    // The animations follow the frames and not the speed of the machine, so each phase draws the same positions.
    std::uint64_t clockMs = comp.currentMonotonicNs() / 1'000'000 + kFrameMs;
    auto now = static_cast<std::uint32_t>(clockMs);
    comp.setClockOverrideNs(clockMs * 1'000'000);
    const auto nextFrame = [&] {
        clockMs += kFrameMs;
        now = static_cast<std::uint32_t>(clockMs);
        comp.setClockOverrideNs(clockMs * 1'000'000);
    };
    // A wheel step before each frame moves the strip.
    const auto frames = [&](std::vector<double>* samples, bool everyFrame, double wheel = 0.0) {
        for (int i = 0; i < kPhaseFrames; ++i, nextFrame()) {
            const auto start = std::chrono::steady_clock::now();
            if (wheel != 0.0) {
                comp.injectPointerAxis(now, WL_POINTER_AXIS_VERTICAL_SCROLL, wheel);
            }
            const std::uint32_t rendered = renderer.renderFrame(comp, now, everyFrame);
            QCoreApplication::processEvents();
            const std::chrono::duration<double, std::micro> time = std::chrono::steady_clock::now() - start;
            if (samples && rendered > 0) {
                samples->push_back(time.count());
            }
        }
    };

    std::vector<double> open;
    std::vector<double> select;
    std::vector<double> strip;
    std::vector<double> rest;
    std::vector<double> close;
    // The first round fills the caches of the shaders, the text and the targets.
    for (int round = 0; round <= rounds; ++round) {
        const bool counts = round > 0;
        frames(nullptr, false);
        comp.setWorkspaceOverview(true);
        // Real time goes on between the key and the frame that shows it, so the zoom has begun in the first frame.
        nextFrame();
        frames(counts ? &open : nullptr, false);
        if (scroll) {
            comp.injectPointerMotionAbsolute(now, spec.width / 2.0, spec.height / 2.0);
            frames(counts ? &strip : nullptr, false, 2.0);
            frames(counts ? &strip : nullptr, false, -2.0);
        }
        for (int step = 1; step < workspaces; ++step) {
            comp.injectKey(now, stepKey, true);
            comp.injectKey(now, stepKey, false);
            frames(counts ? &select : nullptr, false);
        }
        frames(counts ? &rest : nullptr, true);
        comp.setWorkspaceOverview(false);
        frames(counts ? &close : nullptr, false);
    }
    std::printf("overview workspaces=%d windows=%d rounds=%d device=\"%s\"\n", workspaces, windows, rounds,
                qPrintable(gpu.capabilities().deviceName));
    bool complete = report("open", open);
    complete &= report("select", select) || workspaces == 1;
    if (scroll) {
        complete &= report("scroll", strip);
    }
    complete &= report("rest", rest);
    complete &= report("close", close);
    return complete;
}

} // namespace

int main(int argc, char** argv)
{
    int workspaces = 5;
    int windows = 4;
    int rounds = 5;
    std::uint32_t stepKey = KEY_RIGHT;
    bool software = false;
    bool scroll = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--workspaces" && i + 1 < argc) {
            workspaces = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--windows" && i + 1 < argc) {
            windows = std::max(0, std::atoi(argv[++i]));
        } else if (arg == "--rounds" && i + 1 < argc) {
            rounds = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--step-key" && i + 1 < argc) {
            stepKey = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--scroll") {
            scroll = true;
        } else if (arg == "--software-vulkan") {
            software = true;
        } else {
            std::printf(
                "Usage: phosphor_bench_overview [--workspaces N] [--windows N] [--rounds N] [--step-key EVDEV] "
                "[--scroll] [--software-vulkan]\n");
            return arg == "--help" || arg == "-h" ? 0 : 2;
        }
    }

    // Nothing of the user's session: no configuration, no bus and no display.
    QTemporaryDir home;
    if (!home.isValid()) {
        return 1;
    }
    for (const char* const name : {"HOME", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
                                   "XDG_STATE_HOME", "XDG_CONFIG_DIRS"}) {
        const QString path = home.filePath(QString::fromLatin1(name).toLower());
        QDir().mkpath(path);
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv(name, path.toUtf8());
    }
    for (const char* const name :
         {"DBUS_SESSION_BUS_ADDRESS", "WAYLAND_DISPLAY", "DISPLAY", "QT_QPA_PLATFORMTHEME", "QSG_RHI_BACKEND"}) {
        qunsetenv(name);
    }
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    return run(workspaces, windows, rounds, stepKey, software, scroll) ? 0 : 1;
}
