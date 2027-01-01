// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <gpu/AnimationPackController.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/PointerTrailController.h>
#include <gpu/Renderer.h>
#include <gpu/SurfaceDecorationController.h>
#include <ipc/AccessibilityIpcTarget.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/EffectsIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <ipc/WorkspacesIpcTarget.h>
#include <placement/PlacementController.h>

#include <PhosphorAnimation/ProfilePaths.h>
#include <PhosphorAnimation/Spring.h>
#include <PhosphorEngine/WindowRegistry.h>
#include <PhosphorEngineRules/ActionParams.h>
#include <PhosphorEngineRules/ActionTypes.h>
#include <PhosphorEngineRuntime/RuleService.h>
#include <PhosphorEngineRuntime/OverlayService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorIdentity/VirtualScreenId.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorRules/MatchExpression.h>
#include <PhosphorRules/Rule.h>
#include <PhosphorRules/RuleSet.h>
#include <PhosphorScreens/Manager.h>
#include <PhosphorScreens/VirtualScreen.h>

#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
#include "xdg-toplevel-tag-v1-client-protocol.h"
#endif

#include <QColor>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPalette>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtPlugin>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

namespace {

using namespace Phosphor;

struct ShmClientBuffer
{
    wl_buffer* buffer = nullptr;
    wl_shm_pool* pool = nullptr;
    void* data = nullptr;
    std::size_t size = 0;
    int fd = -1;

    ~ShmClientBuffer()
    {
        destroy();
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
        if (data && data != MAP_FAILED) {
            munmap(data, size);
            data = nullptr;
        }
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }

    bool create(wl_shm* shm, int width, int height, std::uint32_t argbPixel, std::uint32_t fmt = WL_SHM_FORMAT_ARGB8888)
    {
        destroy();
        if (!shm || width <= 0 || height <= 0) {
            return false;
        }
        const int stride = width * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
        fd = memfd_create("phosphor-stage7-test", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, static_cast<off_t>(size)) < 0) {
            destroy();
            return false;
        }
        data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            data = nullptr;
            destroy();
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(data);
        const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        for (std::size_t i = 0; i < count; ++i) {
            px[i] = argbPixel;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(size));
        if (!pool) {
            destroy();
            return false;
        }
        buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, fmt);
        if (!buffer) {
            destroy();
            return false;
        }
        return true;
    }
};

struct Stage7WaylandClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wmBase = nullptr;
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
    xdg_toplevel_tag_manager_v1* toplevelTagManager = nullptr;
#endif
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;

    double lastAxisValue = 0.0;
    std::int32_t lastAxisValue120 = 0;
    int axisEvents = 0;
    int value120Events = 0;

    static void onRegistryGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface,
                                 std::uint32_t version)
    {
        auto* self = static_cast<Stage7WaylandClient*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wmBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 2u)));
            static constexpr xdg_wm_base_listener kWmListener{
                [](void*, xdg_wm_base* base, std::uint32_t serial) {
                    xdg_wm_base_pong(base, serial);
                },
            };
            xdg_wm_base_add_listener(self->wmBase, &kWmListener, self);
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        } else if (std::strcmp(iface, xdg_toplevel_tag_manager_v1_interface.name) == 0) {
            self->toplevelTagManager = static_cast<xdg_toplevel_tag_manager_v1*>(
                wl_registry_bind(reg, name, &xdg_toplevel_tag_manager_v1_interface, std::min(version, 1u)));
#endif
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            self->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 8u)));
            static constexpr wl_seat_listener kSeatListener{
                [](void* d, wl_seat* s, std::uint32_t caps) {
                    auto* cl = static_cast<Stage7WaylandClient*>(d);
                    if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && !cl->pointer) {
                        cl->pointer = wl_seat_get_pointer(s);
                        static wl_pointer_listener ptrListener{};
                        ptrListener.enter = [](void*, wl_pointer*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {
                        };
                        ptrListener.leave = [](void*, wl_pointer*, std::uint32_t, wl_surface*) { };
                        ptrListener.motion = [](void*, wl_pointer*, std::uint32_t, wl_fixed_t, wl_fixed_t) { };
                        ptrListener.button = [](void*, wl_pointer*, std::uint32_t, std::uint32_t, std::uint32_t,
                                                std::uint32_t) { };
                        ptrListener.axis = [](void* pd, wl_pointer*, std::uint32_t, std::uint32_t, wl_fixed_t val) {
                            auto* c = static_cast<Stage7WaylandClient*>(pd);
                            c->lastAxisValue = wl_fixed_to_double(val);
                            ++c->axisEvents;
                        };
                        ptrListener.frame = [](void*, wl_pointer*) { };
                        ptrListener.axis_source = [](void*, wl_pointer*, std::uint32_t) { };
                        ptrListener.axis_stop = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) { };
                        ptrListener.axis_discrete = [](void*, wl_pointer*, std::uint32_t, std::int32_t) { };
                        ptrListener.axis_value120 = [](void* pd, wl_pointer*, std::uint32_t, std::int32_t v120) {
                            auto* c = static_cast<Stage7WaylandClient*>(pd);
                            c->lastAxisValue120 = v120;
                            ++c->value120Events;
                        };
                        wl_pointer_add_listener(cl->pointer, &ptrListener, cl);
                    }
                },
                [](void*, wl_seat*, const char*) { },
            };
            wl_seat_add_listener(self->seat, &kSeatListener, self);
        }
    }

    bool connect(const std::string& socketName, Compositor& server)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static constexpr wl_registry_listener kRegListener{
            &Stage7WaylandClient::onRegistryGlobal,
            [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegListener, this);
        pump(server);
        pump(server);
        return compositor != nullptr && shm != nullptr && wmBase != nullptr;
    }

    void pump(Compositor& server, int rounds = 4)
    {
        if (!display) {
            return;
        }
        const int fd = wl_display_get_fd(display);
        for (int i = 0; i < rounds; ++i) {
            wl_display_flush(display);
            server.display().dispatchPending(0);
            server.display().flushClients();
            while (wl_display_prepare_read(display) != 0) {
                (void)wl_display_dispatch_pending(display);
            }
            wl_display_flush(display);
            pollfd pfd{fd, POLLIN, 0};
            if (poll(&pfd, 1, 5) > 0 && (pfd.revents & POLLIN) != 0) {
                (void)wl_display_read_events(display);
            } else {
                wl_display_cancel_read(display);
            }
            (void)wl_display_dispatch_pending(display);
        }
        QCoreApplication::processEvents();
    }

    ~Stage7WaylandClient()
    {
        if (pointer) {
            wl_pointer_destroy(pointer);
        }
        if (seat) {
            wl_seat_destroy(seat);
        }
        if (wmBase) {
            xdg_wm_base_destroy(wmBase);
        }
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        if (toplevelTagManager) {
            xdg_toplevel_tag_manager_v1_destroy(toplevelTagManager);
        }
#endif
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

struct MappedTestWindow
{
    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    ShmClientBuffer buffer;
    bool configured = false;

    ~MappedTestWindow()
    {
        destroy();
    }

    void destroy()
    {
        buffer.destroy();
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

    bool map(Stage7WaylandClient& client, Compositor& server, const char* appId, const char* title, int w, int h,
             std::uint32_t argbPixel, const char* windowTag = nullptr, const char* windowDescription = nullptr)
    {
        surface = wl_compositor_create_surface(client.compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(client.wmBase, surface);
        toplevel = xdg_surface_get_toplevel(xdgSurface);
        if (!surface || !xdgSurface || !toplevel) {
            return false;
        }
        static constexpr xdg_surface_listener kXdgSurfListener{
            [](void* data, xdg_surface* xs, std::uint32_t serial) {
                auto* self = static_cast<MappedTestWindow*>(data);
                xdg_surface_ack_configure(xs, serial);
                self->configured = true;
            },
        };
        static constexpr xdg_toplevel_listener kToplevelListener{
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            [](void*, xdg_toplevel*) { },
            [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_surface_add_listener(xdgSurface, &kXdgSurfListener, this);
        xdg_toplevel_add_listener(toplevel, &kToplevelListener, this);
        if (appId) {
            xdg_toplevel_set_app_id(toplevel, appId);
        }
        if (title) {
            xdg_toplevel_set_title(toplevel, title);
        }
#ifdef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        if (windowTag && client.toplevelTagManager) {
            xdg_toplevel_tag_manager_v1_set_toplevel_tag(client.toplevelTagManager, toplevel, windowTag);
        }
        if (windowDescription && client.toplevelTagManager) {
            xdg_toplevel_tag_manager_v1_set_toplevel_description(client.toplevelTagManager, toplevel,
                                                                 windowDescription);
        }
#else
        (void)windowTag;
        (void)windowDescription;
#endif
        wl_surface_commit(surface);
        client.pump(server);
        if (!buffer.create(client.shm, w, h, argbPixel)) {
            return false;
        }
        wl_surface_attach(surface, buffer.buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, w, h);
        wl_surface_commit(surface);
        client.pump(server);
        return true;
    }
};

[[nodiscard]] PhosphorRules::Rule makeAppRule(const QString& name, int priority, const QString& appId,
                                              QList<PhosphorRules::RuleAction> actions)
{
    PhosphorRules::Rule r;
    r.id = QUuid::createUuid();
    r.name = name;
    r.enabled = true;
    r.priority = priority;
    r.match =
        PhosphorRules::MatchExpression::makeLeaf(PhosphorRules::Field::AppId, PhosphorRules::Operator::Equals, appId);
    r.actions = std::move(actions);
    return r;
}

[[nodiscard]] QString serializeRules(const QList<PhosphorRules::Rule>& rules)
{
    PhosphorRules::RuleSet set;
    (void)set.setRules(rules);
    return QString::fromUtf8(QJsonDocument(set.toJson()).toJson(QJsonDocument::Compact));
}

} // namespace

class TestPhase12RulesAndFacetSync : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        m_runtimeDir = std::make_unique<QTemporaryDir>();
        m_configDir = std::make_unique<QTemporaryDir>();
        m_dataDir = std::make_unique<QTemporaryDir>();
        QVERIFY(m_runtimeDir->isValid());
        QVERIFY(m_configDir->isValid());
        QVERIFY(m_dataDir->isValid());
        m_prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        m_prevConfigHome = qgetenv("XDG_CONFIG_HOME");
        m_prevConfigDirs = qgetenv("XDG_CONFIG_DIRS");
        m_prevDataHome = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_RUNTIME_DIR", m_runtimeDir->path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configDir->path().toUtf8());
        qputenv("XDG_CONFIG_DIRS", m_configDir->path().toUtf8());
        qputenv("XDG_DATA_HOME", m_dataDir->path().toUtf8());
    }

    void cleanup()
    {
        auto restoreEnv = [](const char* key, const QByteArray& prev) {
            if (prev.isEmpty()) {
                qunsetenv(key);
            } else {
                qputenv(key, prev);
            }
        };
        restoreEnv("XDG_RUNTIME_DIR", m_prevRuntimeDir);
        restoreEnv("XDG_CONFIG_HOME", m_prevConfigHome);
        restoreEnv("XDG_CONFIG_DIRS", m_prevConfigDirs);
        restoreEnv("XDG_DATA_HOME", m_prevDataHome);
        m_dataDir.reset();
        m_configDir.reset();
        m_runtimeDir.reset();
    }

    void testStructuralSurfaceShielding()
    {
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        QVERIFY(comp.isRuleShieldedSurface(SurfaceId{}));
        QVERIFY(comp.isRuleShieldedView(ViewId{}));

        auto isRoleShielded = [&comp](SurfaceRole role, bool overrideRedirect) {
            SurfaceHot hot;
            hot.role = role;
            hot.xwaylandOverrideRedirect = overrideRedirect;
            const SurfaceId sid = comp.surfaces().emplace(std::move(hot), SurfaceCold{});
            const bool shielded = comp.isRuleShieldedSurface(sid);
            comp.surfaces().erase(sid);
            return shielded;
        };

        QCOMPARE(isRoleShielded(SurfaceRole::XdgToplevel, false), false);
        QCOMPARE(isRoleShielded(SurfaceRole::XwaylandSurface, false), false);
        QCOMPARE(isRoleShielded(SurfaceRole::XwaylandSurface, true), true);
        QCOMPARE(isRoleShielded(SurfaceRole::LayerSurface, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::SessionLock, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::XdgPopup, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::InputPopup, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::DragIcon, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::Cursor, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::Subsurface, false), true);
        QCOMPARE(isRoleShielded(SurfaceRole::None, false), true);
    }

    void testDualRuleEvaluatorAndExcludeAnimationsIsolation()
    {
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 800;
        spec.height = 600;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        fx.windowAnimMs = 300;
        comp.setEffectsConfig(fx);

        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        QVERIFY(placement.runtime() != nullptr);
        QVERIFY(placement.runtime()->ruleService() != nullptr);

        // High-priority ExcludeAnimations rule with a lower-priority appearance and verdict rule.
        PhosphorRules::Rule excludeAnim =
            makeAppRule(QStringLiteral("NoAnim"), 100, QStringLiteral("verdict.test"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::ExcludeAnimations), {}}});

        PhosphorRules::Rule appearanceAndVerdict =
            makeAppRule(QStringLiteral("AppAndVerdict"), 50, QStringLiteral("verdict.test"),
                        {
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.35}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::OpenFullscreen),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::ScrollFactor),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 2.5}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::KeepPlacement),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                        });

        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({excludeAnim, appearanceAndVerdict})));
        QCoreApplication::processEvents();
        QCOMPARE(placement.loadedRuleCount(), 2);

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "verdict.test", "Verdict Window", 300, 200, 0xFFCC3333u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();

        // Scope::Appearance honors ExcludeAnimations, skips opacity, and suppresses the window.open transform.
        QVERIFY(comp.isViewAnimationsExcluded(vid));
        QCOMPARE(comp.viewOpacity(vid), 1.0f);
        QVERIFY(comp.activeTransform2DForView(vid) == nullptr);

        // Scope::Verdict ignores ExcludeAnimations and applies OpenFullscreen, ScrollFactor, and KeepPlacement.
        QVERIFY(comp.isViewFullscreen(vid));
        QVERIFY(std::abs(comp.viewScrollFactor(vid) - 2.5f) < 1e-4f);
        QVERIFY(comp.isViewKeepPlacement(vid));

        // Higher-priority slot above a lower-priority ExcludeAnimations keeps its filled value.
        PhosphorRules::Rule highPriorityOpacity =
            makeAppRule(QStringLiteral("HighOpacity"), 150, QStringLiteral("verdict.test"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                   QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.6}}}});
        QVERIFY(placement.runtime()->ruleService()->setAllRules(
            serializeRules({highPriorityOpacity, excludeAnim, appearanceAndVerdict})));
        QCoreApplication::processEvents();
        QVERIFY(comp.isViewAnimationsExcluded(vid));
        QVERIFY(std::abs(comp.viewOpacity(vid) - 0.6f) < 1e-4f);

        // Blanket Exclude terminates both Scope::Appearance and Scope::Verdict.
        PhosphorRules::Rule blanketExclude =
            makeAppRule(QStringLiteral("Blanket"), 200, QStringLiteral("verdict.test"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::Exclude), {}}});
        QVERIFY(placement.runtime()->ruleService()->setAllRules(
            serializeRules({blanketExclude, highPriorityOpacity, excludeAnim, appearanceAndVerdict})));
        QCoreApplication::processEvents();

        QVERIFY(comp.isViewAnimationsExcluded(vid));
        QVERIFY(comp.isViewDecorationsExcluded(vid));
        QCOMPARE(comp.viewOpacity(vid), 1.0f);
        QCOMPARE(comp.viewScrollFactor(vid), 1.0f);
        QVERIFY(!comp.isViewKeepPlacement(vid));

        win.destroy();
        client.pump(comp);
    }

    /// A rule for the color scheme, and one for all other schemes, apply to a window that opens. They also follow a
    /// change of the scheme while the window is open.
    void testARuleFollowsTheColorScheme_data()
    {
        QTest::addColumn<bool>("isNegated");
        QTest::addColumn<bool>("isDark");
        QTest::addColumn<bool>("changes");
        for (const bool isNegated : {false, true}) {
            for (const bool isDark : {false, true}) {
                for (const bool changes : {false, true}) {
                    QTest::addRow("%s, %s%s", isNegated ? "not in dark mode" : "in dark mode",
                                  isDark ? "dark" : "light", changes ? ", the scheme changes" : "")
                        << isNegated << isDark << changes;
                }
            }
        }
    }
    void testARuleFollowsTheColorScheme()
    {
        QFETCH(const bool, isNegated);
        QFETCH(const bool, isDark);
        QFETCH(const bool, changes);
        const QPalette before = QGuiApplication::palette();
        const auto restore = qScopeGuard([&before]() {
            QGuiApplication::setPalette(before);
        });
        const auto setDark = [&before](bool dark) {
            QPalette palette = before;
            palette.setColor(QPalette::Window, dark ? QColor(20, 20, 20) : QColor(250, 250, 250));
            QGuiApplication::setPalette(palette);
            QCoreApplication::processEvents();
        };
        setDark(changes ? !isDark : isDark);

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{OutputSpec{.name = "HEADLESS-1", .width = 800, .height = 600}})));
        const auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        using PhosphorRules::MatchExpression;
        const MatchExpression inDarkMode = MatchExpression::makeLeaf(
            PhosphorRules::Field::ColorScheme, PhosphorRules::Operator::Equals, QStringLiteral("dark"));
        PhosphorRules::Rule rule =
            makeAppRule(QStringLiteral("scheme"), 0, QStringLiteral("scheme.test"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                   QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.5}}}});
        rule.match =
            MatchExpression::makeAll({rule.match, isNegated ? MatchExpression::makeNone({inDarkMode}) : inDarkMode});
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({rule})));
        QCoreApplication::processEvents();

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "scheme.test", "Scheme", 300, 200, 0xFFCC3333u));
        const ViewId vid = comp.views().ids().front();
        if (changes) {
            QCOMPARE(comp.viewOpacity(vid), isDark == isNegated ? 0.5f : 1.0f);
            setDark(isDark);
        }
        QCOMPARE(comp.viewOpacity(vid), isDark != isNegated ? 0.5f : 1.0f);
        win.destroy();
        client.pump(comp);
    }

    /// A rule for the width of the screen in pixels follows the window to another output or part, and each change of
    /// its output. While the window has no output, the width is unknown. Then no rule applies, also not one for all
    /// other widths.
    void testARuleFollowsTheWidthOfTheScreen_data()
    {
        QTest::addColumn<int>("width");
        QTest::newRow("opens") << 800;
        QTest::newRow("scaled") << 1600;
        QTest::newRow("moves") << 1024;
        QTest::newRow("new mode") << 1280;
        QTest::newRow("turned") << 600;
        QTest::newRow("split") << 400;
        QTest::newRow("another part") << 600;
        QTest::newRow("another divider") << 560;
        QTest::newRow("another part by the scale") << 600;
        QTest::newRow("unplugged") << 800;
        QTest::newRow("no output") << 800;
        QTest::newRow("no output, comes back") << 800;
        QTest::newRow("off") << 800;
        QTest::newRow("off, comes back") << 800;
        QTest::newRow("off, another one comes") << 1024;
    }
    void testARuleFollowsTheWidthOfTheScreen()
    {
        QFETCH(const int, width);
        const QString what = QString::fromUtf8(QTest::currentDataTag());
        const bool isScaled = what == QStringLiteral("scaled");
        const bool losesOutput = what.startsWith(QStringLiteral("no output"));
        const bool goesOff = what == QStringLiteral("off") || what == QStringLiteral("off, comes back");
        const OutputSpec spec{"OUT-1", isScaled ? 1600 : 800, isScaled ? 1200 : 600, 60000, 0, 0, isScaled ? 2.0 : 1.0};
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{spec, OutputSpec{"OUT-2", 1024, 768, 60000, 800, 0, 1.0}})));
        const auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        auto* const screens = placement.runtime()->screenManager();
        const QString output = QStringLiteral("OUT-1");
        const auto split = [&](double at) {
            PhosphorScreens::VirtualScreenConfig config{output, {}};
            config.screens.append({PhosphorIdentity::VirtualScreenId::make(output, 0), output, QStringLiteral("left"),
                                   QRectF(0, 0, at, 1), 0});
            config.screens.append({PhosphorIdentity::VirtualScreenId::make(output, 1), output, QStringLiteral("right"),
                                   QRectF(at, 0, 1 - at, 1), 1});
            return screens->setVirtualScreenConfig(output, config);
        };
        using PhosphorRules::MatchExpression;
        const MatchExpression hasWidth =
            MatchExpression::makeLeaf(PhosphorRules::Field::ScreenWidth, PhosphorRules::Operator::Equals, width);
        PhosphorRules::Rule rule =
            makeAppRule(QStringLiteral("width"), 0, QStringLiteral("width.test"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                   QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.5}}}});
        PhosphorRules::Rule other =
            makeAppRule(QStringLiteral("other width"), 0, QStringLiteral("width.test"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::ScrollFactor),
                                                   QJsonObject{{PhosphorEngineRules::ActionParam::Value, 2.0}}}});
        other.match = MatchExpression::makeAll({rule.match, MatchExpression::makeNone({hasWidth})});
        rule.match = MatchExpression::makeAll({rule.match, hasWidth});
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({rule, other})));
        if (what == QStringLiteral("another part") || what == QStringLiteral("another part by the scale")) {
            QVERIFY(split(0.25));
        } else if (what == QStringLiteral("another divider")) {
            QVERIFY(split(0.5));
        }
        QCoreApplication::processEvents();

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        const OutputId first = comp.outputByName("OUT-1");
        const OutputId second = comp.outputByName("OUT-2");
        comp.injectPointerMotionAbsolute(1, 100, 100);
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "width.test", "Width", 300, 200, 0xFFCC3333u));
        const ViewId vid = comp.views().ids().front();
        QCOMPARE(comp.views().hot(vid)->output, first);
        if (what == QStringLiteral("another part")) {
            QVERIFY(comp.setViewGeometry(vid, RectI{0, 100, 300, 200}));
        } else if (what == QStringLiteral("another part by the scale")) {
            QVERIFY(comp.setViewGeometry(vid, RectI{30, 100, 300, 200}));
        } else if (what == QStringLiteral("unplugged")) {
            QVERIFY(comp.moveViewToOutput(vid, second));
        }
        client.pump(comp);
        QCoreApplication::processEvents();
        const bool appliesFirst = what == QStringLiteral("opens") || isScaled || losesOutput || goesOff;
        QCOMPARE(comp.viewOpacity(vid), appliesFirst ? 0.5f : 1.0f);
        QCOMPARE(comp.viewScrollFactor(vid), appliesFirst ? 1.0f : 2.0f);

        // The engine lays out when it takes the size, so it has the new area of the output by then.
        std::vector<QSize> areas;
        connect(screens, &PhosphorScreens::ScreenManager::acceptedPixelSizeChanged, &placement, [&]() {
            areas.push_back(screens->physicalScreenFor(output).geometry.size());
        });
        if (what == QStringLiteral("moves")) {
            QVERIFY(comp.moveViewToOutput(vid, second));
        } else if (what == QStringLiteral("new mode")) {
            QVERIFY(comp.resizeOutput(first, 1280, 720, 1.0));
        } else if (what == QStringLiteral("turned")) {
            QVERIFY(comp.setOutputTransform(first, WL_OUTPUT_TRANSFORM_90));
        } else if (what == QStringLiteral("split")) {
            QVERIFY(split(0.5));
        } else if (what == QStringLiteral("another part")) {
            QVERIFY(comp.setViewGeometry(vid, RectI{400, 100, 300, 200}));
        } else if (what == QStringLiteral("another part by the scale")) {
            QVERIFY(comp.setOutputScale(first, 1.25)); // The divider goes from 200 to 160.
        } else if (what == QStringLiteral("another divider")) {
            QVERIFY(split(0.7));
        } else if (what == QStringLiteral("unplugged")) {
            QVERIFY(comp.removeOutput(second));
        } else if (losesOutput) {
            QVERIFY(comp.removeOutput(second) && comp.removeOutput(first));
            client.pump(comp);
            QCoreApplication::processEvents();
            QCOMPARE(comp.viewOpacity(vid), 1.0f);
            QCOMPARE(comp.viewScrollFactor(vid), 1.0f);
            if (what == QStringLiteral("no output")) {
                return;
            }
            QVERIFY(comp.addOutput(spec).isValid());
        } else if (goesOff) {
            QVERIFY(comp.setOutputEnabled(first, false));
            client.pump(comp);
            QCoreApplication::processEvents();
            QCOMPARE(comp.viewOpacity(vid), 1.0f);
            QCOMPARE(comp.viewScrollFactor(vid), 1.0f);
            if (what == QStringLiteral("off")) {
                return;
            }
            QVERIFY(comp.setOutputEnabled(first, true));
        } else if (what == QStringLiteral("off, another one comes")) {
            // The window goes to an output that is off, and an output at the same place comes on. The window stays
            // where it is.
            const OutputId third = comp.addOutput(OutputSpec{"OUT-3", 1024, 768, 60000, 0, 0, 1.0});
            QVERIFY(third.isValid());
            QVERIFY(comp.setOutputEnabled(second, false) && comp.setOutputEnabled(third, false));
            QVERIFY(comp.setOutputPosition(second, 0, 0) && comp.setOutputPosition(third, 0, 0));
            QVERIFY(comp.removeOutput(first));
            client.pump(comp);
            QCoreApplication::processEvents();
            QVERIFY(comp.setOutputEnabled(third, true));
            QCOMPARE(comp.views().hot(vid)->output, third);
        }
        client.pump(comp);
        QCoreApplication::processEvents();
        if (what == QStringLiteral("new mode") || what == QStringLiteral("turned")) {
            const RectI area = comp.outputs().hot(first)->logicalGeometry;
            QCOMPARE(areas, (std::vector<QSize>{QSize(area.width, area.height)}));
        }
        QTRY_COMPARE(comp.viewOpacity(vid), 0.5f);
        QCOMPARE(comp.viewScrollFactor(vid), 1.0f);
        win.destroy();
        client.pump(comp);
    }

    void testAppearanceRulesOpacityScrollFactorHideTitleBarLayerAndRestore()
    {
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        comp.setDecorationMode(DecorationMode::ServerSide);

        GpuDevice gpu;
        QVERIFY(gpu.initVulkan(/*enableValidation=*/false));
        auto gpuGuard = qScopeGuard([&gpu]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId oid = comp.outputs().ids().front();
        renderer.onOutputAdded(oid, 640, 480);
        renderer.attachCompositor(comp);
        auto rendererGuard = qScopeGuard([&renderer, &comp]() {
            renderer.detachCompositor(comp);
            renderer.shutdown();
        });

        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = true;
        opts.discoverSystemEffectPacks = false;
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        opts.extraAnimationPackPaths = {QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR)};
        opts.extraSurfacePackPaths = {QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR)};
        opts.extraPointerPackPaths = {QStringLiteral(PHOSPHOR_POINTER_PACKS_DIR)};
        opts.extraCurvePaths = {QStringLiteral(PHOSPHOR_CURVES_DIR)};
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        // Disable open animations so static opacity pixels render at steady state.
        placement.runtime()->settings()->setAnimationsEnabled(false);
        QCoreApplication::processEvents();

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "styled.app", "Styled Window", 240, 180, 0xFFFF0000u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        comp.setViewServerDecorations(vid, true);
        QVERIFY(comp.setViewGeometry(vid, RectI{100, 100, 240, 180}));
        client.pump(comp);

        const ViewHot* vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(vh->serverDecorations);
        QVERIFY(!vh->noBorder);
        QVERIFY(!vh->keepAbove);
        QVERIFY(!vh->keepBelow);

        // Render full-opacity red window baseline.
        QVERIFY(renderer.renderFrame(comp, 100, /*forceRenderAll=*/true));
        if (gpu.rhi()) {
            gpu.rhi()->finish();
        }
        QImage opaqueImg;
        QVERIFY(renderer.captureOutput(comp, oid, opaqueImg));
        QVERIFY(!opaqueImg.isNull());
        const QRgb opaquePx = opaqueImg.pixel(220, 190);
        QVERIFY(qRed(opaquePx) >= 240);

        // Apply SetOpacity (0.5), ScrollFactor (3.0), SetHideTitleBar (true), SetWindowLayer ("above").
        PhosphorRules::Rule styledRule = makeAppRule(
            QStringLiteral("StyledRule"), 100, QStringLiteral("styled.app"),
            {
                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.5}}},
                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::ScrollFactor),
                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, 3.0}}},
                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetHideTitleBar),
                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetWindowLayer),
                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value,
                                                       QString(PhosphorEngineRules::WindowLayerToken::Above)}}},
                PhosphorRules::RuleAction{
                    QString(PhosphorEngineRules::ActionType::OverrideAnimationTiming),
                    QJsonObject{{PhosphorEngineRules::ActionParam::Event, PhosphorAnimation::ProfilePaths::WindowOpen},
                                {PhosphorEngineRules::ActionParam::DurationMs, 420.0}}},
                PhosphorRules::RuleAction{
                    QString(PhosphorEngineRules::ActionType::OverrideAnimationCurve),
                    QJsonObject{{PhosphorEngineRules::ActionParam::Event, PhosphorAnimation::ProfilePaths::WindowOpen},
                                {PhosphorEngineRules::ActionParam::Curve, QStringLiteral("spring:24,0.85")}}},
            });
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({styledRule})));
        QCoreApplication::processEvents();

        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(std::abs(comp.viewOpacity(vid) - 0.5f) < 1e-4f);
        QVERIFY(std::abs(comp.viewScrollFactor(vid) - 3.0f) < 1e-4f);
        QVERIFY(vh->noBorder);
        QVERIFY(vh->keepAbove);
        QVERIFY(!vh->keepBelow);

        // Verify per-view timing and curve overrides reached MotionRuntime.
        QVERIFY(placement.motionRuntime() != nullptr);
        const auto viewProf =
            placement.motionRuntime()->resolveProfileForView(vid, PhosphorAnimation::ProfilePaths::WindowOpen, 180);
        QVERIFY(viewProf.duration.has_value());
        QVERIFY(std::abs(*viewProf.duration - 420.0) < 1e-3);
        QVERIFY(viewProf.curve != nullptr);
        QCOMPARE(viewProf.curve->typeId(), QStringLiteral("spring"));
        const auto* viewSpring = dynamic_cast<const PhosphorAnimation::Spring*>(viewProf.curve.get());
        QVERIFY(viewSpring != nullptr);
        QVERIFY(std::abs(viewSpring->omega - 24.0) < 1e-3);
        QVERIFY(std::abs(viewSpring->zeta - 0.85) < 1e-3);

        // Verify pixel output reflects 0.5 opacity blending against dark background.
        QVERIFY(renderer.renderFrame(comp, 116, /*forceRenderAll=*/true));
        if (gpu.rhi()) {
            gpu.rhi()->finish();
        }
        QImage halfImg;
        QVERIFY(renderer.captureOutput(comp, oid, halfImg));
        QVERIFY(!halfImg.isNull());
        const QRgb halfPx = halfImg.pixel(220, 190);
        QVERIFY2(qRed(halfPx) < qRed(opaquePx) - 60 && qRed(halfPx) > 60,
                 qPrintable(QStringLiteral("Expected ~50% blended red, got R=%1 vs opaque R=%2")
                                .arg(qRed(halfPx))
                                .arg(qRed(opaquePx))));

        // Verify ScrollFactor (3.0) multiplies pointer wheel axis deltas delivered to the Wayland client.
        comp.injectPointerMotionAbsolute(120, 220.0, 190.0);
        client.pump(comp);
        client.axisEvents = 0;
        client.value120Events = 0;
        comp.injectPointerAxisValue120(WL_POINTER_AXIS_VERTICAL_SCROLL, 120);
        comp.injectPointerAxis(121, WL_POINTER_AXIS_VERTICAL_SCROLL, 10.0);
        comp.injectPointerFrame();
        client.pump(comp);
        QVERIFY(client.axisEvents > 0);
        QVERIFY(std::abs(client.lastAxisValue - 30.0) < 0.1);
        QVERIFY(client.value120Events > 0);
        QCOMPARE(client.lastAxisValue120, 360);

        // Verify a KeepAbove == false rule that sets SetWindowLayer("above") does not oscillate on re-evaluation.
        PhosphorRules::Rule nonOscillatingAbove;
        nonOscillatingAbove.id = QUuid::createUuid();
        nonOscillatingAbove.name = QStringLiteral("NoOscillate");
        nonOscillatingAbove.enabled = true;
        nonOscillatingAbove.priority = 100;
        nonOscillatingAbove.match = PhosphorRules::MatchExpression::makeLeaf(PhosphorRules::Field::KeepAbove,
                                                                             PhosphorRules::Operator::Equals, false);
        nonOscillatingAbove.actions = {
            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetWindowLayer),
                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value,
                                                   QString(PhosphorEngineRules::WindowLayerToken::Above)}}}};
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({nonOscillatingAbove})));
        QCoreApplication::processEvents();
        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(vh->keepAbove);
        // Re-evaluate via reloadWindowRules and verify keepAbove remains true.
        placement.reloadWindowRules();
        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(vh->keepAbove);

        // Flip SetWindowLayer to "below". Verify keepAbove clears and keepBelow engages.
        PhosphorRules::Rule belowRule = makeAppRule(
            QStringLiteral("BelowRule"), 100, QStringLiteral("styled.app"),
            {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetWindowLayer),
                                       QJsonObject{{PhosphorEngineRules::ActionParam::Value,
                                                    QString(PhosphorEngineRules::WindowLayerToken::Below)}}}});
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({belowRule})));
        QCoreApplication::processEvents();
        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(!vh->keepAbove);
        QVERIFY(vh->keepBelow);
        QVERIFY(!vh->noBorder);
        QCOMPARE(comp.viewOpacity(vid), 1.0f);
        QCOMPARE(comp.viewScrollFactor(vid), 1.0f);

        // Clear all rules. The pre-rule layer restores cleanly.
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({})));
        QCoreApplication::processEvents();
        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(!vh->keepAbove);
        QVERIFY(!vh->keepBelow);

        // Verify keepFloatingAbove default promotes floating view to keepAbove and restores when turned off.
        QVERIFY(comp.setViewFloating(vid, true));
        placement.runtime()->settings()->setSnappingKeepFloatingAbove(true);
        QCoreApplication::processEvents();
        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(vh->keepAbove);
        QVERIFY(!vh->keepBelow);

        placement.runtime()->settings()->setSnappingKeepFloatingAbove(false);
        QCoreApplication::processEvents();
        vh = comp.views().hot(vid);
        QVERIFY(vh != nullptr);
        QVERIFY(!vh->keepAbove);
        QVERIFY(!vh->keepBelow);

        win.destroy();
        client.pump(comp);
    }

    /// A rule or the option "keep floating above" gives a Wayland window another layer. The window goes away and comes
    /// back, and then the rule or the option ends. The window has its own layer again.
    void testWindowThatMapsAgainKeepsItsOwnLayer_data()
    {
        QTest::addColumn<QString>("layer");
        QTest::addColumn<bool>("ownAbove");
        QTest::addColumn<bool>("losesOwn");
        QTest::addColumn<bool>("ownBelow");
        QTest::newRow("a rule puts it above")
            << QString(PhosphorEngineRules::WindowLayerToken::Above) << false << false << false;
        QTest::newRow("a rule puts it above, and the user puts it below")
            << QString(PhosphorEngineRules::WindowLayerToken::Above) << false << false << true;
        QTest::newRow("a rule puts it above, and it was above until the user changed it")
            << QString(PhosphorEngineRules::WindowLayerToken::Above) << true << true << false;
        QTest::newRow("a rule puts it below")
            << QString(PhosphorEngineRules::WindowLayerToken::Below) << false << false << false;
        QTest::newRow("a rule puts it below, and it was above")
            << QString(PhosphorEngineRules::WindowLayerToken::Below) << true << false << false;
        QTest::newRow("the option keeps it above") << QString() << false << false << false;
    }
    void testWindowThatMapsAgainKeepsItsOwnLayer()
    {
        QFETCH(QString, layer);
        QFETCH(bool, ownAbove);
        QFETCH(bool, losesOwn);
        QFETCH(bool, ownBelow);
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        const auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        PlacementControllerOptions opts;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        const auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        const auto setLayer = [&](bool on) {
            if (layer.isEmpty()) {
                placement.runtime()->settings()->setSnappingKeepFloatingAbove(on);
            } else {
                QList<PhosphorRules::Rule> rules;
                if (on) {
                    rules.append(makeAppRule(
                        QStringLiteral("Layer"), 100, QStringLiteral("layer.app"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetWindowLayer),
                                                   QJsonObject{{PhosphorEngineRules::ActionParam::Value, layer}}}}));
                }
                QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules(rules)));
            }
            QCoreApplication::processEvents();
        };
        setLayer(false);

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "layer.app", "Layer", 240, 180, 0xFFFF0000u));
        const ViewId vid = comp.views().ids().front();
        (void)comp.setViewFloating(vid, true);
        (void)comp.setViewKeepAbove(vid, ownAbove);
        const bool isBelow = layer == PhosphorEngineRules::WindowLayerToken::Below;
        const auto hasLayer = [&](bool above, bool below) {
            const ViewHot* const vh = comp.views().hot(vid);
            return vh && vh->keepAbove == above && vh->keepBelow == below;
        };
        QVERIFY(hasLayer(ownAbove, false));
        setLayer(true);
        QVERIFY(hasLayer(!isBelow, isBelow));
        if (losesOwn) {
            // The user takes the own layer away. The rule still counts, and the old layer does not come back.
            QVERIFY(comp.setViewKeepAbove(vid, false));
            QCoreApplication::processEvents();
            QVERIFY(hasLayer(!isBelow, isBelow));
            ownAbove = false;
        }
        if (ownBelow) {
            // The rule still counts, and the choice of the user is the own layer now.
            QVERIFY(comp.setViewKeepBelow(vid, true));
            QCoreApplication::processEvents();
            QVERIFY(hasLayer(!isBelow, isBelow));
        }

        wl_surface_attach(win.surface, nullptr, 0, 0);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(!comp.views().hot(vid)->mapped);
        QVERIFY(hasLayer(ownAbove, ownBelow));

        wl_surface_commit(win.surface);
        client.pump(comp);
        wl_surface_attach(win.surface, win.buffer.buffer, 0, 0);
        wl_surface_damage_buffer(win.surface, 0, 0, 240, 180);
        wl_surface_commit(win.surface);
        client.pump(comp);
        QVERIFY(comp.views().hot(vid)->mapped);
        (void)comp.setViewFloating(vid, true);
        QCoreApplication::processEvents();
        QVERIFY(hasLayer(!isBelow, isBelow));

        setLayer(false);
        QVERIFY(hasLayer(ownAbove, ownBelow));
    }

    void testReducedMotionClampingConfigAndIpc()
    {
        // 1. PhosphorConfigManager JSON load and serialization of accessibility.reducedMotion.
        const QString cfgPath = m_configDir->filePath(QStringLiteral("reduced-motion-config.json"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(R"({"accessibility":{"reducedMotion":true,"zoom":1.0}})");
        }
        PhosphorConfigManager cfgMgr(cfgPath);
        QVERIFY(cfgMgr.reload());
        QVERIFY(cfgMgr.data().accessibility.reducedMotion);
        const QVariantMap a11yMap = cfgMgr.toVariantMap().value(QStringLiteral("accessibility")).toMap();
        QCOMPARE(a11yMap.value(QStringLiteral("reducedMotion")).toBool(), true);

        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        cfgMgr.applyTo(comp);
        QVERIFY(comp.isReducedMotion());

        // 2. AccessibilityIpcTarget setReducedMotion and status.
        PhosphorIpc::IpcRouter router;
        AccessibilityIpcTarget a11yIpc(&comp, &router);
        QCOMPARE(a11yIpc.status().value(QStringLiteral("reducedMotion")).toBool(), true);
        QVERIFY(a11yIpc.setReducedMotion(false));
        QCOMPARE(comp.isReducedMotion(), false);
        QCOMPARE(a11yIpc.status().value(QStringLiteral("reducedMotion")).toBool(), false);
        QVERIFY(a11yIpc.setReducedMotion(true));
        QCOMPARE(comp.isReducedMotion(), true);

        // 3. MotionRuntime spring clamp (omega >= 60, zeta >= 1.0) and duration cap (<= 160 ms).
        MotionRuntime motion;
        motion.attachCompositor(comp);
        auto motionGuard = qScopeGuard([&motion, &comp]() {
            motion.detachCompositor(comp);
        });
        PhosphorAnimation::Profile softSpring;
        softSpring.curve = std::make_shared<PhosphorAnimation::Spring>(18.0, 0.80);
        softSpring.duration = 400.0;
        motion.profileTree().setOverride(PhosphorAnimation::ProfilePaths::WindowOpen, softSpring);

        const auto clamped = motion.resolveProfile(PhosphorAnimation::ProfilePaths::WindowOpen, 300);
        QVERIFY(clamped.curve != nullptr);
        const auto* sp = dynamic_cast<const PhosphorAnimation::Spring*>(clamped.curve.get());
        QVERIFY(sp != nullptr);
        QVERIFY(sp->omega >= 60.0);
        QVERIFY(sp->zeta >= 1.0);
        QVERIFY(clamped.duration.has_value());
        QVERIFY(*clamped.duration <= static_cast<qreal>(kReducedMotionFadeMs));

        // 4. Compositor preserves 160 ms opacity fades while suppressing scale displacement and wobbly/held-move loops.
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = true;
        fx.wobblyEnabled = true;
        fx.windowAnimMs = 400;
        comp.setEffectsConfig(fx);
        comp.setHeldMoveAnimationEnabled(true);

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "motion.test", "Motion Test", 200, 160, 0xFF33AA55u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();

        comp.startViewTransform2D(vid, 0.85f, 0.85f, 0.0f, 400);
        const Transform2DState* tr = comp.activeTransform2DForView(vid);
        QVERIFY(tr != nullptr);
        QCOMPARE(tr->fromScaleX, 1.0f);
        QCOMPARE(tr->fromScaleY, 1.0f);
        QCOMPARE(tr->fromOpacity, 0.0f);
        QCOMPARE(tr->toOpacity, 1.0f);
        QCOMPARE(tr->durationNs, static_cast<std::uint64_t>(kReducedMotionFadeMs) * 1'000'000ULL);

        QVERIFY(comp.beginInteractiveMove(vid, BTN_LEFT));
        QVERIFY(comp.activeWobblyForView(vid) == nullptr);
        QVERIFY(comp.activeHeldMoveForView(vid) == nullptr);
        comp.endInteractiveGrab(/*cancelled=*/false);

        win.destroy();
        client.pump(comp);
    }

    void testLiveFacetSettingsSyncAndEffectsIpc()
    {
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        GpuDevice gpu;
        QVERIFY(gpu.initVulkan(/*enableValidation=*/false));
        auto gpuGuard = qScopeGuard([&gpu]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId oid = comp.outputs().ids().front();
        renderer.onOutputAdded(oid, 640, 480);
        renderer.attachCompositor(comp);
        auto rendererGuard = qScopeGuard([&renderer, &comp]() {
            renderer.detachCompositor(comp);
            renderer.shutdown();
        });

        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = true;
        opts.discoverSystemEffectPacks = false;
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        opts.extraAnimationPackPaths = {QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR)};
        opts.extraSurfacePackPaths = {QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR)};
        opts.extraPointerPackPaths = {QStringLiteral(PHOSPHOR_POINTER_PACKS_DIR)};
        opts.extraCurvePaths = {QStringLiteral(PHOSPHOR_CURVES_DIR)};
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        QVERIFY(placement.motionRuntime() != nullptr);
        QVERIFY(placement.animationPackController() != nullptr);
        QVERIFY(placement.surfaceDecorationController() != nullptr);
        QVERIFY(placement.pointerTrailController() != nullptr);

        // Verify EffectsIpcTarget reports 94 animation, 25 surface, and 17 pointer packs and all 8 curves.
        PhosphorIpc::IpcRouter router;
        EffectsIpcTarget fxIpc(&comp, &router);
        fxIpc.setPlacementController(&placement);

        const QVariantMap st = fxIpc.status();
        QCOMPARE(st.value(QStringLiteral("animationPackCount")).toInt(), 94);
        QCOMPARE(st.value(QStringLiteral("surfacePackCount")).toInt(), 25);
        QCOMPARE(st.value(QStringLiteral("pointerPackCount")).toInt(), 17);
        QVERIFY(st.value(QStringLiteral("curveCount")).toInt() >= 8);
        QCOMPARE(st.value(QStringLiteral("reducedMotion")).toBool(), false);
        QCOMPARE(st.value(QStringLiteral("activePointerTrail")).toBool(), false);

        const QVariantMap packLists = fxIpc.packs();
        QCOMPARE(packLists.value(QStringLiteral("animation")).toStringList().size(), 94);
        QCOMPARE(packLists.value(QStringLiteral("surface")).toStringList().size(), 25);
        QCOMPARE(packLists.value(QStringLiteral("pointer")).toStringList().size(), 17);
        QVERIFY(packLists.value(QStringLiteral("curves")).toStringList().size() >= 8);

        // Mutate EngineRuntime::settings() live and verify immediate propagation with zero restart.
        auto* settings = placement.runtime()->settings();
        QVERIFY(settings != nullptr);

        settings->setDecorationAnimateFocusedOnly(true);
        settings->setDecorationPauseWhenIdle(false);
        settings->setDecorationIdleTimeoutSec(12);
        settings->setDecorationBlurScaleMultiplier(2.0);
        settings->setDecorationSuppressWhileFullscreen(true);
        QCoreApplication::processEvents();

        const auto surfPolicy = placement.surfaceDecorationController()->performancePolicy();
        QCOMPARE(surfPolicy.animateFocusedOnly, true);
        QCOMPARE(surfPolicy.pauseWhenIdle, false);
        QCOMPARE(surfPolicy.idleTimeoutMs, std::uint64_t{12000});
        QVERIFY(std::abs(surfPolicy.blurScaleMultiplier - 2.0) < 1e-4);
        QCOMPARE(surfPolicy.suppressWhileFullscreen, true);
        QCOMPARE(placement.pointerTrailController()->performancePolicy().suppressWhileFullscreen, true);

        // Without a curve of the user, a movement uses the spring of the design language and a fade does not.
        const auto curveOf = [&placement](const QString& path) {
            return placement.motionRuntime()->resolveProfile(path, 180).curve;
        };
        const auto flow = MotionRuntime::flowSpring();
        QVERIFY(curveOf(PhosphorAnimation::ProfilePaths::WindowLayoutSwitch)->equals(*flow));
        QVERIFY(curveOf(PhosphorAnimation::ProfilePaths::DesktopSwitch)->equals(*flow));
        QVERIFY(!curveOf(PhosphorAnimation::ProfilePaths::WindowOpen)->equals(*flow));

        // A spring has no duration, so a time that the user sets keeps the curve with a time.
        EffectsConfig timed = comp.effectsConfig();
        const EffectsConfig untimed = timed;
        timed.workspaceSwitchMs = 400;
        comp.setEffectsConfig(timed);
        QVERIFY(!curveOf(PhosphorAnimation::ProfilePaths::DesktopSwitch)->equals(*flow));
        QVERIFY(curveOf(PhosphorAnimation::ProfilePaths::WindowLayoutSwitch)->equals(*flow));
        comp.setEffectsConfig(untimed);
        const PhosphorAnimation::Profile untouched = settings->animationProfile();
        PhosphorAnimation::Profile slow = untouched;
        slow.duration = 600.0;
        settings->setAnimationProfile(slow);
        QCoreApplication::processEvents();
        QVERIFY(!curveOf(PhosphorAnimation::ProfilePaths::WindowLayoutSwitch)->equals(*flow));
        settings->setAnimationProfile(untouched);
        QCoreApplication::processEvents();
        QVERIFY(curveOf(PhosphorAnimation::ProfilePaths::WindowLayoutSwitch)->equals(*flow));
        // The same for the time of a window rule.
        const ViewId ruled{(std::uint64_t{1} << 32) | 7};
        placement.motionRuntime()->setViewMotionOverrides(
            ruled, {{PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, {.durationMs = 420.0, .curveSpec = {}}}});
        const auto ruledProfile = placement.motionRuntime()->resolveProfileForView(
            ruled, PhosphorAnimation::ProfilePaths::WindowLayoutSwitch, 180);
        QVERIFY(!ruledProfile.curve || !ruledProfile.curve->equals(*flow));
        QCOMPARE(*ruledProfile.duration, 420.0);
        placement.motionRuntime()->clearViewMotionOverrides(ruled);

        // Global animationProfile() merges into MotionRuntime baseline.
        PhosphorAnimation::Profile customGlobal;
        customGlobal.duration = 275.0;
        customGlobal.curve = std::make_shared<PhosphorAnimation::Spring>(22.0, 0.9);
        settings->setAnimationProfile(customGlobal);
        QCoreApplication::processEvents();
        const auto resolvedGlobal =
            placement.motionRuntime()->resolveProfile(PhosphorAnimation::ProfilePaths::WindowOpen, 180);
        QVERIFY(resolvedGlobal.duration.has_value());
        QVERIFY(std::abs(*resolvedGlobal.duration - 275.0) < 1e-3);
        QVERIFY(curveOf(PhosphorAnimation::ProfilePaths::WindowLayoutSwitch)->equals(*customGlobal.curve));

        // Tab indicator live sync (0 = Chips, 2 = Top in ConfigDefaults vocabulary).
        settings->setScrollingTabIndicatorEnabled(true);
        settings->setScrollingTabIndicatorStyle(0);
        settings->setScrollingTabIndicatorPosition(2);
        settings->setScrollingTabIndicatorLengthProportion(0.75);
        QCoreApplication::processEvents();

        const TabIndicatorConfig tabCfg = comp.tabIndicatorConfig();
        QCOMPARE(tabCfg.enabled, true);
        QCOMPARE(tabCfg.style, TabIndicatorStyle::Chips);
        QCOMPARE(tabCfg.edge, TabIndicatorEdge::Top);
        QVERIFY(std::abs(tabCfg.fraction - 0.75f) < 1e-4f);

        // The thickness and the radius follow the style, until the user sets them. The setting counts for bars too.
        QCOMPARE(tabCfg.chipThicknessPx, 28);
        QCOMPARE(int(tabCfg.chipRadiusPx), 6);
        settings->setScrollingTabIndicatorStyle(1);
        QCoreApplication::processEvents();
        QCOMPARE(comp.tabIndicatorConfig().style, TabIndicatorStyle::Bar);
        QCOMPARE(comp.tabIndicatorConfig().barThicknessPx, 4);
        QCOMPARE(int(comp.tabIndicatorConfig().barRadiusPx), 2);
        settings->setScrollingTabIndicatorWidth(10);
        settings->setScrollingTabIndicatorCornerRadius(0);
        QCoreApplication::processEvents();
        QCOMPARE(int(comp.tabIndicatorConfig().barRadiusPx), 0);
        settings->setScrollingTabIndicatorCornerRadius(-1);
        QCoreApplication::processEvents();
        QCOMPARE(int(comp.tabIndicatorConfig().barRadiusPx), 5);
        // A file that has only a style gives the values of that style.
        QVERIFY(settings->save());
        {
            const QString path = settings->configFilePath();
            QFile file(path);
            QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(path));
            QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
            file.close();
            QJsonObject scrolling = root.value(QLatin1String("Scrolling")).toObject();
            QVERIFY(scrolling.contains(QLatin1String("TabIndicator")));
            scrolling.insert(QLatin1String("TabIndicator"), QJsonObject{{QStringLiteral("Style"), 0}});
            root.insert(QLatin1String("Scrolling"), scrolling);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(file.write(QJsonDocument(root).toJson()) > 0);
        }
        placement.runtime()->settingsService()->reloadSettings();
        QCoreApplication::processEvents();
        QCOMPARE(comp.tabIndicatorConfig().style, TabIndicatorStyle::Chips);
        QCOMPARE(comp.tabIndicatorConfig().chipThicknessPx, 28);
        QCOMPARE(int(comp.tabIndicatorConfig().chipRadiusPx), 6);

        // Live animationsEnabled toggle propagates directly to Compositor (Settings defaults to true).
        settings->setAnimationsEnabled(false);
        QCoreApplication::processEvents();
        QCOMPARE(comp.effectsConfig().animationsEnabled, false);
        settings->setAnimationsEnabled(true);
        QCoreApplication::processEvents();
        QCOMPARE(comp.effectsConfig().animationsEnabled, true);

        // The IPC call changes only the running state. An old config file can still hold the key, and it does not
        // count.
        fxIpc.setPlacementController(&placement);
        const auto* const overlays = placement.runtime()->overlayService();
        QVERIFY(overlays);
        QVERIFY(overlays->animationsEnabled());
        QVERIFY(fxIpc.setAnimations(false));
        QCoreApplication::processEvents();
        QCOMPARE(settings->animationsEnabled(), true);
        QCOMPARE(comp.effectsConfig().animationsEnabled, false);
        QVERIFY(!overlays->animationsEnabled());
        // A change of the shader packs does this, and it is no reload.
        placement.syncFacetSettingsToEffects();
        QCOMPARE(comp.effectsConfig().animationsEnabled, false);
        {
            QTemporaryDir configDir;
            QVERIFY(configDir.isValid());
            const QString path = configDir.filePath(QStringLiteral("config.json"));
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QVERIFY(file.write(R"({"effects": {"animationsEnabled": true, "analyticShadows": true}})") > 0);
            file.close();
            PhosphorConfigManager config(path);
            QVERIFY(config.reload());
            config.applyTo(comp, nullptr);
            QCOMPARE(comp.effectsConfig().animationsEnabled, false);

            // Each reload over IPC goes back to the placement settings.
            ConfigIpcTarget configIpc(&config, &comp, nullptr, nullptr, &router);
            configIpc.setPlacementController(&placement);
            QVERIFY(configIpc.reload().value(QStringLiteral("ok")).toBool());
            QCOMPARE(comp.effectsConfig().animationsEnabled, true);
            QVERIFY(overlays->animationsEnabled());
            config.applyTo(comp, nullptr);
            QCOMPARE(comp.effectsConfig().animationsEnabled, true);
            QVERIFY(fxIpc.setAnimations(false));
            QCOMPARE(comp.effectsConfig().animationsEnabled, false);
            QVERIFY(configIpc.reloadEngine());
            QCOMPARE(comp.effectsConfig().animationsEnabled, true);
            QVERIFY(overlays->animationsEnabled());

            // The engine saves this edit after a short delay. A reload within that delay keeps the edit.
            auto* const service = placement.runtime()->settingsService();
            QVERIFY(service->setSetting(QStringLiteral("animationsEnabled"), false));
            QVERIFY(configIpc.reload().value(QStringLiteral("ok")).toBool());
            QCOMPARE(settings->animationsEnabled(), false);
            QCOMPARE(comp.effectsConfig().animationsEnabled, false);
            QVERIFY(!overlays->animationsEnabled());

            // A change of the setting ends a change over IPC.
            QVERIFY(fxIpc.setAnimations(true));
            QVERIFY(overlays->animationsEnabled());
            QVERIFY(service->setSetting(QStringLiteral("animationsEnabled"), true));
            QVERIFY(fxIpc.setAnimations(true));
            QVERIFY(service->setSetting(QStringLiteral("animationsEnabled"), false));
            QCOMPARE(comp.effectsConfig().animationsEnabled, false);
            QVERIFY(!overlays->animationsEnabled());
            QVERIFY(service->setSetting(QStringLiteral("animationsEnabled"), true));
        }
        QCOMPARE(settings->animationsEnabled(), true);
        // Test mode keeps both off.
        comp.setAnimationsForcedOff(true);
        placement.applyAnimationSetting();
        QCOMPARE(comp.effectsConfig().animationsEnabled, false);
        QVERIFY(!overlays->animationsEnabled());
        comp.setAnimationsForcedOff(false);
        placement.applyAnimationSetting();

        // Verify EffectsIpcTarget::windowEffects() and reloadRules() on a mapped window.
        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "ipc.inspect", "Inspectable", 220, 160, 0xFF2288CCu));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        const ViewCold* vc = comp.views().cold(vid);
        QVERIFY(vc != nullptr);
        const QString stableId = QString::fromStdString(vc->stableId);

        QVERIFY(fxIpc.setAnimations(false));
        QVERIFY(fxIpc.reloadRules());
        QCOMPARE(comp.effectsConfig().animationsEnabled, true);
        QVERIFY(overlays->animationsEnabled());
        const QVariantMap we = fxIpc.windowEffects(stableId);
        QCOMPARE(we.value(QStringLiteral("opacity")).toDouble(), 1.0);
        QCOMPARE(we.value(QStringLiteral("scrollFactor")).toDouble(), 1.0);
        QCOMPARE(we.value(QStringLiteral("ruleShielded")).toBool(), false);
        QVERIFY(!we.value(QStringLiteral("surfacePath")).toString().isEmpty());

        win.destroy();
        client.pump(comp);
    }

    /// The packs of the settings and of the rules are baked before a window needs them.
    void testChosenPacksAreBakedAhead()
    {
        struct Session
        {
            Compositor comp;
            GpuDevice gpu;
            Renderer renderer;
            std::unique_ptr<PlacementController> placement;

            ~Session()
            {
                if (placement) {
                    placement->stop();
                    placement.reset();
                    renderer.detachCompositor(comp);
                    renderer.shutdown();
                }
                gpu.shutdown();
                comp.shutdown();
            }

            bool start()
            {
                OutputSpec spec{};
                spec.name = "HEADLESS-1";
                spec.width = 640;
                spec.height = 480;
                if (!comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}))
                    || !gpu.initVulkan(/*enableValidation=*/false) || !renderer.init(&gpu)) {
                    return false;
                }
                renderer.attachCompositor(comp);
                PlacementControllerOptions opts;
                opts.enableInProcessOverlays = false;
                opts.enableEffectsRuntime = true;
                opts.discoverSystemEffectPacks = false;
                opts.gpuDevice = &gpu;
                opts.renderer = &renderer;
                opts.extraAnimationPackPaths = {QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR)};
                placement = std::make_unique<PlacementController>(&comp, opts);
                return placement->start();
            }

            std::size_t programCount()
            {
                return renderer.shaderBaker().programCount();
            }
        };

        std::size_t countAtStart = 0;
        {
            Session session;
            QVERIFY(session.start());
            countAtStart = session.programCount();
            auto* const settings = session.placement->runtime()->settings();
            PhosphorAnimationShaders::ShaderProfileTree tree = settings->shaderProfileTree();
            PhosphorAnimationShaders::ShaderProfile profile;
            profile.effectId = QStringLiteral("popin");
            tree.setOverride(PhosphorAnimation::ProfilePaths::WindowOpen, profile);
            settings->setShaderProfileTree(tree);
            QCoreApplication::processEvents();
            QCOMPARE(session.programCount(), countAtStart + 1);
            QVERIFY(settings->save());

            // No window matches the rules. A rule that is off bakes nothing.
            const auto shaderRule = [](const QString& packId) {
                return makeAppRule(
                    packId, 100, QStringLiteral("not.here"),
                    {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::OverrideAnimationShader),
                                               QJsonObject{{PhosphorEngineRules::ActionParam::Event,
                                                            PhosphorAnimation::ProfilePaths::WindowOpen},
                                                           {PhosphorEngineRules::ActionParam::EffectId, packId}}}});
            };
            PhosphorRules::Rule off = shaderRule(QStringLiteral("slidefade"));
            off.enabled = false;
            QVERIFY(session.placement->runtime()->ruleService()->setAllRules(
                serializeRules({shaderRule(QStringLiteral("stretch")), off})));
            QCoreApplication::processEvents();
            QCOMPARE(session.placement->loadedRuleCount(), 2);
            QCOMPARE(session.programCount(), countAtStart + 2);
        }
        // The next start reads both from the files.
        Session session;
        QVERIFY(session.start());
        QCOMPARE(session.programCount(), countAtStart + 2);
    }

    void testDecorationChainAndExcludeDecorationsRules()
    {
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 640;
        spec.height = 480;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });

        GpuDevice gpu;
        QVERIFY(gpu.initVulkan(/*enableValidation=*/false));
        auto gpuGuard = qScopeGuard([&gpu]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        QVERIFY(!comp.outputs().ids().empty());
        const OutputId oid = comp.outputs().ids().front();
        renderer.onOutputAdded(oid, 640, 480);
        renderer.attachCompositor(comp);
        auto rendererGuard = qScopeGuard([&renderer, &comp]() {
            renderer.detachCompositor(comp);
            renderer.shutdown();
        });

        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = true;
        opts.discoverSystemEffectPacks = false;
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        opts.extraAnimationPackPaths = {QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR)};
        opts.extraSurfacePackPaths = {QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR)};
        opts.extraPointerPackPaths = {QStringLiteral(PHOSPHOR_POINTER_PACKS_DIR)};
        opts.extraCurvePaths = {QStringLiteral(PHOSPHOR_CURVES_DIR)};
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });
        // Disable open animations so surface decoration chains run on the first frame.
        placement.runtime()->settings()->setAnimationsEnabled(false);
        QCoreApplication::processEvents();

        auto* surf = placement.surfaceDecorationController();
        QVERIFY(surf != nullptr);
        const std::uint64_t borderProg = surf->requestBakePack(QStringLiteral("border"));
        QVERIFY(borderProg != 0);
        renderer.shaderBaker().waitForIdle();

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        MappedTestWindow win;
        QVERIFY(win.map(client, comp, "deco.app", "Decorated Window", 240, 180, 0xFF224466u));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vid = comp.views().ids().front();
        QVERIFY(comp.setViewGeometry(vid, RectI{80, 80, 240, 180}));
        client.pump(comp);

        // Apply SetBorderVisible(true) + SetBorderWidth(6) + SetBorderRadius(10) + SetBorderColorActive("#ff4fd8").
        PhosphorRules::Rule borderRule =
            makeAppRule(QStringLiteral("BorderRule"), 100, QStringLiteral("deco.app"),
                        {
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderVisible),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderWidth),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 6.0}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderRadius),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 10.0}}},
                            PhosphorRules::RuleAction{
                                QString(PhosphorEngineRules::ActionType::SetBorderColorActive),
                                QJsonObject{{PhosphorEngineRules::ActionParam::Value, QStringLiteral("#ff4fd8")}}},
                        });
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({borderRule})));
        QCoreApplication::processEvents();

        const std::uint64_t chainsBefore = surf->augmentedChainCount();
        QVERIFY(renderer.renderFrame(comp, 100, /*forceRenderAll=*/true));
        if (gpu.rhi()) {
            gpu.rhi()->finish();
        }
        QVERIFY(surf->augmentedChainCount() > chainsBefore);
        QVERIFY(!comp.isViewDecorationsExcluded(vid));

        // Explicit hex border color must override border/metadata.json useSystemAccent default.
        QImage borderImg;
        QVERIFY(renderer.captureOutput(comp, oid, borderImg));
        QVERIFY(!borderImg.isNull());
        // Sample the top border edge midpoint (x = 200, y = 82 inside frame [80, 80, 240, 180]).
        const QRgb borderPx = borderImg.pixel(200, 82);
        QVERIFY2(qRed(borderPx) >= 200 && qBlue(borderPx) >= 170 && qGreen(borderPx) <= 120,
                 qPrintable(QStringLiteral("Expected magenta border (#ff4fd8), got RGB=(%1,%2,%3)")
                                .arg(qRed(borderPx))
                                .arg(qGreen(borderPx))
                                .arg(qBlue(borderPx))));

        // SetBorderColorActive("accent") and SetBorderColorInactive("accent") resolve live theme accent/inactive
        // colors.
        {
            DecorationPalette theme = comp.decorationPalette();
            theme.accent = {224.0f / 255.0f, 144.0f / 255.0f, 32.0f / 255.0f, 1.0f}; // #E09020
            theme.muted = {64.0f / 255.0f, 80.0f / 255.0f, 112.0f / 255.0f, 1.0f}; // #405070
            comp.setDecorationPalette(theme);

            PhosphorRules::Rule accentRule = makeAppRule(
                QStringLiteral("AccentBorderRule"), 105, QStringLiteral("deco.app"),
                {
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderVisible),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderWidth),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value, 6.0}}},
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderColorActive),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value,
                                                           QString(PhosphorEngineRules::BorderColorToken::Accent)}}},
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderColorInactive),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value,
                                                           QString(PhosphorEngineRules::BorderColorToken::Accent)}}},
                });
            QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({accentRule})));
            QCoreApplication::processEvents();
            comp.focusView(vid);
            QVERIFY(renderer.renderFrame(comp, 102, /*forceRenderAll=*/true));
            if (gpu.rhi()) {
                gpu.rhi()->finish();
            }
            QImage activeAccentImg;
            QVERIFY(renderer.captureOutput(comp, oid, activeAccentImg));
            const QRgb activeAccentPx = activeAccentImg.pixel(200, 82);
            QVERIFY2(qRed(activeAccentPx) >= 190 && qGreen(activeAccentPx) >= 110 && qBlue(activeAccentPx) <= 80,
                     qPrintable(QStringLiteral("Expected active theme accent (#e09020), got RGB=(%1,%2,%3)")
                                    .arg(qRed(activeAccentPx))
                                    .arg(qGreen(activeAccentPx))
                                    .arg(qBlue(activeAccentPx))));

            // Unfocus vid so inactiveColor takes effect and resolves the muted color of the theme (#405070).
            comp.focusView(ViewId{});
            QVERIFY(renderer.renderFrame(comp, 104, /*forceRenderAll=*/true));
            if (gpu.rhi()) {
                gpu.rhi()->finish();
            }
            QImage inactiveAccentImg;
            QVERIFY(renderer.captureOutput(comp, oid, inactiveAccentImg));
            const QRgb inactiveAccentPx = inactiveAccentImg.pixel(200, 82);
            QVERIFY2(qRed(inactiveAccentPx) <= 100 && qBlue(inactiveAccentPx) >= 80 && qBlue(inactiveAccentPx) <= 150,
                     qPrintable(QStringLiteral("Expected inactive theme color (#405070), got RGB=(%1,%2,%3)")
                                    .arg(qRed(inactiveAccentPx))
                                    .arg(qGreen(inactiveAccentPx))
                                    .arg(qBlue(inactiveAccentPx))));

            // Inactive-only hex override must preserve live theme active accent instead of metadata #ff3daee9.
            PhosphorRules::Rule inactiveOnlyRule =
                makeAppRule(QStringLiteral("InactiveHexRule"), 106, QStringLiteral("deco.app"),
                            {
                                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderVisible),
                                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderWidth),
                                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, 6.0}}},
                                PhosphorRules::RuleAction{
                                    QString(PhosphorEngineRules::ActionType::SetBorderColorInactive),
                                    QJsonObject{{PhosphorEngineRules::ActionParam::Value, QStringLiteral("#22dd44")}}},
                            });
            QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({inactiveOnlyRule})));
            QCoreApplication::processEvents();
            comp.focusView(vid);
            QVERIFY(renderer.renderFrame(comp, 105, /*forceRenderAll=*/true));
            if (gpu.rhi()) {
                gpu.rhi()->finish();
            }
            QImage preservedActiveImg;
            QVERIFY(renderer.captureOutput(comp, oid, preservedActiveImg));
            const QRgb preservedActivePx = preservedActiveImg.pixel(200, 82);
            QVERIFY2(qRed(preservedActivePx) >= 190 && qGreen(preservedActivePx) >= 110
                         && qBlue(preservedActivePx) <= 80,
                     qPrintable(QStringLiteral("Expected preserved active theme accent (#e09020), got RGB=(%1,%2,%3)")
                                    .arg(qRed(preservedActivePx))
                                    .arg(qGreen(preservedActivePx))
                                    .arg(qBlue(preservedActivePx))));

            comp.focusView(ViewId{});
            QVERIFY(renderer.renderFrame(comp, 106, /*forceRenderAll=*/true));
            if (gpu.rhi()) {
                gpu.rhi()->finish();
            }
            QImage inactiveHexImg;
            QVERIFY(renderer.captureOutput(comp, oid, inactiveHexImg));
            const QRgb inactiveHexPx = inactiveHexImg.pixel(200, 82);
            QVERIFY2(qGreen(inactiveHexPx) >= 180 && qRed(inactiveHexPx) <= 90,
                     qPrintable(QStringLiteral("Expected inactive hex border (#22dd44), got RGB=(%1,%2,%3)")
                                    .arg(qRed(inactiveHexPx))
                                    .arg(qGreen(inactiveHexPx))
                                    .arg(qBlue(inactiveHexPx))));
            comp.focusView(vid);
        }

        // Custom-mode gating: SetBorderVisible(true) and SetOpacityTintVisible(true) must not inject easy-mode packs
        // onto a custom "glow" chain, while "glow" itself still renders its outer halo.
        const std::uint64_t glowProg = surf->requestBakePack(QStringLiteral("glow"));
        QVERIFY(glowProg != 0);
        const std::uint64_t tintProg = surf->requestBakePack(QStringLiteral("opacity-tint"));
        QVERIFY(tintProg != 0);
        renderer.shaderBaker().waitForIdle();
        {
            PhosphorRules::Rule borderAndTintRule = makeAppRule(
                QStringLiteral("BorderAndTintRule"), 107, QStringLiteral("deco.app"),
                {
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderVisible),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderWidth),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value, 6.0}}},
                    PhosphorRules::RuleAction{
                        QString(PhosphorEngineRules::ActionType::SetBorderColorActive),
                        QJsonObject{{PhosphorEngineRules::ActionParam::Value, QStringLiteral("#ff4fd8")}}},
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacityTintVisible),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                    PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetTintStrength),
                                              QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.9}}},
                    PhosphorRules::RuleAction{
                        QString(PhosphorEngineRules::ActionType::SetTintColor),
                        QJsonObject{{PhosphorEngineRules::ActionParam::Value, QStringLiteral("#ff0000")}}},
                });
            QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({borderAndTintRule})));
            QCoreApplication::processEvents();

            PhosphorSurfaceShaders::DecorationProfile customProf;
            customProf.chain = QStringList{QStringLiteral("glow")};
            PhosphorSurfaceShaders::DecorationProfileTree customTree;
            customTree.setOverride(QStringLiteral("window"), customProf);
            surf->setDecorationTree(customTree);
        }
        const std::uint64_t chainsBeforeCustom = surf->augmentedChainCount();
        QVERIFY(renderer.renderFrame(comp, 108, /*forceRenderAll=*/true));
        if (gpu.rhi()) {
            gpu.rhi()->finish();
        }
        QVERIFY(surf->augmentedChainCount() > chainsBeforeCustom);
        QImage customImg;
        QVERIFY(renderer.captureOutput(comp, oid, customImg));
        QVERIFY(!customImg.isNull());
        // Top edge pixel and center pixel must remain window content (0xFF224466), proving neither "border" nor
        // "opacity-tint" was injected onto the custom "glow" chain.
        const QRgb customEdgePx = customImg.pixel(200, 82);
        QVERIFY2(qRed(customEdgePx) <= 80,
                 qPrintable(QStringLiteral("Expected custom-mode chain without prepended border, got RGB=(%1,%2,%3)")
                                .arg(qRed(customEdgePx))
                                .arg(qGreen(customEdgePx))
                                .arg(qBlue(customEdgePx))));
        const QRgb customCenterPx = customImg.pixel(200, 170);
        QVERIFY2(
            qRed(customCenterPx) <= 80,
            qPrintable(QStringLiteral("Expected custom-mode chain without appended opacity-tint, got RGB=(%1,%2,%3)")
                           .arg(qRed(customCenterPx))
                           .arg(qGreen(customCenterPx))
                           .arg(qBlue(customCenterPx))));
        // Verify "glow" actually rendered an outer halo just above the top edge (y = 76 outside [80, 80, 240, 180]).
        const QRgb glowHaloPx = customImg.pixel(200, 76);
        const QRgb farBgPx = customImg.pixel(10, 10);
        const int glowDelta = std::abs(qRed(glowHaloPx) - qRed(farBgPx))
            + std::abs(qGreen(glowHaloPx) - qGreen(farBgPx)) + std::abs(qBlue(glowHaloPx) - qBlue(farBgPx));
        QVERIFY2(
            glowDelta >= 15,
            qPrintable(QStringLiteral("Expected visible outer glow halo at (200,76), halo=(%1,%2,%3) bg=(%4,%5,%6)")
                           .arg(qRed(glowHaloPx))
                           .arg(qGreen(glowHaloPx))
                           .arg(qBlue(glowHaloPx))
                           .arg(qRed(farBgPx))
                           .arg(qGreen(farBgPx))
                           .arg(qBlue(farBgPx))));
        surf->setDecorationTree(PhosphorSurfaceShaders::DecorationProfileTree{});

        // SetHideTitleBar(true) on an SSD window expands configured vh->geometry by titleBarHeight to reclaim the
        // titlebar; before the client commits a taller buffer, the border must still hug the committed 180px surface
        // without leaving an empty gap at the bottom.
        {
            comp.setViewServerDecorations(vid, true);
            QVERIFY(comp.setViewGeometry(vid, RectI{80, 120, 240, 180}));
            const std::int32_t tbH = comp.decorationStyle().resolvedTitleBarHeight();
            QVERIFY(tbH > 0);
            PhosphorRules::Rule hideTbRule =
                makeAppRule(QStringLiteral("HideTitleBarBorderRule"), 109, QStringLiteral("deco.app"),
                            {
                                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetHideTitleBar),
                                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderVisible),
                                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                                PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetBorderWidth),
                                                          QJsonObject{{PhosphorEngineRules::ActionParam::Value, 6.0}}},
                                PhosphorRules::RuleAction{
                                    QString(PhosphorEngineRules::ActionType::SetBorderColorActive),
                                    QJsonObject{{PhosphorEngineRules::ActionParam::Value, QStringLiteral("#ff4fd8")}}},
                            });
            QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({hideTbRule})));
            QCoreApplication::processEvents();
            QVERIFY(renderer.renderFrame(comp, 110, /*forceRenderAll=*/true));
            if (gpu.rhi()) {
                gpu.rhi()->finish();
            }
            const ViewHot* const postVh = comp.views().hot(vid);
            QVERIFY(postVh != nullptr);
            QVERIFY(postVh->noBorder);
            QVERIFY(postVh->geometry.height >= 180 + tbH);
            QImage hideTbImg;
            QVERIFY(renderer.captureOutput(comp, oid, hideTbImg));
            QVERIFY(!hideTbImg.isNull());
            // Bottom border must sit at postVh->geometry.y + 180 - 2 (hugging committed 180px height), NOT at expanded
            // vh->geometry bottom.
            const int bottomBorderY = postVh->geometry.y + 180 - 2;
            const QRgb bottomBorderPx = hideTbImg.pixel(200, bottomBorderY);
            QVERIFY2(
                qRed(bottomBorderPx) >= 190 && qBlue(bottomBorderPx) >= 160 && qGreen(bottomBorderPx) <= 130,
                qPrintable(
                    QStringLiteral("Expected bottom border hugging committed 180px surface at y=%1, got RGB=(%2,%3,%4)")
                        .arg(bottomBorderY)
                        .arg(qRed(bottomBorderPx))
                        .arg(qGreen(bottomBorderPx))
                        .arg(qBlue(bottomBorderPx))));
            const int belowSurfaceY = postVh->geometry.y + postVh->geometry.height - 2;
            const QRgb belowSurfacePx = hideTbImg.pixel(200, belowSurfaceY);
            QVERIFY2(qRed(belowSurfacePx) <= 80,
                     qPrintable(QStringLiteral("Expected no stale border at titlebar-expanded y=%1, got RGB=(%2,%3,%4)")
                                    .arg(belowSurfaceY)
                                    .arg(qRed(belowSurfacePx))
                                    .arg(qGreen(belowSurfacePx))
                                    .arg(qBlue(belowSurfacePx))));
        }

        // ExcludeDecorations strips surface decorations while keeping SetOpacity and animations intact.
        PhosphorRules::Rule exclDec =
            makeAppRule(QStringLiteral("NoDeco"), 150, QStringLiteral("deco.app"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::ExcludeDecorations), {}}});
        PhosphorRules::Rule opRule =
            makeAppRule(QStringLiteral("OpacityKeep"), 80, QStringLiteral("deco.app"),
                        {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                   QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.75}}}});
        QVERIFY(placement.runtime()->ruleService()->setAllRules(serializeRules({exclDec, borderRule, opRule})));
        QCoreApplication::processEvents();

        QVERIFY(comp.isViewDecorationsExcluded(vid));
        QVERIFY(!comp.isViewAnimationsExcluded(vid));
        QVERIFY(std::abs(comp.viewOpacity(vid) - 0.75f) < 1e-4f);

        const std::uint64_t chainsExcludedBefore = surf->augmentedChainCount();
        QVERIFY(renderer.renderFrame(comp, 116, /*forceRenderAll=*/true));
        if (gpu.rhi()) {
            gpu.rhi()->finish();
        }
        QCOMPARE(surf->augmentedChainCount(), chainsExcludedBefore);

        win.destroy();
        client.pump(comp);
    }

    void testWindowTagRulesAndIpc()
    {
#ifndef PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG
        QSKIP("wayland-protocols does not provide xdg-toplevel-tag-v1");
#else
        OutputSpec spec{};
        spec.name = "HEADLESS-1";
        spec.width = 1280;
        spec.height = 720;
        auto backend = std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec});
        Compositor comp;
        QVERIFY(comp.init(std::move(backend)));
        auto compGuard = qScopeGuard([&comp]() {
            comp.shutdown();
        });
        comp.setDecorationMode(DecorationMode::ServerSide);

        PlacementControllerOptions opts;
        opts.enableInProcessOverlays = false;
        opts.enableEffectsRuntime = false;
        opts.discoverSystemEffectPacks = false;
        PlacementController placement(&comp, opts);
        QVERIFY(placement.start());
        auto placementGuard = qScopeGuard([&placement]() {
            placement.stop();
        });

        PhosphorIpc::IpcRouter router;
        WindowsIpcTarget windowsIpc(&comp, &placement, &router);
        WorkspacesIpcTarget workspacesIpc(&comp, &placement, &router);
        QVERIFY(router.registerTarget(QStringLiteral("windows"), &windowsIpc));
        QVERIFY(router.registerTarget(QStringLiteral("workspaces"), &workspacesIpc));

        auto makeTagRule = [](const QString& name, int priority, const QString& tag,
                              QList<PhosphorRules::RuleAction> actions) {
            PhosphorRules::Rule r;
            r.id = QUuid::createUuid();
            r.name = name;
            r.enabled = true;
            r.priority = priority;
            r.match = PhosphorRules::MatchExpression::makeLeaf(PhosphorRules::Field::WindowTag,
                                                               PhosphorRules::Operator::Equals, tag);
            r.actions = std::move(actions);
            return r;
        };

        const PhosphorRules::Rule editorRule =
            makeTagRule(QStringLiteral("RegionEditorTag"), 100, QStringLiteral("region-editor"),
                        {
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.6}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::ScrollFactor),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 2.5}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetHideTitleBar),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                        });
        const PhosphorRules::Rule settingsRule =
            makeTagRule(QStringLiteral("SettingsTag"), 90, QStringLiteral("settings"),
                        {
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.8}}},
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::OpenFullscreen),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, true}}},
                        });
        const PhosphorRules::Rule untaggedRule =
            makeTagRule(QStringLiteral("UntaggedWindow"), 80, QString(),
                        {
                            PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.9}}},
                        });
        QVERIFY(
            placement.runtime()->ruleService()->setAllRules(serializeRules({editorRule, settingsRule, untaggedRule})));
        QCoreApplication::processEvents();

        Stage7WaylandClient client;
        QVERIFY(client.connect(comp.display().socketName(), comp));
        QVERIFY(client.toplevelTagManager != nullptr);

        auto findWindowInList = [](const QVariantList& list, const QString& stableId) -> QVariantMap {
            for (const QVariant& item : list) {
                const QVariantMap map = item.toMap();
                if (map.value(QStringLiteral("stableId")).toString() == stableId) {
                    return map;
                }
            }
            return {};
        };

        // 1. Initial map with pre-set xdg_toplevel tag matches Field::WindowTag (including initial-open actions).
        MappedTestWindow winSettings;
        QVERIFY(winSettings.map(client, comp, "org.phosphor.app", "App Settings", 320, 240, 0xFF00AAFFu, "settings",
                                "Application Settings"));
        QCOMPARE(comp.views().size(), std::size_t{1});
        const ViewId vidSettings = comp.views().ids().front();
        const QString stableSettings = QString::fromStdString(comp.views().cold(vidSettings)->stableId);

        QVERIFY(std::abs(comp.viewOpacity(vidSettings) - 0.8f) < 1e-4f);
        QVERIFY(comp.isViewFullscreen(vidSettings));

        auto regMeta = placement.runtime()->windowRegistry()->metadata(stableSettings);
        QVERIFY(regMeta.has_value());
        QCOMPARE(regMeta->windowTag, std::optional<QString>(QStringLiteral("settings")));

        {
            const QVariantList winList = router.invoke(QStringLiteral("windows"), QStringLiteral("list"), {}).toList();
            const QVariantMap w = findWindowInList(winList, stableSettings);
            QVERIFY(!w.isEmpty());
            QCOMPARE(w.value(QStringLiteral("windowTag")).toString(), QStringLiteral("settings"));
            QCOMPARE(w.value(QStringLiteral("windowDescription")).toString(), QStringLiteral("Application Settings"));

            const QVariantMap snap =
                router.invoke(QStringLiteral("workspaces"), QStringLiteral("liveSnapshot"), {}).toMap();
            const QVariantMap sw = findWindowInList(snap.value(QStringLiteral("windows")).toList(), stableSettings);
            QVERIFY(!sw.isEmpty());
            QCOMPARE(sw.value(QStringLiteral("windowTag")).toString(), QStringLiteral("settings"));
            QCOMPARE(sw.value(QStringLiteral("windowDescription")).toString(), QStringLiteral("Application Settings"));
        }

        // 2. Untagged window maps with engaged empty windowTag (matching untaggedRule),
        // then dynamically matches editorRule when tag changes.
        MappedTestWindow winMain;
        QVERIFY(winMain.map(client, comp, "org.phosphor.app", "Main Window", 320, 240, 0xFF33CC44u));
        QCOMPARE(comp.views().size(), std::size_t{2});
        ViewId vidMain;
        for (const ViewId vid : comp.views().ids()) {
            if (vid != vidSettings) {
                vidMain = vid;
                break;
            }
        }
        QVERIFY(vidMain.isValid());
        const QString stableMain = QString::fromStdString(comp.views().cold(vidMain)->stableId);
        comp.setViewServerDecorations(vidMain, true);
        client.pump(comp);

        QVERIFY(std::abs(comp.viewOpacity(vidMain) - 0.9f) < 1e-4f);
        QVERIFY(std::abs(comp.viewScrollFactor(vidMain) - 1.0f) < 1e-4f);
        QVERIFY(!comp.views().hot(vidMain)->noBorder);

        regMeta = placement.runtime()->windowRegistry()->metadata(stableMain);
        QVERIFY(regMeta.has_value());
        QCOMPARE(regMeta->windowTag, std::optional<QString>(QString()));

        QSignalSpy metaSpy(&windowsIpc, &WindowsIpcTarget::windowMetadataChanged);
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(client.toplevelTagManager, winMain.toplevel, "region-editor");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(client.toplevelTagManager, winMain.toplevel,
                                                             "Region Editor");
        client.pump(comp);

        QVERIFY(std::abs(comp.viewOpacity(vidMain) - 0.6f) < 1e-4f);
        QVERIFY(std::abs(comp.viewScrollFactor(vidMain) - 2.5f) < 1e-4f);
        QVERIFY(comp.views().hot(vidMain)->noBorder);

        regMeta = placement.runtime()->windowRegistry()->metadata(stableMain);
        QVERIFY(regMeta.has_value());
        QCOMPARE(regMeta->windowTag, std::optional<QString>(QStringLiteral("region-editor")));

        QVERIFY(metaSpy.count() >= 2);
        const QVariantMap lastMetaEvent = metaSpy.last().at(0).toMap();
        QCOMPARE(lastMetaEvent.value(QStringLiteral("stableId")).toString(), stableMain);
        QCOMPARE(lastMetaEvent.value(QStringLiteral("windowTag")).toString(), QStringLiteral("region-editor"));
        QCOMPARE(lastMetaEvent.value(QStringLiteral("windowDescription")).toString(), QStringLiteral("Region Editor"));

        {
            const QVariantList winList = router.invoke(QStringLiteral("windows"), QStringLiteral("list"), {}).toList();
            const QVariantMap w = findWindowInList(winList, stableMain);
            QVERIFY(!w.isEmpty());
            QCOMPARE(w.value(QStringLiteral("windowTag")).toString(), QStringLiteral("region-editor"));
            QCOMPARE(w.value(QStringLiteral("windowDescription")).toString(), QStringLiteral("Region Editor"));

            const QVariantMap snap =
                router.invoke(QStringLiteral("workspaces"), QStringLiteral("liveSnapshot"), {}).toMap();
            const QVariantMap sw = findWindowInList(snap.value(QStringLiteral("windows")).toList(), stableMain);
            QVERIFY(!sw.isEmpty());
            QCOMPARE(sw.value(QStringLiteral("windowTag")).toString(), QStringLiteral("region-editor"));
            QCOMPARE(sw.value(QStringLiteral("windowDescription")).toString(), QStringLiteral("Region Editor"));
        }

        // 3. Clearing tag with empty string re-evaluates rules and clears IPC metadata.
        metaSpy.clear();
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(client.toplevelTagManager, winMain.toplevel, "");
        xdg_toplevel_tag_manager_v1_set_toplevel_description(client.toplevelTagManager, winMain.toplevel, "");
        client.pump(comp);

        QVERIFY(std::abs(comp.viewOpacity(vidMain) - 0.9f) < 1e-4f);
        QVERIFY(std::abs(comp.viewScrollFactor(vidMain) - 1.0f) < 1e-4f);
        QVERIFY(!comp.views().hot(vidMain)->noBorder);

        regMeta = placement.runtime()->windowRegistry()->metadata(stableMain);
        QVERIFY(regMeta.has_value());
        QCOMPARE(regMeta->windowTag, std::optional<QString>(QString()));

        QVERIFY(metaSpy.count() >= 2);
        const QVariantMap clearedMetaEvent = metaSpy.last().at(0).toMap();
        QCOMPARE(clearedMetaEvent.value(QStringLiteral("stableId")).toString(), stableMain);
        QCOMPARE(clearedMetaEvent.value(QStringLiteral("windowTag")).toString(), QString());
        QCOMPARE(clearedMetaEvent.value(QStringLiteral("windowDescription")).toString(), QString());

        {
            const QVariantList winList = router.invoke(QStringLiteral("windows"), QStringLiteral("list"), {}).toList();
            const QVariantMap w = findWindowInList(winList, stableMain);
            QVERIFY(!w.isEmpty());
            QCOMPARE(w.value(QStringLiteral("windowTag")).toString(), QString());
            QCOMPARE(w.value(QStringLiteral("windowDescription")).toString(), QString());

            const QVariantMap snap =
                router.invoke(QStringLiteral("workspaces"), QStringLiteral("liveSnapshot"), {}).toMap();
            const QVariantMap sw = findWindowInList(snap.value(QStringLiteral("windows")).toList(), stableMain);
            QVERIFY(!sw.isEmpty());
            QCOMPARE(sw.value(QStringLiteral("windowTag")).toString(), QString());
            QCOMPARE(sw.value(QStringLiteral("windowDescription")).toString(), QString());
        }

        winMain.destroy();
        winSettings.destroy();
        client.pump(comp);
#endif
    }

private:
    std::unique_ptr<QTemporaryDir> m_runtimeDir;
    std::unique_ptr<QTemporaryDir> m_configDir;
    std::unique_ptr<QTemporaryDir> m_dataDir;
    QByteArray m_prevRuntimeDir;
    QByteArray m_prevConfigHome;
    QByteArray m_prevConfigDirs;
    QByteArray m_prevDataHome;
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    TestPhase12RulesAndFacetSync tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase12_rules_and_facet_sync.moc"
