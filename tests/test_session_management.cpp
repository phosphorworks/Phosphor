// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/SessionStore.h>
#include <placement/PlacementController.h>

#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorTileEngine/AutotileEngine.h>
#include <PhosphorTiles/AlgorithmRegistry.h>
#include <PhosphorTiles/TilingAlgorithm.h>
#include <PhosphorZones/LayoutRegistry.h>

#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
#include "xdg-session-management-v1-client-protocol.h"
#endif
#include <wayland-client.h>

#include <QGuiApplication>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

struct ScopedEnvVar
{
    std::string name;
    QByteArray prev;
    bool hadPrev = false;

    ScopedEnvVar(std::string envName, const QByteArray& value, bool unset = false)
        : name(std::move(envName))
    {
        hadPrev = qEnvironmentVariableIsSet(name.c_str());
        if (hadPrev) {
            prev = qgetenv(name.c_str());
        }
        if (unset) {
            qunsetenv(name.c_str());
        } else {
            qputenv(name.c_str(), value);
        }
    }

    ~ScopedEnvVar()
    {
        if (hadPrev) {
            qputenv(name.c_str(), prev);
        } else {
            qunsetenv(name.c_str());
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT

class ScopedTestEnv
{
public:
    ScopedTestEnv()
    {
        if (!m_dir.isValid()) {
            return;
        }
        const std::filesystem::path root(m_dir.path().toStdString());
        const std::filesystem::path runtime = root / "runtime";
        const std::filesystem::path home = root / "home";
        const std::filesystem::path config = root / "config";
        const std::filesystem::path cache = root / "cache";
        const std::filesystem::path data = root / "data";
        const std::filesystem::path state = root / "state";
        std::error_code ec;
        std::filesystem::create_directories(runtime, ec);
        std::filesystem::create_directories(home, ec);
        std::filesystem::create_directories(config, ec);
        std::filesystem::create_directories(cache, ec);
        std::filesystem::create_directories(data, ec);
        std::filesystem::create_directories(state, ec);
        ::chmod(runtime.c_str(), 0700);

        m_vars.push_back(std::make_unique<ScopedEnvVar>("HOME", QByteArray::fromStdString(home.string())));
        m_vars.push_back(
            std::make_unique<ScopedEnvVar>("XDG_RUNTIME_DIR", QByteArray::fromStdString(runtime.string())));
        m_vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CONFIG_HOME", QByteArray::fromStdString(config.string())));
        m_vars.push_back(std::make_unique<ScopedEnvVar>("XDG_CACHE_HOME", QByteArray::fromStdString(cache.string())));
        m_vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_HOME", QByteArray::fromStdString(data.string())));
        m_vars.push_back(std::make_unique<ScopedEnvVar>("XDG_DATA_DIRS", QByteArray::fromStdString(data.string())));
        m_vars.push_back(std::make_unique<ScopedEnvVar>("XDG_STATE_HOME", QByteArray::fromStdString(state.string())));
        m_vars.push_back(std::make_unique<ScopedEnvVar>("DBUS_SESSION_BUS_ADDRESS", QByteArray{}, /*unset=*/true));
        m_valid = !ec;
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_valid;
    }
    [[nodiscard]] std::filesystem::path dirPath() const
    {
        return std::filesystem::path(m_dir.path().toStdString());
    }

private:
    QTemporaryDir m_dir;
    std::vector<std::unique_ptr<ScopedEnvVar>> m_vars;
    bool m_valid = false;
};

struct ShmBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    void* data = nullptr;
    std::size_t size = 0;
    int fd = -1;

    bool create(wl_shm* shm, std::int32_t width, std::int32_t height, std::uint32_t argb = 0xFF336699u)
    {
        const std::int32_t stride = width * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
        fd = ::memfd_create("phosphor-session-test", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            ::close(fd);
            fd = -1;
            return false;
        }
        data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            data = nullptr;
            ::close(fd);
            fd = -1;
            return false;
        }
        auto* pixels = static_cast<std::uint32_t*>(data);
        for (std::size_t i = 0; i < size / 4; ++i) {
            pixels[i] = argb;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
        return buffer != nullptr;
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
        releaseMapping();
    }

    void destroyLocalProxiesOnly()
    {
        if (buffer) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(buffer));
            buffer = nullptr;
        }
        if (pool) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(pool));
            pool = nullptr;
        }
        releaseMapping();
    }

    void releaseMapping()
    {
        if (data) {
            ::munmap(data, size);
            data = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    ~ShmBuffer()
    {
        destroy();
    }
};

struct SessionClient
{
    wl_display* dpy = nullptr;
    wl_registry* reg = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
    xdg_session_manager_v1* sessionMgr = nullptr;
    std::uint32_t sessionMgrVersion = 0;

    static void onWmPing(void*, xdg_wm_base* base, std::uint32_t serial)
    {
        xdg_wm_base_pong(base, serial);
    }

    static void onGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* iface,
                         std::uint32_t version)
    {
        auto* self = static_cast<SessionClient*>(data);
        static constexpr xdg_wm_base_listener kWmListener = {.ping = &SessionClient::onWmPing};
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 6u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1u));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase = static_cast<xdg_wm_base*>(
                wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 6u)));
            xdg_wm_base_add_listener(self->wmBase, &kWmListener, self);
        } else if (std::strcmp(iface, xdg_session_manager_v1_interface.name) == 0) {
            self->sessionMgrVersion = version;
            self->sessionMgr = static_cast<xdg_session_manager_v1*>(
                wl_registry_bind(registry, name, &xdg_session_manager_v1_interface, std::min(version, 1u)));
        }
    }

    static void onGlobalRemove(void*, wl_registry*, std::uint32_t)
    {
    }

    bool connect(const std::string& socketName)
    {
        dpy = wl_display_connect(socketName.c_str());
        if (!dpy) {
            return false;
        }
        static constexpr wl_registry_listener kRegListener = {
            .global = &SessionClient::onGlobal,
            .global_remove = &SessionClient::onGlobalRemove,
        };
        reg = wl_display_get_registry(dpy);
        wl_registry_add_listener(reg, &kRegListener, this);
        return true;
    }

    void disconnect()
    {
        if (sessionMgr) {
            xdg_session_manager_v1_destroy(sessionMgr);
            sessionMgr = nullptr;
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
        if (reg) {
            wl_registry_destroy(reg);
            reg = nullptr;
        }
        if (dpy) {
            wl_display_disconnect(dpy);
            dpy = nullptr;
        }
    }

    void abruptDisconnectLocalCleanup()
    {
        if (sessionMgr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(sessionMgr));
            sessionMgr = nullptr;
        }
        if (wmBase) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(wmBase));
            wmBase = nullptr;
        }
        if (shm) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(shm));
            shm = nullptr;
        }
        if (compositor) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(compositor));
            compositor = nullptr;
        }
        if (reg) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(reg));
            reg = nullptr;
        }
        if (dpy) {
            wl_display_disconnect(dpy);
            dpy = nullptr;
        }
    }

    ~SessionClient()
    {
        disconnect();
    }
};

struct SessionWatcher
{
    int createdCount = 0;
    int restoredCount = 0;
    int replacedCount = 0;
    std::string createdId;

    static void onCreated(void* data, xdg_session_v1*, const char* id)
    {
        auto* self = static_cast<SessionWatcher*>(data);
        ++self->createdCount;
        self->createdId = id ? id : "";
    }
    static void onRestored(void* data, xdg_session_v1*)
    {
        ++static_cast<SessionWatcher*>(data)->restoredCount;
    }
    static void onReplaced(void* data, xdg_session_v1*)
    {
        ++static_cast<SessionWatcher*>(data)->replacedCount;
    }
    static const xdg_session_v1_listener& listener()
    {
        static constexpr xdg_session_v1_listener kListener = {
            .created = &SessionWatcher::onCreated,
            .restored = &SessionWatcher::onRestored,
            .replaced = &SessionWatcher::onReplaced,
        };
        return kListener;
    }
};

struct ClientWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    xdg_toplevel_session_v1* toplevelSession = nullptr;
    ShmBuffer buf;

    std::uint32_t lastSerial = 0;
    int surfaceConfigureCount = 0;
    int toplevelConfigureCount = 0;
    std::int32_t configuredWidth = 0;
    std::int32_t configuredHeight = 0;
    bool configuredMaximized = false;
    bool configuredFullscreen = false;

    int restoredEventCount = 0;
    std::vector<std::string> eventOrder;

    static void onXdgSurfaceConfigure(void* data, xdg_surface*, std::uint32_t serial)
    {
        auto* self = static_cast<ClientWindow*>(data);
        self->lastSerial = serial;
        ++self->surfaceConfigureCount;
    }

    static void onToplevelConfigure(void* data, xdg_toplevel*, std::int32_t w, std::int32_t h, wl_array* states)
    {
        auto* self = static_cast<ClientWindow*>(data);
        ++self->toplevelConfigureCount;
        self->configuredWidth = w;
        self->configuredHeight = h;
        self->configuredMaximized = false;
        self->configuredFullscreen = false;
        if (states) {
            const auto* const begin = static_cast<const std::uint32_t*>(states->data);
            const std::size_t count = states->size / sizeof(std::uint32_t);
            for (std::size_t i = 0; i < count; ++i) {
                if (begin[i] == XDG_TOPLEVEL_STATE_MAXIMIZED) {
                    self->configuredMaximized = true;
                } else if (begin[i] == XDG_TOPLEVEL_STATE_FULLSCREEN) {
                    self->configuredFullscreen = true;
                }
            }
        }
        self->eventOrder.push_back("toplevel_configure");
    }

    static void onToplevelClose(void*, xdg_toplevel*)
    {
    }
    static void onConfigureBounds(void*, xdg_toplevel*, std::int32_t, std::int32_t)
    {
    }
    static void onWmCapabilities(void*, xdg_toplevel*, wl_array*)
    {
    }

    static void onToplevelSessionRestored(void* data, xdg_toplevel_session_v1*)
    {
        auto* self = static_cast<ClientWindow*>(data);
        ++self->restoredEventCount;
        self->eventOrder.push_back("session_restored");
    }

    bool create(SessionClient& client)
    {
        surface = wl_compositor_create_surface(client.compositor);
        if (!surface) {
            return false;
        }
        xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        if (!xdgSurface) {
            return false;
        }
        static constexpr xdg_surface_listener kSurfListener = {.configure = &ClientWindow::onXdgSurfaceConfigure};
        xdg_surface_add_listener(xdgSurface, &kSurfListener, this);

        toplevel = xdg_surface_get_toplevel(xdgSurface);
        if (!toplevel) {
            return false;
        }
        static constexpr xdg_toplevel_listener kTlListener = {
            .configure = &ClientWindow::onToplevelConfigure,
            .close = &ClientWindow::onToplevelClose,
            .configure_bounds = &ClientWindow::onConfigureBounds,
            .wm_capabilities = &ClientWindow::onWmCapabilities,
        };
        xdg_toplevel_add_listener(toplevel, &kTlListener, this);
        return true;
    }

    void attachToplevelSession(xdg_toplevel_session_v1* ts)
    {
        toplevelSession = ts;
        static constexpr xdg_toplevel_session_v1_listener kTsListener = {
            .restored = &ClientWindow::onToplevelSessionRestored,
        };
        if (toplevelSession) {
            xdg_toplevel_session_v1_add_listener(toplevelSession, &kTsListener, this);
        }
    }

    void attachAndCommit(wl_shm* shm, std::int32_t w, std::int32_t h)
    {
        buf.destroy();
        (void)buf.create(shm, w, h);
        if (lastSerial != 0) {
            xdg_surface_ack_configure(xdgSurface, lastSerial);
        }
        wl_surface_attach(surface, buf.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
    }

    void destroy()
    {
        if (toplevelSession) {
            xdg_toplevel_session_v1_destroy(toplevelSession);
            toplevelSession = nullptr;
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
        buf.destroy();
    }

    void destroyLocalProxiesOnly()
    {
        if (toplevelSession) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(toplevelSession));
            toplevelSession = nullptr;
        }
        if (toplevel) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(toplevel));
            toplevel = nullptr;
        }
        if (xdgSurface) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(xdgSurface));
            xdgSurface = nullptr;
        }
        if (surface) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(surface));
            surface = nullptr;
        }
        buf.destroyLocalProxiesOnly();
    }

    ~ClientWindow()
    {
        destroy();
    }
};

bool pumpOnce(Compositor& comp, wl_display* dpy, bool applyCommits = true)
{
    if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
        return false;
    }
    comp.display().dispatchPending(0);
    if (applyCommits) {
        comp.applyCommits();
    }
    comp.display().flushClients();
    while (wl_display_prepare_read(dpy) != 0) {
        if (wl_display_dispatch_pending(dpy) < 0) {
            return false;
        }
    }
    if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(dpy);
        return false;
    }
    pollfd pfd{wl_display_get_fd(dpy), POLLIN, 0};
    if (poll(&pfd, 1, 10) > 0 && (pfd.revents & POLLIN) != 0) {
        if (wl_display_read_events(dpy) != 0) {
            return false;
        }
    } else {
        wl_display_cancel_read(dpy);
    }
    if (wl_display_dispatch_pending(dpy) < 0) {
        return false;
    }
    return wl_display_get_error(dpy) == 0;
}

bool pump(Compositor& comp, wl_display* dpy, int rounds = 4, bool applyCommits = true)
{
    for (int i = 0; i < rounds; ++i) {
        if (!pumpOnce(comp, dpy, applyCommits)) {
            return false;
        }
    }
    return wl_display_get_error(dpy) == 0;
}

bool pumpTwo(Compositor& comp, wl_display* dpy1, wl_display* dpy2, int rounds = 4)
{
    for (int i = 0; i < rounds; ++i) {
        if (!pumpOnce(comp, dpy1) || !pumpOnce(comp, dpy2)) {
            return false;
        }
    }
    return wl_display_get_error(dpy1) == 0 && wl_display_get_error(dpy2) == 0;
}

std::uint32_t pumpExpectProtocolError(Compositor& comp, wl_display* dpy, const wl_interface** outIface = nullptr)
{
    for (int i = 0; i < 6; ++i) {
        (void)pumpOnce(comp, dpy, /*applyCommits=*/false);
        if (wl_display_get_error(dpy) == EPROTO) {
            return wl_display_get_protocol_error(dpy, outIface, nullptr);
        }
    }
    return 0;
}

#endif // PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT

} // namespace

#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
class SessionTestTilingAlgorithm final : public PhosphorTiles::TilingAlgorithm
{
    Q_OBJECT

public:
    explicit SessionTestTilingAlgorithm(QObject* parent = nullptr)
        : PhosphorTiles::TilingAlgorithm(parent)
    {
    }

    QString name() const override
    {
        return QStringLiteral("Session Test Columns");
    }

    QString description() const override
    {
        return QStringLiteral("Equal-width column tiling algorithm for session management tests");
    }

    QVector<QRect> calculateZones(const PhosphorTiles::TilingParams& params) const override
    {
        QVector<QRect> zones;
        if (params.windowCount <= 0 || params.screenGeometry.isEmpty()) {
            return zones;
        }
        const int colW = std::max(1, params.screenGeometry.width() / params.windowCount);
        for (int i = 0; i < params.windowCount; ++i) {
            const int x = params.screenGeometry.x() + i * colW;
            const int w = (i + 1 == params.windowCount) ? (params.screenGeometry.right() - x + 1) : colW;
            zones.append(QRect(x, params.screenGeometry.y(), std::max(1, w), params.screenGeometry.height()));
        }
        return zones;
    }
};
#endif // PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT

class TestSessionManagement : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void sessionStorePersistenceAndEdgeCases()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const std::filesystem::path rootPath(dir.path().toStdString());
        const std::filesystem::path storePath = rootPath / "sessions.json";

        // Missing file loads cleanly as empty.
        SessionStore store;
        store.setPath(storePath);
        QVERIFY(store.load());
        QCOMPARE(store.sessionCount(), std::size_t{0});

        // Relative XDG_STATE_HOME must fall back to HOME per XDG Base Directory Specification.
        {
            ScopedEnvVar homeEnv("HOME", QByteArray::fromStdString((rootPath / "abs-home").string()));
            ScopedEnvVar relStateEnv("XDG_STATE_HOME", QByteArrayLiteral("relative/state"));
            const std::filesystem::path resolved = SessionStore::defaultStatePath();
            QCOMPARE(resolved,
                     rootPath / "abs-home" / ".local" / "state" / "phosphor-works" / "phosphor" / "sessions.json");
        }
        {
            ScopedEnvVar absStateEnv("XDG_STATE_HOME", QByteArray::fromStdString((rootPath / "abs-state").string()));
            const std::filesystem::path resolved = SessionStore::defaultStatePath();
            QCOMPARE(resolved, rootPath / "abs-state" / "phosphor-works" / "phosphor" / "sessions.json");
        }

        // Identifier validation.
        QVERIFY(SessionStore::isValidIdentifier("main-window", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(SessionStore::isValidIdentifier("editor-\xC3\xA9-\xE2\x9C\x93-\xF0\x9F\x8C\x9F",
                                                SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("bad\nline", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("bad\x7f", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("\xFF\xFE", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("\xC0\xAF", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("\xED\xA0\x80", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier("\xF4\x90\x80\x80", SessionStore::kMaxToplevelNameBytes));
        QVERIFY(!SessionStore::isValidIdentifier(std::string(SessionStore::kMaxToplevelNameBytes + 1, 'a'),
                                                 SessionStore::kMaxToplevelNameBytes));

        // Roundtrip save and reload with negative coordinates.
        const std::string sid = store.generateUniqueSessionId();
        QVERIFY(SessionStore::isValidIdentifier(sid, SessionStore::kMaxSessionIdBytes));
        QVERIFY(store.createSession(sid, 1000));

        ToplevelSessionRecord rec{};
        rec.outputName = "DP-2";
        rec.workspaceUuid = "ws-uuid-2";
        rec.workspaceNumber = 2;
        rec.geometry = RectI{-1640, -820, 960, 640};
        rec.hasGeometry = true;
        rec.floating = true;
        rec.hasFloating = true;
        rec.maximized = true;
        rec.fullscreen = false;
        rec.minimized = false;
        rec.tiled = false;
        rec.lastUsedEpochSec = 1005;
        QVERIFY(store.upsertToplevel(sid, "main-\"quoted\"-\\slash", rec));
        QVERIFY(store.save());

        // Verify file permissions are 0600.
        struct stat st{};
        QCOMPARE(::stat(storePath.c_str(), &st), 0);
        QCOMPARE(st.st_mode & 0777, mode_t{0600});

        SessionStore reloaded;
        reloaded.setPath(storePath);
        QVERIFY(reloaded.load());
        QCOMPARE(reloaded.sessionCount(), std::size_t{1});
        const ToplevelSessionRecord* loadedRec = reloaded.findToplevel(sid, "main-\"quoted\"-\\slash");
        QVERIFY(loadedRec != nullptr);
        QCOMPARE(loadedRec->outputName, std::string("DP-2"));
        QCOMPARE(loadedRec->workspaceUuid, std::string("ws-uuid-2"));
        QCOMPARE(loadedRec->workspaceNumber, 2u);
        QVERIFY(loadedRec->hasGeometry);
        QCOMPARE(loadedRec->geometry, (RectI{-1640, -820, 960, 640}));
        QVERIFY(loadedRec->hasFloating);
        QVERIFY(loadedRec->floating);
        QVERIFY(loadedRec->maximized);
        QVERIFY(!loadedRec->fullscreen);
        QCOMPARE(loadedRec->lastUsedEpochSec, std::int64_t{1005});

        // Malformed JSON fails load without clobbering existing in-memory state.
        auto writeFile = [&](const std::string& name, std::string_view payload) {
            const std::filesystem::path p = rootPath / name;
            std::ofstream ofs(p, std::ios::binary);
            ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            return p;
        };

        reloaded.setPath(writeFile("bad.json", "{ \"version\": 1, \"sessions\": { broken "));
        QVERIFY(!reloaded.load());
        QCOMPARE(reloaded.sessionCount(), std::size_t{1});

        // Verify RFC 8259 parser edge cases including escapes, surrogates, overflows, nesting depth, and version.
        {
            SessionStore unicodeStore;
            unicodeStore.setPath(writeFile("unicode.json",
                                           "{\"version\":1,\"sessions\":{\"s1\":{\"lastUsedEpochSec\":10,"
                                           "\"toplevels\":{\"win-\\u00e9-\\uD83D\\uDE00\":{"
                                           "\"outputName\":\"DP-1\",\"workspaceNumber\":1}}}}}"));
            QVERIFY(unicodeStore.load());
            const ToplevelSessionRecord* urec = unicodeStore.findToplevel("s1", "win-\xC3\xA9-\xF0\x9F\x98\x80");
            QVERIFY(urec != nullptr);
            QCOMPARE(urec->outputName, std::string("DP-1"));
        }
        {
            SessionStore s;
            // Lone high surrogate rejected.
            s.setPath(
                writeFile("lone-hi.json", "{\"version\":1,\"sessions\":{\"s1\":{\"toplevels\":{\"a\\uD800b\":{}}}}}"));
            QVERIFY(!s.load());
            // Lone low surrogate rejected.
            s.setPath(
                writeFile("lone-lo.json", "{\"version\":1,\"sessions\":{\"s1\":{\"toplevels\":{\"a\\uDC00b\":{}}}}}"));
            QVERIFY(!s.load());
            // Int32 overflow in geometry width rejected.
            s.setPath(writeFile("int32-ovf.json",
                                "{\"version\":1,\"sessions\":{\"s1\":{\"toplevels\":{\"w\":"
                                "{\"geometry\":{\"x\":0,\"y\":0,\"width\":9999999999,\"height\":10}}}}}}"));
            QVERIFY(!s.load());
            // Int64 overflow in lastUsedEpochSec rejected.
            s.setPath(writeFile("int64-ovf.json",
                                "{\"version\":1,\"sessions\":{\"s1\":{\"lastUsedEpochSec\":999999999999999999999}}}"));
            QVERIFY(!s.load());
            // Trailing comma rejected.
            s.setPath(writeFile("trailing-comma.json", "{\"version\":1,\"sessions\":{},}"));
            QVERIFY(!s.load());
            // Trailing garbage rejected.
            s.setPath(writeFile("trailing-garbage.json", "{\"version\":1,\"sessions\":{}} extra"));
            QVERIFY(!s.load());
            // Missing version on non-empty root rejected.
            s.setPath(writeFile("no-version.json", "{\"sessions\":{}}"));
            QVERIFY(!s.load());
            // Wrong version rejected.
            s.setPath(writeFile("wrong-version.json", "{\"version\":2,\"sessions\":{}}"));
            QVERIFY(!s.load());
            // Non-RFC-8259 vertical tab whitespace rejected.
            s.setPath(writeFile("vtab.json", "{\x0B\"version\":1,\"sessions\":{}}"));
            QVERIFY(!s.load());
            // Deeply nested unknown value (>32) rejected.
            std::string deep = "{\"version\":1,\"extra\":";
            for (int i = 0; i < 40; ++i) {
                deep.push_back('[');
            }
            for (int i = 0; i < 40; ++i) {
                deep.push_back(']');
            }
            deep.append("}");
            s.setPath(writeFile("deep.json", deep));
            QVERIFY(!s.load());
        }

        // Duplicate key at cap updates existing entry rather than silently dropping it.
        {
            std::string json = "{\"version\":1,\"sessions\":{";
            for (std::size_t i = 0; i < SessionStore::kMaxSessions; ++i) {
                json += "\"s" + std::to_string(i) + "\":{\"lastUsedEpochSec\":10,\"toplevels\":{}},";
            }
            json += "\"s0\":{\"lastUsedEpochSec\":777,\"toplevels\":{}}}}";
            SessionStore dupStore;
            dupStore.setPath(writeFile("dup-cap.json", json));
            QVERIFY(dupStore.load());
            QCOMPARE(dupStore.sessionCount(), SessionStore::kMaxSessions);
            const SessionEntry* s0 = dupStore.findSession("s0");
            QVERIFY(s0 != nullptr);
            QCOMPARE(s0->lastUsedEpochSec, std::int64_t{777});
        }

        // Symlink rejected on load and save.
        const std::filesystem::path linkPath = rootPath / "link.json";
        QCOMPARE(::symlink(storePath.c_str(), linkPath.c_str()), 0);
        SessionStore linkStore;
        linkStore.setPath(linkPath);
        QVERIFY(!linkStore.load());
        QVERIFY(!linkStore.save());

        // Directory (non-regular file) rejected on load and save.
        const std::filesystem::path dirAsFile = rootPath / "subdir";
        QVERIFY(std::filesystem::create_directory(dirAsFile));
        SessionStore dirStore;
        dirStore.setPath(dirAsFile);
        QVERIFY(!dirStore.load());
        QVERIFY(!dirStore.save());

        // Oversized file (> kMaxFileBytes) rejected on load.
        const std::filesystem::path bigPath = rootPath / "big.json";
        {
            std::ofstream ofs(bigPath, std::ios::binary);
            std::string pad(SessionStore::kMaxFileBytes + 64, ' ');
            ofs.write(pad.data(), static_cast<std::streamsize>(pad.size()));
        }
        SessionStore bigStore;
        bigStore.setPath(bigPath);
        QVERIFY(!bigStore.load());

        // Session cap eviction (kMaxSessions = 256) respects active sessions.
        SessionStore capStore;
        for (std::size_t i = 0; i < SessionStore::kMaxSessions; ++i) {
            QVERIFY(capStore.createSession("s-" + std::to_string(i), static_cast<std::int64_t>(100 + i)));
        }
        QCOMPARE(capStore.sessionCount(), SessionStore::kMaxSessions);
        QVERIFY(capStore.createSession("s-overflow", 9999, [](std::string_view id) {
            return id == "s-0";
        }));
        QCOMPARE(capStore.sessionCount(), SessionStore::kMaxSessions);
        QVERIFY(capStore.hasSession("s-0"));
        QVERIFY(!capStore.hasSession("s-1"));
        QVERIFY(capStore.hasSession("s-overflow"));

        // Toplevel cap eviction (kMaxToplevelsPerSession = 128) respects active toplevels.
        for (std::size_t i = 0; i < SessionStore::kMaxToplevelsPerSession; ++i) {
            ToplevelSessionRecord tr{};
            tr.lastUsedEpochSec = static_cast<std::int64_t>(200 + i);
            QVERIFY(capStore.upsertToplevel("s-0", "w-" + std::to_string(i), tr));
        }
        ToplevelSessionRecord overflowRec{};
        overflowRec.lastUsedEpochSec = 9999;
        QVERIFY(capStore.upsertToplevel("s-0", "w-overflow", overflowRec, [](std::string_view name) {
            return name == "w-0";
        }));
        QVERIFY(capStore.hasToplevel("s-0", "w-0"));
        QVERIFY(!capStore.hasToplevel("s-0", "w-1"));
        QVERIFY(capStore.hasToplevel("s-0", "w-overflow"));

        // Verify save() evicts oldest inactive entries so the serialized file never exceeds kMaxFileBytes.
        {
            SessionStore budgetStore;
            const std::filesystem::path budgetPath = rootPath / "budget.json";
            budgetStore.setPath(budgetPath);
            const std::string longPrefix(800, 'x');
            // 60 sessions * 100 toplevels * ~900 bytes exceeds 4 MiB.
            for (std::size_t si = 0; si < 60; ++si) {
                const std::string sidN = "budget-s-" + std::to_string(si);
                QVERIFY(budgetStore.createSession(sidN, static_cast<std::int64_t>(1000 + si)));
                for (std::size_t ti = 0; ti < 100; ++ti) {
                    ToplevelSessionRecord tr{};
                    tr.outputName = "HEADLESS-1";
                    tr.lastUsedEpochSec = static_cast<std::int64_t>(1000 + si);
                    QVERIFY(budgetStore.upsertToplevel(sidN, longPrefix + "-" + std::to_string(ti), tr));
                }
            }
            // Pin oldest session "budget-s-0" as active so save() preserves it and evicts oldest inactive sessions.
            QVERIFY(budgetStore.save([](std::string_view id) {
                return id == "budget-s-0";
            }));
            QVERIFY(std::filesystem::file_size(budgetPath) <= SessionStore::kMaxFileBytes);
            QVERIFY(budgetStore.hasSession("budget-s-0"));
            QVERIFY(budgetStore.hasSession("budget-s-59"));
            QVERIFY(!budgetStore.hasSession("budget-s-1"));

            SessionStore verifyBudget;
            verifyBudget.setPath(budgetPath);
            QVERIFY(verifyBudget.load());
            QVERIFY(verifyBudget.hasSession("budget-s-0"));
            QVERIFY(verifyBudget.hasSession("budget-s-59"));
        }
    }

    void getSessionCreateRestoreAndReplace()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());

        std::vector<OutputSpec> specs{*parseOutputSpec("1280x720")};
        Compositor comp;
        QVERIFY(comp.setSessionStorePath(env.dirPath() / "sessions.json"));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto guard = qScopeGuard([&]() {
            comp.shutdown();
        });

        SessionClient c1;
        QVERIFY(c1.connect(comp.display().socketName()));
        QVERIFY(pump(comp, c1.dpy));
        QVERIFY(c1.sessionMgr != nullptr);
        QCOMPARE(c1.sessionMgrVersion, 1u);

        // get_session(null) emits created(uniqueId).
        SessionWatcher w1;
        xdg_session_v1* s1 =
            xdg_session_manager_v1_get_session(c1.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        xdg_session_v1_add_listener(s1, &SessionWatcher::listener(), &w1);
        QVERIFY(pump(comp, c1.dpy));
        QCOMPARE(w1.createdCount, 1);
        QCOMPARE(w1.restoredCount, 0);
        QCOMPARE(w1.replacedCount, 0);
        QVERIFY(!w1.createdId.empty());
        const std::string sid1 = w1.createdId;

        // Add a toplevel on s1 so its handle also becomes inert on replace.
        ClientWindow c1Win;
        QVERIFY(c1Win.create(c1));
        c1Win.attachToplevelSession(xdg_session_v1_add_toplevel(s1, c1Win.toplevel, "held-by-c1"));
        wl_surface_commit(c1Win.surface);
        QVERIFY(pump(comp, c1.dpy));
        c1Win.attachAndCommit(c1.shm, 400, 300);
        QVERIFY(pump(comp, c1.dpy));

        // get_session(unknownId) is treated as NULL and emits created(newId != unknownId).
        SessionWatcher wUnknown;
        xdg_session_v1* sUnknown = xdg_session_manager_v1_get_session(
            c1.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, "does-not-exist-yet");
        xdg_session_v1_add_listener(sUnknown, &SessionWatcher::listener(), &wUnknown);
        QVERIFY(pump(comp, c1.dpy));
        QCOMPARE(wUnknown.createdCount, 1);
        QCOMPARE(wUnknown.restoredCount, 0);
        QVERIFY(!wUnknown.createdId.empty());
        QVERIFY(wUnknown.createdId != "does-not-exist-yet");
        QVERIFY(wUnknown.createdId != sid1);
        xdg_session_v1_remove(sUnknown);
        QVERIFY(pump(comp, c1.dpy));

        // Destroying manager does not disturb active xdg_session_v1.
        xdg_session_manager_v1_destroy(c1.sessionMgr);
        c1.sessionMgr = nullptr;
        QVERIFY(pump(comp, c1.dpy));
        QVERIFY(comp.sessionStore().hasSession(sid1));

        // Second client requesting sid1 replaces c1's session (emits replaced on c1, restored on c2).
        SessionClient c2;
        QVERIFY(c2.connect(comp.display().socketName()));
        QVERIFY(pumpTwo(comp, c1.dpy, c2.dpy));
        QVERIFY(c2.sessionMgr != nullptr);

        SessionWatcher w2;
        xdg_session_v1* s2 =
            xdg_session_manager_v1_get_session(c2.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_RECOVER, sid1.c_str());
        xdg_session_v1_add_listener(s2, &SessionWatcher::listener(), &w2);
        QVERIFY(pumpTwo(comp, c1.dpy, c2.dpy));
        QCOMPARE(w1.replacedCount, 1);
        QCOMPARE(w2.restoredCount, 1);
        QCOMPARE(w2.createdCount, 0);

        // Inert s1 requests (add_toplevel, restore_toplevel, rename, remove_toplevel, remove) stay safe no-ops.
        ClientWindow inertWinA;
        ClientWindow inertWinB;
        QVERIFY(inertWinA.create(c1));
        QVERIFY(inertWinB.create(c1));
        xdg_toplevel_session_v1* inertAdd = xdg_session_v1_add_toplevel(s1, inertWinA.toplevel, "inert-add");
        xdg_toplevel_session_v1* inertRestore = xdg_session_v1_restore_toplevel(s1, inertWinB.toplevel, "held-by-c1");
        xdg_toplevel_session_v1_rename(c1Win.toplevelSession, "renamed-inert");
        xdg_toplevel_session_v1_rename(inertAdd, "renamed-inert-2");
        xdg_toplevel_session_v1_rename(inertRestore, "renamed-inert-3");
        xdg_session_v1_remove_toplevel(s1, "held-by-c1");
        xdg_session_v1_remove(s1);
        QVERIFY(pumpTwo(comp, c1.dpy, c2.dpy));
        QCOMPARE(wl_display_get_error(c1.dpy), 0);
        QVERIFY(comp.sessionStore().hasSession(sid1));
        QVERIFY(comp.sessionStore().hasToplevel(sid1, "held-by-c1"));
        QVERIFY(!comp.sessionStore().hasToplevel(sid1, "inert-add"));

        xdg_toplevel_session_v1_destroy(inertAdd);
        xdg_toplevel_session_v1_destroy(inertRestore);
        inertWinA.destroy();
        inertWinB.destroy();
        c1Win.destroy();
        QVERIFY(pumpTwo(comp, c1.dpy, c2.dpy));

        // Destroy s2 (preserving state), then re-open sid1 and verify restored().
        xdg_session_v1_destroy(s2);
        QVERIFY(pump(comp, c2.dpy));

        SessionWatcher w2Again;
        xdg_session_v1* s2Again = xdg_session_manager_v1_get_session(
            c2.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, sid1.c_str());
        xdg_session_v1_add_listener(s2Again, &SessionWatcher::listener(), &w2Again);
        QVERIFY(pump(comp, c2.dpy));
        QCOMPARE(w2Again.restoredCount, 1);
        QCOMPARE(w2Again.createdCount, 0);
        xdg_session_v1_destroy(s2Again);
        QVERIFY(pump(comp, c2.dpy));
#endif
    }

    void addRestorePersistAcrossCompositorRestart()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "sessions.json";

        std::string savedSessionId;

        // Run 1 creates a session, maps windows across positive and negative outputs, and saves state.
        {
            std::vector<OutputSpec> specs{
                *parseOutputSpec("1280x720@1+0,0"),
                *parseOutputSpec("1920x1080@1+-1920,-1080"),
            };
            Compositor comp;
            QVERIFY(comp.setSessionStorePath(storePath));
            QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
            auto guard = qScopeGuard([&]() {
                comp.shutdown();
            });

            const WorkspaceId ws2 = comp.createWorkspace("Workspace 2");
            QVERIFY(ws2.isValid());
            const OutputId out2 = comp.outputByName("HEADLESS-2");
            QVERIFY(out2.isValid());

            SessionClient client;
            QVERIFY(client.connect(comp.display().socketName()));
            QVERIFY(pump(comp, client.dpy));

            SessionWatcher sw;
            xdg_session_v1* session =
                xdg_session_manager_v1_get_session(client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
            QVERIFY(pump(comp, client.dpy));
            QCOMPARE(sw.createdCount, 1);
            savedSessionId = sw.createdId;

            // Window 1 floats on negative-coordinate output HEADLESS-2, workspace 2.
            ClientWindow editor;
            QVERIFY(editor.create(client));
            editor.attachToplevelSession(xdg_session_v1_add_toplevel(session, editor.toplevel, "editor"));
            wl_surface_commit(editor.surface);
            QVERIFY(pump(comp, client.dpy));
            QCOMPARE(editor.restoredEventCount, 0);
            editor.attachAndCommit(client.shm, 720, 480);
            QVERIFY(pump(comp, client.dpy));

            // Window 2 maximizes on HEADLESS-2, workspace 2, with pre-maximized geometry.
            ClientWindow browser;
            QVERIFY(browser.create(client));
            browser.attachToplevelSession(xdg_session_v1_add_toplevel(session, browser.toplevel, "browser"));
            wl_surface_commit(browser.surface);
            QVERIFY(pump(comp, client.dpy));
            browser.attachAndCommit(client.shm, 800, 600);
            QVERIFY(pump(comp, client.dpy));

            const auto viewIds = comp.views().ids();
            QCOMPARE(viewIds.size(), std::size_t{2});
            const ViewId editorView = viewIds[0];
            const ViewId browserView = viewIds[1];

            QVERIFY(comp.setViewFloating(editorView, true));
            QVERIFY(comp.moveViewToWorkspace(editorView, ws2));
            QVERIFY(comp.setViewGeometry(editorView, RectI{-1800, -940, 720, 480}));

            QVERIFY(comp.setViewFloating(browserView, true));
            QVERIFY(comp.moveViewToWorkspace(browserView, ws2));
            QVERIFY(comp.setViewGeometry(browserView, RectI{-1700, -900, 800, 600}));
            QVERIFY(comp.setViewMaximized(browserView, true));
            QVERIFY(pump(comp, client.dpy));

            // A float that only comes from the end of the tiling is not saved. One of the user is.
            const auto savesFloat = [&] {
                const ToplevelSessionRecord* const record = comp.sessionStore().findToplevel(savedSessionId, "editor");
                return record && record->hasFloating && record->floating;
            };
            QVERIFY(comp.setViewFloating(editorView, false));
            comp.views().hot(editorView)->floatsWithoutChoice = true;
            QVERIFY(comp.setViewFloating(editorView, true));
            QVERIFY(!savesFloat());
            QVERIFY(comp.setViewFloating(editorView, false));
            QVERIFY(comp.setViewFloating(editorView, true));
            QVERIFY(savesFloat());

            // The geometry below a maximized window is still that of the tile.
            const auto savesTile = [&] {
                const ToplevelSessionRecord* const record = comp.sessionStore().findToplevel(savedSessionId, "editor");
                return record && record->tiled;
            };
            QVERIFY(!savesTile());
            comp.views().hot(editorView)->hasTileGeometry = true;
            QVERIFY(comp.setViewMaximized(editorView, true));
            QVERIFY(savesTile());
            comp.views().hot(editorView)->hasTileGeometry = false;
            QVERIFY(comp.setViewMaximized(editorView, false));
            QVERIFY(!savesTile());

            // Rename "editor" to "editor-main" before destroying the session.
            xdg_toplevel_session_v1_rename(editor.toplevelSession, "editor-main");
            QVERIFY(pump(comp, client.dpy));

            // Destroy session (preserving state) and verify inert handle rename stays a no-op.
            xdg_session_v1_destroy(session);
            xdg_toplevel_session_v1_rename(editor.toplevelSession, "post-destroy-rename");
            QVERIFY(pump(comp, client.dpy));
            QCOMPARE(wl_display_get_error(client.dpy), 0);

            // Moving editor after xdg_session_v1.destroy() must not mutate saved state.
            QVERIFY(comp.setViewGeometry(editorView, RectI{10, 10, 300, 200}));
            QVERIFY(pump(comp, client.dpy));

            editor.destroy();
            browser.destroy();
            QVERIFY(pump(comp, client.dpy));
        }

        // Verify persisted JSON file exists on disk.
        QVERIFY(std::filesystem::exists(storePath));

        // Run 2 starts a fresh Compositor, reloads sessions.json, and restores both windows.
        {
            std::vector<OutputSpec> specs{
                *parseOutputSpec("1280x720@1+0,0"),
                *parseOutputSpec("1920x1080@1+-1920,-1080"),
            };
            Compositor comp2;
            QVERIFY(comp2.setSessionStorePath(storePath));
            QVERIFY(comp2.init(std::make_unique<HeadlessBackend>(specs)));
            auto guard = qScopeGuard([&]() {
                comp2.shutdown();
            });

            const WorkspaceId ws2 = comp2.createWorkspace("Workspace 2");
            QVERIFY(ws2.isValid());
            const OutputId out2 = comp2.outputByName("HEADLESS-2");
            QVERIFY(out2.isValid());

            SessionClient client;
            QVERIFY(client.connect(comp2.display().socketName()));
            QVERIFY(pump(comp2, client.dpy));

            SessionWatcher sw;
            xdg_session_v1* session = xdg_session_manager_v1_get_session(
                client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, savedSessionId.c_str());
            xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
            QVERIFY(pump(comp2, client.dpy));
            QCOMPARE(sw.restoredCount, 1);
            QCOMPARE(sw.createdCount, 0);

            // Restore renamed "editor-main" before its initial commit.
            ClientWindow editor;
            QVERIFY(editor.create(client));
            editor.attachToplevelSession(xdg_session_v1_restore_toplevel(session, editor.toplevel, "editor-main"));
            wl_surface_commit(editor.surface);
            QVERIFY(pump(comp2, client.dpy));

            QCOMPARE(editor.restoredEventCount, 1);
            QVERIFY(editor.eventOrder.size() >= 2);
            // The protocol requires restored to precede the first xdg_toplevel.configure event.
            QCOMPARE(editor.eventOrder[0], std::string("session_restored"));
            QCOMPARE(editor.eventOrder[1], std::string("toplevel_configure"));
            QCOMPARE(editor.configuredWidth, 720);
            QCOMPARE(editor.configuredHeight, 480);
            QVERIFY(!editor.configuredMaximized);

            editor.attachAndCommit(client.shm, 720, 480);
            QVERIFY(pump(comp2, client.dpy));

            // Restore "browser" before its initial commit.
            ClientWindow browser;
            QVERIFY(browser.create(client));
            browser.attachToplevelSession(xdg_session_v1_restore_toplevel(session, browser.toplevel, "browser"));
            wl_surface_commit(browser.surface);
            QVERIFY(pump(comp2, client.dpy));

            QCOMPARE(browser.restoredEventCount, 1);
            QVERIFY(browser.eventOrder.size() >= 2);
            QCOMPARE(browser.eventOrder[0], std::string("session_restored"));
            QCOMPARE(browser.eventOrder[1], std::string("toplevel_configure"));
            QVERIFY(browser.configuredMaximized);
            QCOMPARE(browser.configuredWidth, 1920);
            QCOMPARE(browser.configuredHeight, 1080);

            browser.attachAndCommit(client.shm, 1920, 1080);
            QVERIFY(pump(comp2, client.dpy));

            // Restoring the old pre-rename name "editor" acts like add_toplevel and emits no restored event.
            ClientWindow unknownWin;
            QVERIFY(unknownWin.create(client));
            unknownWin.attachToplevelSession(xdg_session_v1_restore_toplevel(session, unknownWin.toplevel, "editor"));
            wl_surface_commit(unknownWin.surface);
            QVERIFY(pump(comp2, client.dpy));
            QCOMPARE(unknownWin.restoredEventCount, 0);

            const auto viewIds = comp2.views().ids();
            QCOMPARE(viewIds.size(), std::size_t{3});

            const ViewHot* const edVh = comp2.views().hot(viewIds[0]);
            QVERIFY(edVh != nullptr);
            QVERIFY(edVh->mapped);
            QCOMPARE(edVh->output, out2);
            QCOMPARE(edVh->workspace, ws2);
            QVERIFY(edVh->floating);
            QVERIFY(edVh->hasRestoredFreePlace);
            QCOMPARE(edVh->geometry, (RectI{-1800, -940, 720, 480}));

            const ViewHot* const brVh = comp2.views().hot(viewIds[1]);
            QVERIFY(brVh != nullptr);
            QVERIFY(brVh->mapped);
            QCOMPARE(brVh->output, out2);
            QCOMPARE(brVh->workspace, ws2);
            QVERIFY(comp2.isViewMaximized(viewIds[1]));
            // Unmaximizing browser returns it to its saved pre-maximized geometry.
            QVERIFY(comp2.setViewMaximized(viewIds[1], false));
            const ViewHot* const brUnmax = comp2.views().hot(viewIds[1]);
            QVERIFY(brUnmax != nullptr);
            QCOMPARE(brUnmax->geometry, (RectI{-1700, -900, 800, 600}));

            unknownWin.destroy();
            browser.destroy();
            editor.destroy();
            xdg_session_v1_destroy(session);
            QVERIFY(pump(comp2, client.dpy));
        }
#endif
    }

    void handleDestroyInteractiveResizeAndSurfaceBeforeToplevel()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "lifecycle.json";

        std::vector<OutputSpec> specs{*parseOutputSpec("1280x720")};
        Compositor comp;
        QVERIFY(comp.setSessionStorePath(storePath));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto guard = qScopeGuard([&]() {
            comp.shutdown();
        });

        SessionClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        QVERIFY(pump(comp, client.dpy));

        SessionWatcher sw;
        xdg_session_v1* session =
            xdg_session_manager_v1_get_session(client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
        QVERIFY(pump(comp, client.dpy));
        const std::string sid = sw.createdId;

        // 1. Destroying xdg_toplevel_session_v1 handle preserves toplevel membership and updates.
        ClientWindow kept;
        QVERIFY(kept.create(client));
        kept.attachToplevelSession(xdg_session_v1_add_toplevel(session, kept.toplevel, "kept"));
        wl_surface_commit(kept.surface);
        QVERIFY(pump(comp, client.dpy));
        kept.attachAndCommit(client.shm, 420, 300);
        QVERIFY(pump(comp, client.dpy));

        xdg_toplevel_session_v1_destroy(kept.toplevelSession);
        kept.toplevelSession = nullptr;
        QVERIFY(pump(comp, client.dpy));

        QCOMPARE(comp.views().ids().size(), std::size_t{1});
        const ViewId keptView = comp.views().ids().front();

        // Interactive geometry update marks store dirty without immediate disk write, then flushPending persists it.
        QVERIFY(comp.xdgSessionManagement().flushPending());
        QVERIFY(!comp.xdgSessionManagement().hasPendingFlush());
        QVERIFY(comp.setViewGeometry(keptView, RectI{210, 150, 500, 360}, /*interactive=*/true));
        QVERIFY(comp.xdgSessionManagement().hasPendingFlush());
        // Calling non-interactive state change with identical geometry still keeps pending flush armed.
        comp.xdgSessionManagement().onToplevelStateChanged(comp.views().hot(keptView)->toplevel, /*persistNow=*/true);
        QVERIFY(comp.xdgSessionManagement().hasPendingFlush());
        QVERIFY(comp.xdgSessionManagement().flushPending());
        QVERIFY(!comp.xdgSessionManagement().hasPendingFlush());

        // Non-interactive layout transaction geometry updates also arm the debounced flush timer.
        comp.applyTransactionViewGeometry(keptView, RectI{220, 160, 520, 380}, /*cropLateClient=*/false, 0);
        QVERIFY(comp.xdgSessionManagement().hasPendingFlush());
        QVERIFY(comp.xdgSessionManagement().flushPending());
        QVERIFY(!comp.xdgSessionManagement().hasPendingFlush());

        // A layout gives a window in a state a new place, and the area of the state stays. The session has the place.
        const RectI beforeState = comp.views().hot(keptView)->geometry;
        for (const bool fullscreen : {true, false}) {
            const RectI place = fullscreen ? RectI{100, 90, 400, 300} : RectI{140, 110, 440, 320};
            QVERIFY(fullscreen ? comp.setViewFullscreen(keptView, true) : comp.setViewMaximized(keptView, true));
            QVERIFY(comp.xdgSessionManagement().flushPending());
            const RectI area = comp.views().hot(keptView)->geometry;
            if (fullscreen) {
                const LayoutTransactionTarget target{keptView, place, /*resizing=*/false,
                                                     comp.placeFrame(keptView, place)};
                (void)comp.beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
            } else {
                comp.applyTransactionViewGeometry(keptView, area, /*cropLateClient=*/false, 0,
                                                  comp.placeFrame(keptView, place));
            }
            QCOMPARE(comp.views().hot(keptView)->geometry, area);
            const ToplevelSessionRecord* const record = comp.sessionStore().findToplevel(sid, "kept");
            QVERIFY(record != nullptr);
            QCOMPARE(record->geometry, place);
            QVERIFY(fullscreen ? comp.setViewFullscreen(keptView, false) : comp.setViewMaximized(keptView, false));
        }
        // A maximized tab that shows again takes the place of its group.
        {
            ClientWindow mate;
            QVERIFY(mate.create(client));
            wl_surface_commit(mate.surface);
            QVERIFY(pump(comp, client.dpy));
            mate.attachAndCommit(client.shm, 400, 300);
            QVERIFY(pump(comp, client.dpy));
            QCOMPARE(comp.views().ids().size(), std::size_t{2});
            const ViewId mateView = comp.views().ids().back();
            const TabGroupId group = comp.createTabGroup(keptView);
            QVERIFY(comp.addViewToTabGroup(group, mateView));
            QVERIFY(comp.activateTabInGroup(group, keptView));
            QVERIFY(comp.setViewMaximized(keptView, true));
            QVERIFY(comp.activateTabInGroup(group, mateView));
            const RectI groupPlace{160, 120, 460, 340};
            QVERIFY(comp.setViewGeometry(mateView, groupPlace));
            // The window opens again without the group, so the session has the place with the room of the indicator.
            const RectI wholePlace = comp.viewFrameGeometry(mateView);
            QVERIFY(wholePlace != groupPlace);
            QVERIFY(comp.activateTabInGroup(group, keptView));
            const ToplevelSessionRecord* const record = comp.sessionStore().findToplevel(sid, "kept");
            QVERIFY(record != nullptr);
            QCOMPARE(record->geometry, wholePlace);
            QVERIFY(comp.removeViewFromTabGroup(mateView));
            QVERIFY(comp.setViewMaximized(keptView, false));
            mate.destroy();
            QVERIFY(pump(comp, client.dpy));
        }
        QVERIFY(comp.setViewGeometry(keptView, beforeState));
        QVERIFY(comp.xdgSessionManagement().flushPending());

        SessionStore afterInteractive;
        afterInteractive.setPath(storePath);
        QVERIFY(afterInteractive.load());
        const ToplevelSessionRecord* keptRec = afterInteractive.findToplevel(sid, "kept");
        QVERIFY(keptRec != nullptr);
        QCOMPARE(keptRec->geometry, (RectI{220, 160, 520, 380}));

        // 2. Destroying wl_surface before xdg_toplevel captures final mapped geometry in Compositor::destroySurface.
        {
            SessionClient surfClient;
            QVERIFY(surfClient.connect(comp.display().socketName()));
            QVERIFY(pump(comp, surfClient.dpy));

            SessionWatcher surfSw;
            xdg_session_v1* surfSession = xdg_session_manager_v1_get_session(
                surfClient.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            xdg_session_v1_add_listener(surfSession, &SessionWatcher::listener(), &surfSw);
            QVERIFY(pump(comp, surfClient.dpy));
            const std::string sidSurf = surfSw.createdId;

            ClientWindow surfFirst;
            QVERIFY(surfFirst.create(surfClient));
            surfFirst.attachToplevelSession(xdg_session_v1_add_toplevel(surfSession, surfFirst.toplevel, "surf-first"));
            wl_surface_commit(surfFirst.surface);
            QVERIFY(pump(comp, surfClient.dpy));
            surfFirst.attachAndCommit(surfClient.shm, 380, 260);
            QVERIFY(pump(comp, surfClient.dpy));

            QCOMPARE(comp.views().ids().size(), std::size_t{2});
            const ViewId surfFirstView = comp.views().ids()[1];
            QVERIFY(comp.setViewGeometry(surfFirstView, RectI{333, 222, 380, 260}, /*interactive=*/true));
            QVERIFY(pump(comp, surfClient.dpy));

            // Destroy wl_surface first while xdg_toplevel is still alive, which triggers a protocol error and
            // runs Compositor::destroySurface() before xdg_toplevel teardown.
            wl_surface_destroy(surfFirst.surface);
            surfFirst.surface = nullptr;
            (void)wl_display_flush(surfClient.dpy);
            comp.display().dispatchPending(0);
            comp.applyCommits();
            QVERIFY(comp.xdgSessionManagement().flushPending());

            SessionStore afterSurfDestroy;
            afterSurfDestroy.setPath(storePath);
            QVERIFY(afterSurfDestroy.load());
            const ToplevelSessionRecord* sfRec = afterSurfDestroy.findToplevel(sidSurf, "surf-first");
            QVERIFY(sfRec != nullptr);
            QCOMPARE(sfRec->geometry, (RectI{333, 222, 380, 260}));

            surfFirst.destroy();
            xdg_session_v1_destroy(surfSession);
        }

        // A tab that closes keeps its whole place, also when it is maximized.
        for (const bool maximized : {false, true}) {
            ClientWindow closing;
            QVERIFY(closing.create(client));
            const std::string name = maximized ? "closing-maximized" : "closing";
            closing.attachToplevelSession(xdg_session_v1_add_toplevel(session, closing.toplevel, name.c_str()));
            wl_surface_commit(closing.surface);
            QVERIFY(pump(comp, client.dpy));
            closing.attachAndCommit(client.shm, 400, 300);
            QVERIFY(pump(comp, client.dpy));
            const ViewId closingView = comp.views().ids().back();
            const RectI place{240, 130, 400, 300};
            QVERIFY(comp.setViewGeometry(closingView, place));
            if (maximized) {
                QVERIFY(comp.setViewMaximized(closingView, true));
            }
            const RectI keptPlace = comp.views().hot(keptView)->geometry;
            const TabGroupId group = comp.createTabGroup(closingView);
            QVERIFY(comp.addViewToTabGroup(group, keptView));
            const auto recorded = [&] {
                const ToplevelSessionRecord* const record = comp.sessionStore().findToplevel(sid, name);
                return record ? record->geometry : RectI{};
            };
            QCOMPARE(recorded(), place);
            closing.destroy();
            QVERIFY(pump(comp, client.dpy));
            QCOMPARE(recorded(), place);
            QVERIFY(!comp.views().hot(keptView)->tabGroup.isValid());
            QVERIFY(comp.setViewGeometry(keptView, keptPlace));
        }

        // A window that unmaps during its resize goes back to the place from before the resize.
        const RectI beforeResize = comp.views().hot(keptView)->geometry;
        QVERIFY(comp.beginInteractiveResize(keptView, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT));
        QVERIFY(comp.setViewGeometry(keptView, RectI{beforeResize.x, beforeResize.y, 300, beforeResize.height},
                                     /*interactive=*/true));
        comp.views().hot(keptView)->hasRestoredFreePlace = true;
        wl_surface_attach(kept.surface, nullptr, 0, 0);
        wl_surface_commit(kept.surface);
        QVERIFY(pump(comp, client.dpy));
        QVERIFY(!comp.views().hot(keptView)->mapped);
        // The next map is a new window for the engine.
        QVERIFY(!comp.views().hot(keptView)->hasRestoredFreePlace);
        const ToplevelSessionRecord* const unmappedRecord = comp.sessionStore().findToplevel(sid, "kept");
        QVERIFY(unmappedRecord != nullptr);
        QCOMPARE(unmappedRecord->geometry, beforeResize);

        // 3. Re-adding a toplevel whose handle was destroyed still raises already_added.
        xdg_toplevel_session_v1* dupAfterHandleDestroy = xdg_session_v1_add_toplevel(session, kept.toplevel, "kept-2");
        const wl_interface* errIface = nullptr;
        const std::uint32_t code = pumpExpectProtocolError(comp, client.dpy, &errIface);
        QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_ALREADY_ADDED));
        QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);

        xdg_toplevel_session_v1_destroy(dupAfterHandleDestroy);
        kept.destroy();
        xdg_session_v1_destroy(session);
#endif
    }

    void fullscreenRestoreAndUnpluggedOutputFallback()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "unplugged.json";

        // Pre-populate store with records from a second monitor ("DP-2") absent on restart.
        SessionStore seed;
        seed.setPath(storePath);
        QVERIFY(seed.createSession("sess-unplugged", 500));

        ToplevelSessionRecord fsRec{};
        fsRec.outputName = "DP-2";
        fsRec.workspaceNumber = 1;
        fsRec.geometry = RectI{2000, 120, 800, 600};
        fsRec.hasGeometry = true;
        fsRec.fullscreen = true;
        fsRec.lastUsedEpochSec = 501;
        QVERIFY(seed.upsertToplevel("sess-unplugged", "video", fsRec));

        ToplevelSessionRecord bigFloatRec{};
        bigFloatRec.outputName = "DP-2";
        bigFloatRec.workspaceNumber = 99;
        bigFloatRec.geometry = RectI{2400, 300, 1600, 900};
        bigFloatRec.hasGeometry = true;
        bigFloatRec.floating = true;
        bigFloatRec.hasFloating = true;
        bigFloatRec.lastUsedEpochSec = 502;
        QVERIFY(seed.upsertToplevel("sess-unplugged", "canvas", bigFloatRec));
        QVERIFY(seed.save());

        // Start compositor with only HEADLESS-1 (1280x720 at +0,0).
        std::vector<OutputSpec> specs{*parseOutputSpec("1280x720@1+0,0")};
        Compositor comp;
        QVERIFY(comp.setSessionStorePath(storePath));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        WorkspaceConfig config = comp.workspaceConfig();
        config.dynamic = true;
        comp.setWorkspaceConfig(config);
        auto guard = qScopeGuard([&]() {
            comp.shutdown();
        });
        const OutputId out1 = comp.outputByName("HEADLESS-1");
        QVERIFY(out1.isValid());

        SessionClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        QVERIFY(pump(comp, client.dpy));

        SessionWatcher sw;
        xdg_session_v1* session = xdg_session_manager_v1_get_session(
            client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_RECOVER, "sess-unplugged");
        xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(sw.restoredCount, 1);

        // Fullscreen window falls back to HEADLESS-1 at 1280x720 with FULLSCREEN state.
        ClientWindow video;
        QVERIFY(video.create(client));
        video.attachToplevelSession(xdg_session_v1_restore_toplevel(session, video.toplevel, "video"));
        wl_surface_commit(video.surface);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(video.restoredEventCount, 1);
        QVERIFY(video.configuredFullscreen);
        QCOMPARE(video.configuredWidth, 1280);
        QCOMPARE(video.configuredHeight, 720);
        video.attachAndCommit(client.shm, 1280, 720);
        QVERIFY(pump(comp, client.dpy));

        // Oversized off-screen floating window clamps cleanly into HEADLESS-1 (1280x720).
        ClientWindow canvas;
        QVERIFY(canvas.create(client));
        canvas.attachToplevelSession(xdg_session_v1_restore_toplevel(session, canvas.toplevel, "canvas"));
        wl_surface_commit(canvas.surface);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(canvas.restoredEventCount, 1);
        QVERIFY(!canvas.configuredFullscreen);
        QVERIFY(canvas.configuredWidth > 0 && canvas.configuredWidth <= 1280);
        QVERIFY(canvas.configuredHeight > 0 && canvas.configuredHeight <= 720);
        canvas.attachAndCommit(client.shm, canvas.configuredWidth, canvas.configuredHeight);
        QVERIFY(pump(comp, client.dpy));

        const auto viewIds = comp.views().ids();
        QCOMPARE(viewIds.size(), std::size_t{2});
        const ViewHot* const videoVh = comp.views().hot(viewIds[0]);
        const ViewHot* const canvasVh = comp.views().hot(viewIds[1]);
        QVERIFY(videoVh != nullptr);
        QVERIFY(canvasVh != nullptr);
        QCOMPARE(videoVh->output, out1);
        QVERIFY(comp.isViewFullscreen(viewIds[0]));
        QCOMPARE(canvasVh->output, out1);
        // The row has no workspace 99, so the window gets a workspace of its own.
        QVERIFY(canvasVh->workspace != comp.activeWorkspace());
        QVERIFY(canvasVh->geometry.x >= 0);
        QVERIFY(canvasVh->geometry.y >= 0);
        QVERIFY(canvasVh->geometry.right() <= 1280);
        QVERIFY(canvasVh->geometry.bottom() <= 720);

        canvas.destroy();
        video.destroy();
        xdg_session_v1_destroy(session);
        QVERIFY(pump(comp, client.dpy));
#endif
    }

    void savedWorkspacesStayApart_data()
    {
        QTest::addColumn<bool>("dynamic");
        QTest::addColumn<bool>("perOutput");
        QTest::addColumn<bool>("withUuid");
        QTest::newRow("dynamic") << true << false << true;
        QTest::newRow("dynamic, no UUID") << true << false << false;
        QTest::newRow("dynamic, a row for each output") << true << true << true;
        QTest::newRow("fixed") << false << false << true;
    }

    /// The windows come back into a row that does not have their workspaces yet, the last workspace first. The windows
    /// of one saved workspace stay together, and those of two saved workspaces do not mix. A fixed row does not grow.
    void savedWorkspacesStayApart()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        QFETCH(const bool, dynamic);
        QFETCH(const bool, perOutput);
        QFETCH(const bool, withUuid);
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "apart.json";
        struct Saved
        {
            const char* name;
            std::uint32_t number;
        };
        const std::array<Saved, 5> saved{
            {{"three-a", 3}, {"three-b", 3}, {"two-a", 2}, {"one-a", 1}, {"two-b", 2}},
        };
        SessionStore seed;
        seed.setPath(storePath);
        QVERIFY(seed.createSession("sess-apart", 500));
        for (const Saved& window : saved) {
            ToplevelSessionRecord rec{};
            rec.outputName = "HEADLESS-1";
            rec.workspaceNumber = window.number;
            if (withUuid) {
                rec.workspaceUuid = "saved-" + std::to_string(window.number);
            }
            rec.geometry = RectI{100, 100, 400, 300};
            rec.hasGeometry = true;
            rec.lastUsedEpochSec = 501;
            QVERIFY(seed.upsertToplevel("sess-apart", window.name, rec));
        }
        QVERIFY(seed.save());

        std::vector<OutputSpec> specs{*parseOutputSpec("1280x720")};
        Compositor comp;
        QVERIFY(comp.setSessionStorePath(storePath));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        const auto guard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        WorkspaceConfig config = comp.workspaceConfig();
        config.dynamic = dynamic;
        config.count = 1;
        config.mode = perOutput ? WorkspaceSwitchMode::PerOutput : config.mode;
        comp.setWorkspaceConfig(config);

        SessionClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        QVERIFY(pump(comp, client.dpy));
        SessionWatcher sw;
        xdg_session_v1* const session = xdg_session_manager_v1_get_session(
            client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, "sess-apart");
        xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(sw.restoredCount, 1);
        const WorkspaceId first = comp.activeWorkspace();
        const std::size_t before = comp.workspaces().size();

        std::array<ClientWindow, saved.size()> windows;
        std::array<WorkspaceId, saved.size()> places;
        for (std::size_t i = 0; i < saved.size(); ++i) {
            QVERIFY(windows[i].create(client));
            windows[i].attachToplevelSession(
                xdg_session_v1_restore_toplevel(session, windows[i].toplevel, saved[i].name));
            wl_surface_commit(windows[i].surface);
            QVERIFY(pump(comp, client.dpy));
            QCOMPARE(windows[i].restoredEventCount, 1);
            windows[i].attachAndCommit(client.shm, 400, 300);
            QVERIFY(pump(comp, client.dpy));
            comp.settleWorkspaces();
            QCOMPARE(comp.views().size(), i + 1);
            places[i] = comp.views().hot(comp.views().ids().back())->workspace;
        }
        QCOMPARE(comp.activeWorkspace(), first);
        if (dynamic) {
            QVERIFY(places[0] != first);
            QCOMPARE(places[1], places[0]);
            QVERIFY(places[2] != first && places[2] != places[0]);
            QCOMPARE(places[3], first);
            QCOMPARE(places[4], places[2]);
            // One workspace for each saved one, and the empty one at the end.
            QCOMPARE(comp.workspaces().size(), std::size_t{4});
        } else {
            for (const WorkspaceId place : places) {
                QCOMPARE(place, first);
            }
            QCOMPARE(comp.workspaces().size(), before);
        }

        if (dynamic) {
            // The workspace of the saved number 3 loses its windows, so the row closes the gap and the other
            // workspaces get new numbers. The windows of the saved workspaces still do not mix.
            const auto reopen = [&](std::size_t i) {
                windows[i].destroy();
                if (!pump(comp, client.dpy) || !windows[i].create(client)) {
                    return WorkspaceId{};
                }
                comp.settleWorkspaces();
                windows[i].attachToplevelSession(
                    xdg_session_v1_restore_toplevel(session, windows[i].toplevel, saved[i].name));
                wl_surface_commit(windows[i].surface);
                if (!pump(comp, client.dpy)) {
                    return WorkspaceId{};
                }
                windows[i].attachAndCommit(client.shm, 400, 300);
                return pump(comp, client.dpy) ? comp.views().hot(comp.views().ids().back())->workspace : WorkspaceId{};
            };
            windows[1].destroy();
            windows[0].destroy();
            QVERIFY(pump(comp, client.dpy));
            comp.settleWorkspaces();
            QCOMPARE(comp.workspaces().hot(places[2])->number, 2u);
            QCOMPARE(reopen(2), places[2]);
            const WorkspaceId again = reopen(0);
            QVERIFY(again.isValid() && again != first && again != places[2]);
            QCOMPARE(reopen(1), again);
        }

        for (ClientWindow& window : windows) {
            window.destroy();
        }
        xdg_session_v1_destroy(session);
        QVERIFY(pump(comp, client.dpy));
#endif
    }

    void removeToplevelAndRemoveSession()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "remove.json";

        std::vector<OutputSpec> specs{*parseOutputSpec("1280x720")};
        Compositor comp;
        QVERIFY(comp.setSessionStorePath(storePath));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto guard = qScopeGuard([&]() {
            comp.shutdown();
        });

        SessionClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        QVERIFY(pump(comp, client.dpy));

        SessionWatcher sw;
        xdg_session_v1* session =
            xdg_session_manager_v1_get_session(client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
        xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
        QVERIFY(pump(comp, client.dpy));
        const std::string sid = sw.createdId;

        ClientWindow winA;
        ClientWindow winB;
        QVERIFY(winA.create(client));
        QVERIFY(winB.create(client));
        winA.attachToplevelSession(xdg_session_v1_add_toplevel(session, winA.toplevel, "a"));
        winB.attachToplevelSession(xdg_session_v1_add_toplevel(session, winB.toplevel, "b"));
        wl_surface_commit(winA.surface);
        wl_surface_commit(winB.surface);
        QVERIFY(pump(comp, client.dpy));
        winA.attachAndCommit(client.shm, 400, 300);
        winB.attachAndCommit(client.shm, 500, 350);
        QVERIFY(pump(comp, client.dpy));

        QVERIFY(comp.sessionStore().hasToplevel(sid, "a"));
        QVERIFY(comp.sessionStore().hasToplevel(sid, "b"));

        // remove_toplevel("a") erases "a", keeps "b", and renders winA's handle inert.
        xdg_session_v1_remove_toplevel(session, "a");
        xdg_toplevel_session_v1_rename(winA.toplevelSession, "inert-after-remove");
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(wl_display_get_error(client.dpy), 0);
        QVERIFY(!comp.sessionStore().hasToplevel(sid, "a"));
        QVERIFY(!comp.sessionStore().hasToplevel(sid, "inert-after-remove"));
        QVERIFY(comp.sessionStore().hasToplevel(sid, "b"));

        // Destroying winA after remove_toplevel must not re-add "a".
        winA.destroy();
        QVERIFY(pump(comp, client.dpy));
        QVERIFY(!comp.sessionStore().hasToplevel(sid, "a"));

        // Verify persisted file matches immediately (remove_toplevel flushes synchronously).
        SessionStore checkDisk;
        checkDisk.setPath(storePath);
        QVERIFY(checkDisk.load());
        QVERIFY(!checkDisk.hasToplevel(sid, "a"));
        QVERIFY(checkDisk.hasToplevel(sid, "b"));

        // remove() erases the entire session from memory and disk immediately.
        xdg_session_v1_remove(session);
        QVERIFY(pump(comp, client.dpy));
        QVERIFY(!comp.sessionStore().hasSession(sid));

        winB.destroy();
        QVERIFY(pump(comp, client.dpy));
        QVERIFY(!comp.sessionStore().hasSession(sid));

        SessionStore checkDiskAfterRemove;
        checkDiskAfterRemove.setPath(storePath);
        QVERIFY(checkDiskAfterRemove.load());
        QVERIFY(!checkDiskAfterRemove.hasSession(sid));

        // Requesting the removed sid yields a fresh created() session with a new ID.
        SessionWatcher sw2;
        xdg_session_v1* session2 =
            xdg_session_manager_v1_get_session(client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_RECOVER, sid.c_str());
        xdg_session_v1_add_listener(session2, &SessionWatcher::listener(), &sw2);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(sw2.createdCount, 1);
        QCOMPARE(sw2.restoredCount, 0);
        QVERIFY(sw2.createdId != sid);
        xdg_session_v1_destroy(session2);
        QVERIFY(pump(comp, client.dpy));
#endif
    }

    void protocolErrorCodes()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());

        std::vector<OutputSpec> specs{*parseOutputSpec("1280x720")};
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto guard = qScopeGuard([&]() {
            comp.shutdown();
        });

        auto connectClient = [&](SessionClient& c) -> bool {
            return c.connect(comp.display().socketName()) && pump(comp, c.dpy) && c.sessionMgr != nullptr;
        };

        // 1. invalid_reason (0 and 99).
        for (const std::uint32_t badReason : {0u, 99u}) {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s = xdg_session_manager_v1_get_session(c.sessionMgr, badReason, nullptr);
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_MANAGER_V1_ERROR_INVALID_REASON));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_manager_v1_interface.name) == 0);
            xdg_session_v1_destroy(s);
        }

        // 2. invalid_session_id (empty string, invalid UTF-8, control byte).
        for (const char* badId : {"", "\xFF\xFE", "bad\nid"}) {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, badId);
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_MANAGER_V1_ERROR_INVALID_SESSION_ID));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_manager_v1_interface.name) == 0);
            xdg_session_v1_destroy(s);
        }

        // 3. in_use (same client requests its own active session ID).
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            SessionWatcher sw;
            xdg_session_v1* s1 =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            xdg_session_v1_add_listener(s1, &SessionWatcher::listener(), &sw);
            QVERIFY(pump(comp, c.dpy));
            QCOMPARE(sw.createdCount, 1);

            xdg_session_v1* s2 = xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH,
                                                                    sw.createdId.c_str());
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_MANAGER_V1_ERROR_IN_USE));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_manager_v1_interface.name) == 0);
            xdg_session_v1_destroy(s2);
            xdg_session_v1_destroy(s1);
        }

        // 4a. invalid_name on add_toplevel.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w;
            QVERIFY(w.create(c));
            QVERIFY(pump(comp, c.dpy));
            xdg_toplevel_session_v1* ts = xdg_session_v1_add_toplevel(s, w.toplevel, "");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_INVALID_NAME));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(ts);
            w.destroy();
            xdg_session_v1_destroy(s);
        }

        // 4b. invalid_name on restore_toplevel.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w;
            QVERIFY(w.create(c));
            QVERIFY(pump(comp, c.dpy));
            xdg_toplevel_session_v1* ts = xdg_session_v1_restore_toplevel(s, w.toplevel, "\xFF\xFE");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_INVALID_NAME));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(ts);
            w.destroy();
            xdg_session_v1_destroy(s);
        }

        // 4c. invalid_name on remove_toplevel.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            QVERIFY(pump(comp, c.dpy));
            xdg_session_v1_remove_toplevel(s, "bad\tname");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_INVALID_NAME));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_session_v1_destroy(s);
        }

        // 4d. invalid_name on xdg_toplevel_session_v1.rename.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w;
            QVERIFY(w.create(c));
            w.attachToplevelSession(xdg_session_v1_add_toplevel(s, w.toplevel, "valid"));
            QVERIFY(pump(comp, c.dpy));
            xdg_toplevel_session_v1_rename(w.toplevelSession, "");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_INVALID_NAME));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            w.destroy();
            xdg_session_v1_destroy(s);
        }

        // 5. already_added (same toplevel added twice, including across two sessions of same client).
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s1 =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            xdg_session_v1* s2 =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w;
            QVERIFY(w.create(c));
            w.attachToplevelSession(xdg_session_v1_add_toplevel(s1, w.toplevel, "win1"));
            QVERIFY(pump(comp, c.dpy));

            xdg_toplevel_session_v1* dup = xdg_session_v1_add_toplevel(s2, w.toplevel, "win2");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_ALREADY_ADDED));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(dup);
            w.destroy();
            xdg_session_v1_destroy(s2);
            xdg_session_v1_destroy(s1);
        }

        // 6. name_in_use on add_toplevel (active name and previously persisted name).
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            SessionWatcher sw;
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            xdg_session_v1_add_listener(s, &SessionWatcher::listener(), &sw);
            ClientWindow w1;
            QVERIFY(w1.create(c));
            w1.attachToplevelSession(xdg_session_v1_add_toplevel(s, w1.toplevel, "dup"));
            QVERIFY(pump(comp, c.dpy));
            w1.destroy();
            QVERIFY(pump(comp, c.dpy));

            ClientWindow w2;
            QVERIFY(w2.create(c));
            QVERIFY(pump(comp, c.dpy));
            xdg_toplevel_session_v1* ts2 = xdg_session_v1_add_toplevel(s, w2.toplevel, "dup");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_NAME_IN_USE));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(ts2);
            w2.destroy();
            xdg_session_v1_destroy(s);
        }

        // 7. name_in_use on restore_toplevel when another live toplevel already holds the name.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w1;
            ClientWindow w2;
            QVERIFY(w1.create(c));
            QVERIFY(w2.create(c));
            w1.attachToplevelSession(xdg_session_v1_add_toplevel(s, w1.toplevel, "held"));
            QVERIFY(pump(comp, c.dpy));

            xdg_toplevel_session_v1* ts2 = xdg_session_v1_restore_toplevel(s, w2.toplevel, "held");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_NAME_IN_USE));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(ts2);
            w2.destroy();
            w1.destroy();
            xdg_session_v1_destroy(s);
        }

        // 8. name_in_use on xdg_toplevel_session_v1.rename.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w1;
            ClientWindow w2;
            QVERIFY(w1.create(c));
            QVERIFY(w2.create(c));
            w1.attachToplevelSession(xdg_session_v1_add_toplevel(s, w1.toplevel, "first"));
            w2.attachToplevelSession(xdg_session_v1_add_toplevel(s, w2.toplevel, "second"));
            QVERIFY(pump(comp, c.dpy));

            xdg_toplevel_session_v1_rename(w2.toplevelSession, "first");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_NAME_IN_USE));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            w2.destroy();
            w1.destroy();
            xdg_session_v1_destroy(s);
        }

        // 9a. already_mapped when restore_toplevel follows first wl_surface.commit before applyCommits.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w;
            QVERIFY(w.create(c));
            QVERIFY(pump(comp, c.dpy));

            wl_surface_commit(w.surface);
            xdg_toplevel_session_v1* ts = xdg_session_v1_restore_toplevel(s, w.toplevel, "late");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_ALREADY_MAPPED));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(ts);
            w.destroy();
            xdg_session_v1_destroy(s);
        }

        // 9b. already_mapped when restore_toplevel is called after map and null-buffer unmap.
        {
            SessionClient c;
            QVERIFY(connectClient(c));
            xdg_session_v1* s =
                xdg_session_manager_v1_get_session(c.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            ClientWindow w;
            QVERIFY(w.create(c));
            wl_surface_commit(w.surface);
            QVERIFY(pump(comp, c.dpy));
            w.attachAndCommit(c.shm, 320, 240);
            QVERIFY(pump(comp, c.dpy));
            // Unmap with a null buffer.
            wl_surface_attach(w.surface, nullptr, 0, 0);
            wl_surface_commit(w.surface);
            QVERIFY(pump(comp, c.dpy));

            xdg_toplevel_session_v1* ts = xdg_session_v1_restore_toplevel(s, w.toplevel, "after-unmap");
            const wl_interface* errIface = nullptr;
            const std::uint32_t code = pumpExpectProtocolError(comp, c.dpy, &errIface);
            QCOMPARE(code, static_cast<std::uint32_t>(XDG_SESSION_V1_ERROR_ALREADY_MAPPED));
            QVERIFY(errIface != nullptr && std::strcmp(errIface->name, xdg_session_v1_interface.name) == 0);
            xdg_toplevel_session_v1_destroy(ts);
            w.destroy();
            xdg_session_v1_destroy(s);
        }
#endif
    }

    void placementControllerIntegration()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "placement.json";

        SessionStore seed;
        seed.setPath(storePath);
        QVERIFY(seed.createSession("sess-placement", 900));

        // 1. Floating window on HEADLESS-2 workspace 2.
        ToplevelSessionRecord floatRec{};
        floatRec.outputName = "HEADLESS-2";
        floatRec.workspaceNumber = 2;
        floatRec.geometry = RectI{1450, 160, 640, 480};
        floatRec.hasGeometry = true;
        floatRec.floating = true;
        floatRec.hasFloating = true;
        floatRec.lastUsedEpochSec = 901;
        QVERIFY(seed.upsertToplevel("sess-placement", "panel-tool", floatRec));

        // 2. Non-floating maximized window on HEADLESS-1 workspace 1.
        ToplevelSessionRecord maxRec{};
        maxRec.outputName = "HEADLESS-1";
        maxRec.workspaceNumber = 1;
        maxRec.geometry = RectI{100, 80, 600, 400};
        maxRec.hasGeometry = true;
        maxRec.floating = false;
        maxRec.hasFloating = true;
        maxRec.maximized = true;
        maxRec.lastUsedEpochSec = 902;
        QVERIFY(seed.upsertToplevel("sess-placement", "nonfloat-max", maxRec));

        // 3. Non-floating minimized window on HEADLESS-1 workspace 1.
        ToplevelSessionRecord minRec{};
        minRec.outputName = "HEADLESS-1";
        minRec.workspaceNumber = 1;
        minRec.geometry = RectI{120, 90, 500, 350};
        minRec.hasGeometry = true;
        minRec.floating = false;
        minRec.hasFloating = true;
        minRec.minimized = true;
        minRec.tiled = true;
        minRec.lastUsedEpochSec = 903;
        QVERIFY(seed.upsertToplevel("sess-placement", "nonfloat-min", minRec));

        // 4. Non-floating fullscreen window on HEADLESS-1 workspace 1.
        ToplevelSessionRecord fsRec{};
        fsRec.outputName = "HEADLESS-1";
        fsRec.workspaceNumber = 1;
        fsRec.geometry = RectI{140, 110, 560, 360};
        fsRec.hasGeometry = true;
        fsRec.floating = false;
        fsRec.hasFloating = true;
        fsRec.fullscreen = true;
        fsRec.lastUsedEpochSec = 904;
        QVERIFY(seed.upsertToplevel("sess-placement", "nonfloat-fs", fsRec));
        QVERIFY(seed.save());

        std::vector<OutputSpec> specs{
            *parseOutputSpec("1280x720@1+0,0"),
            *parseOutputSpec("1920x1080@1+1280,0"),
        };
        Compositor comp;
        QVERIFY(comp.setSessionStorePath(storePath));
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto compGuard = qScopeGuard([&]() {
            comp.shutdown();
        });

        const WorkspaceId ws2 = comp.createWorkspace("Workspace 2");
        QVERIFY(ws2.isValid());
        const OutputId out1 = comp.outputByName("HEADLESS-1");
        const OutputId out2 = comp.outputByName("HEADLESS-2");
        QVERIFY(out1.isValid());
        QVERIFY(out2.isValid());

        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = false;
        opts.discoverSystemEffectPacks = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto placementGuard = qScopeGuard([&]() {
            placement.stop();
        });

        // Turn on autotiling on HEADLESS-1 with an in-process algorithm so isolated XDG_DATA_DIRS
        // still exercises real AutotileEngine zone calculation and fullscreen-exit adoption.
        QVERIFY(placement.runtime() != nullptr);
        QVERIFY(placement.runtime()->settings() != nullptr);
        QVERIFY(placement.runtime()->layoutManager() != nullptr);
        auto* autotile = qobject_cast<PhosphorTileEngine::AutotileEngine*>(placement.runtime()->autotileEngine());
        QVERIFY(autotile != nullptr);
        auto* algoReg = autotile->algorithmRegistry();
        QVERIFY(algoReg != nullptr);
        algoReg->registerAlgorithm(QStringLiteral("session-test-cols"), new SessionTestTilingAlgorithm(algoReg));
        placement.runtime()->settings()->setSnappingEnabled(false);
        placement.runtime()->settings()->setAutotileEnabled(true);
        placement.runtime()->layoutManager()->assignLayoutById(QStringLiteral("HEADLESS-1"), 0, QString(),
                                                               QStringLiteral("autotile:session-test-cols"));
        QCoreApplication::processEvents();
        QTRY_VERIFY(autotile->isAutotileScreen(QStringLiteral("HEADLESS-1")));
        QTRY_VERIFY(placement.tilingHandler() != nullptr
                    && placement.tilingHandler()->isManagedScreen(QStringLiteral("HEADLESS-1")));

        SessionClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        QVERIFY(pump(comp, client.dpy));

        SessionWatcher sw;
        xdg_session_v1* session = xdg_session_manager_v1_get_session(
            client.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE, "sess-placement");
        xdg_session_v1_add_listener(session, &SessionWatcher::listener(), &sw);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(sw.restoredCount, 1);

        ClientWindow tool;
        QVERIFY(tool.create(client));
        tool.attachToplevelSession(xdg_session_v1_restore_toplevel(session, tool.toplevel, "panel-tool"));
        wl_surface_commit(tool.surface);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(tool.restoredEventCount, 1);
        QCOMPARE(tool.configuredWidth, 640);
        QCOMPARE(tool.configuredHeight, 480);
        tool.attachAndCommit(client.shm, 640, 480);
        QVERIFY(pump(comp, client.dpy));

        ClientWindow maxWin;
        QVERIFY(maxWin.create(client));
        xdg_toplevel_set_app_id(maxWin.toplevel, "org.phosphor.test.max");
        maxWin.attachToplevelSession(xdg_session_v1_restore_toplevel(session, maxWin.toplevel, "nonfloat-max"));
        wl_surface_commit(maxWin.surface);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(maxWin.restoredEventCount, 1);
        QVERIFY(maxWin.configuredMaximized);
        QCOMPARE(maxWin.configuredWidth, 1280);
        QCOMPARE(maxWin.configuredHeight, 720);
        maxWin.attachAndCommit(client.shm, 1280, 720);
        QVERIFY(pump(comp, client.dpy));

        ClientWindow minWin;
        QVERIFY(minWin.create(client));
        xdg_toplevel_set_app_id(minWin.toplevel, "org.phosphor.test.min");
        minWin.attachToplevelSession(xdg_session_v1_restore_toplevel(session, minWin.toplevel, "nonfloat-min"));
        wl_surface_commit(minWin.surface);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(minWin.restoredEventCount, 1);
        QCOMPARE(minWin.configuredWidth, 500);
        QCOMPARE(minWin.configuredHeight, 350);
        minWin.attachAndCommit(client.shm, 500, 350);
        QVERIFY(pump(comp, client.dpy));

        ClientWindow fsWin;
        QVERIFY(fsWin.create(client));
        xdg_toplevel_set_app_id(fsWin.toplevel, "org.phosphor.test.fs");
        fsWin.attachToplevelSession(xdg_session_v1_restore_toplevel(session, fsWin.toplevel, "nonfloat-fs"));
        wl_surface_commit(fsWin.surface);
        QVERIFY(pump(comp, client.dpy));
        QCOMPARE(fsWin.restoredEventCount, 1);
        QVERIFY(fsWin.configuredFullscreen);
        QCOMPARE(fsWin.configuredWidth, 1280);
        QCOMPARE(fsWin.configuredHeight, 720);
        fsWin.attachAndCommit(client.shm, 1280, 720);
        QVERIFY(pump(comp, client.dpy));
        QCoreApplication::processEvents();

        const auto viewIds = comp.views().ids();
        QCOMPARE(viewIds.size(), std::size_t{4});

        const ViewHot* const toolVh = comp.views().hot(viewIds[0]);
        QVERIFY(toolVh != nullptr);
        QVERIFY(toolVh->mapped);
        QCOMPARE(toolVh->output, out2);
        QCOMPARE(toolVh->workspace, ws2);
        QVERIFY(toolVh->floating);
        QCOMPARE(toolVh->geometry, (RectI{1450, 160, 640, 480}));

        const ViewHot* const maxVh = comp.views().hot(viewIds[1]);
        QVERIFY(maxVh != nullptr);
        QVERIFY(maxVh->mapped);
        QCOMPARE(maxVh->output, out1);
        QVERIFY(comp.isViewMaximized(viewIds[1]));
        QCOMPARE(maxVh->geometry, (RectI{0, 0, 1280, 720}));

        const ViewHot* const minVh = comp.views().hot(viewIds[2]);
        QVERIFY(minVh != nullptr);
        QVERIFY(minVh->mapped);
        QCOMPARE(minVh->output, out1);
        QVERIFY(minVh->minimized);
        QCOMPARE(minVh->geometry, (RectI{120, 90, 500, 350}));

        const ViewHot* const fsVh = comp.views().hot(viewIds[3]);
        QVERIFY(fsVh != nullptr);
        QVERIFY(fsVh->mapped);
        QCOMPARE(fsVh->output, out1);
        QVERIFY(comp.isViewFullscreen(viewIds[3]));
        QCOMPARE(fsVh->geometry, (RectI{0, 0, 1280, 720}));
        // Only the window that was a tile when the client saved the session has the geometry of a tile.
        QVERIFY(comp.views().hot(viewIds[2])->hasTileGeometry);
        QVERIFY(!fsVh->hasTileGeometry && !maxVh->hasTileGeometry);
        const QString fsCanon = placement.canonicalIdForView(viewIds[3]);
        QVERIFY(placement.tilingHandler() != nullptr);
        QVERIFY(!placement.tilingHandler()->isWindowTiled(fsCanon));

        // Exiting fullscreen adopts the restored non-floating window into tiling on HEADLESS-1.
        QVERIFY(comp.setViewFullscreen(viewIds[3], false));
        QVERIFY(pump(comp, client.dpy));
        QCoreApplication::processEvents();
        QVERIFY(!comp.isViewFullscreen(viewIds[3]));
        QVERIFY(placement.tilingHandler()->isWindowTiled(fsCanon));

        fsWin.destroy();
        minWin.destroy();
        maxWin.destroy();
        tool.destroy();
        xdg_session_v1_destroy(session);
        QVERIFY(pump(comp, client.dpy));
#endif
    }

    void abruptDisconnectAndShutdownWithLiveSessions()
    {
#ifndef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        QSKIP("wayland-protocols does not provide xdg-session-management-v1");
#else
        ScopedTestEnv env;
        QVERIFY(env.isValid());
        const std::filesystem::path storePath = env.dirPath() / "abrupt.json";

        std::string sid1;
        std::string sid2;

        {
            std::vector<OutputSpec> specs{*parseOutputSpec("1280x720")};
            Compositor comp;
            QVERIFY(comp.setSessionStorePath(storePath));
            QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
            auto guard = qScopeGuard([&]() {
                comp.shutdown();
            });

            // Client 1 maps a toplevel, moves it, and disconnects abruptly without wire destroys.
            {
                SessionClient c1;
                QVERIFY(c1.connect(comp.display().socketName()));
                QVERIFY(pump(comp, c1.dpy));

                SessionWatcher sw1;
                xdg_session_v1* s1 =
                    xdg_session_manager_v1_get_session(c1.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
                xdg_session_v1_add_listener(s1, &SessionWatcher::listener(), &sw1);
                QVERIFY(pump(comp, c1.dpy));
                sid1 = sw1.createdId;

                ClientWindow w1;
                QVERIFY(w1.create(c1));
                w1.attachToplevelSession(xdg_session_v1_add_toplevel(s1, w1.toplevel, "abrupt-win"));
                wl_surface_commit(w1.surface);
                QVERIFY(pump(comp, c1.dpy));
                w1.attachAndCommit(c1.shm, 512, 384);
                QVERIFY(pump(comp, c1.dpy));

                QCOMPARE(comp.views().ids().size(), std::size_t{1});
                const ViewId vid = comp.views().ids().front();
                QVERIFY(comp.setViewGeometry(vid, RectI{88, 99, 512, 384}));
                QVERIFY(pump(comp, c1.dpy));

                // Free client proxy memory locally without sending wire destroy requests before disconnecting.
                w1.destroyLocalProxiesOnly();
                wl_proxy_destroy(reinterpret_cast<wl_proxy*>(s1));
                c1.abruptDisconnectLocalCleanup();
                comp.display().dispatchPending(0);
                comp.applyCommits();
            }

            // Client 2 stays live with an active session and handle when Compositor::shutdown() executes.
            SessionClient c2;
            QVERIFY(c2.connect(comp.display().socketName()));
            QVERIFY(pump(comp, c2.dpy));

            SessionWatcher sw2;
            xdg_session_v1* s2 =
                xdg_session_manager_v1_get_session(c2.sessionMgr, XDG_SESSION_MANAGER_V1_REASON_LAUNCH, nullptr);
            xdg_session_v1_add_listener(s2, &SessionWatcher::listener(), &sw2);
            QVERIFY(pump(comp, c2.dpy));
            sid2 = sw2.createdId;

            ClientWindow w2;
            QVERIFY(w2.create(c2));
            w2.attachToplevelSession(xdg_session_v1_add_toplevel(s2, w2.toplevel, "live-at-shutdown"));
            wl_surface_commit(w2.surface);
            QVERIFY(pump(comp, c2.dpy));
            w2.attachAndCommit(c2.shm, 600, 420);
            QVERIFY(pump(comp, c2.dpy));

            QCOMPARE(comp.views().ids().size(), std::size_t{1});
            const ViewId vid2 = comp.views().ids().front();
            QVERIFY(comp.setViewGeometry(vid2, RectI{120, 130, 600, 420}));
            QVERIFY(pump(comp, c2.dpy));

            // Explicitly trigger shutdown while c2's session, toplevel, and handle are all live.
            comp.shutdown();

            // Clean up client-side proxies after server display teardown.
            w2.destroy();
            xdg_session_v1_destroy(s2);
        }

        // Verify both abrupt-disconnect and live-at-shutdown sessions persisted cleanly.
        SessionStore reloaded;
        reloaded.setPath(storePath);
        QVERIFY(reloaded.load());
        const ToplevelSessionRecord* r1 = reloaded.findToplevel(sid1, "abrupt-win");
        QVERIFY(r1 != nullptr);
        QCOMPARE(r1->geometry, (RectI{88, 99, 512, 384}));
        const ToplevelSessionRecord* r2 = reloaded.findToplevel(sid2, "live-at-shutdown");
        QVERIFY(r2 != nullptr);
        QCOMPARE(r2->geometry, (RectI{120, 130, 600, 420}));
#endif
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestSessionManagement tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_session_management.moc"
