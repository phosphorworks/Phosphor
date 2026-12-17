// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <config/ProjectSessionStore.h>
#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <ipc/SessionIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <ipc/WorkspacesIpcTarget.h>
#include <placement/PlacementController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
#include "ext-workspace-v1-client-protocol.h"
#endif

#include <wayland-client.h>

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <algorithm>
#include <array>
#include <memory>
#include <poll.h>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
    {
        if (!m_dir.isValid()) {
            return;
        }
        const QString root = m_dir.path();
        const QString runtimePath = root + QStringLiteral("/runtime");
        const QString homePath = root + QStringLiteral("/home");
        const QString configPath = root + QStringLiteral("/config");
        const QString cachePath = root + QStringLiteral("/cache");
        const QString dataPath = root + QStringLiteral("/data");
        const QString statePath = root + QStringLiteral("/state");
        QDir().mkpath(runtimePath);
        QDir().mkpath(homePath);
        QDir().mkpath(configPath);
        QDir().mkpath(cachePath);
        QDir().mkpath(dataPath);
        QDir().mkpath(statePath);
        (void)QFile::setPermissions(runtimePath,
                                    QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        setEnv("XDG_RUNTIME_DIR", runtimePath.toUtf8());
        setEnv("HOME", homePath.toUtf8());
        setEnv("XDG_CONFIG_HOME", configPath.toUtf8());
        setEnv("XDG_CACHE_HOME", cachePath.toUtf8());
        setEnv("XDG_DATA_HOME", dataPath.toUtf8());
        setEnv("XDG_STATE_HOME", statePath.toUtf8());
        unsetEnv("DBUS_SESSION_BUS_ADDRESS");
    }

    ~ScopedRuntimeDir()
    {
        for (auto it = m_saved.rbegin(); it != m_saved.rend(); ++it) {
            if (it->hadOld) {
                qputenv(it->key.constData(), it->oldVal);
            } else {
                qunsetenv(it->key.constData());
            }
        }
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_dir.isValid();
    }

private:
    struct SavedEnv
    {
        QByteArray key;
        bool hadOld = false;
        QByteArray oldVal;
    };

    void saveEnv(const char* key)
    {
        m_saved.push_back(SavedEnv{QByteArray(key), qEnvironmentVariableIsSet(key), qgetenv(key)});
    }

    void setEnv(const char* key, const QByteArray& val)
    {
        saveEnv(key);
        qputenv(key, val);
    }

    void unsetEnv(const char* key)
    {
        saveEnv(key);
        qunsetenv(key);
    }

    QTemporaryDir m_dir;
    std::vector<SavedEnv> m_saved;
};

ViewId createMappedTestView(Compositor& comp, OutputId outputId, WorkspaceId wsId, const RectI& geom,
                            std::string_view title)
{
    const SurfaceId surfId = comp.createSurface(nullptr);
    if (!surfId.isValid()) {
        return {};
    }
    const XdgSurfaceId xdgSurf = comp.createXdgSurface(surfId, nullptr);
    const XdgToplevelId toplevel = comp.createXdgToplevel(xdgSurf, nullptr);
    const XdgToplevelHot* const tl = comp.xdgToplevels().hot(toplevel);
    if (!tl || !tl->view.isValid()) {
        return {};
    }
    const ViewId vid = tl->view;
    if (ViewHot* const vh = comp.views().hot(vid)) {
        vh->output = outputId;
        vh->workspace = wsId;
        vh->geometry = geom;
        vh->mapped = true;
        comp.scene().setGeometry(vh->viewRootNode, geom);
    }
    if (ViewCold* const vc = comp.views().cold(vid)) {
        vc->title = std::string(title);
        vc->appId = "org.phosphor.test";
    }
    if (SurfaceHot* const sh = comp.surfaces().hot(surfId)) {
        sh->committed.mapped = true;
        sh->committed.isSinglePixel = true;
        sh->committed.singlePixelRgba = {0.2f, 0.5f, 0.9f, 1.0f};
        sh->committed.surfaceWidth = geom.width;
        sh->committed.surfaceHeight = geom.height;
        sh->committed.bufferWidth = geom.width;
        sh->committed.bufferHeight = geom.height;
        sh->committed.primaryOutput = outputId;
        comp.scene().setGeometry(sh->containerNode, RectI{0, 0, geom.width, geom.height});
        comp.scene().setGeometry(sh->contentNode, RectI{0, 0, geom.width, geom.height});
        comp.scene().setEnabled(sh->containerNode, true);
        comp.scene().setEnabled(sh->contentNode, true);
    }
    if (const ViewHot* const vh = comp.views().hot(vid)) {
        comp.scene().setEnabled(vh->viewRootNode, comp.isViewVisibleOnActiveWorkspace(vid));
    }
    return vid;
}

#ifdef PHOSPHOR_HAVE_EXT_WORKSPACE
void pumpWayland(Compositor& comp, wl_display* clientDpy, int rounds = 6)
{
    for (int i = 0; i < rounds; ++i) {
        wl_display_flush(clientDpy);
        comp.display().dispatchPending(5);
        wl_display_dispatch_pending(clientDpy);
        if (wl_display_prepare_read(clientDpy) == 0) {
            pollfd pfd{};
            pfd.fd = wl_display_get_fd(clientDpy);
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 5) > 0) {
                wl_display_read_events(clientDpy);
            } else {
                wl_display_cancel_read(clientDpy);
            }
            wl_display_dispatch_pending(clientDpy);
        }
    }
}
#endif

} // namespace

class TestPhase14Workspaces : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void perOutputIndependentWorkspacesAndHotplugMigration();
    void extWorkspacePerOutputGroupsAssignAnd2DCoordinates();
    void stickyAndMultiWorkspacePinningVisibilityAndStreams();
    void grid2DNavigationSlideConfigAndIpc();
    void mixedPerWorkspaceLayoutModesAndBinds();
    void universalWindowGroupsDragMergeAndTearOff();
    void multiTagViewsGlobalPerOutputAndIpc();
    void atomicNamedProjectSessionsAndMonitorProfileScaling();
};

void TestPhase14Workspaces::perOutputIndependentWorkspacesAndHotplugMigration()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
        OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const auto outputIds = comp.outputs().ids();
    QCOMPARE(outputIds.size(), std::size_t{2});
    const OutputId dp1 = outputIds[0];
    const OutputId dp2 = outputIds[1];

    // Place a view on DP-2 before entering PerOutput mode to verify automatic remapping.
    const ViewId preModeView =
        createMappedTestView(comp, dp2, comp.activeWorkspace(), RectI{2040, 120, 480, 360}, "DP2-PreMode");
    QVERIFY(preModeView.isValid());

    // Enter PerOutput mode so each output receives its own active workspace.
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
    QCOMPARE(comp.workspaceSwitchMode(), WorkspaceSwitchMode::PerOutput);

    const WorkspaceId dp1Ws1 = comp.activeWorkspaceForOutput(dp1);
    const WorkspaceId dp2Ws1 = comp.activeWorkspaceForOutput(dp2);
    QVERIFY(dp1Ws1.isValid());
    QVERIFY(dp2Ws1.isValid());
    QVERIFY(dp1Ws1 != dp2Ws1);
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(preModeView));
    const ViewHot* const preModeHot = comp.views().hot(preModeView);
    QVERIFY(preModeHot != nullptr);
    QCOMPARE(preModeHot->workspace, dp2Ws1);

    // Create a second workspace on DP-1.
    const WorkspaceId dp1Ws2 = comp.createWorkspace("DP1-Code", dp1);
    QVERIFY(dp1Ws2.isValid());
    QCOMPARE(comp.workspacesForOutput(dp1).size(), std::size_t{2});
    QCOMPARE(comp.workspacesForOutput(dp2).size(), std::size_t{1});

    // Reject removal of the last remaining workspace on DP-2.
    QVERIFY(!comp.removeWorkspace(dp2Ws1));

    // Place one view on DP-1 ws1 and verify both monitors show their own active windows.
    const ViewId v1 = createMappedTestView(comp, dp1, dp1Ws1, RectI{100, 100, 500, 400}, "DP1-Win1");
    QVERIFY(v1.isValid());
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(preModeView));

    // Verify PhosphorHost reports per-output active desktops accurately.
    PhosphorHost host(&comp);
    const WorkspaceCold* const dp1Ws1Cold = comp.workspaces().cold(dp1Ws1);
    const WorkspaceCold* const dp2Ws1Cold = comp.workspaces().cold(dp2Ws1);
    QVERIFY(dp1Ws1Cold != nullptr && dp2Ws1Cold != nullptr);
    QCOMPARE(host.currentDesktop(PhosphorCompositor::OutputId{dp1.raw}), QString::fromStdString(dp1Ws1Cold->uuid));
    QCOMPARE(host.currentDesktop(PhosphorCompositor::OutputId{dp2.raw}), QString::fromStdString(dp2Ws1Cold->uuid));

    // Switch DP-1 to dp1Ws2 so v1 hides, DP-2 stays visible, and SwitchSlide scopes to DP-1.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 250;
    comp.setEffectsConfig(fx);

    QVERIFY(comp.activateWorkspace(dp1Ws2, dp1));
    QCOMPARE(comp.activeWorkspaceForOutput(dp1), dp1Ws2);
    QCOMPARE(comp.activeWorkspaceForOutput(dp2), dp2Ws1);
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(v1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(preModeView));
    QVERIFY(comp.isWorkspaceStreamActiveForOutput(dp1));
    QVERIFY(!comp.isWorkspaceStreamActiveForOutput(dp2));

    // Reject cross-output pin in PerOutput mode.
    QVERIFY(!comp.pinViewToWorkspace(preModeView, dp1Ws2));

    // Moving a view to a workspace on another output relocates its geometry onto that output.
    QVERIFY(comp.moveViewToWorkspace(v1, dp2Ws1));
    const ViewHot* const v1Moved = comp.views().hot(v1);
    QVERIFY(v1Moved != nullptr);
    QCOMPARE(v1Moved->output, dp2);
    QVERIFY(v1Moved->geometry.x >= 1920);
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v1));
    // Move v1 back onto dp1Ws2 so DP-1 has a visible focus fallback before removing DP-2.
    QVERIFY(comp.moveViewToWorkspace(v1, dp1Ws2));
    QCOMPARE(comp.views().hot(v1)->output, dp1);

    // Moving a sticky view to another output and unsticking keeps it on the target output's active workspace.
    const ViewId stickyMoved = createMappedTestView(comp, dp1, dp1Ws2, RectI{80, 80, 220, 160}, "StickyMoved");
    QVERIFY(stickyMoved.isValid());
    QVERIFY(comp.setViewSticky(stickyMoved, true));
    QVERIFY(comp.moveViewToOutput(stickyMoved, dp2));
    QCOMPARE(comp.views().hot(stickyMoved)->output, dp2);
    QVERIFY(comp.setViewSticky(stickyMoved, false));
    QCOMPARE(comp.views().hot(stickyMoved)->workspace, dp2Ws1);
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(stickyMoved));

    // Reassigning a workspace strips it from pinnedWorkspaces of views remaining on the old output.
    const WorkspaceId dp1Extra = comp.createWorkspace("DP1-MoveOut", dp1);
    QVERIFY(dp1Extra.isValid());
    QVERIFY(comp.pinViewToWorkspace(v1, dp1Extra));
    QVERIFY(comp.isViewOnWorkspace(v1, dp1Extra));
    QVERIFY(comp.assignWorkspaceToOutput(dp1Extra, dp2));
    QVERIFY(!comp.isViewOnWorkspace(v1, dp1Extra));
    QVERIFY(comp.removeWorkspace(dp1Extra));

    // Hotplug HDMI-1 and verify automatic workspace creation.
    const OutputId hdmi = comp.addOutput(OutputSpec{"HDMI-1", 1280, 720, 60000, 3840, 0, 1.0});
    QVERIFY(hdmi.isValid());
    const WorkspaceId hdmiWs = comp.activeWorkspaceForOutput(hdmi);
    QVERIFY(hdmiWs.isValid());
    QVERIFY(hdmiWs != dp1Ws2 && hdmiWs != dp2Ws1);
    QCOMPARE(comp.workspacesForOutput(hdmi).size(), std::size_t{1});

    // Start a SwitchSlide on DP-2 and focus preModeView before removing DP-2.
    const WorkspaceId dp2Ws2 = comp.createWorkspace("DP2-Extra", dp2);
    QVERIFY(dp2Ws2.isValid());
    QVERIFY(comp.activateWorkspace(dp2Ws2, dp2));
    QVERIFY(comp.activateWorkspace(dp2Ws1, dp2));
    QVERIFY(comp.isWorkspaceStreamActiveForOutput(dp2));
    comp.focusView(preModeView);
    QCOMPARE(comp.activeView(), preModeView);

    // Hotplug-remove DP-2 so its slide cancels, workspaces migrate inactive, and focus moves off hidden preModeView.
    QVERIFY(comp.removeOutput(dp2));
    QVERIFY(comp.workspaceStream().mode != WorkspaceStreamMode::SwitchSlide);
    QVERIFY(comp.workspaces().alive(dp2Ws1));
    const WorkspaceHot* const migratedHot = comp.workspaces().hot(dp2Ws1);
    QVERIFY(migratedHot != nullptr);
    QVERIFY(migratedHot->output.isValid());
    QVERIFY(migratedHot->output != dp2);
    QVERIFY(comp.outputs().alive(migratedHot->output));
    QVERIFY(!migratedHot->active);
    const ViewHot* const v2Hot = comp.views().hot(preModeView);
    QVERIFY(v2Hot != nullptr);
    QCOMPARE(v2Hot->output, migratedHot->output);
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(preModeView));
    QVERIFY(comp.activeView() != preModeView);

    // Switch back to GlobalSync so all remaining outputs share one active workspace.
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
    QCOMPARE(comp.workspaceSwitchMode(), WorkspaceSwitchMode::GlobalSync);
    QCOMPARE(comp.activeWorkspaceForOutput(dp1), comp.activeWorkspaceForOutput(hdmi));
}

void TestPhase14Workspaces::extWorkspacePerOutputGroupsAssignAnd2DCoordinates()
{
#ifndef PHOSPHOR_HAVE_EXT_WORKSPACE
    QSKIP("ext-workspace-v1 not available in system wayland-protocols");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
        OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const auto outputIds = comp.outputs().ids();
    QCOMPARE(outputIds.size(), std::size_t{2});
    const OutputId dp1 = outputIds[0];
    const OutputId dp2 = outputIds[1];

    // Configure PerOutput mode with a 2x2 grid on DP-1 (4 workspaces) and 1 workspace on DP-2.
    comp.setWorkspaceGridConfig(WorkspaceGridConfig{WorkspaceSwitchMode::PerOutput, 2, 2});
    (void)comp.createWorkspace("DP1-W2", dp1);
    (void)comp.createWorkspace("DP1-W3", dp1);
    (void)comp.createWorkspace("DP1-W4", dp1);

    wl_display* const clientDpy = wl_display_connect(comp.display().socketName().c_str());
    QVERIFY(clientDpy != nullptr);
    const auto dpyGuard = qScopeGuard([&]() {
        wl_display_disconnect(clientDpy);
    });

    struct GroupInfo
    {
        ext_workspace_group_handle_v1* handle = nullptr;
        std::vector<wl_output*> outputs;
        std::vector<ext_workspace_handle_v1*> workspaces;
        bool removed = false;
    };
    struct WsInfo
    {
        ext_workspace_handle_v1* handle = nullptr;
        std::string id;
        std::string name;
        std::vector<std::uint32_t> coords;
        std::uint32_t state = 0;
        std::uint32_t caps = 0;
        bool removed = false;
    };
    struct ClientTrack
    {
        ext_workspace_manager_v1* mgr = nullptr;
        ext_workspace_manager_v1* mgr2 = nullptr;
        std::vector<wl_output*> outputs;
        std::vector<std::unique_ptr<GroupInfo>> groups;
        std::vector<std::unique_ptr<WsInfo>> workspaces;
        std::vector<std::unique_ptr<GroupInfo>> groups2;
        std::vector<std::unique_ptr<WsInfo>> workspaces2;
        int doneCount = 0;
        int doneCount2 = 0;
    } ct;

    static const ext_workspace_group_handle_v1_listener kGroupL = {
        .capabilities = [](void*, ext_workspace_group_handle_v1*, std::uint32_t) { },
        .output_enter =
            [](void* d, ext_workspace_group_handle_v1*, wl_output* out) {
                static_cast<GroupInfo*>(d)->outputs.push_back(out);
            },
        .output_leave =
            [](void* d, ext_workspace_group_handle_v1*, wl_output* out) {
                auto& v = static_cast<GroupInfo*>(d)->outputs;
                v.erase(std::remove(v.begin(), v.end(), out), v.end());
            },
        .workspace_enter =
            [](void* d, ext_workspace_group_handle_v1*, ext_workspace_handle_v1* ws) {
                static_cast<GroupInfo*>(d)->workspaces.push_back(ws);
            },
        .workspace_leave =
            [](void* d, ext_workspace_group_handle_v1*, ext_workspace_handle_v1* ws) {
                auto& v = static_cast<GroupInfo*>(d)->workspaces;
                v.erase(std::remove(v.begin(), v.end(), ws), v.end());
            },
        .removed =
            [](void* d, ext_workspace_group_handle_v1*) {
                static_cast<GroupInfo*>(d)->removed = true;
            },
    };
    static const ext_workspace_handle_v1_listener kWsL = {
        .id =
            [](void* d, ext_workspace_handle_v1*, const char* id) {
                static_cast<WsInfo*>(d)->id = id ? id : "";
            },
        .name =
            [](void* d, ext_workspace_handle_v1*, const char* name) {
                static_cast<WsInfo*>(d)->name = name ? name : "";
            },
        .coordinates =
            [](void* d, ext_workspace_handle_v1*, wl_array* coords) {
                auto& out = static_cast<WsInfo*>(d)->coords;
                out.clear();
                const auto* p = static_cast<const std::uint32_t*>(coords->data);
                const std::size_t n = coords->size / sizeof(std::uint32_t);
                out.assign(p, p + n);
            },
        .state =
            [](void* d, ext_workspace_handle_v1*, std::uint32_t st) {
                static_cast<WsInfo*>(d)->state = st;
            },
        .capabilities =
            [](void* d, ext_workspace_handle_v1*, std::uint32_t caps) {
                static_cast<WsInfo*>(d)->caps = caps;
            },
        .removed =
            [](void* d, ext_workspace_handle_v1*) {
                static_cast<WsInfo*>(d)->removed = true;
            },
    };
    static const ext_workspace_manager_v1_listener kMgrL = {
        .workspace_group =
            [](void* d, ext_workspace_manager_v1*, ext_workspace_group_handle_v1* g) {
                auto* t = static_cast<ClientTrack*>(d);
                auto info = std::make_unique<GroupInfo>();
                info->handle = g;
                ext_workspace_group_handle_v1_add_listener(g, &kGroupL, info.get());
                t->groups.push_back(std::move(info));
            },
        .workspace =
            [](void* d, ext_workspace_manager_v1*, ext_workspace_handle_v1* w) {
                auto* t = static_cast<ClientTrack*>(d);
                auto info = std::make_unique<WsInfo>();
                info->handle = w;
                ext_workspace_handle_v1_add_listener(w, &kWsL, info.get());
                t->workspaces.push_back(std::move(info));
            },
        .done =
            [](void* d, ext_workspace_manager_v1*) {
                ++static_cast<ClientTrack*>(d)->doneCount;
            },
        .finished = [](void*, ext_workspace_manager_v1*) { },
    };
    static const ext_workspace_manager_v1_listener kMgr2L = {
        .workspace_group =
            [](void* d, ext_workspace_manager_v1*, ext_workspace_group_handle_v1* g) {
                auto* t = static_cast<ClientTrack*>(d);
                auto info = std::make_unique<GroupInfo>();
                info->handle = g;
                ext_workspace_group_handle_v1_add_listener(g, &kGroupL, info.get());
                t->groups2.push_back(std::move(info));
            },
        .workspace =
            [](void* d, ext_workspace_manager_v1*, ext_workspace_handle_v1* w) {
                auto* t = static_cast<ClientTrack*>(d);
                auto info = std::make_unique<WsInfo>();
                info->handle = w;
                ext_workspace_handle_v1_add_listener(w, &kWsL, info.get());
                t->workspaces2.push_back(std::move(info));
            },
        .done =
            [](void* d, ext_workspace_manager_v1*) {
                ++static_cast<ClientTrack*>(d)->doneCount2;
            },
        .finished = [](void*, ext_workspace_manager_v1*) { },
    };

    wl_registry* const reg = wl_display_get_registry(clientDpy);
    static const wl_registry_listener kRegL = {
        .global =
            [](void* d, wl_registry* r, std::uint32_t name, const char* iface, std::uint32_t) {
                auto* t = static_cast<ClientTrack*>(d);
                if (std::string_view(iface) == wl_output_interface.name) {
                    auto* out = static_cast<wl_output*>(wl_registry_bind(r, name, &wl_output_interface, 1));
                    t->outputs.push_back(out);
                } else if (std::string_view(iface) == ext_workspace_manager_v1_interface.name) {
                    t->mgr = static_cast<ext_workspace_manager_v1*>(
                        wl_registry_bind(r, name, &ext_workspace_manager_v1_interface, 1));
                    ext_workspace_manager_v1_add_listener(t->mgr, &kMgrL, t);
                    t->mgr2 = static_cast<ext_workspace_manager_v1*>(
                        wl_registry_bind(r, name, &ext_workspace_manager_v1_interface, 1));
                    ext_workspace_manager_v1_add_listener(t->mgr2, &kMgr2L, t);
                }
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };
    wl_registry_add_listener(reg, &kRegL, &ct);
    const auto clientGuard = qScopeGuard([&]() {
        for (auto& w : ct.workspaces) {
            if (w && w->handle) {
                ext_workspace_handle_v1_destroy(w->handle);
            }
        }
        for (auto& g : ct.groups) {
            if (g && g->handle) {
                ext_workspace_group_handle_v1_destroy(g->handle);
            }
        }
        for (auto& w : ct.workspaces2) {
            if (w && w->handle) {
                ext_workspace_handle_v1_destroy(w->handle);
            }
        }
        for (auto& g : ct.groups2) {
            if (g && g->handle) {
                ext_workspace_group_handle_v1_destroy(g->handle);
            }
        }
        if (ct.mgr) {
            ext_workspace_manager_v1_destroy(ct.mgr);
        }
        if (ct.mgr2) {
            ext_workspace_manager_v1_destroy(ct.mgr2);
        }
        for (wl_output* o : ct.outputs) {
            wl_output_destroy(o);
        }
        wl_registry_destroy(reg);
    });

    pumpWayland(comp, clientDpy);
    QVERIFY(ct.mgr != nullptr);
    QVERIFY(ct.mgr2 != nullptr);
    QVERIFY(ct.doneCount > 0);
    QCOMPARE(ct.groups.size(), std::size_t{2});
    QCOMPARE(ct.workspaces.size(), std::size_t{5});

    // Verify each group holds one output and the expected workspace counts.
    std::size_t fourCount = 0;
    std::size_t oneCount = 0;
    GroupInfo* singleWsGroup = nullptr;
    GroupInfo* multiWsGroup = nullptr;
    for (auto& g : ct.groups) {
        QCOMPARE(g->outputs.size(), std::size_t{1});
        if (g->workspaces.size() == 4) {
            ++fourCount;
            multiWsGroup = g.get();
        } else if (g->workspaces.size() == 1) {
            ++oneCount;
            singleWsGroup = g.get();
        }
    }
    QCOMPARE(fourCount, std::size_t{1});
    QCOMPARE(oneCount, std::size_t{1});
    QVERIFY(singleWsGroup != nullptr);
    QVERIFY(multiWsGroup != nullptr);

    // Verify simultaneous ACTIVE state (one per output group), REMOVE caps, and 2D coordinates.
    int activeCount = 0;
    bool saw00 = false;
    bool saw10 = false;
    bool saw01 = false;
    bool saw11 = false;
    ext_workspace_handle_v1* dp1W4Handle = nullptr;
    for (const auto& w : ct.workspaces) {
        QCOMPARE(w->coords.size(), std::size_t{2});
        QVERIFY((w->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ASSIGN) != 0);
        if ((w->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0) {
            ++activeCount;
        }
        const bool inMulti = std::find(multiWsGroup->workspaces.begin(), multiWsGroup->workspaces.end(), w->handle)
            != multiWsGroup->workspaces.end();
        if (inMulti) {
            QVERIFY((w->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE) != 0);
            if (w->coords[0] == 0 && w->coords[1] == 0) {
                saw00 = true;
            } else if (w->coords[0] == 1 && w->coords[1] == 0) {
                saw10 = true;
            } else if (w->coords[0] == 0 && w->coords[1] == 1) {
                saw01 = true;
            } else if (w->coords[0] == 1 && w->coords[1] == 1) {
                saw11 = true;
            }
        } else {
            QVERIFY((w->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE) == 0);
        }
        if (w->name == "DP1-W4") {
            dp1W4Handle = w->handle;
            QCOMPARE(w->coords[0], std::uint32_t{1});
            QCOMPARE(w->coords[1], std::uint32_t{1});
        }
    }
    QCOMPARE(activeCount, 2);
    QVERIFY(saw00 && saw10 && saw01 && saw11);
    QVERIFY(dp1W4Handle != nullptr);

    // Stop manager 2 and verify wsAssign on manager 1 rejects DP-2's group handle belonging to manager 2.
    QCOMPARE(ct.groups2.size(), std::size_t{2});
    ext_workspace_group_handle_v1* foreignGroup = nullptr;
    for (const auto& g : ct.groups2) {
        if (g && g->workspaces.size() == 1) {
            foreignGroup = g->handle;
            break;
        }
    }
    QVERIFY(foreignGroup != nullptr);
    ext_workspace_manager_v1_stop(ct.mgr2);
    pumpWayland(comp, clientDpy);
    ext_workspace_handle_v1_assign(dp1W4Handle, foreignGroup);
    ext_workspace_manager_v1_commit(ct.mgr);
    pumpWayland(comp, clientDpy);
    QCOMPARE(comp.workspacesForOutput(dp1).size(), std::size_t{4});
    QCOMPARE(comp.workspacesForOutput(dp2).size(), std::size_t{1});

    // Create a workspace on DP-2 via ext_workspace_group_handle_v1.create_workspace.
    ext_workspace_group_handle_v1_create_workspace(singleWsGroup->handle, "DP2-Extra");
    ext_workspace_manager_v1_commit(ct.mgr);
    pumpWayland(comp, clientDpy);
    QCOMPARE(comp.workspacesForOutput(dp2).size(), std::size_t{2});
    QCOMPARE(singleWsGroup->workspaces.size(), std::size_t{2});

    // Reassign DP1-W4 from DP-1 to DP-2 and verify exact handle membership.
    ext_workspace_handle_v1_assign(dp1W4Handle, singleWsGroup->handle);
    ext_workspace_manager_v1_commit(ct.mgr);
    pumpWayland(comp, clientDpy);
    QCOMPARE(comp.workspacesForOutput(dp1).size(), std::size_t{3});
    QCOMPARE(comp.workspacesForOutput(dp2).size(), std::size_t{3});
    QVERIFY(std::find(singleWsGroup->workspaces.begin(), singleWsGroup->workspaces.end(), dp1W4Handle)
            != singleWsGroup->workspaces.end());
    QVERIFY(std::find(multiWsGroup->workspaces.begin(), multiWsGroup->workspaces.end(), dp1W4Handle)
            == multiWsGroup->workspaces.end());

    // Disable DP-2 and verify its group retires cleanly without moving workspaces into DP-1's group.
    QVERIFY(comp.setOutputEnabled(dp2, false));
    pumpWayland(comp, clientDpy);
    QVERIFY(singleWsGroup->removed);
    QVERIFY(singleWsGroup->workspaces.empty());
    QVERIFY(singleWsGroup->outputs.empty());
    QCOMPARE(multiWsGroup->workspaces.size(), std::size_t{3});

    // Re-enable DP-2 and verify a fresh group forms with DP-2's 3 workspaces.
    QVERIFY(comp.setOutputEnabled(dp2, true));
    pumpWayland(comp, clientDpy);
    GroupInfo* dp2Reborn = nullptr;
    for (auto& g : ct.groups) {
        if (!g->removed && g.get() != multiWsGroup) {
            dp2Reborn = g.get();
            break;
        }
    }
    QVERIFY(dp2Reborn != nullptr);
    QCOMPARE(dp2Reborn->outputs.size(), std::size_t{1});
    QCOMPARE(dp2Reborn->workspaces.size(), std::size_t{3});

    // Destroy DP-2's group handle from the client side and confirm DP-1's group never absorbs DP-2 workspaces.
    ext_workspace_group_handle_v1_destroy(dp2Reborn->handle);
    dp2Reborn->handle = nullptr;
    pumpWayland(comp, clientDpy);
    comp.extWorkspace().notifyWorkspacesChanged();
    pumpWayland(comp, clientDpy);
    QCOMPARE(multiWsGroup->workspaces.size(), std::size_t{3});

    // Disable and re-enable DP-2 after client-side group destruction to confirm recreation and workspace_enter.
    QVERIFY(comp.setOutputEnabled(dp2, false));
    pumpWayland(comp, clientDpy);
    QVERIFY(comp.setOutputEnabled(dp2, true));
    pumpWayland(comp, clientDpy);
    GroupInfo* dp2Third = nullptr;
    for (auto& g : ct.groups) {
        if (!g->removed && g->handle != nullptr && g.get() != multiWsGroup) {
            dp2Third = g.get();
            break;
        }
    }
    QVERIFY(dp2Third != nullptr);
    QCOMPARE(dp2Third->workspaces.size(), std::size_t{3});

    // Verify column-wrapped rows == 1 with columns == 2 emits unique 2D coordinates.
    comp.setWorkspaceGrid(1, 2);
    pumpWayland(comp, clientDpy);
    std::set<std::pair<std::uint32_t, std::uint32_t>> multiCoords;
    for (const auto& w : ct.workspaces) {
        QCOMPARE(w->coords.size(), std::size_t{2});
        if (std::find(multiWsGroup->workspaces.begin(), multiWsGroup->workspaces.end(), w->handle)
            != multiWsGroup->workspaces.end()) {
            multiCoords.insert({w->coords[0], w->coords[1]});
        }
    }
    QCOMPARE(multiCoords.size(), std::size_t{3});

    // Switch back to GlobalSync with rows == 1 and columns == 0 to verify 1D coordinates and group retirement.
    comp.setWorkspaceGridConfig(WorkspaceGridConfig{WorkspaceSwitchMode::GlobalSync, 1, 0});
    pumpWayland(comp, clientDpy);
    QVERIFY(multiWsGroup->removed);
    for (const auto& w : ct.workspaces) {
        QCOMPARE(w->coords.size(), std::size_t{1});
    }
#endif
}

void TestPhase14Workspaces::stickyAndMultiWorkspacePinningVisibilityAndStreams()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 1280, 720, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const auto outputIds = comp.outputs().ids();
    QVERIFY(!outputIds.empty());
    const OutputId outId = outputIds.front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");
    const WorkspaceId ws3 = comp.createWorkspace("WS3");
    QVERIFY(ws1.isValid() && ws2.isValid() && ws3.isValid());

    // Disable switch animations for instant visibility and hit-test verification.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const ViewId stickyView = createMappedTestView(comp, outId, ws1, RectI{40, 40, 200, 160}, "Sticky");
    const ViewId pinnedView = createMappedTestView(comp, outId, ws1, RectI{300, 40, 200, 160}, "Pinned13");
    const ViewId normalView = createMappedTestView(comp, outId, ws1, RectI{560, 40, 200, 160}, "Normal1");
    QVERIFY(stickyView.isValid() && pinnedView.isValid() && normalView.isValid());

    QVERIFY(comp.setViewSticky(stickyView, true));
    QVERIFY(comp.pinViewToWorkspace(pinnedView, ws3));
    QVERIFY(comp.pinViewToWorkspace(pinnedView, ws3));
    QCOMPARE(comp.viewWorkspaces(pinnedView).size(), std::size_t{2});

    // Verify PhosphorHost::windowSnapshot exports all pinned workspaces.
    PhosphorHost host(&comp);
    const auto snap = host.windowSnapshot(PhosphorCompositor::WindowId{pinnedView.raw});
    QVERIFY(snap.has_value());
    QCOMPARE(snap->desktops.size(), 2);

    // All three views are visible on WS1.
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(stickyView));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(pinnedView));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(normalView));

    // Only stickyView is visible and hit-testable on WS2.
    QVERIFY(comp.activateWorkspace(ws2));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(stickyView));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(pinnedView));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(normalView));

    double lx = 0.0;
    double ly = 0.0;
    ViewId hitView;
    QVERIFY(comp.surfaceAt(100.0, 100.0, lx, ly, &hitView).isValid());
    QCOMPARE(hitView, stickyView);
    hitView = {};
    QVERIFY(!comp.surfaceAt(360.0, 100.0, lx, ly, &hitView).isValid());

    // Both stickyView and pinnedView are visible and hit-testable on WS3.
    QVERIFY(comp.activateWorkspace(ws3));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(stickyView));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(pinnedView));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(normalView));
    hitView = {};
    QVERIFY(comp.surfaceAt(360.0, 100.0, lx, ly, &hitView).isValid());
    QCOMPARE(hitView, pinnedView);

    // Verify Overview emits 3 draws on ws1, 1 on ws2, and 2 on ws3.
    comp.setWorkspaceOverview(true);
    {
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(outId, arena, plan);
        QCOMPARE(plan.offscreenPasses.size(), std::size_t{3});
        QCOMPARE(plan.offscreenPasses[0].draws.size(), std::size_t{3});
        QCOMPARE(plan.offscreenPasses[1].draws.size(), std::size_t{1});
        QCOMPARE(plan.offscreenPasses[2].draws.size(), std::size_t{2});
    }
    comp.setWorkspaceOverview(false);

    // Verify Overview3D renders all three workspace passes with draw counts {1, 2, 3}.
    comp.setWorkspaceOverview3D(true);
    {
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(outId, arena, plan);
        QCOMPARE(plan.offscreenPasses.size(), std::size_t{3});
        std::vector<std::size_t> drawCounts;
        for (const auto& pass : plan.offscreenPasses) {
            drawCounts.push_back(pass.draws.size());
        }
        std::sort(drawCounts.begin(), drawCounts.end());
        const std::vector<std::size_t> expected{1, 2, 3};
        QCOMPARE(drawCounts, expected);
    }
    comp.setWorkspaceOverview3D(false);

    // Verify Cube renders active ws3 with 2 draws (stickyView and pinnedView).
    comp.setWorkspaceCube(true);
    {
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(outId, arena, plan);
        QVERIFY(!plan.offscreenPasses.empty());
        bool sawActiveTwoDraws = false;
        for (const auto& pass : plan.offscreenPasses) {
            if (pass.draws.size() == 2) {
                sawActiveTwoDraws = true;
            }
        }
        QVERIFY(sawActiveTwoDraws);
    }
    comp.setWorkspaceCube(false);

    // Unpinning ws1 promotes ws3 to primary, and unpinning the last workspace fails.
    QVERIFY(comp.unpinViewFromWorkspace(pinnedView, ws1));
    QCOMPARE(comp.viewWorkspaces(pinnedView).size(), std::size_t{1});
    QCOMPARE(comp.viewWorkspaces(pinnedView).front(), ws3);
    QVERIFY(!comp.unpinViewFromWorkspace(pinnedView, ws3));

    // Removing ws1 promotes ws3 instead of relocating pinnedView to ws2.
    const std::array<WorkspaceId, 2> ws13{ws1, ws3};
    QVERIFY(comp.setViewWorkspaces(pinnedView, ws13));
    QVERIFY(comp.removeWorkspace(ws1));
    QCOMPARE(comp.viewWorkspaces(pinnedView).size(), std::size_t{1});
    QCOMPARE(comp.viewWorkspaces(pinnedView).front(), ws3);
    QVERIFY(comp.isViewOnWorkspace(pinnedView, ws3));
}

void TestPhase14Workspaces::grid2DNavigationSlideConfigAndIpc()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
        OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const auto outputIds = comp.outputs().ids();
    QCOMPARE(outputIds.size(), std::size_t{2});
    const OutputId dp1 = outputIds[0];
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("W2");
    const WorkspaceId ws3 = comp.createWorkspace("W3");
    const WorkspaceId ws4 = comp.createWorkspace("W4");
    QVERIFY(ws1.isValid() && ws2.isValid() && ws3.isValid() && ws4.isValid());

    // Arrange workspaces in a 2x2 grid: (0,0)=ws1, (0,1)=ws2, (1,0)=ws3, (1,1)=ws4.
    comp.setWorkspaceGrid(2, 2);
    QCOMPARE(comp.workspaceGridRows(), std::uint32_t{2});
    QCOMPARE(comp.workspaceGridColumns(), std::uint32_t{2});
    const WorkspaceHot* const h1 = comp.workspaces().hot(ws1);
    const WorkspaceHot* const h2 = comp.workspaces().hot(ws2);
    const WorkspaceHot* const h3 = comp.workspaces().hot(ws3);
    const WorkspaceHot* const h4 = comp.workspaces().hot(ws4);
    QVERIFY(h1 != nullptr && h2 != nullptr && h3 != nullptr && h4 != nullptr);
    QCOMPARE(h1->row, std::uint32_t{0});
    QCOMPARE(h1->column, std::uint32_t{0});
    QCOMPARE(h2->row, std::uint32_t{0});
    QCOMPARE(h2->column, std::uint32_t{1});
    QCOMPARE(h3->row, std::uint32_t{1});
    QCOMPARE(h3->column, std::uint32_t{0});
    QCOMPARE(h4->row, std::uint32_t{1});
    QCOMPARE(h4->column, std::uint32_t{1});

    // Verify 4-way navigation without wrap, including right-edge boundary on non-final row 0.
    QCOMPARE(comp.workspaceInDirection(ws1, WorkspaceDirection::Right, false), ws2);
    QVERIFY(!comp.workspaceInDirection(ws2, WorkspaceDirection::Right, false).isValid());
    QCOMPARE(comp.workspaceInDirection(ws2, WorkspaceDirection::Right, true), ws1);
    QCOMPARE(comp.workspaceInDirection(ws1, WorkspaceDirection::Down, false), ws3);
    QVERIFY(!comp.workspaceInDirection(ws1, WorkspaceDirection::Left, false).isValid());
    QVERIFY(!comp.workspaceInDirection(ws1, WorkspaceDirection::Up, false).isValid());
    QCOMPARE(comp.workspaceInDirection(ws1, WorkspaceDirection::Left, true), ws2);
    QCOMPARE(comp.workspaceInDirection(ws1, WorkspaceDirection::Up, true), ws3);

    // Enable animations and move Down (ws1 to ws3) to verify vertical 2D SwitchSlide.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 250;
    comp.setEffectsConfig(fx);

    QVERIFY(comp.activateWorkspaceInDirection(WorkspaceDirection::Down, dp1, false));
    QCOMPARE(comp.activeWorkspace(), ws3);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::SwitchSlide);
    QCOMPARE(comp.workspaceStream().slideDeltaX, 0);
    QCOMPARE(comp.workspaceStream().slideDeltaY, 1);

    WorkspaceStreamState midSlide = comp.workspaceStream();
    midSlide.progress = 0.5f;
    std::vector<WorkspaceStreamTile> slideTiles;
    midSlide.computeSwitchSlideLayout(RectI{0, 0, 1920, 1080}, slideTiles);
    QCOMPARE(slideTiles.size(), std::size_t{2});
    QCOMPARE(slideTiles[0].dstRect.x, 0);
    QCOMPARE(slideTiles[0].dstRect.y, -540);
    QCOMPARE(slideTiles[1].dstRect.x, 0);
    QCOMPARE(slideTiles[1].dstRect.y, 540);

    // Move Right (ws3 to ws4) to verify horizontal SwitchSlide.
    QVERIFY(comp.activateWorkspaceInDirection(WorkspaceDirection::Right, dp1, false));
    QCOMPARE(comp.activeWorkspace(), ws4);
    QCOMPARE(comp.workspaceStream().slideDeltaX, 1);
    QCOMPARE(comp.workspaceStream().slideDeltaY, 0);

    // Jump diagonally from ws4 (1,1) to ws1 (0,0) to verify negative X and Y deltas.
    QVERIFY(comp.activateWorkspace(ws1));
    QCOMPARE(comp.workspaceStream().slideDeltaX, -1);
    QCOMPARE(comp.workspaceStream().slideDeltaY, -1);

    // Verify PhosphorConfig JSON parsing, clamping, applyTo, and serialization.
    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    const QString cfgPath = cfgDir.path() + QStringLiteral("/config.json");
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray json = R"({
            "workspaces": {
                "mode": "per-output",
                "rows": 99,
                "columns": 3
            }
        })";
        QCOMPARE(f.write(json), json.size());
    }
    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().workspaces.mode, WorkspaceSwitchMode::PerOutput);
    QCOMPARE(cfgMgr.data().workspaces.rows, WorkspaceGridConfig::kMaxGridDimension);
    QCOMPARE(cfgMgr.data().workspaces.columns, std::uint32_t{3});
    const QVariantMap wsCfgMap = cfgMgr.toVariantMap().value(QStringLiteral("workspaces")).toMap();
    QCOMPARE(wsCfgMap.value(QStringLiteral("mode")).toString(), QStringLiteral("per-output"));
    QCOMPARE(wsCfgMap.value(QStringLiteral("rows")).toInt(), static_cast<int>(WorkspaceGridConfig::kMaxGridDimension));
    QCOMPARE(wsCfgMap.value(QStringLiteral("columns")).toInt(), 3);
    cfgMgr.applyTo(comp, nullptr);
    QCOMPARE(comp.workspaceSwitchMode(), WorkspaceSwitchMode::PerOutput);
    QCOMPARE(comp.workspaceGridRows(), WorkspaceGridConfig::kMaxGridDimension);
    QCOMPARE(comp.workspaceGridColumns(), std::uint32_t{3});

    // Verify WorkspacesIpcTarget and WindowsIpcTarget verbs and error handling.
    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);
    WindowsIpcTarget winIpc(&comp, nullptr, nullptr);
    QVERIFY(!wsIpc.setMode(QStringLiteral("invalid-mode")));
    QVERIFY(!wsIpc.setGrid(0, 0));
    QVERIFY(!wsIpc.activateDirection(QStringLiteral("diagonal")));

    const QVariantMap createdOnDp2 = wsIpc.createOnOutput(QStringLiteral("DP2-Ipc"), QStringLiteral("DP-2"));
    QCOMPARE(createdOnDp2.value(QStringLiteral("output")).toString(), QStringLiteral("DP-2"));
    QVERIFY(wsIpc.activateOnOutput(QStringLiteral("DP2-Ipc"), QStringLiteral("DP-2")));

    QVERIFY(wsIpc.setMode(QStringLiteral("global")));
    QVERIFY(wsIpc.setGrid(2, 2));
    QCOMPARE(wsIpc.grid().value(QStringLiteral("rows")).toInt(), 2);
    QCOMPARE(wsIpc.grid().value(QStringLiteral("columns")).toInt(), 2);

    const ViewId vid = createMappedTestView(comp, dp1, ws1, RectI{50, 50, 400, 300}, "IpcWin");
    QVERIFY(vid.isValid());
    const QString winIdStr = QString::number(vid.raw);
    QVERIFY(wsIpc.setWindowWorkspaces(winIdStr, {QStringLiteral("1"), QStringLiteral("3")}));
    const QVariantList wins = winIpc.list();
    QCOMPARE(wins.size(), 1);
    const QVariantList winWsList = wins.front().toMap().value(QStringLiteral("workspaces")).toList();
    QCOMPARE(winWsList.size(), 2);

    // Check list() metadata (row, column, output, windowCount).
    const QVariantList listed = wsIpc.list();
    QVERIFY(listed.size() >= 4);
    bool sawWs3Count = false;
    for (const QVariant& item : listed) {
        const QVariantMap m = item.toMap();
        if (m.value(QStringLiteral("number")).toInt() == 3) {
            QCOMPARE(m.value(QStringLiteral("row")).toInt(), 1);
            QCOMPARE(m.value(QStringLiteral("column")).toInt(), 0);
            QCOMPARE(m.value(QStringLiteral("windowCount")).toInt(), 1);
            sawWs3Count = true;
        }
    }
    QVERIFY(sawWs3Count);

    QVERIFY(wsIpc.activate(QStringLiteral("1")));
    QVERIFY(wsIpc.activateDirection(QStringLiteral("down")));
    QCOMPARE(comp.activeWorkspace(), ws3);
    // Focusing a window pinned to the active workspace keeps ws3 active.
    QVERIFY(winIpc.focus(winIdStr));
    QCOMPARE(comp.activeWorkspace(), ws3);

    QVERIFY(wsIpc.setWindowSticky(winIdStr, true));
    const ViewHot* const vidHot = comp.views().hot(vid);
    QVERIFY(vidHot != nullptr);
    QVERIFY(vidHot->sticky);
    QVERIFY(wsIpc.unpinWindow(winIdStr, QStringLiteral("3")));
    QCOMPARE(comp.viewWorkspaces(vid).size(), std::size_t{1});
    QVERIFY(!wsIpc.unpinWindow(winIdStr, QStringLiteral("1")));
}

void TestPhase14Workspaces::mixedPerWorkspaceLayoutModesAndBinds()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("SnapRoom");
    const WorkspaceId ws3 = comp.createWorkspace("AutotileRoom");
    const WorkspaceId ws4 = comp.createWorkspace("LuauRoom");
    QVERIFY(ws1.isValid() && ws2.isValid() && ws3.isValid() && ws4.isValid());

    // Default mode starts at Default with empty scriptId.
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Default);
    QVERIFY(comp.workspaceLayoutScriptId(ws1).empty());

    // Assign mixed modes per workspace and verify observer + invalid input rejection.
    struct ModeTracker
    {
        int count = 0;
        WorkspaceLayoutMode mode = WorkspaceLayoutMode::Default;
        std::string script;
    } tracker;
    PlacementObserver obs{};
    obs.userData = &tracker;
    obs.onWorkspaceLayoutModeChanged = [](void* data, WorkspaceId, WorkspaceLayoutMode mode, std::string_view script) {
        auto* t = static_cast<ModeTracker*>(data);
        ++t->count;
        t->mode = mode;
        t->script = std::string(script);
    };
    comp.setPlacementObserver(obs);
    const auto clearObsGuard = qScopeGuard([&]() {
        comp.setPlacementObserver(PlacementObserver{});
    });

    QVERIFY(comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Scroll));
    QVERIFY(comp.setWorkspaceLayoutMode(ws2, WorkspaceLayoutMode::Snap));
    QVERIFY(comp.setWorkspaceLayoutMode(ws3, WorkspaceLayoutMode::Autotile, "master-stack"));
    QVERIFY(comp.setWorkspaceLayoutMode(ws4, WorkspaceLayoutMode::Luau, "custom/deck.luau"));
    QCOMPARE(tracker.count, 4);
    QCOMPARE(tracker.mode, WorkspaceLayoutMode::Luau);
    QCOMPARE(tracker.script, std::string("custom/deck.luau"));

    // Reject traversal, absolute paths, shell characters, and scriptId on non-script modes.
    QVERIFY(!comp.setWorkspaceLayoutMode(ws4, WorkspaceLayoutMode::Luau, "bad script;rm"));
    QVERIFY(!comp.setWorkspaceLayoutMode(ws4, WorkspaceLayoutMode::Luau, "../escape.luau"));
    QVERIFY(!comp.setWorkspaceLayoutMode(ws4, WorkspaceLayoutMode::Luau, "/etc/passwd"));
    QVERIFY(!comp.setWorkspaceLayoutMode(ws4, WorkspaceLayoutMode::Luau, "a//b.luau"));
    QVERIFY(!comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Scroll, "unexpected"));
    QCOMPARE(comp.workspaceLayoutScriptId(ws4), std::string_view("custom/deck.luau"));

    // Verify IPC target setLayoutMode (failure and success), layoutMode, cycleLayoutMode, and list() fields.
    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);
    QVERIFY(!wsIpc.setLayoutMode(QStringLiteral("1"), QStringLiteral("nonsense-mode")));
    QVERIFY(!wsIpc.setLayoutMode(QStringLiteral("1"), QStringLiteral("scroll"), QStringLiteral("extra")));
    QVERIFY(wsIpc.setLayoutMode(QStringLiteral("2"), QStringLiteral("autotile"), QStringLiteral("bsp")));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("2")).value(QStringLiteral("mode")).toString(),
             QStringLiteral("autotile"));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("2")).value(QStringLiteral("scriptId")).toString(), QStringLiteral("bsp"));
    QVERIFY(wsIpc.setLayoutMode(QStringLiteral("2"), QStringLiteral("snap")));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("1")).value(QStringLiteral("mode")).toString(), QStringLiteral("scroll"));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("2")).value(QStringLiteral("mode")).toString(), QStringLiteral("snap"));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("3")).value(QStringLiteral("mode")).toString(),
             QStringLiteral("autotile"));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("3")).value(QStringLiteral("scriptId")).toString(),
             QStringLiteral("master-stack"));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("4")).value(QStringLiteral("mode")).toString(), QStringLiteral("luau"));
    QCOMPARE(wsIpc.layoutMode(QStringLiteral("4")).value(QStringLiteral("scriptId")).toString(),
             QStringLiteral("custom/deck.luau"));

    QVERIFY(wsIpc.cycleLayoutMode(QStringLiteral("1")));
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Snap);

    // Verify bind action validation and execution on the active workspace.
    QVERIFY(isValidCompositorAction("layout-mode scroll"));
    QVERIFY(isValidCompositorAction("layout-mode luau custom/deck.luau"));
    QVERIFY(isValidCompositorAction("layout-mode-next"));
    QVERIFY(!isValidCompositorAction("layout-mode bogus"));
    QVERIFY(!isValidCompositorAction("layout-mode luau bad;cmd"));
    QVERIFY(!isValidCompositorAction("layout-mode luau ../escape.luau"));
    QVERIFY(!isValidCompositorAction("layout-mode luau /abs/path.luau"));
    QVERIFY(!isValidCompositorAction("layout-mode scroll trailing"));

    comp.executeBindAction("layout-mode luau custom/spiral.luau");
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Luau);
    QCOMPARE(comp.workspaceLayoutScriptId(ws1), std::string_view("custom/spiral.luau"));
    comp.executeBindAction("layout-mode-next");
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Scroll);

    const QVariantList listed = wsIpc.list();
    QCOMPARE(listed.size(), 4);
    QCOMPARE(listed[0].toMap().value(QStringLiteral("layoutMode")).toString(), QStringLiteral("scroll"));
    QCOMPARE(listed[3].toMap().value(QStringLiteral("layoutMode")).toString(), QStringLiteral("luau"));
    QCOMPARE(listed[3].toMap().value(QStringLiteral("layoutScriptId")).toString(), QStringLiteral("custom/deck.luau"));

    // Verify PlacementController routes workspace layout modes via 1-based workspacePosition and emits signals.
    PlacementControllerOptions pOpts;
    pOpts.registerOnSessionBus = false;
    pOpts.enableInProcessOverlays = false;
    pOpts.enableEffectsRuntime = false;
    pOpts.discoverSystemEffectPacks = false;
    PlacementController placement(&comp, pOpts);
    QVERIFY(placement.start());
    const auto stopPlacement = qScopeGuard([&]() {
        placement.stop();
    });
    QSignalSpy layoutSpy(&placement, &PlacementController::workspaceLayoutModeChanged);
    QSignalSpy groupSpy(&placement, &PlacementController::tabGroupsChanged);
    QVERIFY(comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Autotile));
    QCOMPARE(layoutSpy.count(), 1);
    const ViewId pv1 = createMappedTestView(comp, comp.outputs().ids().front(), ws1, RectI{20, 20, 300, 200}, "P1");
    QVERIFY(pv1.isValid());
    QVERIFY(comp.createTabGroup(pv1).isValid());
    QVERIFY(groupSpy.count() >= 1);
}

void TestPhase14Workspaces::universalWindowGroupsDragMergeAndTearOff()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();

    const ViewId v1 = createMappedTestView(comp, dp1, ws1, RectI{100, 100, 500, 400}, "Term-A");
    const ViewId v2 = createMappedTestView(comp, dp1, ws1, RectI{700, 100, 500, 400}, "Term-B");
    const ViewId v3 = createMappedTestView(comp, dp1, ws1, RectI{100, 560, 500, 400}, "Browser");
    QVERIFY(v1.isValid() && v2.isValid() && v3.isValid());

    // Make v1 floating while v2 is tiled; dragging v2 onto v1's top drop band merges them universally.
    QVERIFY(comp.setViewFloating(v1, true));
    QVERIFY(!comp.views().hot(v2)->floating);

    comp.injectPointerMotionAbsolute(1, 750.0, 120.0);
    QVERIFY(comp.beginInteractiveMove(v2, 272));
    comp.injectPointerMotionAbsolute(2, 250.0, 110.0);
    QCOMPARE(comp.activeTabDropTarget(), v1);

    // Verify compositor emits a drop-target highlight overlay draw during drag-over.
    {
        FrameArena arena;
        std::pmr::vector<QuadDrawItem> draws(arena.resource());
        const OutputHot* const oh = comp.outputs().hot(dp1);
        QVERIFY(oh != nullptr);
        comp.appendTabIndicatorDraws(dp1, *oh, 0, 0, draws);
        QVERIFY(!draws.empty());
    }

    // Releasing onto v1 merges v2 into v1's new tab group, syncs floating state, and activates v2.
    comp.endInteractiveGrab(/*cancelled=*/false);
    const ViewHot* const vh1 = comp.views().hot(v1);
    const ViewHot* const vh2 = comp.views().hot(v2);
    QVERIFY(vh1 != nullptr && vh2 != nullptr);
    QVERIFY(vh1->tabGroup.isValid());
    QCOMPARE(vh1->tabGroup, vh2->tabGroup);
    QCOMPARE(vh2->floating, true);
    const TabGroupId gid = vh1->tabGroup;
    QCOMPARE(comp.tabGroups().hot(gid)->activeView, v2);
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(v1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(v2));

    // Toggle floating on the active tab syncs floating across all group members.
    QVERIFY(comp.setViewFloating(v2, false));
    QCOMPARE(comp.views().hot(v1)->floating, false);
    QCOMPARE(comp.views().hot(v2)->floating, false);

    // Click tab 0 segment without dragging past tear-off threshold -> activates v1 without detaching.
    RectI barRect;
    std::vector<RectI> segments;
    QVERIFY(comp.computeTabIndicatorLayout(gid, barRect, segments));
    QCOMPARE(segments.size(), std::size_t{2});
    const double seg0X = static_cast<double>(segments[0].x + segments[0].width / 2);
    const double seg0Y = static_cast<double>(segments[0].y + segments[0].height / 2);
    comp.injectPointerMotionAbsolute(10, seg0X, seg0Y);
    comp.injectPointerButton(11, 272, true);
    QCOMPARE(comp.tabGroups().hot(gid)->activeView, v1);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::TabTearOff);
    comp.injectPointerMotionAbsolute(12, seg0X + 5.0, seg0Y + 5.0);
    comp.injectPointerButton(13, 272, false);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
    QVERIFY(comp.tabGroups().alive(gid));
    QCOMPARE(comp.views().hot(v1)->tabGroup, gid);

    // Drag tab 1 chip beyond kTabTearOffThresholdPx -> detaches v2 and enters InteractiveGrabKind::Move
    // without leaving XDG_TOPLEVEL_STATE_RESIZING stuck on v2.
    QVERIFY(comp.computeTabIndicatorLayout(gid, barRect, segments));
    const double seg1X = static_cast<double>(segments[1].x + segments[1].width / 2);
    const double seg1Y = static_cast<double>(segments[1].y + segments[1].height / 2);
    comp.injectPointerMotionAbsolute(20, seg1X, seg1Y);
    comp.injectPointerButton(21, 272, true);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::TabTearOff);
    comp.injectPointerMotionAbsolute(22, seg1X + 40.0, seg1Y + 40.0);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::Move);
    QCOMPARE(comp.interactiveGrab().view, v2);
    QVERIFY(!comp.views().hot(v2)->tabGroup.isValid());
    QVERIFY(!comp.views().hot(v1)->tabGroup.isValid());
    comp.injectPointerButton(23, 272, false);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
    if (const XdgToplevelHot* const tl2 = comp.xdgToplevels().hot(comp.views().hot(v2)->toplevel)) {
        QVERIFY(!tl2->resizing);
    }

    // Verify findTabDropTarget does not punch through an occluding foreground window.
    const ViewId occluder = createMappedTestView(comp, dp1, ws1, RectI{80, 60, 560, 460}, "Occluder");
    QVERIFY(occluder.isValid());
    comp.raiseView(occluder);
    // Pointer at (250, 110) hits v1's top drop band, but occluder's body covers it.
    QVERIFY(!comp.findTabDropTarget(v2, 250.0, 110.0).isValid());
    comp.setViewMinimized(occluder, true);

    // Exercise WindowsIpcTarget group verbs + list() metadata + bind actions.
    WindowsIpcTarget winIpc(&comp, nullptr, nullptr);
    const QString s1 = QString::number(v1.raw);
    const QString s2 = QString::number(v2.raw);
    const QString s3 = QString::number(v3.raw);
    const QString ipcGid = winIpc.createGroup(s1);
    QVERIFY(ipcGid.startsWith(QStringLiteral("group:")));
    QVERIFY(winIpc.addToGroup(ipcGid, s2));
    QVERIFY(winIpc.addToGroup(ipcGid, s3));
    const QVariantList groups = winIpc.listGroups();
    QCOMPARE(groups.size(), 1);
    QCOMPARE(groups.front().toMap().value(QStringLiteral("id")).toString(), ipcGid);
    QCOMPARE(groups.front().toMap().value(QStringLiteral("windowCount")).toInt(), 3);
    // 1-arg activateTab resolves the view's own tabGroup cleanly without handle-id collision.
    QVERIFY(winIpc.activateTab(s2));
    QCOMPARE(comp.activeView(), v2);
    QVERIFY(winIpc.cycleTab(ipcGid, 1));
    QCOMPARE(comp.activeView(), v3);

    // Verify WindowsIpcTarget::list() exposes tabGroup, tabIndex, tabCount.
    const QVariantList winList = winIpc.list();
    bool sawV3GroupFields = false;
    for (const QVariant& item : winList) {
        const QVariantMap m = item.toMap();
        if (m.value(QStringLiteral("id")).toString() == s3) {
            QCOMPARE(m.value(QStringLiteral("tabGroup")).toString(), ipcGid);
            QCOMPARE(m.value(QStringLiteral("tabIndex")).toInt(), 2);
            QCOMPARE(m.value(QStringLiteral("tabCount")).toInt(), 3);
            sawV3GroupFields = true;
        }
    }
    QVERIFY(sawV3GroupFields);

    // Verify bind actions for tab groups and guarded listGroups check.
    QVERIFY(isValidCompositorAction("tab-group-create"));
    QVERIFY(isValidCompositorAction("tab-group-next"));
    QVERIFY(isValidCompositorAction("tab-group-prev"));
    QVERIFY(isValidCompositorAction("tab-group-ungroup"));
    comp.executeBindAction("tab-group-prev");
    QCOMPARE(comp.activeView(), v2);
    comp.executeBindAction("tab-group-ungroup");
    QVERIFY(!comp.views().hot(v2)->tabGroup.isValid());
    const QVariantList remainingGroups = winIpc.listGroups();
    QCOMPARE(remainingGroups.size(), 1);
    QCOMPARE(remainingGroups.front().toMap().value(QStringLiteral("windowCount")).toInt(), 2);
    QVERIFY(winIpc.removeFromGroup(s3));
    QVERIFY(winIpc.listGroups().isEmpty());
}

void TestPhase14Workspaces::multiTagViewsGlobalPerOutputAndIpc()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
        OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const OutputId dp1 = comp.outputs().ids()[0];
    const OutputId dp2 = comp.outputs().ids()[1];
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("WS2");

    const ViewId vCodeWs1 = createMappedTestView(comp, dp1, ws1, RectI{40, 40, 300, 240}, "Editor");
    const ViewId vCodeWs2 = createMappedTestView(comp, dp1, ws2, RectI{380, 40, 300, 240}, "Terminal");
    const ViewId vDocsWs2 = createMappedTestView(comp, dp1, ws2, RectI{720, 40, 300, 240}, "Docs");
    const ViewId vUntaggedWs1 = createMappedTestView(comp, dp1, ws1, RectI{40, 320, 300, 240}, "Chat");
    QVERIFY(vCodeWs1.isValid() && vCodeWs2.isValid() && vDocsWs2.isValid() && vUntaggedWs1.isValid());

    // Tag normalization & invalid tag rejection.
    QCOMPARE(Compositor::normalizeTagName("  Dev.Core  "), std::string("dev.core"));
    QVERIFY(Compositor::normalizeTagName("bad/tag").empty());
    QVERIFY(Compositor::normalizeTagName("").empty());

    QVERIFY(comp.addViewTag(vCodeWs1, "Code"));
    QVERIFY(comp.addViewTag(vCodeWs2, "code"));
    QVERIFY(comp.addViewTag(vCodeWs2, "ops"));
    QVERIFY(comp.addViewTag(vDocsWs2, "docs"));
    QVERIFY(!comp.addViewTag(vDocsWs2, "bad tag"));

    // Baseline workspace 1 shows vCodeWs1 and vUntaggedWs1 only.
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vCodeWs1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vUntaggedWs1));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vCodeWs2));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vDocsWs2));

    // Activating tag "code" shows tagged views across ws1 and ws2 together without sticky clutter.
    const std::array<std::string, 1> codeOnly{"code"};
    QVERIFY(comp.setActiveTags(codeOnly));
    QVERIFY(comp.isTagViewActive());
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vCodeWs1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vCodeWs2));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vDocsWs2));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vUntaggedWs1));

    // Toggling "docs" adds docs windows to the live multi-tag view.
    QVERIFY(comp.toggleActiveTag("docs"));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vDocsWs2));
    QCOMPARE(comp.activeTagsForOutput().size(), std::size_t{2});

    // Clearing active tags returns to workspace 1 visibility.
    comp.clearActiveTags();
    QVERIFY(!comp.isTagViewActive());
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vUntaggedWs1));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vCodeWs2));

    // Verify bind actions for tag-view, tag-toggle, and tag-clear.
    QVERIFY(isValidCompositorAction("tag-view code"));
    QVERIFY(isValidCompositorAction("tag-toggle docs"));
    QVERIFY(isValidCompositorAction("tag-clear"));
    QVERIFY(!isValidCompositorAction("tag-view bad/tag"));
    comp.executeBindAction("tag-view code");
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vCodeWs2));
    // Activating a workspace exits tag filter mode cleanly.
    QVERIFY(comp.activateWorkspace(ws1));
    QVERIFY(!comp.isTagViewActive());
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vUntaggedWs1));

    // Per-output multi-tag view in PerOutput mode filters DP-1 without disturbing DP-2.
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
    const WorkspaceId dp2Ws1 = comp.activeWorkspaceForOutput(dp2);
    const ViewId vDp2 = createMappedTestView(comp, dp2, dp2Ws1, RectI{2000, 100, 400, 300}, "DP2-Win");
    QVERIFY(vDp2.isValid());
    QVERIFY(comp.setActiveTags(codeOnly, dp1));
    QVERIFY(comp.isTagViewActive(dp1));
    QVERIFY(!comp.isTagViewActive(dp2));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vCodeWs1));
    QVERIFY(!comp.isViewVisibleOnActiveWorkspace(vUntaggedWs1));
    QVERIFY(comp.isViewVisibleOnActiveWorkspace(vDp2));

    // Verify WorkspacesIpcTarget and WindowsIpcTarget tag verbs, multi-tag focus preservation, and list() tags.
    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);
    WindowsIpcTarget winIpc(&comp, nullptr, nullptr);
    QVERIFY(winIpc.addTag(QString::number(vUntaggedWs1.raw), QStringLiteral("chat")));
    QVERIFY(winIpc.setTags(QString::number(vDocsWs2.raw), {QStringLiteral("docs"), QStringLiteral("ref")}));
    QVERIFY(winIpc.removeTag(QString::number(vDocsWs2.raw), QStringLiteral("ref")));
    QVERIFY(wsIpc.setActiveTags({QStringLiteral("code")}, QStringLiteral("DP-1")));
    QVERIFY(wsIpc.toggleActiveTag(QStringLiteral("docs"), QStringLiteral("DP-1")));
    // Focusing a window visible through an active multi-tag filter preserves the tag view.
    QVERIFY(winIpc.focus(QString::number(vDocsWs2.raw)));
    QCOMPARE(comp.activeView(), vDocsWs2);
    QVERIFY(comp.isTagViewActive(dp1));
    const QVariantMap tagInfo = wsIpc.listTags(QStringLiteral("DP-1"));
    QCOMPARE(tagInfo.value(QStringLiteral("tagViewActive")).toBool(), true);
    QVERIFY(tagInfo.value(QStringLiteral("activeTags")).toStringList().contains(QStringLiteral("code")));
    QVERIFY(tagInfo.value(QStringLiteral("activeTags")).toStringList().contains(QStringLiteral("docs")));
    // Verify WindowsIpcTarget::list() includes normalized tags.
    bool sawDocsTag = false;
    for (const QVariant& item : winIpc.list()) {
        const QVariantMap m = item.toMap();
        if (m.value(QStringLiteral("id")).toString() == QString::number(vDocsWs2.raw)) {
            QCOMPARE(m.value(QStringLiteral("tags")).toStringList(), QStringList{QStringLiteral("docs")});
            sawDocsTag = true;
        }
    }
    QVERIFY(sawDocsTag);
    // Switching back to GlobalSync clears stale per-output tag masks cleanly.
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
    QVERIFY(!comp.isTagViewActive());
    QVERIFY(wsIpc.clearActiveTags(QStringLiteral("DP-1")));
    QCOMPARE(wsIpc.listTags(QStringLiteral("DP-1")).value(QStringLiteral("tagViewActive")).toBool(), false);
}

void TestPhase14Workspaces::atomicNamedProjectSessionsAndMonitorProfileScaling()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());
    QTemporaryDir sessionDir;
    QVERIFY(sessionDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"DP-1", 2560, 1440, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("Debug");
    QVERIFY(comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Scroll));
    QVERIFY(comp.setWorkspaceLayoutMode(ws2, WorkspaceLayoutMode::Luau, "project/debug.luau"));

    const ViewId vA = createMappedTestView(comp, dp1, ws1, RectI{0, 0, 1280, 1440}, "Editor");
    const ViewId vB = createMappedTestView(comp, dp1, ws1, RectI{1280, 0, 1280, 1440}, "Terminal");
    const ViewId vC = createMappedTestView(comp, dp1, ws2, RectI{200, 100, 1600, 900}, "Debugger");
    QVERIFY(vA.isValid() && vB.isValid() && vC.isValid());
    comp.views().cold(vA)->appId = "org.phosphor.editor";
    comp.views().cold(vB)->appId = "org.phosphor.afterglow";
    comp.views().cold(vC)->appId = "org.phosphor.debugger";

    QVERIFY(comp.addViewTag(vA, "code"));
    QVERIFY(comp.addViewTag(vB, "code"));
    QVERIFY(comp.addViewTag(vC, "debug"));
    QVERIFY(comp.setViewKeepPlacement(vC, true));

    const TabGroupId gid = comp.createTabGroup(vA);
    QVERIFY(gid.isValid());
    QVERIFY(comp.addViewToTabGroup(gid, vB));
    QVERIFY(comp.activateTabInGroup(gid, vB));
    const std::array<std::string, 1> savedTags{"code"};
    QVERIFY(comp.setActiveTags(savedTags));

    SessionIpcTarget sessIpc(&comp, nullptr, nullptr);
    sessIpc.setProjectSessionDirectory(sessionDir.path());

    // Security validation: reject path traversal and hidden session names.
    QVERIFY(sessIpc.saveProjectSession(QStringLiteral("../escape")).isEmpty());
    QVERIFY(sessIpc.saveProjectSession(QStringLiteral(".hidden")).isEmpty());
    QVERIFY(sessIpc.saveProjectSession(QStringLiteral("a/b")).isEmpty());

    const QVariantMap saved = sessIpc.saveProjectSession(QStringLiteral("kernel-dev"));
    QCOMPARE(saved.value(QStringLiteral("ok")).toBool(), true);
    QCOMPARE(saved.value(QStringLiteral("windowCount")).toInt(), 3);
    QCOMPARE(saved.value(QStringLiteral("groupCount")).toInt(), 1);
    QCOMPARE(sessIpc.listProjectSessions(), QStringList{QStringLiteral("kernel-dev")});

    // Mutate state heavily AND shrink the monitor profile from 2560x1440 to 1280x720.
    comp.clearActiveTags();
    QVERIFY(comp.removeViewFromTabGroup(vB));
    QVERIFY(comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Snap));
    QVERIFY(comp.setWorkspaceLayoutMode(ws2, WorkspaceLayoutMode::Default));
    QVERIFY(comp.setViewTags(vA, {}));
    QVERIFY(comp.setViewKeepPlacement(vC, false));
    QVERIFY(comp.resizeOutput(dp1, 1280, 720, 1.0));

    // Restore atomically onto the smaller monitor profile.
    const QVariantMap restored = sessIpc.restoreProjectSession(QStringLiteral("kernel-dev"));
    QCOMPARE(restored.value(QStringLiteral("ok")).toBool(), true);
    QCOMPARE(restored.value(QStringLiteral("restoredWorkspaces")).toInt(), 2);
    QCOMPARE(restored.value(QStringLiteral("matchedWindows")).toInt(), 3);
    QCOMPARE(restored.value(QStringLiteral("restoredGroups")).toInt(), 1);
    QVERIFY(restored.value(QStringLiteral("transactionId")).toULongLong() > 0);

    // Per-workspace layout modes and script IDs are restored.
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Scroll);
    QCOMPARE(comp.workspaceLayoutMode(ws2), WorkspaceLayoutMode::Luau);
    QCOMPARE(comp.workspaceLayoutScriptId(ws2), std::string_view("project/debug.luau"));

    // Tags, flags, active tag filter, and tab group (with vB active) are restored.
    QCOMPARE(comp.viewTags(vA), std::vector<std::string>{"code"});
    QCOMPARE(comp.viewTags(vC), std::vector<std::string>{"debug"});
    QVERIFY(comp.isViewKeepPlacement(vC));
    QVERIFY(comp.isTagViewActive());
    QCOMPARE(comp.activeTagsForOutput(), std::vector<std::string>{"code"});
    const TabGroupId restoredGid = comp.views().hot(vA)->tabGroup;
    QVERIFY(restoredGid.isValid());
    QCOMPARE(comp.views().hot(vB)->tabGroup, restoredGid);
    QCOMPARE(comp.tabGroups().hot(restoredGid)->activeView, vB);

    // Geometries scaled proportionally (0.5x from 2560x1440 to 1280x720) into exact expected bounds.
    const RectI cGeom = comp.views().hot(vC)->geometry;
    QCOMPARE(cGeom, (RectI{100, 50, 800, 450}));

    // Verify appId+title fallback matching when stableIds differ (simulating a fresh restart).
    comp.views().cold(vA)->stableId = "restarted-a";
    comp.views().cold(vB)->stableId = "restarted-b";
    comp.views().cold(vC)->stableId = "restarted-c";
    QVERIFY(comp.removeViewFromTabGroup(vB));
    QVERIFY(comp.setViewTags(vC, {}));
    const QVariantMap restoredFallback = sessIpc.restoreProjectSession(QStringLiteral("kernel-dev"));
    QCOMPARE(restoredFallback.value(QStringLiteral("ok")).toBool(), true);
    QCOMPARE(restoredFallback.value(QStringLiteral("matchedWindows")).toInt(), 3);
    QCOMPARE(restoredFallback.value(QStringLiteral("restoredGroups")).toInt(), 1);
    QCOMPARE(comp.viewTags(vC), std::vector<std::string>{"debug"});

    // Negative security & schema tests via ProjectSessionStore directly.
    ProjectSessionStore store(sessionDir.path());
    // Symlinked session file rejected on restore, save, and delete.
    const QString targetFile = sessionDir.filePath(QStringLiteral("real.json"));
    {
        QFile f(targetFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(R"({"version":1})");
    }
    const QString symFile = sessionDir.filePath(QStringLiteral("linked.json"));
    QVERIFY(QFile::link(targetFile, symFile));
    QVERIFY(!store.restoreSession(comp, QStringLiteral("linked")).ok);
    QString err;
    QVERIFY(!store.saveSession(comp, QStringLiteral("linked"), &err));
    QVERIFY(!store.deleteSession(QStringLiteral("linked"), &err));

    // Malformed JSON and unsupported schema version rejected before mutating compositor state.
    {
        QFile bad(sessionDir.filePath(QStringLiteral("bad-json.json")));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("{not-valid");
    }
    QVERIFY(!store.restoreSession(comp, QStringLiteral("bad-json")).ok);
    {
        QFile badVer(sessionDir.filePath(QStringLiteral("bad-ver.json")));
        QVERIFY(badVer.open(QIODevice::WriteOnly));
        badVer.write(R"({"version":99})");
    }
    QVERIFY(!store.restoreSession(comp, QStringLiteral("bad-ver")).ok);
    {
        QFile badTypes(sessionDir.filePath(QStringLiteral("bad-types.json")));
        QVERIFY(badTypes.open(QIODevice::WriteOnly));
        badTypes.write(R"({"version":1,"workspaces":"not-an-array"})");
    }
    QVERIFY(!store.restoreSession(comp, QStringLiteral("bad-types")).ok);

    // Delete session cleanly.
    QVERIFY(sessIpc.deleteProjectSession(QStringLiteral("kernel-dev")));
    QVERIFY(!sessIpc.listProjectSessions().contains(QStringLiteral("kernel-dev")));
    QVERIFY(!sessIpc.deleteProjectSession(QStringLiteral("kernel-dev")));
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase14Workspaces tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_workspaces.moc"
