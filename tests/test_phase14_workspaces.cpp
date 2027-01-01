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
#include <QRegularExpression>
#include <QTest>
#include <QtPlugin>

#include <linux/input-event-codes.h>

#include <algorithm>
#include <array>
#include <optional>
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

/// The rules of a menu that opens at @p place in its parent.
XdgPositionerHot positionerAt(const RectI& place)
{
    XdgPositionerHot positioner;
    positioner.width = place.width;
    positioner.height = place.height;
    positioner.anchorRect = RectI{place.x + place.width / 2, place.y + place.height / 2, 0, 0};
    return positioner;
}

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
    void rowNavigationSlideConfigAndIpc();
    void dynamicWorkspacesKeepOneEmptyAtTheEnd();
    void dynamicWorkspacesKeepNamedPinnedAndShown();
    void dynamicWorkspacesOfEachOutput();
    void overviewKeepsTheSelectedWorkspace();
    void fixedCountSurvivesAnOutputThatReturns();
    void configuredWorkspaceStays();
    void unstickyWindowStaysInView();
    void workspaceIdsAreOfOneSession();
    void sessionRestoreKeepsTheOutput();
    void sessionRestoreKeepsTheFrameOfAGroup();
    void sessionRestoreKeepsTheRow();
    void smallerCountKeepsWorkspacesWithSettings();
    void newWorkspacesGoWhereTheyBelong();
    void renameFieldIsOnOneOutput();
    void sessionRestoreKeepsWorkspacesApart();
    void fixedCountAndConfiguredNames();
    void overviewLayoutFits();
    void overviewCardRowShowsWholeCards();
    void overviewMenuTakesThePressOnAnotherOutput();
    void overviewEscapeRestoresEachOutput();
    void overviewCardsAndZonesTakeThePointer();
    void overviewDragsToAZoneOfAnotherOutput_data();
    void overviewDragsToAZoneOfAnotherOutput();
    void overviewCardsComeAfterTheOverviewOpened();
    void overviewTabTakesThePress();
    void overviewShowsANewTitle();
    void overviewContentStartsBelowTheTitle_data();
    void overviewContentStartsBelowTheTitle();
    void overviewContentMovesWithTheZoom();
    void overviewCutsTheShadowOfAClient_data();
    void overviewCutsTheShadowOfAClient();
    void overviewEdgesShowTheState();
    void overviewAsksTheOverlaysAfterAGesture();
    void overviewKeepsTheFocusOfTheChosenWindow();
    void focusFollowsTheMouseAfterATitleBarButton();
    void cubeKeepsTheFocus();
    void overviewEdgeCoversOnlyABorder();
    void overviewStripMovesByWholePixels();
    void overviewScrollsItsParts();
    void overviewStripKeepsItsPlaceWhenTheEngineMoves();
    void overviewScrollsAfterAnOutputCame();
    void overviewShowsTheWindowsOfItsOutput();
    void overviewEndsItsScrollsBesideADisabledOutput();
    void overviewKeysAreForOneOutput();
    void windowsLeaveAnOutputThatIsNoLongerKeptOn();
    void overviewShowsTheCardThatTheUserRenames();
    void focusHistoryStepsAndMoveToTheNextWorkspace();
    void windowSwitch();
    void windowSwitchKeys();
    void windowSwitchOfOneApp();
    void windowSwitchOnTwoOutputs();
    void mixedPerWorkspaceLayoutModesAndBinds();
    void universalWindowGroupsDragMergeAndTearOff();
    void multiTagViewsGlobalPerOutputAndIpc();
    void atomicNamedProjectSessionsAndMonitorProfileScaling();
    void sessionRestoreOfAMinimizedGroup();
    void zeroCopyPipPortalsClickMoveResizeAndIpc();
    void interactiveOverviewDragAcrossWorkspacesTagsAndGroups();
    void perWindowAndPerTagCapturePrivacyRedaction();
    void smartDropdownScratchpads();
    void directionalFocusNavigation();
    void liveSnapshotIpc();
    void liveSnapshotTellsTheActiveOutput();
    void liveSnapshotListsTheOutputsThatShowAFullscreenWindow();
    void scrollingOffscreenColumnsNotClampedOnDecorationOrWorkAreaChange();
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

    // Four workspaces in the row of DP-1 and one on DP-2.
    comp.setWorkspaceConfig(WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput});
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

    // Verify simultaneous ACTIVE state (one per output group), REMOVE caps, and the place in the row.
    int activeCount = 0;
    std::set<std::uint32_t> places;
    ext_workspace_handle_v1* dp1W4Handle = nullptr;
    for (const auto& w : ct.workspaces) {
        QCOMPARE(w->coords.size(), std::size_t{1});
        QVERIFY((w->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ASSIGN) != 0);
        if ((w->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0) {
            ++activeCount;
        }
        const bool inMulti = std::find(multiWsGroup->workspaces.begin(), multiWsGroup->workspaces.end(), w->handle)
            != multiWsGroup->workspaces.end();
        if (inMulti) {
            QVERIFY((w->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE) != 0);
            places.insert(w->coords[0]);
        } else {
            QVERIFY((w->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE) == 0);
        }
        if (w->name == "DP1-W4") {
            dp1W4Handle = w->handle;
            QCOMPARE(w->coords[0], std::uint32_t{3});
        }
    }
    QCOMPARE(activeCount, 2);
    QCOMPARE(places, (std::set<std::uint32_t>{0, 1, 2, 3}));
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

    // Switch back to GlobalSync to verify the retirement of the second group.
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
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

    // The overview draws each workspace that is large: 3 windows on ws1, 1 on ws2, and 2 on ws3.
    comp.setWorkspaceOverview(true);
    for (const auto& [workspace, count] :
         {std::pair{ws1, std::size_t{3}}, std::pair{ws2, std::size_t{1}}, std::pair{ws3, std::size_t{2}}}) {
        comp.selectOverviewWorkspace(workspace);
        QCOMPARE(comp.overviewSections(outId).windows.size(), count);
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildWorkspaceStreamPlan(outId, arena, plan);
        QCOMPARE(plan.offscreenPasses.size(), std::size_t{1});
        const auto& draws = plan.offscreenPasses.front().draws;
        const auto edges = std::ranges::count_if(draws, [](const QuadDrawItem& item) {
            return item.op == DrawOpKind::SolidRect && !item.cutoutPixels.isEmpty();
        });
        QCOMPARE(draws.size() - static_cast<std::size_t>(edges), count);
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

void TestPhase14Workspaces::rowNavigationSlideConfigAndIpc()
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

    // The workspaces are one row, in the order of their creation.
    std::uint32_t place = 0;
    for (const WorkspaceId wid : {ws1, ws2, ws3, ws4}) {
        QCOMPARE(comp.workspaces().hot(wid)->index, place++);
        QCOMPARE(comp.workspaces().hot(wid)->number, place);
    }
    QCOMPARE(comp.workspaceInDirection(ws1, WorkspaceDirection::Right, false), ws2);
    QCOMPARE(comp.workspaceInDirection(ws2, WorkspaceDirection::Left, false), ws1);
    QVERIFY(!comp.workspaceInDirection(ws4, WorkspaceDirection::Right, false).isValid());
    QCOMPARE(comp.workspaceInDirection(ws4, WorkspaceDirection::Right, true), ws1);
    QVERIFY(!comp.workspaceInDirection(ws1, WorkspaceDirection::Left, false).isValid());
    QCOMPARE(comp.workspaceInDirection(ws1, WorkspaceDirection::Left, true), ws4);
    QVERIFY(!comp.workspaceInDirection(ws1, WorkspaceDirection::Down, true).isValid());
    QVERIFY(!comp.workspaceInDirection(ws1, WorkspaceDirection::Up, true).isValid());

    // The slide is horizontal.
    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 250;
    comp.setEffectsConfig(fx);

    QVERIFY(!comp.activateWorkspaceInDirection(WorkspaceDirection::Down, dp1, false));
    QVERIFY(comp.activateWorkspaceInDirection(WorkspaceDirection::Right, dp1, false));
    QCOMPARE(comp.activeWorkspace(), ws2);
    QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::SwitchSlide);
    QCOMPARE(comp.workspaceStream().slideDirection, 1);

    WorkspaceStreamState midSlide = comp.workspaceStream();
    midSlide.progress = 0.5f;
    std::vector<WorkspaceStreamTile> slideTiles;
    midSlide.computeSwitchSlideLayout(RectI{0, 0, 1920, 1080}, slideTiles);
    QCOMPARE(slideTiles.size(), std::size_t{2});
    QCOMPARE(slideTiles[0].dstRect, (RectI{-960, 0, 1920, 1080}));
    QCOMPARE(slideTiles[1].dstRect, (RectI{960, 0, 1920, 1080}));

    // A jump back over two workspaces slides the other way.
    QVERIFY(comp.activateWorkspace(ws4));
    QVERIFY(comp.activateWorkspace(ws1));
    QCOMPARE(comp.workspaceStream().slideDirection, -1);

    // Verify PhosphorConfig JSON parsing, applyTo, and serialization.
    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    const QString cfgPath = cfgDir.path() + QStringLiteral("/config.json");
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray json = R"({
            "workspaces": {
                "mode": "per-output",
                "dynamic": false,
                "count": 12,
                "wrap": true,
                "rows": 2,
                "names": ["Code", " Web "]
            }
        })";
        QCOMPARE(f.write(json), json.size());
    }
    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().workspaces.mode, WorkspaceSwitchMode::PerOutput);
    QCOMPARE(cfgMgr.data().workspaces.dynamic, false);
    QCOMPARE(cfgMgr.data().workspaces.count, 12);
    QCOMPARE(cfgMgr.data().workspaces.wrap, true);
    QCOMPARE(cfgMgr.data().workspaces.names, (std::vector<std::string>{"Code", "Web"}));
    const QVariantMap wsCfgMap = cfgMgr.toVariantMap().value(QStringLiteral("workspaces")).toMap();
    QCOMPARE(wsCfgMap.value(QStringLiteral("mode")).toString(), QStringLiteral("per-output"));
    QCOMPARE(wsCfgMap.value(QStringLiteral("count")).toInt(), 12);
    QCOMPARE(wsCfgMap.value(QStringLiteral("names")).toStringList(),
             (QStringList{QStringLiteral("Code"), QStringLiteral("Web")}));
    cfgMgr.applyTo(comp, nullptr);
    QCOMPARE(comp.workspaceSwitchMode(), WorkspaceSwitchMode::PerOutput);
    QCOMPARE(comp.workspaceConfig(), cfgMgr.data().workspaces);
    // Back to the four workspaces of this test.
    comp.setWorkspaceConfig(WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .count = 1});

    // Verify WorkspacesIpcTarget and WindowsIpcTarget verbs and error handling.
    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);
    WindowsIpcTarget winIpc(&comp, nullptr, nullptr);
    QVERIFY(!wsIpc.setMode(QStringLiteral("invalid-mode")));
    QVERIFY(!wsIpc.rename(QStringLiteral("no such workspace"), QStringLiteral("x")));
    QVERIFY(!wsIpc.activateDirection(QStringLiteral("diagonal")).value(QStringLiteral("changed")).toBool());

    const QVariantMap createdOnDp2 = wsIpc.createOnOutput(QStringLiteral("DP2-Ipc"), QStringLiteral("DP-2"));
    QCOMPARE(createdOnDp2.value(QStringLiteral("output")).toString(), QStringLiteral("DP-2"));
    QVERIFY(wsIpc.activateOnOutput(QStringLiteral("DP2-Ipc"), QStringLiteral("DP-2")));

    QVERIFY(wsIpc.setMode(QStringLiteral("global")));
    QCOMPARE(wsIpc.settings().value(QStringLiteral("count")).toInt(), 1);
    QCOMPARE(wsIpc.settings().value(QStringLiteral("dynamic")).toBool(), false);

    const ViewId vid = createMappedTestView(comp, dp1, ws1, RectI{50, 50, 400, 300}, "IpcWin");
    QVERIFY(vid.isValid());
    const QString winIdStr = QString::number(vid.raw);
    QVERIFY(winIpc.setWorkspaces(winIdStr, {QStringLiteral("1"), QStringLiteral("3")}));
    const QVariantList wins = winIpc.list();
    QCOMPARE(wins.size(), 1);
    const QVariantList winWsList = wins.front().toMap().value(QStringLiteral("workspaces")).toList();
    QCOMPARE(winWsList.size(), 2);

    // Check list() metadata (index, output, windowCount).
    const QVariantList listed = wsIpc.list();
    QVERIFY(listed.size() >= 4);
    bool sawWs3Count = false;
    for (const QVariant& item : listed) {
        const QVariantMap m = item.toMap();
        if (m.value(QStringLiteral("number")).toInt() == 3) {
            QCOMPARE(m.value(QStringLiteral("index")).toInt(), 2);
            QCOMPARE(m.value(QStringLiteral("windowCount")).toInt(), 1);
            sawWs3Count = true;
        }
    }
    QVERIFY(sawWs3Count);

    QVERIFY(wsIpc.activate(QStringLiteral("1")));
    QVERIFY(!wsIpc.activateDirection(QStringLiteral("down")).value(QStringLiteral("changed")).toBool());
    QVERIFY(wsIpc.activate(QStringLiteral("2")));
    QVERIFY(wsIpc.activateDirection(QStringLiteral("right")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeWorkspace(), ws3);
    // Focusing a window pinned to the active workspace keeps ws3 active.
    QVERIFY(winIpc.focus(winIdStr));
    QCOMPARE(comp.activeWorkspace(), ws3);

    QVERIFY(winIpc.setSticky(winIdStr, true));
    const ViewHot* const vidHot = comp.views().hot(vid);
    QVERIFY(vidHot != nullptr);
    QVERIFY(vidHot->sticky);
    QVERIFY(winIpc.unpinFromWorkspace(winIdStr, QStringLiteral("3")));
    QCOMPARE(comp.viewWorkspaces(vid).size(), std::size_t{1});
    QVERIFY(!winIpc.unpinFromWorkspace(winIdStr, QStringLiteral("1")));
}

namespace {

/// A compositor with outputs of 1920x1080 side by side and with no animations.
struct RowFixture
{
    explicit RowFixture(int outputs, const WorkspaceConfig& config)
    {
        std::vector<OutputSpec> specs;
        for (int i = 0; i < outputs; ++i) {
            specs.push_back(OutputSpec{"DP-" + std::to_string(i + 1), 1920, 1080, 60000, 1920 * i, 0, 1.0});
        }
        ok = rtDir.isValid() && comp.init(std::make_unique<HeadlessBackend>(std::move(specs)));
        EffectsConfig fx = comp.effectsConfig();
        fx.animationsEnabled = false;
        comp.setEffectsConfig(fx);
        comp.setWorkspaceConfig(config);
    }
    ~RowFixture()
    {
        comp.shutdown();
    }
    ViewId window(WorkspaceId workspace, int output = 0)
    {
        const ViewId view = createMappedTestView(comp, comp.outputs().ids()[static_cast<std::size_t>(output)],
                                                 workspace, RectI{50 + 1920 * output, 50, 400, 300}, "RowWin");
        comp.applyCommits();
        return view;
    }
    std::vector<WorkspaceId> row()
    {
        comp.applyCommits();
        const auto& order = comp.orderedWorkspaces();
        return {order.begin(), order.end()};
    }
    ScopedRuntimeDir rtDir;
    Compositor comp;
    bool ok = false;
};

} // namespace

void TestPhase14Workspaces::dynamicWorkspacesKeepOneEmptyAtTheEnd()
{
    RowFixture f(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(f.ok);
    const WorkspaceId first = f.comp.activeWorkspace();
    QCOMPARE(f.row(), (std::vector<WorkspaceId>{first}));
    QVERIFY(f.comp.workspaces().cold(first)->name.empty());

    // A window makes the first one busy, and an empty one comes after it.
    const ViewId a = f.window(first);
    std::vector<WorkspaceId> row = f.row();
    QCOMPARE(row.size(), std::size_t{2});
    QCOMPARE(row[0], first);
    const WorkspaceId second = row[1];

    // Look at the empty one: nothing more comes. A window there gives the next empty one.
    QVERIFY(f.comp.activateWorkspace(second));
    QCOMPARE(f.row(), (std::vector<WorkspaceId>{first, second}));
    const ViewId b = f.window(second);
    row = f.row();
    QCOMPARE(row.size(), std::size_t{3});
    const WorkspaceId third = row[2];

    // The first one loses its window and is not current, so it goes away and the numbers close up.
    QVERIFY(f.comp.moveViewToWorkspace(a, second));
    QCOMPARE(f.row(), (std::vector<WorkspaceId>{second, third}));
    QCOMPARE(f.comp.workspaces().hot(second)->number, std::uint32_t{1});
    QCOMPARE(f.comp.workspaces().hot(third)->index, std::uint32_t{1});

    // The windows go to the last one. The current one is empty now and stays while the user looks at it.
    QVERIFY(f.comp.moveViewToWorkspace(a, third));
    QVERIFY(f.comp.moveViewToWorkspace(b, third));
    row = f.row();
    QCOMPARE(row.size(), std::size_t{3});
    QCOMPARE(row[0], second);
    QVERIFY(f.comp.activateWorkspace(third));
    row = f.row();
    QCOMPARE(row.size(), std::size_t{2});
    QCOMPARE(row[0], third);

    // A sticky window is on each workspace and keeps none.
    QVERIFY(f.comp.setViewSticky(a, true));
    QVERIFY(f.comp.setViewSticky(b, true));
    QCOMPARE(f.row(), (std::vector<WorkspaceId>{third}));
}

void TestPhase14Workspaces::dynamicWorkspacesKeepNamedPinnedAndShown()
{
    RowFixture f(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(f.ok);
    WorkspacesIpcTarget ipc(&f.comp, nullptr, nullptr);
    const WorkspaceId first = f.comp.activeWorkspace();
    QCOMPARE(ipc.list().first().toMap().value(QStringLiteral("name")).toString(), QString());

    // `create` with no name gives the empty one that the row has.
    (void)f.window(first);
    const int spare = ipc.create().value(QStringLiteral("number")).toInt();
    QCOMPARE(spare, 2);
    QCOMPARE(f.row().size(), std::size_t{2});

    // An empty workspace with a name stays, and so does one with a pin.
    QVERIFY(ipc.rename(QStringLiteral("2"), QStringLiteral(" Mail ")));
    QCOMPARE(f.row().size(), std::size_t{3});
    QCOMPARE(ipc.list().at(1).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("Mail"));
    QVERIFY(ipc.setPinned(QStringLiteral("3"), true));
    QCOMPARE(f.row().size(), std::size_t{4});

    // Without them, both go away.
    QVERIFY(ipc.rename(QStringLiteral("Mail"), QString()));
    QVERIFY(ipc.setPinned(QStringLiteral("3"), false));
    QCOMPARE(f.row().size(), std::size_t{2});
    QVERIFY(!ipc.rename(QStringLiteral("1"), QString(200, QLatin1Char('x'))));

    // The workspace that a slide leaves stays until the slide ends.
    QVERIFY(f.comp.activateWorkspace(f.row()[1]));
    const ViewId moved = f.window(f.row()[1]);
    const WorkspaceId last = f.row()[2];
    EffectsConfig fx = f.comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 100;
    f.comp.setEffectsConfig(fx);
    const WorkspaceId left = f.comp.activeWorkspace();
    QVERIFY(f.comp.moveViewToWorkspace(moved, last));
    QVERIFY(f.comp.activateWorkspace(last));
    f.comp.applyCommits();
    QCOMPARE(f.comp.workspaceStream().mode, WorkspaceStreamMode::SwitchSlide);
    QVERIFY(f.comp.workspaces().alive(left));
}

/// The overview keeps the workspace that the user selected, also when its last window goes away.
void TestPhase14Workspaces::overviewKeepsTheSelectedWorkspace()
{
    RowFixture f(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(f.ok);
    const WorkspaceId first = f.comp.activeWorkspace();
    (void)f.window(first);
    const WorkspaceId second = f.row().back();
    const ViewId moved = f.window(second);
    (void)f.window(f.row().back());
    QCOMPARE(f.row().size(), std::size_t{4});
    f.comp.setWorkspaceOverview(true);
    f.comp.injectKey(100, KEY_RIGHT, true);
    f.comp.injectKey(101, KEY_RIGHT, false);
    QCOMPARE(f.comp.workspaceStream().overviewSelectedWorkspace, second);
    QVERIFY(f.comp.moveViewToWorkspace(moved, first));
    f.comp.applyCommits();
    QCOMPARE(f.comp.workspaceStream().overviewSelectedWorkspace, second);
    f.comp.setWorkspaceOverview(false);
    f.comp.applyCommits();
    QVERIFY(!f.comp.workspaces().alive(second));
}

/// With a fixed count, an output that goes away and returns leaves the count as it is.
void TestPhase14Workspaces::fixedCountSurvivesAnOutputThatReturns()
{
    RowFixture f(2, WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .count = 4});
    QVERIFY(f.ok);
    QCOMPARE(f.row().size(), std::size_t{8});
    for (int i = 0; i < 2; ++i) {
        QVERIFY(f.comp.removeOutput(f.comp.outputByName("DP-2")));
        QCOMPARE(f.row().size(), std::size_t{4});
        QVERIFY(f.comp.addOutput(OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0}).isValid());
        QCOMPARE(f.row().size(), std::size_t{8});
    }
}

/// A workspace of the configuration always exists, so nothing removes it.
void TestPhase14Workspaces::configuredWorkspaceStays()
{
    RowFixture f(1, WorkspaceConfig{.dynamic = true, .names = {"Code"}});
    QVERIFY(f.ok);
    const WorkspaceId code = f.row().front();
    (void)f.window(f.row().back());
    QVERIFY(f.comp.isConfiguredWorkspace(code));
    QVERIFY(!f.comp.removeWorkspace(code));
    QVERIFY(f.comp.workspaces().alive(code));
}

/// A window that leaves all workspaces stays on the one that shows, also when its own workspace is gone.
void TestPhase14Workspaces::unstickyWindowStaysInView()
{
    RowFixture f(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(f.ok);
    (void)f.window(f.comp.activeWorkspace());
    const WorkspaceId second = f.row().back();
    (void)f.window(second);
    const WorkspaceId third = f.row().back();
    const ViewId sticky = f.window(third);
    QVERIFY(f.comp.setViewSticky(sticky, true));
    QVERIFY(f.comp.activateWorkspace(second));
    QCOMPARE(f.row().size(), std::size_t{3});
    QVERIFY(f.comp.setViewSticky(sticky, false));
    QCOMPARE(f.comp.views().hot(sticky)->workspace, second);
}

/// The ids of two sessions differ, so that saved settings follow the place and not another workspace.
void TestPhase14Workspaces::workspaceIdsAreOfOneSession()
{
    RowFixture a(1, WorkspaceConfig{.dynamic = true});
    RowFixture b(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(a.ok && b.ok);
    QVERIFY(a.comp.workspaces().cold(a.row().front())->uuid != b.comp.workspaces().cold(b.row().front())->uuid);
}

/// With a row for each output, a saved workspace returns to its own output whatever its number was.
void TestPhase14Workspaces::sessionRestoreKeepsTheOutput()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProjectSessionStore store(dir.path());
    const WorkspaceConfig config{.mode = WorkspaceSwitchMode::PerOutput, .dynamic = true};
    const auto onOutput = [](RowFixture& f, std::size_t output) {
        std::vector<WorkspaceId> ids;
        for (const WorkspaceId wid : f.row()) {
            if (f.comp.workspaces().hot(wid)->output == f.comp.outputs().ids()[output]) {
                ids.push_back(wid);
            }
        }
        return ids;
    };
    {
        // The second output gets its spare first.
        RowFixture f(2, config);
        QVERIFY(f.ok);
        (void)f.window(onOutput(f, 1).front(), 1);
        (void)f.window(onOutput(f, 0).front(), 0);
        (void)f.window(onOutput(f, 1).back(), 1);
        QVERIFY(store.saveSession(f.comp, QStringLiteral("outputs")));
    }
    // The windows open in the same order, so each one gets the id that the session has for it. One more workspace on
    // the first output moves the numbers.
    RowFixture f(2, config);
    QVERIFY(f.ok);
    QVERIFY(f.comp.setWorkspacePinned(f.comp.createWorkspace("Extra", f.comp.outputs().ids()[0]), true));
    const ViewId one = f.window(onOutput(f, 1).front(), 1);
    (void)f.window(onOutput(f, 0).front(), 0);
    const ViewId two = f.window(onOutput(f, 1).front(), 1);
    const auto restored = store.restoreSession(f.comp, QStringLiteral("outputs"));
    QVERIFY2(restored.ok, qPrintable(restored.error));
    QCOMPARE(restored.matchedWindows, 3);
    const OutputId right = f.comp.outputs().ids()[1];
    QCOMPARE(f.comp.views().hot(one)->output, right);
    QCOMPARE(f.comp.views().hot(two)->output, right);
    QCOMPARE(f.comp.workspaces().hot(f.comp.views().hot(two)->workspace)->output, right);
}

/// Each output shows the same row in the global mode, and one of them has the name field.
void TestPhase14Workspaces::renameFieldIsOnOneOutput()
{
    RowFixture f(2, WorkspaceConfig{.dynamic = true});
    QVERIFY(f.ok);
    (void)f.window(f.comp.activeWorkspace());
    f.comp.setWorkspaceOverview(true);
    f.comp.injectPointerMotionAbsolute(1, 1920 + 900, 500);
    f.comp.setOverviewRenamedWorkspace(f.comp.activeWorkspace());
    const OutputId right = f.comp.outputs().ids()[1];
    QCOMPARE(f.comp.workspaceStream().overviewRenamedOutput, right);

    // The field goes to the other output when the user asks for it there.
    const OutputId left = f.comp.outputs().ids()[0];
    f.comp.injectPointerMotionAbsolute(2, 900, 500);
    f.comp.setOverviewRenamedWorkspace(f.comp.activeWorkspace());
    QCOMPARE(f.comp.workspaceStream().overviewRenamedOutput, left);

    // With a row for each output, the field is where the workspace is, and it goes with that output.
    RowFixture g(2, WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .dynamic = true});
    QVERIFY(g.ok);
    const OutputId first = g.comp.outputs().ids()[0];
    const OutputId second = g.comp.outputs().ids()[1];
    g.comp.setWorkspaceOverview(true);
    g.comp.injectPointerMotionAbsolute(1, 900, 500);
    g.comp.setOverviewRenamedWorkspace(g.comp.activeWorkspaceForOutput(second));
    QCOMPARE(g.comp.workspaceStream().overviewRenamedOutput, second);
    QVERIFY(g.comp.workspaceStream().overviewRenamedOutput != first);
    QVERIFY(g.comp.removeOutput(second));
    QVERIFY(!g.comp.overviewRenamedWorkspace().isValid());
}

/// A press on another output closes the menu, and no overlay there gets it.
void TestPhase14Workspaces::overviewMenuTakesThePressOnAnotherOutput()
{
    RowFixture f(2, WorkspaceConfig{});
    QVERIFY(f.ok);
    const OutputId first = f.comp.outputs().ids()[0];
    const ViewId view = f.window(f.comp.activeWorkspace());
    int presses = 0;
    f.comp.setOverlayInputHooks(OverlayInputHooks{
        .userData = &presses,
        .onPointerButton =
            [](void* userData, std::uint32_t, std::uint32_t, bool, double, double) {
                ++*static_cast<int*>(userData);
                return true;
            },
    });
    const auto endHooks = qScopeGuard([&f] {
        f.comp.setOverlayInputHooks({});
    });
    f.comp.setWorkspaceOverview(true);
    QVERIFY(f.comp.createWorkspace("Second").isValid());
    f.comp.openOverviewMenu(first, view, 100, 100);
    QCOMPARE(f.comp.workspaceStream().overviewMenuView, view);
    // Before the menu has a window, a key is not for the overview, and Escape closes only the menu.
    const WorkspaceId selected = f.comp.overviewSelectedWorkspace();
    f.comp.injectKey(1, KEY_PAGEDOWN, true);
    f.comp.injectKey(1, KEY_PAGEDOWN, false);
    QCOMPARE(f.comp.workspaceStream().overviewMenuView, view);
    QCOMPARE(f.comp.overviewSelectedWorkspace(), selected);
    f.comp.injectKey(1, KEY_ESC, true);
    f.comp.injectKey(1, KEY_ESC, false);
    QVERIFY(!f.comp.workspaceStream().overviewMenuView.isValid());
    QVERIFY(f.comp.isWorkspaceOverview());
    f.comp.openOverviewMenu(first, view, 100, 100);
    f.comp.injectPointerMotionAbsolute(1, 1920 + 900, 500);
    // The keys stay with the output of the menu.
    QCOMPARE(f.comp.overviewCursorOutput(), first);
    f.comp.injectPointerButton(2, BTN_LEFT, true);
    f.comp.injectPointerButton(3, BTN_LEFT, false);
    QVERIFY(!f.comp.workspaceStream().overviewMenuView.isValid());
    QCOMPARE(presses, 0);
    QVERIFY(f.comp.isWorkspaceOverview());
}

/// An action can change the workspace of an output that is not the one in use.
void TestPhase14Workspaces::overviewEscapeRestoresEachOutput()
{
    RowFixture f(2, WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput});
    QVERIFY(f.ok);
    f.comp.injectPointerMotionAbsolute(1, 900, 500);
    const OutputId second = f.comp.outputs().ids()[1];
    const WorkspaceId shown = f.comp.activeWorkspaceForOutput(second);
    const WorkspaceId next = f.comp.createWorkspace("Next", second);
    QVERIFY(next.isValid());
    f.comp.setWorkspaceOverview(true);
    QVERIFY(f.comp.activateWorkspace(next, second));
    f.comp.injectKey(2, KEY_ESC, true);
    f.comp.injectKey(3, KEY_ESC, false);
    QVERIFY(!f.comp.isWorkspaceOverview());
    QCOMPARE(f.comp.activeWorkspaceForOutput(second), shown);
}

/// A group keeps its frame over a restore, whatever room its indicator takes then.
void TestPhase14Workspaces::sessionRestoreKeepsTheFrameOfAGroup()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProjectSessionStore store(dir.path());
    const RectI frame{300, 200, 800, 600};
    {
        RowFixture f(1, WorkspaceConfig{});
        QVERIFY(f.ok);
        const ViewId a = f.window(f.comp.activeWorkspace());
        const ViewId b = f.window(f.comp.activeWorkspace());
        QVERIFY(f.comp.setViewGeometry(a, frame));
        QVERIFY(f.comp.addViewToTabGroup(f.comp.createTabGroup(a), b));
        QCOMPARE(f.comp.viewFrameGeometry(a), frame);
        QVERIFY(f.comp.views().hot(a)->geometry != frame);
        QVERIFY(store.saveSession(f.comp, QStringLiteral("group")));
    }
    for (const bool shown : {true, false}) {
        RowFixture f(1, WorkspaceConfig{});
        QVERIFY(f.ok);
        TabIndicatorConfig indicator = f.comp.tabIndicatorConfig();
        indicator.enabled = shown;
        f.comp.setTabIndicatorConfig(indicator);
        const ViewId a = f.window(f.comp.activeWorkspace());
        (void)f.window(f.comp.activeWorkspace());
        const auto restored = store.restoreSession(f.comp, QStringLiteral("group"));
        QVERIFY2(restored.ok, qPrintable(restored.error));
        QCOMPARE(restored.restoredGroups, 1);
        const ViewId active = f.comp.shownTabFor(a);
        QCOMPARE(f.comp.viewFrameGeometry(active), frame);
        QCOMPARE(f.comp.views().hot(active)->geometry != frame, shown);
    }
}

/// A restore puts each window where it was, and it adds no workspace that nobody asked for.
void TestPhase14Workspaces::sessionRestoreKeepsTheRow()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProjectSessionStore store(dir.path());
    const WorkspaceConfig config{.dynamic = false, .count = 4};
    {
        RowFixture f(1, config);
        QVERIFY(f.ok);
        (void)f.window(f.row()[2]);
        QVERIFY(store.saveSession(f.comp, QStringLiteral("row")));
    }
    RowFixture f(1, config);
    QVERIFY(f.ok);
    const WorkspaceId third = f.row()[2];
    const ViewId window = f.window(f.row()[0]);
    QVERIFY(f.comp.setViewSticky(window, true));
    QVERIFY(store.restoreSession(f.comp, QStringLiteral("row")).ok);
    QVERIFY(!f.comp.views().hot(window)->sticky);
    QCOMPARE(f.comp.views().hot(window)->workspace, third);
    QCOMPARE(f.row().size(), std::size_t{4});

    // One live workspace belongs to the user now, so one new one comes, and only once.
    QVERIFY(f.comp.setWorkspaceName(f.row()[1], "Mine"));
    QVERIFY(store.restoreSession(f.comp, QStringLiteral("row")).ok);
    QCOMPARE(f.row().size(), std::size_t{5});
    QVERIFY(store.restoreSession(f.comp, QStringLiteral("row")).ok);
    QCOMPARE(f.row().size(), std::size_t{5});
}

/// An empty workspace with settings stays while the removal would delete them.
void TestPhase14Workspaces::smallerCountKeepsWorkspacesWithSettings()
{
    WorkspaceConfig config{.dynamic = false, .count = 4};
    RowFixture f(1, config);
    QVERIFY(f.ok);
    const std::vector<WorkspaceId> row = f.row();
    WorkspaceId withSettings = row[2];
    PlacementObserver observer;
    observer.userData = &withSettings;
    observer.workspaceHasSettings = [](void* data, WorkspaceId id) {
        return id == *static_cast<WorkspaceId*>(data);
    };
    f.comp.setPlacementObserver(observer);
    (void)f.window(row[3]);
    config.count = 1;
    f.comp.setWorkspaceConfig(config);
    QCOMPARE(f.row(), (std::vector<WorkspaceId>{row[0], row[2], row[3]}));
    f.comp.setPlacementObserver({});
}

/// A configured name goes to the main output, and a request for an empty workspace never gives one in use.
void TestPhase14Workspaces::newWorkspacesGoWhereTheyBelong()
{
    WorkspaceConfig config{.mode = WorkspaceSwitchMode::PerOutput, .dynamic = true};
    RowFixture f(2, config);
    QVERIFY(f.ok);
    const OutputId main = f.comp.primaryOutput();
    QCOMPARE(main, f.comp.outputs().ids()[0]);
    f.comp.focusView(f.window(f.comp.activeWorkspaceForOutput(f.comp.outputs().ids()[1]), 1));
    config.names = {"Mail"};
    f.comp.setWorkspaceConfig(config);
    const auto& order = f.comp.orderedWorkspaces();
    const auto mail = std::find_if(order.begin(), order.end(), [&](WorkspaceId wid) {
        return f.comp.workspaces().cold(wid)->name == "Mail";
    });
    QVERIFY(mail != order.end());
    QCOMPARE(f.comp.workspaces().hot(*mail)->output, main);

    // The row does not settle while the cube shows.
    RowFixture g(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(g.ok);
    (void)g.window(g.comp.activeWorkspace());
    const WorkspaceId spare = g.comp.spareWorkspace({});
    QCOMPARE(spare, g.row().back());
    g.comp.setWorkspaceCube(true);
    (void)g.window(spare);
    const WorkspaceId next = g.comp.spareWorkspace({});
    QVERIFY(next != spare);
    QVERIFY(g.comp.setWorkspaceName(next, "Mail"));
    QVERIFY(g.comp.spareWorkspace({}) != next);
    g.comp.setWorkspaceCube(false);
}

/// Each saved workspace gets a live workspace of its own, whatever names and numbers the live ones have.
void TestPhase14Workspaces::sessionRestoreKeepsWorkspacesApart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProjectSessionStore store(dir.path());
    {
        // Saved: an unnamed workspace with a window, "web" with a window, "mail".
        RowFixture f(1, WorkspaceConfig{.dynamic = true});
        QVERIFY(f.ok);
        (void)f.window(f.comp.activeWorkspace());
        const WorkspaceId web = f.row().back();
        QVERIFY(f.comp.setWorkspaceName(web, "web"));
        (void)f.window(web);
        QVERIFY(f.comp.setWorkspaceName(f.row().back(), "mail"));
        QVERIFY(store.saveSession(f.comp, QStringLiteral("apart")));
    }
    // Live: "web" has the number of the unnamed one, and it has both windows.
    RowFixture f(1, WorkspaceConfig{.dynamic = true});
    QVERIFY(f.ok);
    const WorkspaceId web = f.comp.activeWorkspace();
    QVERIFY(f.comp.setWorkspaceName(web, "web"));
    const ViewId a = f.window(web);
    const ViewId b = f.window(web);
    QVERIFY(store.restoreSession(f.comp, QStringLiteral("apart")).ok);
    QCOMPARE(f.comp.views().hot(b)->workspace, web);
    const WorkspaceId other = f.comp.views().hot(a)->workspace;
    QVERIFY(other != web);
    QVERIFY(f.comp.workspaces().cold(other)->name.empty());
    int mails = 0;
    for (const WorkspaceId wid : f.row()) {
        mails += f.comp.workspaces().cold(wid)->name == "mail" ? 1 : 0;
    }
    QCOMPARE(mails, 1);
}

/// A session is restored over a minimized group. Each tab shows after the user brings the group back.
void TestPhase14Workspaces::sessionRestoreOfAMinimizedGroup()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ProjectSessionStore store(dir.path());
    RowFixture f(1, WorkspaceConfig{});
    QVERIFY(f.ok);
    const ViewId a = f.window(f.comp.activeWorkspace());
    const ViewId b = f.window(f.comp.activeWorkspace());
    const TabGroupId group = f.comp.createTabGroup(a);
    QVERIFY(f.comp.addViewToTabGroup(group, b));
    QVERIFY(f.comp.setViewMinimized(f.comp.shownTabFor(a), true));
    QVERIFY(store.saveSession(f.comp, QStringLiteral("minimized")));
    QVERIFY(store.restoreSession(f.comp, QStringLiteral("minimized")).ok);
    const TabGroupId now = f.comp.views().hot(a)->tabGroup;
    QVERIFY(now.isValid());
    QCOMPARE(f.comp.views().hot(b)->tabGroup, now);
    (void)f.comp.setViewMinimized(f.comp.shownTabFor(a), false);
    for (const ViewId tab : {a, b, a}) {
        (void)f.comp.activateTabInGroup(now, tab);
        QCOMPARE(f.comp.shownTabFor(a), tab);
        QVERIFY(!f.comp.views().hot(tab)->minimized);
        QVERIFY(f.comp.isViewVisibleOnActiveWorkspace(tab));
    }
}

void TestPhase14Workspaces::dynamicWorkspacesOfEachOutput()
{
    RowFixture f(2, WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .dynamic = true});
    QVERIFY(f.ok);
    const OutputId dp1 = f.comp.outputs().ids()[0];
    const OutputId dp2 = f.comp.outputs().ids()[1];
    const auto count = [&](OutputId output) {
        int n = 0;
        for (const WorkspaceId wid : f.row()) {
            n += f.comp.workspaces().hot(wid)->output == output ? 1 : 0;
        }
        return n;
    };
    QCOMPARE(count(dp1), 1);
    QCOMPARE(count(dp2), 1);
    (void)f.window(f.comp.activeWorkspaceForOutput(dp2), 1);
    QCOMPARE(count(dp1), 1);
    QCOMPARE(count(dp2), 2);
}

void TestPhase14Workspaces::fixedCountAndConfiguredNames()
{
    WorkspaceConfig config{.dynamic = false, .count = 3};
    RowFixture f(1, config);
    QVERIFY(f.ok);
    QCOMPARE(f.row().size(), std::size_t{3});

    // The step after the last one stops, or goes to the first one when the user wants that.
    QVERIFY(f.comp.activateWorkspace(f.row()[2]));
    QVERIFY(!f.comp.stepWorkspace(WorkspaceDirection::Right));
    config.wrap = true;
    f.comp.setWorkspaceConfig(config);
    QVERIFY(f.comp.stepWorkspace(WorkspaceDirection::Right));
    QCOMPARE(f.comp.activeWorkspace(), f.row()[0]);

    // A smaller count removes the empty ones only.
    const WorkspaceId busy = f.row()[2];
    (void)f.window(busy);
    config.count = 1;
    f.comp.setWorkspaceConfig(config);
    QCOMPARE(f.row(), (std::vector<WorkspaceId>{f.comp.activeWorkspace(), busy}));

    // The names are at the start, in the order of the list.
    config.dynamic = true;
    config.names = {"Code", "Web"};
    f.comp.setWorkspaceConfig(config);
    const auto names = [&]() {
        QStringList out;
        for (const WorkspaceId wid : f.row()) {
            out.append(QString::fromStdString(f.comp.workspaces().cold(wid)->name));
        }
        return out;
    };
    QCOMPARE(names().mid(0, 2), (QStringList{QStringLiteral("Code"), QStringLiteral("Web")}));
    const WorkspaceId code = f.row()[0];

    // A new order moves them, a new name stays on its workspace, and a name that goes frees its workspace.
    config.names = {"Web", "Code"};
    f.comp.setWorkspaceConfig(config);
    QCOMPARE(f.row()[1], code);
    config.names = {"Web", "Editor"};
    f.comp.setWorkspaceConfig(config);
    QCOMPARE(f.row()[1], code);
    QCOMPARE(names().at(1), QStringLiteral("Editor"));
    config.names.clear();
    f.comp.setWorkspaceConfig(config);
    QCOMPARE(names().filter(QRegularExpression(QStringLiteral("."))), QStringList());
}

/// The parts of the overview do not touch, they stay on the work area, and no place depends on the selection.
void TestPhase14Workspaces::overviewLayoutFits()
{
    struct Screen
    {
        RectI output;
        RectI work;
        bool upright;
    };
    const std::array screens{
        Screen{{0, 0, 1920, 1080}, {0, 0, 1920, 1080}, false},
        Screen{{0, 0, 2560, 1440}, {0, 64, 2560, 1376}, false},
        Screen{{1920, 0, 3440, 1440}, {1920, 0, 3440, 1440}, false},
        Screen{{0, 0, 1280, 720}, {0, 48, 1280, 672}, false},
        Screen{{0, 0, 1080, 1920}, {0, 0, 1080, 1920}, true},
    };
    // The message of a refused mode has a place beside the controls, and above them where it does not fit.
    QVERIFY(computeOverviewLayout(screens[0].output, screens[0].work, 3, 0).messageBeside);
    const OverviewLayout narrow = computeOverviewLayout({0, 0, 900, 1400}, {0, 0, 900, 1400}, 3, 0);
    QVERIFY(!narrow.messageBeside);
    QVERIFY(narrow.controls.y - narrow.column.bottom() > 60);
    const OverviewLayout largeText =
        computeOverviewLayout({0, 0, 900, 1400}, {0, 0, 900, 1400}, 3, 0, OverviewMeasures{.messageHeight = 66});
    // With a space below the column, above the message and below it.
    QVERIFY(largeText.controls.y - largeText.column.bottom() >= 66 + 3 * 12);
    for (const Screen& screen : screens) {
        std::optional<OverviewLayout> before;
        for (std::size_t count = 1; count <= 24; ++count) {
            const OverviewLayout layout = computeOverviewLayout(screen.output, screen.work, count, 22);
            QCOMPARE(layout.upright, screen.upright);
            for (const RectI& part : {layout.large, layout.column, layout.controls, layout.slot}) {
                QCOMPARE(part.intersected(screen.work), part);
            }
            QVERIFY(!layout.large.intersects(layout.column));
            QVERIFY(!layout.large.intersects(layout.chips));
            QVERIFY(!layout.controls.intersects(layout.large));
            QVERIFY(!layout.controls.intersects(layout.column));
            // The picture has the shape of the work area.
            QVERIFY(std::abs(layout.picture.width * screen.work.height / screen.work.width - layout.picture.height)
                    <= 1);
            if (before) {
                // A new workspace moves nothing but the cards of an upright output, which are in the center.
                QCOMPARE(layout.large, before->large);
                QCOMPARE(layout.controls, before->controls);
                QCOMPARE(layout.card, before->card);
            }
            before = layout;

            // Each card can come into view, and a part of its neighbor shows.
            for (std::size_t i = 0; i < count; ++i) {
                for (const std::int32_t from : {0, layout.maxOffset()}) {
                    const std::int32_t offset = layout.offsetFor(i, from);
                    const RectI card = layout.cardRect(i, offset);
                    QCOMPARE(card.intersected(layout.column), card);
                    QVERIFY(i == 0 || layout.cardRect(i - 1, offset).intersects(layout.column));
                    QVERIFY(i + 1 == count || layout.cardRect(i + 1, offset).intersects(layout.column));
                }
            }
        }
        // The line of the name follows the text size, and the picture of a card keeps the shape of the work area.
        for (const std::int32_t name : {13, 14, 16}) {
            const OverviewLayout layout =
                computeOverviewLayout(screen.output, screen.work, 3, 22, OverviewMeasures{.nameHeight = name});
            const std::int32_t width = layout.card.width - 2 * kOverviewCardPadding;
            const std::int32_t height = layout.card.height - 2 * kOverviewCardPadding - kOverviewNameGap - name;
            QVERIFY(std::abs(width * screen.work.height / screen.work.width - height) <= 1);
            QCOMPARE(layout.column.intersected(screen.work), layout.column);
        }
        QVERIFY(before->maxOffset() > 0);
        QVERIFY(!before->columnTrack.isEmpty());
        QCOMPARE(computeOverviewLayout(screen.output, screen.work, 2, 22).maxOffset(), 0);
    }
}

/// The row of cards shows only whole cards in the middle of its place, and an arrow at each side when not all fit.
void TestPhase14Workspaces::overviewCardRowShowsWholeCards()
{
    QVERIFY(computeOverviewCardRow(RectI{0, 0, 900, 48}, 0).view.isEmpty());
    for (const std::int32_t width : {300, 640, 900, 1600}) {
        const RectI slot{40, 500, width, 48};
        for (std::size_t count = 1; count < 30; ++count) {
            const OverviewCardRow row = computeOverviewCardRow(slot, count);
            QCOMPARE(row.view.intersected(slot), row.view);
            QVERIFY(std::abs((row.view.x - slot.x) - (slot.right() - row.view.right())) <= 1);
            QCOMPARE((row.view.width + 8) % row.step, 0);
            QVERIFY(row.width <= 220);
            QCOMPARE(row.before.isEmpty(), row.maxOffset() == 0);
            if (row.maxOffset() == 0) {
                QCOMPARE(row.cardRect(count - 1, 0).right(), row.view.right());
                continue;
            }
            QCOMPARE(row.before.intersected(slot), row.before);
            QCOMPARE(row.after.intersected(slot), row.after);
            QVERIFY(!row.before.intersects(row.view) && !row.after.intersects(row.view));
            // The arrows reach each card, and an offset for a card shows all of it.
            std::int32_t offset = 0;
            for (std::size_t i = 0; i < count && offset < row.maxOffset(); ++i) {
                const std::int32_t next = row.pageFrom(offset, 1);
                QVERIFY(next > offset && next - offset <= row.view.width + 8);
                offset = next;
            }
            QCOMPARE(offset, row.maxOffset());
            QCOMPARE(row.pageFrom(0, -1), 0);
            QVERIFY(row.pageFrom(offset, -1) < offset);
            for (std::size_t i = 0; i < count; ++i) {
                const RectI card = row.cardRect(i, row.offsetFor(i, 0));
                QCOMPARE(card.intersected(row.view), card);
            }
        }
    }
}

/// A window in no zone is a card. The pointer opens a card, moves the row with an arrow and picks a zone.
void TestPhase14Workspaces::overviewCardsAndZonesTakeThePointer()
{
    RowFixture f(1, WorkspaceConfig{.count = 2});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const WorkspaceId workspace = f.comp.activeWorkspace();
    const ViewId snapped = f.window(workspace);
    std::vector<ViewId> loose;
    for (int i = 0; i < 12; ++i) {
        loose.push_back(f.window(workspace));
    }
    const RectI work = f.comp.outputs().hot(output)->workArea();
    const RectI left{work.x, work.y, work.width / 2, work.height};
    const RectI right{work.x + work.width / 2, work.y, work.width / 2, work.height};
    QVERIFY(f.comp.setViewGeometry(snapped, left));
    f.comp.focusView(loose.back());
    f.comp.applyCommits();
    f.comp.setOverviewZones(
        {OverviewZones{.output = output,
                       .workspace = workspace,
                       .zones = {{.id = "a", .screen = "DP-1", .frame = left, .number = 1, .occupied = true},
                                 {.id = "b", .screen = "DP-1", .frame = right, .number = 2, .occupied = false}},
                       .loose = loose}});
    struct Put
    {
        ViewId view;
        std::string zone;
    };
    std::vector<Put> puts;
    f.comp.setPlacementObserver(PlacementObserver{
        .userData = &puts,
        .onOverviewZone =
            [](void* userData, ViewId view, OutputId, WorkspaceId, const OverviewZone& zone) {
                static_cast<std::vector<Put>*>(userData)->push_back({view, zone.id});
            },
    });
    const auto endObserver = qScopeGuard([&f] {
        f.comp.setPlacementObserver({});
    });
    const auto press = [&f](double x, double y) {
        f.comp.injectPointerMotionAbsolute(1, x, y);
        f.comp.injectPointerButton(2, BTN_LEFT, true);
        f.comp.injectPointerButton(3, BTN_LEFT, false);
    };
    const auto pressRect = [&press](const RectI& rect) {
        press(rect.x + rect.width / 2.0, rect.y + rect.height / 2.0);
    };
    const auto sectionsNow = [&] {
        return f.comp.overviewSections(output);
    };

    f.comp.setWorkspaceOverview(true);
    OverviewSections sections = sectionsNow();
    QCOMPARE(sections.windows.size(), std::size_t{1});
    QCOMPARE(sections.windows.front().view, snapped);
    QCOMPARE(sections.cards.size(), loose.size());
    QVERIFY(sections.cardRow.maxOffset() > 0);
    // The last window has the focus, so the row shows its card.
    QCOMPARE(sections.selectedView, loose.back());
    QCOMPARE(sections.cardOffset, sections.cardRow.maxOffset());

    // The arrow shows the next one that wants attention, or the next cards.
    f.comp.views().hot(loose[1])->urgent = true;
    sections = sectionsNow();
    QCOMPARE(f.comp.askingOverviewCards(sections, -1), std::vector<std::size_t>{1});
    QVERIFY(f.comp.askingOverviewCards(sections, 1).empty());
    pressRect(sections.cardRow.before);
    sections = sectionsNow();
    QCOMPARE(sections.cardOffset, sections.cardRow.step);
    QVERIFY(f.comp.askingOverviewCards(sections, -1).empty());
    QCOMPARE(sections.selectedView, loose.back());
    pressRect(sections.cardRow.after);
    QVERIFY(f.comp.isWorkspaceOverview());
    QCOMPARE(sectionsNow().cardOffset, sections.cardRow.pageFrom(sections.cardOffset, 1));

    // The wheel moves the cards and not the workspaces.
    for (int i = 0; i < 100; ++i) {
        f.comp.injectPointerAxis(4, WL_POINTER_AXIS_VERTICAL_SCROLL, -15.0);
    }
    QCOMPARE(sectionsNow().cardOffset, 0);
    QCOMPARE(sectionsNow().columnOffset, 0);

    // A press on an empty zone gives it the selected window. A press on the space between the cards does nothing.
    sections = sectionsNow();
    const double zoom = static_cast<double>(sections.layout.picture.width) / sections.layout.area.width;
    const auto pictured = [&](const RectI& rect) {
        return std::pair{sections.layout.picture.x + (rect.x + rect.width / 2.0 - sections.layout.area.x) * zoom,
                         sections.layout.picture.y + (rect.y + rect.height / 2.0 - sections.layout.area.y) * zoom};
    };
    const auto [zoneX, zoneY] = pictured(right);
    press(zoneX, zoneY);
    QCOMPARE(puts.size(), std::size_t{1});
    QCOMPARE(puts.back().view, loose.back());
    QCOMPARE(puts.back().zone, std::string("b"));
    const RectI firstCard = sections.cardRow.cardRect(0, 0);
    press(firstCard.right() + 3.0, firstCard.y + 10.0);
    QVERIFY(f.comp.isWorkspaceOverview());

    // A press at an arrow that does not show, or on a zone with a window beside that window, does nothing.
    QCOMPARE(sections.cardOffset, 0);
    pressRect(sections.cardRow.before);
    QVERIFY(f.comp.isWorkspaceOverview());
    QVERIFY(f.comp.setViewGeometry(snapped, RectI{left.x, left.y, 200, 200}));
    f.comp.applyCommits();
    const auto [besideX, besideY] = pictured(left);
    QVERIFY(!f.comp.overviewHitAt(besideX, besideY).view.isValid());
    press(besideX, besideY);
    QCOMPARE(puts.size(), std::size_t{1});
    QVERIFY(f.comp.isWorkspaceOverview());

    // A card that the user drags to a zone goes there, also when a window is in that zone.
    const auto [takenX, takenY] = pictured(left);
    f.comp.injectPointerMotionAbsolute(10, firstCard.x + 20.0, firstCard.y + 20.0);
    f.comp.injectPointerButton(11, BTN_LEFT, true);
    f.comp.injectPointerMotionAbsolute(12, takenX, takenY);
    QVERIFY(f.comp.overviewDrag().dragging);
    QCOMPARE(f.comp.overviewDrag().hoverZone, 0);
    f.comp.injectPointerButton(13, BTN_LEFT, false);
    QCOMPARE(puts.size(), std::size_t{2});
    QCOMPARE(puts.back().view, loose.front());
    QCOMPARE(puts.back().zone, std::string("a"));
    QVERIFY(f.comp.isWorkspaceOverview());
    QVERIFY(!f.comp.views().hot(snapped)->tabGroup.isValid());

    // The right button selects a window and opens its menu. It does nothing on an empty place.
    const auto rightPress = [&](std::int32_t x, std::int32_t y) {
        f.comp.injectPointerMotionAbsolute(16, x, y);
        f.comp.injectPointerButton(17, BTN_RIGHT, true);
        f.comp.injectPointerButton(18, BTN_RIGHT, false);
    };
    const RectI menuCard = sectionsNow().cardRow.cardRect(1, sectionsNow().cardOffset);
    rightPress(menuCard.x + 20, menuCard.y + 20);
    QCOMPARE(f.comp.workspaceStream().overviewMenuView, loose[1]);
    QCOMPARE(f.comp.workspaceStream().overviewMenuX, menuCard.x + 20);
    QCOMPARE(sectionsNow().selectedView, loose[1]);
    // Nothing behind the menu scrolls.
    const std::int32_t cardsAt = sectionsNow().cardOffset;
    f.comp.injectPointerAxis(19, WL_POINTER_AXIS_VERTICAL_SCROLL, 15.0);
    QCOMPARE(sectionsNow().cardOffset, cardsAt);
    // No overlay shows the menu here, so the next press only closes it.
    f.comp.injectPointerButton(19, BTN_LEFT, true);
    f.comp.injectPointerButton(19, BTN_LEFT, false);
    QVERIFY(!f.comp.workspaceStream().overviewMenuView.isValid());
    QVERIFY(f.comp.isWorkspaceOverview());
    rightPress(sectionsNow().layout.large.x + 1, sectionsNow().layout.large.y + 1);
    QVERIFY(!f.comp.workspaceStream().overviewMenuView.isValid());

    // With Shift, the window makes a tab group with the one in the zone.
    QVERIFY(f.comp.setViewGeometry(snapped, left));
    f.comp.applyCommits();
    const auto dragToTaken = [&](bool withShift) {
        const RectI from = sectionsNow().cardRow.cardRect(1, sectionsNow().cardOffset);
        f.comp.injectPointerMotionAbsolute(20, from.x + 20.0, from.y + 20.0);
        f.comp.injectPointerButton(21, BTN_LEFT, true);
        f.comp.injectPointerMotionAbsolute(22, takenX, takenY);
        QCOMPARE(f.comp.overviewDrag().hoverView, snapped);
        QVERIFY(!f.comp.overviewDragMakesTab());
        f.comp.injectKey(23, KEY_LEFTSHIFT, true);
        QVERIFY(f.comp.overviewDragMakesTab());
        if (!withShift) {
            f.comp.injectKey(24, KEY_LEFTSHIFT, false);
            QVERIFY(!f.comp.overviewDragMakesTab());
        }
        f.comp.injectPointerButton(25, BTN_LEFT, false);
        f.comp.injectKey(26, KEY_LEFTSHIFT, false);
    };
    // A window in fullscreen makes no tab group, so Shift does not promise one.
    QVERIFY(f.comp.canMergeViews(loose[1], snapped));
    QVERIFY(f.comp.setViewFullscreen(loose[1], true));
    QVERIFY(!f.comp.canMergeViews(loose[1], snapped));
    QVERIFY(f.comp.setViewFullscreen(loose[1], false));
    dragToTaken(false);
    QCOMPARE(puts.size(), std::size_t{3});
    QCOMPARE(puts.back().view, loose[1]);
    dragToTaken(true);
    QCOMPARE(puts.size(), std::size_t{3});
    const TabGroupId joined = f.comp.views().hot(snapped)->tabGroup;
    QVERIFY(joined.isValid());
    QCOMPARE(f.comp.views().hot(loose[1])->tabGroup, joined);
    QVERIFY(f.comp.removeViewFromTabGroup(loose[1]));
    f.comp.applyCommits();
    f.comp.focusView(loose.back());
    f.comp.placeInOverviewZone(output, loose.front(), 0);

    // The keys go from the picture to the cards and along them.
    const auto tap = [&f](std::uint32_t code) {
        f.comp.injectKey(100, code, true);
        f.comp.injectKey(101, code, false);
    };
    tap(KEY_RIGHT);
    QCOMPARE(sectionsNow().selectedView, loose[1]);
    for (std::size_t i = 2; i < loose.size(); ++i) {
        tap(KEY_RIGHT);
        QCOMPARE(sectionsNow().selectedView, loose[i]);
    }
    QCOMPARE(sectionsNow().cardOffset, sections.cardRow.maxOffset());
    tap(KEY_UP);
    QCOMPARE(sectionsNow().selectedView, snapped);
    tap(KEY_DOWN);
    QVERIFY(std::ranges::contains(loose, sectionsNow().selectedView));
    // Right on a window goes to the next workspace and not to a card, also when the window is low.
    tap(KEY_UP);
    QVERIFY(f.comp.setViewGeometry(snapped, RectI{left.x, left.y + left.height / 2, left.width, left.height / 2}));
    f.comp.applyCommits();
    tap(KEY_RIGHT);
    QCOMPARE(sectionsNow().selected, std::size_t{1});
    tap(KEY_LEFT);
    QCOMPARE(sectionsNow().selected, std::size_t{0});

    // A press on a card opens its window.
    sections = sectionsNow();
    QCOMPARE(sections.cardOffset, sections.cardRow.maxOffset());
    pressRect(sections.cardRow.cardRect(loose.size() - 1, sections.cardRow.maxOffset()));
    QVERIFY(!f.comp.isWorkspaceOverview());
    QCOMPARE(f.comp.activeView(), loose.back());
}

/// The zone is the one of the output below the pointer. A window goes to a zone only on its own workspace.
void TestPhase14Workspaces::overviewDragsToAZoneOfAnotherOutput_data()
{
    QTest::addColumn<bool>("perOutput");
    QTest::newRow("one row of workspaces for all outputs") << false;
    QTest::newRow("a row of workspaces for each output") << true;
}
void TestPhase14Workspaces::overviewDragsToAZoneOfAnotherOutput()
{
    QFETCH(bool, perOutput);
    WorkspaceConfig config{.count = 2};
    config.mode = perOutput ? WorkspaceSwitchMode::PerOutput : WorkspaceSwitchMode::GlobalSync;
    RowFixture f(2, config);
    QVERIFY(f.ok);
    const std::vector<OutputId> outputs{f.comp.outputs().ids().begin(), f.comp.outputs().ids().end()};
    QCOMPARE(outputs.size(), std::size_t{2});
    const WorkspaceId from = f.comp.activeWorkspaceForOutput(outputs[0]);
    const WorkspaceId to = f.comp.activeWorkspaceForOutput(outputs[1]);
    QCOMPARE(from == to, !perOutput);
    const ViewId dragged = f.window(from);
    std::vector<OverviewZones> zones;
    for (std::size_t i = 0; i < 2; ++i) {
        const RectI work = f.comp.outputs().hot(outputs[i])->workArea();
        zones.push_back({.output = outputs[i],
                         .workspace = i == 0 ? from : to,
                         .zones = {{.id = i == 0 ? "first" : "second", .screen = "DP", .frame = work, .number = 1}},
                         .loose = {}});
    }
    f.comp.setOverviewZones(zones);
    struct Put
    {
        OutputId output;
        std::string zone;
    };
    std::vector<Put> puts;
    f.comp.setPlacementObserver(PlacementObserver{
        .userData = &puts,
        .onOverviewZone =
            [](void* userData, ViewId, OutputId output, WorkspaceId, const OverviewZone& zone) {
                static_cast<std::vector<Put>*>(userData)->push_back({output, zone.id});
            },
    });
    const auto endObserver = qScopeGuard([&f] {
        f.comp.setPlacementObserver({});
    });

    f.comp.setWorkspaceOverview(true);
    const OverviewSections sections = f.comp.overviewSections(outputs[0]);
    QCOMPARE(sections.windows.size(), std::size_t{1});
    const RectI picture = sections.layout.picture;
    const RectI frame = sections.windows.front().frame;
    const double zoom = static_cast<double>(picture.width) / sections.layout.area.width;
    f.comp.injectPointerMotionAbsolute(1, picture.x + (frame.x + 50 - sections.layout.area.x) * zoom,
                                       picture.y + (frame.y + 50 - sections.layout.area.y) * zoom);
    f.comp.injectPointerButton(2, BTN_LEFT, true);
    const RectI target = f.comp.overviewSections(outputs[1]).layout.picture;
    f.comp.injectPointerMotionAbsolute(3, target.x + target.width / 2.0, target.y + target.height / 2.0);
    QVERIFY(f.comp.overviewDrag().dragging);
    QCOMPARE(f.comp.overviewDrag().hoverOutput, outputs[1]);
    QVERIFY(!f.comp.overviewDrag().hoverIsCard);
    QCOMPARE(f.comp.overviewDrag().hoverZone, perOutput ? -1 : 0);
    f.comp.injectPointerButton(4, BTN_LEFT, false);
    if (perOutput) {
        QVERIFY(puts.empty());
        QVERIFY(f.comp.isViewOnWorkspace(dragged, to));
    } else {
        QCOMPARE(puts.size(), std::size_t{1});
        QCOMPARE(puts.front().output, outputs[1]);
        QCOMPARE(puts.front().zone, std::string("second"));
    }
}

/// The placement gives the zones after the overview opened. The row then shows the selected card, and two quick presses
/// on an arrow move it two times.
void TestPhase14Workspaces::overviewCardsComeAfterTheOverviewOpened()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const WorkspaceId workspace = f.comp.activeWorkspace();
    std::vector<ViewId> loose;
    for (int i = 0; i < 16; ++i) {
        loose.push_back(f.window(workspace));
    }
    f.comp.focusView(loose.back());
    f.comp.setWorkspaceOverview(true);
    f.comp.setOverviewZones({OverviewZones{.output = output, .workspace = workspace, .zones = {}, .loose = loose}});
    const OverviewSections sections = f.comp.overviewSections(output);
    QCOMPARE(sections.selectedView, loose.back());
    QCOMPARE(sections.cardOffset, sections.cardRow.maxOffset());

    EffectsConfig effects = f.comp.effectsConfig();
    effects.animationsEnabled = true;
    f.comp.setEffectsConfig(effects);
    const std::int32_t one = sections.cardRow.pageFrom(sections.cardOffset, -1);
    const std::int32_t two = sections.cardRow.pageFrom(one, -1);
    QVERIFY(two < one);
    f.comp.stepOverviewCards(output, -1);
    f.comp.stepOverviewCards(output, -1);
    effects.animationsEnabled = false;
    f.comp.setEffectsConfig(effects);
    f.comp.stepOverviewCards(output, 1);
    QCOMPARE(f.comp.overviewSections(output).cardOffset, sections.cardRow.pageFrom(two, 1));
}

/// A window with its own title bar gets a new title or icon and draws nothing. The overview shows both, so it draws.
void TestPhase14Workspaces::overviewShowsANewTitle()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const ViewId view = f.window(f.comp.activeWorkspace());
    QVERIFY(f.comp.views().hot(view)->ssdBounds.isEmpty());
    OutputFrameScheduler* const scheduler = f.comp.outputScheduler(f.comp.outputs().ids().front());
    for (const bool isOpen : {false, true}) {
        f.comp.setWorkspaceOverview(isOpen);
        scheduler->damagePending = false;
        f.comp.notifyViewMetadataChanged(view);
        QCOMPARE(scheduler->damagePending, isOpen);
    }
}

/// A press on a tab that does not show opens it.
void TestPhase14Workspaces::overviewTabTakesThePress()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const WorkspaceId workspace = f.comp.activeWorkspace();
    const ViewId a = f.window(workspace);
    const ViewId b = f.window(workspace);
    QVERIFY(f.comp.addViewToTabGroup(f.comp.createTabGroup(a), b));
    f.comp.applyCommits();
    f.comp.setWorkspaceOverview(true);
    const OverviewSections sections = f.comp.overviewSections(output);
    QCOMPARE(sections.windows.size(), std::size_t{1});
    const ViewId front = sections.windows.front().view;
    const ViewId behind = front == a ? b : a;
    f.comp.setOverviewTabs(output,
                           {{.output = output, .window = front, .view = front, .place = RectI{4, 20, 40, 20}},
                            {.output = output, .window = front, .view = behind, .place = RectI{50, 20, 40, 20}}});
    const RectI frame = sections.windows.front().frame;
    const double zoom = static_cast<double>(sections.layout.picture.width) / sections.layout.area.width;
    f.comp.injectPointerMotionAbsolute(1, sections.layout.picture.x + (frame.x - sections.layout.area.x) * zoom + 70.0,
                                       sections.layout.picture.y + (frame.y - sections.layout.area.y) * zoom + 30.0);
    f.comp.injectPointerButton(2, BTN_LEFT, true);
    f.comp.injectPointerButton(3, BTN_LEFT, false);
    QVERIFY(!f.comp.isWorkspaceOverview());
    QCOMPARE(f.comp.activeView(), behind);
    QCOMPARE(f.comp.shownTabFor(front), behind);
}

namespace {

/// The draws of the large workspace on @p output.
std::vector<QuadDrawItem> overviewDraws(const Compositor& comp, OutputId output)
{
    FrameArena arena;
    FramePlan plan(arena.resource());
    comp.buildWorkspaceStreamPlan(output, arena, plan);
    if (plan.offscreenPasses.empty()) {
        return {};
    }
    const auto& draws = plan.offscreenPasses.front().draws;
    return {draws.begin(), draws.end()};
}

QuadDrawItem drawOf(const std::vector<QuadDrawItem>& draws, SurfaceId surface)
{
    const auto found = std::ranges::find(draws, surface, &QuadDrawItem::surface);
    return found == draws.end() ? QuadDrawItem{} : *found;
}

/// The edges of the windows, from the lowest window to the highest one.
std::vector<QuadDrawItem> edgesOf(const std::vector<QuadDrawItem>& draws)
{
    std::vector<QuadDrawItem> edges;
    std::ranges::copy_if(draws, std::back_inserter(edges), [](const QuadDrawItem& item) {
        return !item.surface.isValid() && !item.cutoutPixels.isEmpty();
    });
    return edges;
}

} // namespace

void TestPhase14Workspaces::overviewContentStartsBelowTheTitle_data()
{
    QTest::addColumn<double>("scale");
    for (const double scale : {1.0, 1.25, 1.5, 1.75}) {
        QTest::addRow("scale %.2f", scale) << scale;
    }
}

/// The overview draws the title and the tabs over a window, so its content starts below them and ends at its edge.
void TestPhase14Workspaces::overviewContentStartsBelowTheTitle()
{
    QFETCH(const double, scale);
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    QVERIFY(f.comp.setOutputScale(output, scale));
    const ViewId view = f.window(f.comp.activeWorkspace());
    const ViewId behind = f.window(f.comp.activeWorkspace());
    QVERIFY(f.comp.setViewMinimized(behind, true));
    f.comp.setWorkspaceOverview(true);
    // The content has no gap to a title that ends inside a pixel.
    const auto check = [&](int title) {
        const std::vector<QuadDrawItem> draws = overviewDraws(f.comp, output);
        const auto found = std::ranges::find_if(draws, [](const QuadDrawItem& item) {
            return item.surface.isValid();
        });
        QVERIFY(found != draws.end());
        const QuadDrawItem content = *found;
        const std::vector<QuadDrawItem> edges = edgesOf(draws);
        QVERIFY(!edges.empty());
        const RectI edge = edges.front().dstPixels;
        QCOMPARE(content.dstPixels.y - edge.y, static_cast<int>(std::floor((1 + title) * scale)));
        QCOMPARE(content.dstPixels.bottom(), edge.bottom());
        QCOMPARE(content.srcUv[3], static_cast<float>(content.dstPixels.height) / static_cast<float>(edge.height));
    };
    check(kOverviewTitleHeight);
    if (QTest::currentTestFailed()) {
        return;
    }
    // The corners of the window are not outside of its edge.
    const std::vector<QuadDrawItem> draws = overviewDraws(f.comp, output);
    const std::array<std::uint16_t, 4> corners = drawOf(draws, f.comp.views().hot(view)->surface).cornerRadiiPx;
    const std::uint16_t radius = edgesOf(draws).front().cornerRadiiPx[2];
    QVERIFY(radius > 0);
    QCOMPARE(corners,
             (std::array<std::uint16_t, 4>{0, 0, static_cast<std::uint16_t>(radius + 1),
                                           static_cast<std::uint16_t>(radius + 1)}));
    QVERIFY(f.comp.setViewMinimized(behind, false));
    const TabGroupId group = f.comp.createTabGroup(view);
    QVERIFY(group.isValid());
    QVERIFY(f.comp.addViewToTabGroup(group, behind));
    check(kOverviewTitleHeight + kOverviewTabsHeight);
}

/// The content goes below the title with the zoom, and nothing of it goes away in one step. A popup stays whole.
void TestPhase14Workspaces::overviewContentMovesWithTheZoom()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const ViewId view = f.window(f.comp.activeWorkspace());
    const SurfaceId content = f.comp.views().hot(view)->surface;
    const auto place = [&f](SurfaceId surface, const RectI& geometry) {
        SurfaceHot* const hot = f.comp.surfaces().hot(surface);
        hot->committed.mapped = true;
        hot->committed.isSinglePixel = true;
        hot->committed.surfaceWidth = geometry.width;
        hot->committed.surfaceHeight = geometry.height;
        f.comp.scene().setGeometry(hot->containerNode, geometry);
        f.comp.scene().setGeometry(hot->contentNode, RectI{0, 0, geometry.width, geometry.height});
        f.comp.scene().setEnabled(hot->containerNode, true);
        f.comp.scene().setEnabled(hot->contentNode, true);
    };
    // The client draws a shadow of 20 pixels below its frame, and a menu that ends below the window.
    place(content, RectI{0, 0, 400, 320});
    const SurfaceId menu = f.comp.createSurface(nullptr);
    const RectI menuRect{50, 250, 100, 200};
    QVERIFY(f.comp
                .createXdgPopup(f.comp.createXdgSurface(menu, nullptr), f.comp.surfaces().hot(content)->xdgSurface,
                                positionerAt(menuRect), nullptr)
                .isValid());
    place(menu, menuRect);
    // A part of the window that ends above the end of its frame.
    const SurfaceId part = f.comp.createSurface(nullptr);
    QVERIFY(f.comp.createSubsurface(part, content, nullptr).isValid());
    place(part, RectI{10, 100, 60, 180});

    f.comp.beginOverviewInteractiveZoom();
    for (const float progress : {0.0f, 0.01f, 0.5f, 0.99f, 1.0f}) {
        f.comp.updateOverviewInteractiveZoom(progress);
        std::vector<WorkspaceStreamTile> tiles;
        f.comp.computeOverviewTiles(output, tiles);
        const double zoom = static_cast<double>(tiles.front().zoomScale);
        const std::vector<QuadDrawItem> draws = overviewDraws(f.comp, output);
        const RectI shown = drawOf(draws, content).dstPixels;
        const RectI popup = drawOf(draws, menu).dstPixels;
        const auto px = [zoom](double value) {
            return static_cast<int>(std::lround(value * zoom));
        };
        const int by = static_cast<int>(std::lround((1 + kOverviewTitleHeight) * static_cast<double>(progress)));
        QCOMPARE(shown.y, px(50) + by);
        const double wholeEnd = px(50 + 320);
        const double frameEnd = px(50 + 300);
        QCOMPARE(shown.bottom(), static_cast<int>(std::llround(wholeEnd + (frameEnd - wholeEnd) * progress)));
        QCOMPARE(popup, (RectI::fromEdges(px(100), px(300) + by, px(200), px(500) + by)));
        // It goes away only where it comes to the end of the frame.
        const RectI partShown = drawOf(draws, part).dstPixels;
        QCOMPARE(partShown.y, px(50 + 100) + by);
        QCOMPARE(partShown.bottom(), std::min(px(50 + 280) + by, px(50 + 300)));
    }
}

void TestPhase14Workspaces::overviewCutsTheShadowOfAClient_data()
{
    QTest::addColumn<bool>("hasTitleBar");
    QTest::newRow("no title bar") << false;
    QTest::newRow("title bar of the compositor") << true;
}

/// The client draws a shadow around its frame. The open overview shows nothing of it, and the frame has the corners of
/// the edge. The cut comes with the zoom, also when the title bar of the window leaves nothing to move.
void TestPhase14Workspaces::overviewCutsTheShadowOfAClient()
{
    QFETCH(const bool, hasTitleBar);
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const ViewId view = f.window(f.comp.activeWorkspace());
    const SurfaceId content = f.comp.views().hot(view)->surface;
    if (hasTitleBar) {
        DecorationStyle style = f.comp.decorationStyle();
        style.enabled = true;
        f.comp.setDecorationStyle(style);
        f.comp.setDecorationMode(DecorationMode::ServerSide);
        f.comp.setViewServerDecorations(view, true);
        f.comp.applyCommits();
        QVERIFY(f.comp.viewDecorationInsets(view).top > kOverviewTitleHeight / 2);
    }
    SurfaceHot* const hot = f.comp.surfaces().hot(content);
    const RectI frame = f.comp.scene().hot(hot->containerNode)->localGeometry;
    // The frame starts at 30, 25 in the surface.
    hot->committed.surfaceWidth = frame.width + 60;
    hot->committed.surfaceHeight = frame.height + 70;
    f.comp.xdgSurfaces().hot(hot->xdgSurface)->effectiveGeometry = RectI{30, 25, frame.width, frame.height};
    f.comp.scene().setGeometry(hot->containerNode, RectI{-30, -25, frame.width + 60, frame.height + 70});
    f.comp.scene().setGeometry(hot->contentNode, RectI{0, 0, frame.width + 60, frame.height + 70});

    f.comp.beginOverviewInteractiveZoom();
    f.comp.updateOverviewInteractiveZoom(1.0f);
    std::vector<QuadDrawItem> draws = overviewDraws(f.comp, output);
    if (!hasTitleBar) {
        const QuadDrawItem open = drawOf(draws, content);
        const std::vector<QuadDrawItem> edges = edgesOf(draws);
        QVERIFY(!edges.empty());
        const RectI edge = edges.front().dstPixels;
        QCOMPARE(open.dstPixels.x, edge.x);
        QCOMPARE(open.dstPixels.right(), edge.right());
        QCOMPARE(open.dstPixels.y, edge.y + 1 + kOverviewTitleHeight);
        QCOMPARE(open.dstPixels.bottom(), edge.bottom());
        const auto radius = static_cast<std::uint16_t>(edges.front().cornerRadiiPx[2] + 1);
        QCOMPARE(open.cornerRadiiPx, (std::array<std::uint16_t, 4>{0, 0, radius, radius}));
        // The picture is not stretched: the parts that go have the width of the shadow.
        const float side = 30.0f / static_cast<float>(frame.width + 60);
        QVERIFY(std::abs(open.srcUv[0] - side) < 0.004f);
        QVERIFY(std::abs(open.srcUv[2] - (1.0f - side)) < 0.004f);
        QVERIFY(std::abs(open.srcUv[1] - 25.0f / static_cast<float>(frame.height + 70)) < 0.006f);
        // The first row below the title is a row of the frame, at each place of the window.
        for (int y = 50; y < 90; ++y) {
            QVERIFY(f.comp.setViewGeometry(view, RectI{50, y, 400, 300}));
            f.comp.scene().setGeometry(hot->containerNode, RectI{-30, -25, frame.width + 60, frame.height + 70});
            const float first = drawOf(overviewDraws(f.comp, output), content).srcUv[1];
            QVERIFY2(first >= 25.0f / static_cast<float>(frame.height + 70), qPrintable(QString::number(y)));
        }
    }

    // No step of the zoom cuts more than its part. That is less than 2 pixels, and both edges are at whole pixels.
    QSize last;
    for (int step = 0; step <= 100; ++step) {
        f.comp.updateOverviewInteractiveZoom(static_cast<float>(step) / 100.0f);
        draws = overviewDraws(f.comp, output);
        const RectI shown = drawOf(draws, content).dstPixels;
        if (step > 0) {
            QVERIFY2(std::abs(shown.width - last.width()) <= 4, qPrintable(QString::number(step)));
            QVERIFY2(std::abs(shown.height - last.height()) <= 4, qPrintable(QString::number(step)));
        }
        last = QSize(shown.width, shown.height);
    }
}

/// The selected window and the one below the pointer have an accent edge. The others have a quiet line, also the window
/// that the user drags.
void TestPhase14Workspaces::overviewEdgesShowTheState()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const ViewId quiet = f.window(f.comp.activeWorkspace());
    const ViewId selected = f.window(f.comp.activeWorkspace());
    QVERIFY(f.comp.setViewGeometry(selected, RectI{900, 50, 400, 300}));
    f.comp.focusView(selected);
    f.comp.applyCommits();
    f.comp.setWorkspaceOverview(true);
    const OverviewSections sections = f.comp.overviewSections(output);
    QCOMPARE(sections.selectedView, selected);
    QCOMPARE(sections.windows.front().view, quiet);

    const DecorationStyle& style = f.comp.decorationStyle();
    const std::array<float, 4>& accent = style.accentColor;
    // The ground of the large card has 20 percent of the accent color.
    const std::array<float, 4> line =
        colorOver(style.inactiveBorderColor,
                  colorOver({accent[0], accent[1], accent[2], 0.2f}, colorOver(style.shadeColor, style.desktopColor)));
    const auto compare = [&](bool isAccent) {
        const std::vector<QuadDrawItem> edges = edgesOf(overviewDraws(f.comp, output));
        // The windows of a client that draws its own border have one ring each.
        QCOMPARE(edges.size(), std::size_t{2});
        const std::array<float, 4>& color = isAccent ? accent : line;
        for (const std::size_t channel : {0U, 1U, 2U}) {
            QCOMPARE(edges.front().colorRgba[channel], color[channel]);
            QCOMPARE(edges.back().colorRgba[channel], accent[channel]);
        }
        QCOMPARE(edges.front().cutoutPixels.x - edges.front().dstPixels.x, isAccent ? 2 : 1);
    };
    compare(false);
    const RectI& picture = sections.layout.picture;
    const RectI& area = sections.layout.area;
    const double zoom = static_cast<double>(picture.width) / area.width;
    const double x = picture.x + (250 - area.x) * zoom;
    const double y = picture.y + (200 - area.y) * zoom;
    f.comp.injectPointerMotionAbsolute(1, x, y);
    QCOMPARE(f.comp.workspaceStream().overviewHoveredView, quiet);
    compare(true);
    // The controls of the overview take the pointer, and then no window is below it.
    f.comp.setOverlayInputHooks(OverlayInputHooks{
        .onPointerMotion =
            [](void*, std::uint32_t, double, double) {
                return true;
            },
    });
    f.comp.injectPointerMotionAbsolute(1, x, y);
    QVERIFY(!f.comp.workspaceStream().overviewHoveredView.isValid());
    f.comp.refreshPointerOverOverlay();
    QVERIFY(!f.comp.workspaceStream().overviewHoveredView.isValid());
    compare(false);
    f.comp.setOverlayInputHooks({});
    f.comp.refreshPointerOverOverlay();
    QCOMPARE(f.comp.workspaceStream().overviewHoveredView, quiet);
    compare(true);
    // The menu covers all windows, and the pointer does not have to move when it closes.
    f.comp.openOverviewMenu(output, f.comp.overviewSections(output).selectedView, 100, 100);
    QVERIFY(f.comp.workspaceStream().overviewMenuView.isValid());
    f.comp.injectPointerMotionAbsolute(1, x, y);
    compare(false);
    f.comp.closeOverviewMenu();
    compare(true);
    // Escape can close the menu before it has a window.
    f.comp.openOverviewMenu(output, f.comp.overviewSections(output).selectedView, 100, 100);
    compare(false);
    f.comp.injectKey(2, KEY_ESC, true);
    f.comp.injectKey(2, KEY_ESC, false);
    QVERIFY(!f.comp.workspaceStream().overviewMenuView.isValid());
    compare(true);
    f.comp.injectPointerButton(2, BTN_LEFT, true);
    f.comp.injectPointerMotionAbsolute(3, x + 40, y + 20);
    QVERIFY(f.comp.overviewDrag().dragging);
    compare(false);
}

/// The controls of the overview do not end the gesture that opens it. After the gesture or the zoom, they are asked.
void TestPhase14Workspaces::overviewAsksTheOverlaysAfterAGesture()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const ViewId view = f.window(f.comp.activeWorkspace());
    QVERIFY(view.isValid());
    bool isOver = false;
    int asked = 0;
    struct Hook
    {
        bool& isOver;
        int& asked;
    } hook{isOver, asked};
    f.comp.setOverlayInputHooks(OverlayInputHooks{
        .userData = &hook,
        .onPointerMotion =
            [](void* userData, std::uint32_t, double, double) {
                auto* const self = static_cast<Hook*>(userData);
                ++self->asked;
                return self->isOver;
            },
        .onPointerButton =
            [](void*, std::uint32_t, std::uint32_t, bool, double, double) {
                return false;
            },
    });
    const auto endHooks = qScopeGuard([&f] {
        f.comp.setOverlayInputHooks({});
    });
    const OutputId output = f.comp.outputs().ids().front();
    f.comp.setWorkspaceOverview(true);
    const OverviewSections sections = f.comp.overviewSections(output);
    const double zoom = static_cast<double>(sections.layout.picture.width) / sections.layout.area.width;
    const double x = sections.layout.picture.x + (250 - sections.layout.area.x) * zoom;
    const double y = sections.layout.picture.y + (200 - sections.layout.area.y) * zoom;
    f.comp.injectPointerMotionAbsolute(1, x, y);
    QCOMPARE(f.comp.workspaceStream().overviewHoveredView, view);
    f.comp.setWorkspaceOverview(false);

    // The controls come below the pointer during the swipe, and a rule asks for the pointer.
    f.comp.injectPointerSwipeBegin(10, 4);
    f.comp.injectPointerSwipeUpdate(20, 0.0, -60.0);
    QVERIFY(f.comp.isOverviewInteractiveZoom());
    isOver = true;
    f.comp.setLayerRules({LayerRule{}});
    QVERIFY(f.comp.isOverviewInteractiveZoom());
    // The mouse can move too, and the swipe goes on.
    f.comp.injectPointerMotionAbsolute(21, x + 1, y);
    QVERIFY(f.comp.isOverviewInteractiveZoom());
    f.comp.injectPointerMotionRelative(22, -1.0, 0.0, -1.0, 0.0);
    QVERIFY(f.comp.isOverviewInteractiveZoom());
    // An overlay that hears of the pointer shows its hover color.
    asked = 0;
    f.comp.refreshPointerOverOverlay();
    QCOMPARE(asked, 0);
    f.comp.injectPointerSwipeUpdate(30, 0.0, -30.0);
    f.comp.injectPointerSwipeEnd(40, false);
    QVERIFY(f.comp.isWorkspaceOverview());
    QVERIFY(!f.comp.workspaceStream().overviewHoveredView.isValid());
    // A canceled gesture leaves the overview open, and it asks too.
    isOver = false;
    f.comp.injectPointerMotionAbsolute(41, x, y);
    QCOMPARE(f.comp.workspaceStream().overviewHoveredView, view);
    f.comp.injectPointerSwipeBegin(50, 4);
    f.comp.injectPointerSwipeUpdate(60, 0.0, 60.0);
    QVERIFY(f.comp.isOverviewInteractiveZoom());
    isOver = true;
    f.comp.injectPointerSwipeEnd(70, true);
    QVERIFY(f.comp.isWorkspaceOverview());
    QVERIFY(!f.comp.workspaceStream().overviewHoveredView.isValid());
    f.comp.setWorkspaceOverview(false);

    // A press takes the pointer from the overlays. The end of the zoom gives it back.
    EffectsConfig fx = f.comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 100;
    f.comp.setEffectsConfig(fx);
    isOver = false;
    std::uint64_t clock = f.comp.currentMonotonicNs();
    f.comp.setClockOverrideNs(clock);
    f.comp.setWorkspaceOverview(true);
    f.comp.injectPointerMotionAbsolute(80, x, y);
    f.comp.injectPointerButton(81, BTN_LEFT, true);
    QVERIFY(f.comp.overviewDrag().active);
    isOver = true;
    // A drag, because a click would open the window.
    f.comp.injectPointerMotionAbsolute(82, x + 40, y + 20);
    f.comp.injectPointerButton(83, BTN_LEFT, false);
    QVERIFY(!f.comp.overviewDrag().active);
    QVERIFY(f.comp.workspaceStream().overviewAnimating);
    asked = 0;
    clock += 200'000'000;
    f.comp.setClockOverrideNs(clock);
    f.comp.advanceOverview(clock);
    QVERIFY(!f.comp.workspaceStream().overviewAnimating);
    QVERIFY(asked > 0);
    QVERIFY(!f.comp.workspaceStream().overviewHoveredView.isValid());

    // Reduced motion ends the zoom at once, and that asks too.
    f.comp.setWorkspaceOverview(false);
    f.comp.advanceOverview(clock += 200'000'000);
    isOver = false;
    f.comp.setClockOverrideNs(clock);
    f.comp.setWorkspaceOverview(true);
    f.comp.injectPointerMotionAbsolute(90, x, y);
    f.comp.injectPointerButton(91, BTN_LEFT, true);
    isOver = true;
    f.comp.injectPointerMotionAbsolute(92, x + 40, y + 20);
    f.comp.injectPointerButton(93, BTN_LEFT, false);
    QVERIFY(f.comp.workspaceStream().overviewAnimating);
    asked = 0;
    f.comp.setReducedMotion(true);
    QVERIFY(!f.comp.workspaceStream().overviewAnimating);
    QVERIFY(asked > 0);
    QVERIFY(!f.comp.workspaceStream().overviewHoveredView.isValid());
}

/// The end of the overview is no motion of the pointer, so focus that follows the mouse does not replace the window
/// that the user chose.
void TestPhase14Workspaces::overviewKeepsTheFocusOfTheChosenWindow()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const ViewId chosen = f.window(f.comp.activeWorkspace());
    const ViewId other = f.window(f.comp.activeWorkspace());
    QVERIFY(f.comp.setViewGeometry(other, RectI{900, 500, 400, 300}));
    f.comp.applyCommits();
    f.comp.injectPointerMotionAbsolute(1, 1000.0, 600.0);
    FocusConfig focus = f.comp.input().focusConfig();
    focus.policy = FocusPolicy::FollowMouse;
    focus.focusFollowsMouseDelayMs = 0;
    f.comp.input().setFocusConfig(focus);
    const auto open = [&] {
        f.comp.focusView(chosen);
        f.comp.setWorkspaceOverview(true);
        QCOMPARE(f.comp.activeView(), chosen);
    };

    open();
    f.comp.setWorkspaceOverview(false);
    QCOMPARE(f.comp.activeView(), chosen);

    // A click opens the chosen window, and the other one is below the pointer then.
    f.comp.focusView(other);
    f.comp.setWorkspaceOverview(true);
    const RectI under = f.comp.views().hot(other)->geometry;
    QVERIFY(f.comp.setViewGeometry(chosen, RectI{150, 150, 1600, 750}));
    f.comp.raiseView(other);
    f.comp.applyCommits();
    const OverviewSections sections = f.comp.overviewSections(f.comp.outputs().ids().front());
    const RectI picture = sections.layout.picture;
    double clickX = 0.0;
    double clickY = 0.0;
    for (int py = picture.y; py < picture.bottom() && clickX == 0.0; py += 10) {
        for (int px = picture.x; px < picture.right(); px += 10) {
            if (under.contains(px, py) && f.comp.overviewHitAt(px, py).view == chosen) {
                clickX = px;
                clickY = py;
                break;
            }
        }
    }
    QVERIFY(clickX > 0.0);
    f.comp.injectPointerMotionAbsolute(2, clickX, clickY);
    f.comp.injectPointerButton(3, BTN_LEFT, true);
    f.comp.injectPointerButton(4, BTN_LEFT, false);
    QVERIFY(!f.comp.isWorkspaceOverview());
    QCOMPARE(f.comp.activeView(), chosen);

    // The overview closes while the user holds a button, and the release is no motion either.
    for (const std::uint32_t button : {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE}) {
        open();
        f.comp.injectPointerButton(3, button, true);
        f.comp.setWorkspaceOverview(false);
        QCOMPARE(f.comp.activeView(), chosen);
        f.comp.injectPointerButton(4, button, false);
        QCOMPARE(f.comp.activeView(), chosen);
        f.comp.injectPointerMotionAbsolute(5, clickX + 1.0, clickY);
        QCOMPARE(f.comp.activeView(), other);
        f.comp.injectPointerMotionAbsolute(5, clickX, clickY);
    }
    f.comp.injectPointerMotionAbsolute(5, 1000.0, 600.0);

    EffectsConfig fx = f.comp.effectsConfig();
    fx.animationsEnabled = true;
    fx.workspaceSwitchMs = 100;
    f.comp.setEffectsConfig(fx);
    std::uint64_t clock = f.comp.currentMonotonicNs();
    const auto step = [&] {
        clock += 200'000'000;
        f.comp.setClockOverrideNs(clock);
        f.comp.advanceOverview(clock);
    };
    f.comp.setClockOverrideNs(clock);
    open();
    step();
    f.comp.setWorkspaceOverview(false);
    step();
    QVERIFY(f.comp.workspaceStream().mode != WorkspaceStreamMode::Overview);
    QCOMPARE(f.comp.activeView(), chosen);

    // The user holds a button until the zoom is over.
    open();
    step();
    f.comp.injectPointerButton(6, BTN_RIGHT, true);
    f.comp.setWorkspaceOverview(false);
    step();
    QVERIFY(f.comp.workspaceStream().mode != WorkspaceStreamMode::Overview);
    f.comp.injectPointerButton(7, BTN_RIGHT, false);
    QCOMPARE(f.comp.activeView(), chosen);

    // Reduced motion ends the zoom at once.
    open();
    step();
    f.comp.injectPointerButton(8, BTN_RIGHT, true);
    f.comp.setWorkspaceOverview(false);
    f.comp.setReducedMotion(true);
    QVERIFY(f.comp.workspaceStream().mode != WorkspaceStreamMode::Overview);
    f.comp.injectPointerButton(9, BTN_RIGHT, false);
    QCOMPARE(f.comp.activeView(), chosen);

    // A swipe that goes back to the start.
    f.comp.injectPointerSwipeBegin(10, 4);
    f.comp.injectPointerSwipeUpdate(20, 0.0, -60.0);
    QVERIFY(f.comp.isOverviewInteractiveZoom());
    f.comp.injectPointerButton(25, BTN_RIGHT, true);
    f.comp.injectPointerSwipeEnd(30, true);
    QVERIFY(f.comp.workspaceStream().mode != WorkspaceStreamMode::Overview);
    f.comp.injectPointerButton(35, BTN_RIGHT, false);
    QCOMPARE(f.comp.activeView(), chosen);

    // The mouse chooses again when it moves.
    f.comp.injectPointerMotionAbsolute(40, 1001.0, 600.0);
    QCOMPARE(f.comp.activeView(), other);

    // A window that waits for the focus loses its turn when the overview opens. Its time ends while the overview
    // closes.
    f.comp.setReducedMotion(false);
    focus.focusFollowsMouseDelayMs = 250;
    f.comp.input().setFocusConfig(focus);
    f.comp.focusView(chosen);
    f.comp.injectPointerMotionAbsolute(50, 1002.0, 600.0);
    f.comp.setWorkspaceOverview(true);
    step();
    f.comp.setWorkspaceOverview(false);
    clock += 60'000'000;
    f.comp.setClockOverrideNs(clock);
    QVERIFY(f.comp.isOverviewAnimating());
    f.comp.advanceInputTimers(clock);
    QCOMPARE(f.comp.activeView(), chosen);

    // The mouse moves while the user still holds a button from the overview. The release does not take the turn away.
    step();
    f.comp.setWorkspaceOverview(true);
    step();
    f.comp.injectPointerButton(60, BTN_RIGHT, true);
    f.comp.setWorkspaceOverview(false);
    step();
    f.comp.injectPointerMotionAbsolute(70, 1001.0, 600.0);
    f.comp.injectPointerButton(80, BTN_RIGHT, false);
    QCOMPARE(f.comp.activeView(), chosen);
    clock += 300'000'000;
    f.comp.setClockOverrideNs(clock);
    f.comp.advanceInputTimers(clock);
    QCOMPARE(f.comp.activeView(), other);
}

/// The mouse chooses again with the first press after the overview: a button of a title bar takes a window away, and
/// the next window below the pointer gets the focus.
void TestPhase14Workspaces::focusFollowsTheMouseAfterATitleBarButton()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const ViewId below = f.window(f.comp.activeWorkspace());
    const ViewId first = f.window(f.comp.activeWorkspace());
    const ViewId top = f.window(f.comp.activeWorkspace());
    QVERIFY(f.comp.setViewGeometry(below, RectI{1100, 350, 400, 300}));
    f.comp.setViewServerDecorations(top, true);
    QVERIFY(f.comp.setViewGeometry(top, RectI{900, 500, 400, 300}));
    f.comp.raiseView(first);
    f.comp.raiseView(top);
    f.comp.applyCommits();
    double x = 0.0;
    double y = 0.0;
    ViewId hit;
    for (int py = 440; py < 500 && x == 0.0; py += 2) {
        for (int px = 900; px < 1300; px += 2) {
            if (f.comp.hitTestDecoration(px, py, hit) == DecorationHitPart::ButtonMinimize) {
                x = px;
                y = py;
                break;
            }
        }
    }
    QVERIFY(x > 0.0);
    f.comp.injectPointerMotionAbsolute(1, x, y);
    FocusConfig focus = f.comp.input().focusConfig();
    focus.policy = FocusPolicy::FollowMouse;
    focus.focusFollowsMouseDelayMs = 0;
    f.comp.input().setFocusConfig(focus);
    f.comp.focusView(first);
    f.comp.setWorkspaceOverview(true);
    f.comp.setWorkspaceOverview(false);
    QCOMPARE(f.comp.activeView(), first);
    f.comp.injectPointerButton(2, BTN_LEFT, true);
    f.comp.injectPointerButton(3, BTN_LEFT, false);
    QVERIFY(f.comp.views().hot(top)->minimized);
    QCOMPARE(f.comp.activeView(), below);
}

/// The end of the cube and of the 3D overview is no motion of the pointer either.
void TestPhase14Workspaces::cubeKeepsTheFocus()
{
    RowFixture f(1, WorkspaceConfig{.count = 2});
    QVERIFY(f.ok);
    const ViewId chosen = f.window(f.comp.activeWorkspace());
    const ViewId other = f.window(f.comp.activeWorkspace());
    QVERIFY(f.comp.setViewGeometry(other, RectI{900, 500, 400, 300}));
    f.comp.applyCommits();
    f.comp.injectPointerMotionAbsolute(1, 1000.0, 600.0);
    FocusConfig focus = f.comp.input().focusConfig();
    focus.policy = FocusPolicy::FollowMouse;
    focus.focusFollowsMouseDelayMs = 0;
    f.comp.input().setFocusConfig(focus);
    f.comp.focusView(chosen);
    f.comp.setWorkspaceCube(true);
    f.comp.injectPointerButton(2, BTN_RIGHT, true);
    f.comp.setWorkspaceCube(false);
    QCOMPARE(f.comp.activeView(), chosen);
    f.comp.injectPointerButton(3, BTN_RIGHT, false);
    QCOMPARE(f.comp.activeView(), chosen);
    f.comp.setWorkspaceOverview3D(true);
    f.comp.injectPointerButton(3, BTN_RIGHT, true);
    f.comp.setWorkspaceOverview3D(false);
    QCOMPARE(f.comp.activeView(), chosen);
    f.comp.injectPointerButton(3, BTN_RIGHT, false);
    QCOMPARE(f.comp.activeView(), chosen);
    f.comp.injectPointerMotionAbsolute(4, 1001.0, 600.0);
    QCOMPARE(f.comp.activeView(), other);
}

/// The compositor covers its own border below a quiet line. A tab group has the place of its indicator at the left, and
/// that is not a border.
void TestPhase14Workspaces::overviewEdgeCoversOnlyABorder()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const ViewId tab = f.window(f.comp.activeWorkspace());
    const ViewId other = f.window(f.comp.activeWorkspace());
    const ViewId selected = f.window(f.comp.activeWorkspace());
    const TabGroupId group = f.comp.createTabGroup(tab);
    QVERIFY(f.comp.addViewToTabGroup(group, other));
    f.comp.focusView(selected);
    f.comp.applyCommits();
    f.comp.setWorkspaceOverview(true);
    QCOMPARE(f.comp.overviewSections(output).selectedView, selected);
    const ViewId shown = f.comp.tabGroups().hot(group)->activeView;
    QVERIFY(f.comp.viewDecorationInsets(shown).left > 0);
    QCOMPARE(edgesOf(overviewDraws(f.comp, output)).size(), std::size_t{2});

    DecorationStyle style = f.comp.decorationStyle();
    style.enabled = true;
    style.borderWidth = 6;
    f.comp.setDecorationStyle(style);
    f.comp.setDecorationMode(DecorationMode::ServerSide);
    f.comp.setViewServerDecorations(shown, true);
    f.comp.applyCommits();
    const std::int32_t border = f.comp.viewDecorationInsets(shown).right;
    QVERIFY(border > 2);
    std::vector<WorkspaceStreamTile> tiles;
    f.comp.computeOverviewTiles(output, tiles);
    const RectI frame = f.comp.overviewSections(output).windows.front().frame;
    const RectI place = overviewPixels(frame, f.comp.outputs().hot(output)->logicalGeometry,
                                       static_cast<double>(tiles.front().zoomScale));
    std::vector<std::int32_t> widths;
    for (const QuadDrawItem& edge : edgesOf(overviewDraws(f.comp, output))) {
        if (edge.dstPixels == place && edge.cutoutPixels.y - place.y == edge.cutoutPixels.x - place.x) {
            widths.push_back(edge.cutoutPixels.x - place.x);
        }
    }
    const auto cover = static_cast<std::int32_t>(std::ceil(border * static_cast<double>(tiles.front().zoomScale)));
    QVERIFY(std::ranges::contains(widths, cover));
    QVERIFY(std::ranges::contains(widths, 1));
}

/// The strip moves by whole pixels. So a scroll changes the size of no window, and the parts of a window stay together.
void TestPhase14Workspaces::overviewStripMovesByWholePixels()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const WorkspaceId workspace = f.comp.activeWorkspace();
    const ViewId near = f.window(workspace);
    const ViewId behind = f.window(workspace);
    const TabGroupId group = f.comp.createTabGroup(near);
    QVERIFY(f.comp.addViewToTabGroup(group, behind));
    const ViewId far = f.window(workspace);
    const ViewId tab = f.comp.tabGroups().hot(group)->activeView;
    // The far window comes into the output after a scroll of 41 pixels.
    f.comp.setOverviewStrips(
        {OverviewStrip{.output = output,
                       .workspace = workspace,
                       .places = {{.view = tab, .x = 300, .y = 8}, {.view = far, .x = 1961, .y = 8}}}});
    f.comp.setWorkspaceOverview(true);
    const SurfaceId farContent = f.comp.views().hot(far)->surface;
    const SurfaceId nearContent = f.comp.views().hot(tab)->surface;
    // The parts of the tab indicator are solid, and have no surface and no hole.
    const auto indicatorOf = [](const std::vector<QuadDrawItem>& draws) {
        std::vector<RectI> places;
        for (const QuadDrawItem& item : draws) {
            if (!item.surface.isValid() && item.cutoutPixels.isEmpty()) {
                places.push_back(item.dstPixels);
            }
        }
        return places;
    };
    std::vector<WorkspaceStreamTile> tiles;
    f.comp.computeOverviewTiles(output, tiles);
    const double zoom = static_cast<double>(tiles.front().zoomScale);
    const std::vector<QuadDrawItem> atStart = edgesOf(overviewDraws(f.comp, output));
    QCOMPARE(atStart.size(), std::size_t{2});
    QVERIFY(drawOf(overviewDraws(f.comp, output), farContent).dstPixels.isEmpty());
    const RectI nearAtStart = drawOf(overviewDraws(f.comp, output), nearContent).dstPixels;
    QVERIFY(!nearAtStart.isEmpty());
    const std::vector<RectI> indicatorAtStart = indicatorOf(overviewDraws(f.comp, output));
    QCOMPARE(indicatorAtStart.size(), std::size_t{2});
    int farShown = 0;

    const RectI large = f.comp.overviewSections(output).layout.large;
    f.comp.injectPointerMotionAbsolute(1, large.x + large.width / 2.0, large.y + large.height / 2.0);
    std::int32_t strip = 0;
    for (int i = 0; i < 100; ++i) {
        f.comp.injectPointerAxis(2, WL_POINTER_AXIS_VERTICAL_SCROLL, 0.3);
        strip = f.comp.overviewSections(output).stripX;
        const std::int32_t by = static_cast<std::int32_t>(std::lround(strip * zoom));
        const std::vector<QuadDrawItem> draws = overviewDraws(f.comp, output);
        const std::vector<QuadDrawItem> edges = edgesOf(draws);
        QCOMPARE(edges.size(), atStart.size());
        for (std::size_t window = 0; window < edges.size(); ++window) {
            QCOMPARE(edges[window].dstPixels, atStart[window].dstPixels.translated(-by, 0));
        }
        QCOMPARE(drawOf(draws, nearContent).dstPixels, nearAtStart.translated(-by, 0));
        std::vector<RectI> indicator = indicatorAtStart;
        for (RectI& part : indicator) {
            part = part.translated(-by, 0);
        }
        QCOMPARE(indicatorOf(draws), indicator);
        if (const RectI content = drawOf(draws, farContent).dstPixels; !content.isEmpty()) {
            ++farShown;
            QCOMPARE(content.x, edges.back().dstPixels.x);
            QCOMPARE(content.width, edges.back().dstPixels.width);
        }
    }
    QVERIFY(strip > 60);
    QVERIFY(farShown > 0);
    for (int i = 0; i < 100; ++i) {
        f.comp.injectPointerAxis(3, WL_POINTER_AXIS_VERTICAL_SCROLL, 15.0);
    }
    const std::vector<QuadDrawItem> atEnd = overviewDraws(f.comp, output);
    QCOMPARE(drawOf(atEnd, farContent).dstPixels.x, edgesOf(atEnd).back().dstPixels.x);
}

/// The wheel moves the column of the workspaces and the strip of the large one. The selection stays.
void TestPhase14Workspaces::overviewScrollsItsParts()
{
    RowFixture f(1, WorkspaceConfig{.count = 12});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const WorkspaceId first = f.comp.activeWorkspace();
    const ViewId near = f.window(first);
    const ViewId far = f.window(first);
    // The engine keeps the window of a column that does not show in a different place than the strip has for it.
    f.comp.setOverviewStrips(
        {OverviewStrip{.output = output,
                       .workspace = first,
                       .places = {{.view = near, .x = 8, .y = 8}, {.view = far, .x = 2400, .y = 8}}}});
    f.comp.setWorkspaceOverview(true);
    OverviewSections sections = f.comp.overviewSections(output);
    QCOMPARE(sections.windows.size(), std::size_t{2});
    QVERIFY(sections.stripScrolls());
    QVERIFY(!sections.stripIsVertical());
    QCOMPARE(sections.stripX, 0);
    QCOMPARE(sections.columnOffset, 0);

    const auto wheel = [&f](const RectI& part, double value) {
        f.comp.injectPointerMotionAbsolute(1, part.x + part.width / 2.0, part.y + part.height / 2.0);
        f.comp.injectPointerAxis(2, WL_POINTER_AXIS_VERTICAL_SCROLL, value);
    };
    wheel(sections.layout.column, 15.0);
    sections = f.comp.overviewSections(output);
    QVERIFY(sections.columnOffset > 0);
    QCOMPARE(sections.stripX, 0);
    QCOMPARE(sections.selected, std::size_t{0});

    for (int i = 0; i < 100; ++i) {
        wheel(sections.layout.large, 15.0);
    }
    sections = f.comp.overviewSections(output);
    QCOMPARE(sections.stripX, sections.content.right() - sections.layout.area.right());
    // The pointer hits the window at the place that the strip has for it.
    const auto window = std::ranges::find(sections.windows, far, &OverviewWindow::view);
    QVERIFY(window != sections.windows.end());
    const RectI shown = sections.shownFrame(*window);
    const double zoom = static_cast<double>(sections.layout.picture.width) / sections.layout.area.width;
    const OverviewHit hit =
        f.comp.overviewHitAt(sections.layout.picture.x + (shown.x - sections.layout.area.x + 20) * zoom,
                             sections.layout.picture.y + (shown.y - sections.layout.area.y + 20) * zoom);
    QCOMPARE(hit.view, far);

    // A selection by the keyboard brings its card into view, and the strip of a different workspace is at its start.
    for (int i = 0; i < 11; ++i) {
        f.comp.injectKey(100, KEY_RIGHT, true);
        f.comp.injectKey(101, KEY_RIGHT, false);
    }
    sections = f.comp.overviewSections(output);
    QCOMPARE(sections.selected, std::size_t{11});
    QCOMPARE(sections.columnOffset, sections.layout.maxOffset());
    QCOMPARE(sections.stripX, 0);

    // A workspace that goes leaves no space after the last card.
    f.comp.setWorkspaceConfig(WorkspaceConfig{.count = 2});
    f.comp.applyCommits();
    QCOMPARE(f.comp.overviewSections(output).columnOffset, 0);
}

/// A click on a window of a strip that the user scrolled makes the engine move to it. The user sees no jump.
void TestPhase14Workspaces::overviewStripKeepsItsPlaceWhenTheEngineMoves()
{
    RowFixture f(1, WorkspaceConfig{.count = 1});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    const WorkspaceId workspace = f.comp.activeWorkspace();
    const ViewId near = f.window(workspace);
    const ViewId far = f.window(workspace);
    const auto setStrip = [&](std::int32_t by, std::int32_t farBy) {
        f.comp.setOverviewStrips(
            {OverviewStrip{.output = output,
                           .workspace = workspace,
                           .places = {{.view = near, .x = 8 - by, .y = 8}, {.view = far, .x = 2400 - farBy, .y = 8}}}});
    };
    setStrip(0, 0);
    f.comp.setWorkspaceOverview(true);
    const RectI large = f.comp.overviewSections(output).layout.large;
    f.comp.injectPointerMotionAbsolute(1, large.x + large.width / 2.0, large.y + large.height / 2.0);
    for (int i = 0; i < 100; ++i) {
        f.comp.injectPointerAxis(2, WL_POINTER_AXIS_VERTICAL_SCROLL, 15.0);
    }
    const auto shownX = [&] {
        const OverviewSections sections = f.comp.overviewSections(output);
        const auto window = std::ranges::find(sections.windows, far, &OverviewWindow::view);
        return window != sections.windows.end() ? sections.shownFrame(*window).x : -1;
    };
    const std::int32_t scrolled = f.comp.overviewSections(output).stripX;
    const std::int32_t before = shownX();
    QVERIFY(scrolled > 0);
    setStrip(scrolled, scrolled);
    QCOMPARE(shownX(), before);
    QCOMPARE(f.comp.overviewSections(output).stripX, 0);

    // A panel that comes at the top moves the work area, and the strip does not scroll.
    f.comp.injectPointerAxis(3, WL_POINTER_AXIS_VERTICAL_SCROLL, -15.0);
    const std::int32_t offset = f.comp.overviewSections(output).stripX;
    f.comp.setOverviewStrips({OverviewStrip{
        .output = output,
        .workspace = workspace,
        .places = {{.view = near, .x = 8 - scrolled, .y = 38}, {.view = far, .x = 2400 - scrolled, .y = 38}}}});
    QCOMPARE(f.comp.overviewSections(output).stripX, offset);
    f.comp.injectPointerAxis(4, WL_POINTER_AXIS_VERTICAL_SCROLL, 15.0);
    setStrip(scrolled, scrolled);
    QCOMPARE(f.comp.overviewSections(output).stripX, 0);

    // One window that moves is not a scroll of the engine.
    setStrip(scrolled, scrolled - 100);
    QCOMPARE(f.comp.overviewSections(output).stripX, 0);
    QCOMPARE(shownX(), before + 100);
}

void TestPhase14Workspaces::overviewScrollsAfterAnOutputCame()
{
    RowFixture f(1, WorkspaceConfig{.count = 2});
    QVERIFY(f.ok);
    f.comp.setWorkspaceOverview(true);
    const OutputId output = f.comp.addOutput(OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0});
    QVERIFY(output.isValid());
    const WorkspaceId workspace = f.comp.activeWorkspaceForOutput(output);
    const ViewId near = f.window(workspace, 1);
    const ViewId far = f.window(workspace, 1);
    f.comp.setOverviewStrips(
        {OverviewStrip{.output = output,
                       .workspace = workspace,
                       .places = {{.view = near, .x = 1928, .y = 8}, {.view = far, .x = 4320, .y = 8}}}});
    f.comp.advanceOverview(16'000'000);
    const RectI large = f.comp.overviewSections(output).layout.large;
    f.comp.injectPointerMotionAbsolute(1, large.x + large.width / 2.0, large.y + large.height / 2.0);
    f.comp.injectPointerAxis(2, WL_POINTER_AXIS_VERTICAL_SCROLL, 15.0);
    QVERIFY(f.comp.overviewSections(output).stripX > 0);
}

/// The outputs share the workspaces by default.
void TestPhase14Workspaces::overviewShowsTheWindowsOfItsOutput()
{
    RowFixture f(2, WorkspaceConfig{.count = 2});
    QVERIFY(f.ok);
    const WorkspaceId workspace = f.comp.activeWorkspace();
    const ViewId left = f.window(workspace, 0);
    const ViewId right = f.window(workspace, 1);
    f.comp.setWorkspaceOverview(true);
    const auto shown = [&f](std::size_t output) {
        std::vector<ViewId> views;
        for (const OverviewWindow& window : f.comp.overviewSections(f.comp.outputs().ids()[output]).windows) {
            views.push_back(window.view);
        }
        return views;
    };
    QCOMPARE(shown(0), (std::vector<ViewId>{left}));
    QCOMPARE(shown(1), (std::vector<ViewId>{right}));
}

/// The user opened the window there while the file had no other output, and did not ask to turn it off.
void TestPhase14Workspaces::windowsLeaveAnOutputThatIsNoLongerKeptOn()
{
    RowFixture f(2, WorkspaceConfig{.count = 2});
    QVERIFY(f.ok);
    const OutputId left = f.comp.outputs().ids().front();
    const OutputId right = f.comp.outputs().ids().back();
    QVERIFY(f.comp.setOutputEnabled(left, false));
    f.comp.setOutputKeptOn(right);
    const ViewId window = f.window(f.comp.activeWorkspace(), 1);
    QCOMPARE(f.comp.views().hot(window)->output, right);
    {
        const OutputChangeScope changes(f.comp);
        f.comp.setOutputKeptOn({});
        QVERIFY(f.comp.setOutputEnabled(right, false));
        QVERIFY(f.comp.setOutputEnabled(left, true));
    }
    const ViewHot& view = *f.comp.views().hot(window);
    QCOMPARE(view.output, left);
    const RectI area = f.comp.outputs().hot(left)->logicalGeometry;
    QVERIFY(view.geometry.x >= area.x && view.geometry.x < area.x + area.width);

    // This one stays on when it is no longer kept on. The user turns it off later, and the window waits there.
    f.comp.setOutputKeptOn(left);
    f.comp.setOutputKeptOn({});
    {
        const OutputChangeScope changes(f.comp);
        QVERIFY(f.comp.setOutputEnabled(right, true));
        QVERIFY(f.comp.setOutputEnabled(left, false));
    }
    QCOMPARE(f.comp.views().hot(window)->output, left);
}

/// A wheel step runs to its end and then draws nothing more, also when one output is off.
void TestPhase14Workspaces::overviewEndsItsScrollsBesideADisabledOutput()
{
    RowFixture f(2, WorkspaceConfig{.count = 12});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    QVERIFY(f.comp.setOutputEnabled(f.comp.outputs().ids().back(), false));
    EffectsConfig fx = f.comp.effectsConfig();
    fx.animationsEnabled = true;
    f.comp.setEffectsConfig(fx);
    f.comp.setReducedMotion(false);
    const OverviewLayout layout = f.comp.overviewSections(output).layout;
    f.comp.injectPointerMotionAbsolute(1, layout.column.x + layout.column.width / 2.0,
                                       layout.column.y + layout.column.height / 2.0);
    // The zoom starts on this clock, so that it is over before the scroll.
    std::uint64_t now = 1'000'000'000;
    f.comp.setClockOverrideNs(now);
    f.comp.setWorkspaceOverview(true);
    const auto run = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            now += 16'666'667;
            f.comp.setClockOverrideNs(now);
            f.comp.advanceOverview(now);
        }
    };
    QVERIFY(!f.comp.workspaceStream().overviewHoveredWorkspace.isValid());
    run(120);
    QVERIFY2(f.comp.workspaceStream().overviewHoveredWorkspace.isValid(), "a card came below the pointer");
    f.comp.injectPointerAxis(2, WL_POINTER_AXIS_VERTICAL_SCROLL, 15.0);
    run(1);
    const std::int32_t first = f.comp.overviewSections(output).columnOffset;
    QVERIFY(first > 0);
    run(120);
    const std::int32_t end = f.comp.overviewSections(output).columnOffset;
    QVERIFY(end > first);
    // The hover follows the cards.
    const OverviewHit below = f.comp.overviewHitAt(f.comp.input().pointerX(), f.comp.input().pointerY());
    QVERIFY(below.isCard);
    QCOMPARE(f.comp.workspaceStream().overviewHoveredWorkspace, below.workspace);
    OutputDamageRing* const damage = f.comp.outputDamageRing(output);
    QVERIFY(damage);
    damage->commitFrame(1);
    run(10);
    QCOMPARE(f.comp.overviewSections(output).columnOffset, end);
    QVERIFY(!damage->hasCurrentDamage());

    // The zoom also ends with a card below the pointer when the user turns the motion off.
    f.comp.setWorkspaceOverview(false);
    run(120);
    f.comp.setWorkspaceOverview(true);
    run(1);
    QVERIFY(!f.comp.workspaceStream().overviewHoveredWorkspace.isValid());
    f.comp.setReducedMotion(true);
    QVERIFY(!f.comp.isOverviewAnimating());
    QVERIFY(f.comp.workspaceStream().overviewHoveredWorkspace.isValid());
}

/// The keys act on the output below the pointer, or on the one where the controls have the keyboard.
void TestPhase14Workspaces::overviewKeysAreForOneOutput()
{
    RowFixture f(2, WorkspaceConfig{.count = 2});
    QVERIFY(f.ok);
    const OutputId left = f.comp.outputs().ids().front();
    const OutputId right = f.comp.outputs().ids().back();
    const WorkspaceId workspace = f.comp.activeWorkspace();
    std::vector<OverviewStrip> strips;
    std::array<ViewId, 2> near;
    std::array<ViewId, 2> far;
    for (int i = 0; i < 2; ++i) {
        const auto at = static_cast<std::size_t>(i);
        near[at] = f.window(workspace, i);
        far[at] = f.window(workspace, i);
        strips.push_back(OverviewStrip{.output = i == 0 ? left : right,
                                       .workspace = workspace,
                                       .places = {{.view = near[at], .x = 1920 * i + 8, .y = 8},
                                                  {.view = far[at], .x = 1920 * i + 2400, .y = 8}}});
    }
    f.comp.setOverviewStrips(std::move(strips));
    f.comp.focusView(near[1]);
    f.comp.focusView(near[0]);
    f.comp.setWorkspaceOverview(true);
    const auto key = [&f](std::uint32_t code) {
        QVERIFY(f.comp.handleOverviewKey(code, 0, 0));
    };
    // The empty edges of the outputs, where the pointer is above nothing.
    f.comp.injectPointerMotionAbsolute(1, 4, 4);
    QCOMPARE(f.comp.overviewSections(left).selectedView, near[0]);

    // The controls of the left output have the keyboard, and the pointer goes to the right output.
    key(KEY_TAB);
    QCOMPARE(f.comp.workspaceStream().overviewControlsOutput, left);
    f.comp.injectPointerMotionAbsolute(2, 1924, 4);
    key(KEY_RIGHT);
    QCOMPARE(f.comp.workspaceStream().overviewSelectedView, far[0]);
    QVERIFY2(f.comp.overviewSections(left).stripX > 0, "the strip of the window did not move");
    QCOMPARE(f.comp.overviewSections(right).stripX, 0);

    // The keyboard cursor follows the pointer to the other output, so both need a new frame.
    OutputDamageRing* const damage = f.comp.outputDamageRing(left);
    QVERIFY(damage);
    damage->commitFrame(1);
    QVERIFY(!damage->hasCurrentDamage());
    f.comp.injectPointerMotionAbsolute(3, 4, 4);
    QVERIFY(damage->hasCurrentDamage());

    // An output that goes off has no controls and no name field.
    key(KEY_TAB);
    key(KEY_F2);
    QCOMPARE(f.comp.workspaceStream().overviewRenamedOutput, left);
    QVERIFY(f.comp.setOutputEnabled(left, false));
    QVERIFY(!f.comp.workspaceStream().overviewControlsOutput.isValid());
    QVERIFY(!f.comp.workspaceStream().overviewRenamedOutput.isValid());
    QCOMPARE(f.comp.overviewFocusOutput(), right);
}

void TestPhase14Workspaces::overviewShowsTheCardThatTheUserRenames()
{
    RowFixture f(1, WorkspaceConfig{.count = 12});
    QVERIFY(f.ok);
    const OutputId output = f.comp.outputs().ids().front();
    f.comp.setWorkspaceOverview(true);
    const std::vector<WorkspaceId> row = f.row();
    QCOMPARE(row.size(), std::size_t{12});
    f.comp.setOverviewRenamedWorkspace(row.back());
    const OverviewSections sections = f.comp.overviewSections(output);
    QCOMPARE(sections.columnOffset, sections.layout.maxOffset());

    // The field stays where it is until the name is ready.
    const RectI column = sections.layout.column;
    f.comp.injectPointerMotionAbsolute(1, column.x + column.width / 2.0, column.y + column.height / 2.0);
    f.comp.injectPointerAxis(2, WL_POINTER_AXIS_VERTICAL_SCROLL, -15.0);
    QCOMPARE(f.comp.overviewSections(output).columnOffset, sections.columnOffset);
    f.comp.setOverviewRenamedWorkspace({});
    f.comp.injectPointerAxis(3, WL_POINTER_AXIS_VERTICAL_SCROLL, -15.0);
    QVERIFY(f.comp.overviewSections(output).columnOffset < sections.columnOffset);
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
    obs.onWorkspaceLayoutModeChanged = [](void* data, WorkspaceId, WorkspaceLayoutMode mode, std::string_view script,
                                          bool) {
        auto* t = static_cast<ModeTracker*>(data);
        ++t->count;
        t->mode = mode;
        t->script = std::string(script);
        return true;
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

    (void)comp.executeBindAction("layout-mode luau custom/spiral.luau");
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Luau);
    QCOMPARE(comp.workspaceLayoutScriptId(ws1), std::string_view("custom/spiral.luau"));
    (void)comp.executeBindAction("layout-mode-next");
    QCOMPARE(comp.workspaceLayoutMode(ws1), WorkspaceLayoutMode::Scroll);

    const QVariantList listed = wsIpc.list();
    QCOMPARE(listed.size(), 4);
    QCOMPARE(listed[0].toMap().value(QStringLiteral("layoutMode")).toString(), QStringLiteral("scroll"));
    QCOMPARE(listed[3].toMap().value(QStringLiteral("layoutMode")).toString(), QStringLiteral("luau"));
    QCOMPARE(listed[3].toMap().value(QStringLiteral("layoutScriptId")).toString(), QStringLiteral("custom/deck.luau"));

    // Verify PlacementController routes workspace layout modes via 1-based workspacePosition and emits signals.
    PlacementControllerOptions pOpts;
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
        comp.appendTabDropTargetDraw(*oh, 0, 0, draws);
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

    // The chip of the tab that is not current is glass over a blur of the windows. With no blur it is solid.
    {
        const TabIndicatorConfig bars = comp.tabIndicatorConfig();
        TabIndicatorConfig chips = bars;
        chips.style = TabIndicatorStyle::Chips;
        comp.setTabIndicatorConfig(chips);
        RectI chipBar;
        std::vector<RectI> chipRects;
        QVERIFY(comp.computeTabIndicatorLayout(gid, chipBar, chipRects));
        const auto chipBlurs = [&] {
            FrameArena arena;
            OutputFramePlan plan(arena.resource());
            OutputDamageRing::DamageList all;
            all.add(comp.outputs().hot(dp1)->logicalGeometry);
            buildOutputFramePlan(comp, dp1, all, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                                 arena, plan);
            std::vector<QuadDrawItem> blurs;
            for (const QuadDrawItem& item : plan.draws) {
                if (item.op == DrawOpKind::BlurBackdrop) {
                    blurs.push_back(item);
                }
            }
            if (plan.hasLiveBlur == blurs.empty() || plan.hasStaticBlur) {
                blurs.clear();
            }
            return blurs;
        };
        const std::vector<QuadDrawItem> blurs = chipBlurs();
        QCOMPARE(blurs.size(), std::size_t{1});
        QCOMPARE(blurs[0].dstPixels, chipRects[0]);
        QCOMPARE(blurs[0].cornerRadiiPx[0], chips.chipRadiusPx);
        QVERIFY(!blurs[0].blur.optimizedStaticBackdrop);
        // A change of the window beside the chip changes the blur of the chip too.
        {
            FrameArena arena;
            OutputFramePlan plan(arena.resource());
            const RectI beside{chipRects[0].x, chipRects[0].y + chipRects[0].height + 4, 8, 2};
            OutputDamageRing::DamageList damage;
            damage.add(beside);
            buildOutputFramePlan(comp, dp1, damage, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), arena, plan);
            const RectI drawn = plan.fbDamageClipsPx.extents();
            QVERIFY(drawn.y < chipRects[0].y + chipRects[0].height);
            QVERIFY(std::any_of(plan.draws.begin(), plan.draws.end(), [&](const QuadDrawItem& item) {
                return item.op == DrawOpKind::BlurBackdrop && item.dstPixels == chipRects[0];
            }));
        }
        QCOMPARE(comp.decorationStyle().chipColor, comp.decorationPalette().shellSurface);
        QVERIFY(comp.decorationStyle().chipColor[3] < 1.0f);

        // Each blur is right below its own chips. The window of another group is between the two.
        {
            const ViewId low = createMappedTestView(comp, dp1, ws1, RectI{1200, 100, 500, 400}, "Low");
            const ViewId high = createMappedTestView(comp, dp1, ws1, RectI{1200, 100, 500, 400}, "High");
            const TabGroupId other = comp.createTabGroup(low);
            QVERIFY(comp.addViewToTabGroup(other, high));
            comp.raiseView(comp.tabGroups().hot(other)->activeView);
            const SurfaceId between = comp.views().hot(comp.tabGroups().hot(other)->activeView)->surface;
            RectI otherBar;
            std::vector<RectI> otherRects;
            QVERIFY(comp.computeTabIndicatorLayout(other, otherBar, otherRects));
            const std::size_t glass = comp.tabGroups().hot(other)->activeView == low ? 1 : 0;
            FrameArena arena;
            OutputFramePlan plan(arena.resource());
            OutputDamageRing::DamageList all;
            all.add(comp.outputs().hot(dp1)->logicalGeometry);
            buildOutputFramePlan(comp, dp1, all, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                                 arena, plan);
            const auto at = [&](const auto& matches) {
                return std::find_if(plan.draws.begin(), plan.draws.end(), matches);
            };
            const auto blurOf = [&](const RectI& chip) {
                return at([&](const QuadDrawItem& item) {
                    return item.op == DrawOpKind::BlurBackdrop && item.dstPixels == chip;
                });
            };
            const auto window = at([&](const QuadDrawItem& item) {
                return item.surface == between;
            });
            const auto end = plan.draws.end();
            QVERIFY(blurOf(chipRects[0]) != end && window != end && blurOf(otherRects[glass]) != end);
            const auto drawnOver = [&](const RectI& bar, const auto& blur) {
                return std::find_if(blur, end, [&](const QuadDrawItem& item) {
                    return item.op != DrawOpKind::BlurBackdrop && item.dstPixels.intersects(bar)
                        && !item.node.isValid();
                });
            };
            QVERIFY(drawnOver(chipBar, blurOf(chipRects[0])) < window);
            QVERIFY(window < blurOf(otherRects[glass]));
            QVERIFY(drawnOver(otherBar, blurOf(otherRects[glass])) != end);
            comp.destroySurface(comp.views().hot(low)->surface);
            comp.destroySurface(comp.views().hot(high)->surface);
        }

        // A picture with no blur below the chips, such as a tile of the overview: the glass is on its solid color.
        const auto offscreen = [&](std::int32_t shiftX) {
            FrameArena arena;
            std::pmr::vector<QuadDrawItem> draws(arena.resource());
            const OutputHot& shownOn = *comp.outputs().hot(dp1);
            comp.appendTabIndicatorDraws(shownOn, shownOn.fractionalScale, gid, shiftX, 0, draws,
                                         /*blurredBelow=*/false, WindowPicture::Overview);
            return std::vector<QuadDrawItem>(draws.begin(), draws.end());
        };
        const std::vector<QuadDrawItem> still = offscreen(0);
        QVERIFY(still.size() >= 2);
        QCOMPARE(still[0].op, DrawOpKind::SolidRect);
        QCOMPARE(still[0].dstPixels, chipRects[0]);
        QCOMPARE(still[0].colorRgba, comp.decorationPalette().surface);
        // A chip that is partly outside the output keeps its size.
        const std::int32_t toEdge = -(chipRects[0].x + 10);
        const std::vector<QuadDrawItem> moved = offscreen(toEdge);
        QCOMPARE(moved.size(), still.size());
        for (std::size_t i = 0; i < moved.size(); ++i) {
            QCOMPARE(moved[i].dstPixels, still[i].dstPixels.translated(toEdge, 0));
        }

        // The layers above the windows cover the chips.
        const NodeId panel = comp.scene().createNode(NodeKind::Rect, comp.layerRoot(3), "panel");
        comp.scene().setGeometry(panel, chipBar);
        comp.scene().setColor(panel, {1.0f, 0.0f, 1.0f, 0.5f});
        {
            FrameArena arena;
            OutputFramePlan plan(arena.resource());
            OutputDamageRing::DamageList all;
            all.add(comp.outputs().hot(dp1)->logicalGeometry);
            buildOutputFramePlan(comp, dp1, all, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                                 arena, plan);
            QVERIFY(!plan.draws.empty());
            QCOMPARE(plan.draws.back().node, panel);
        }
        comp.scene().destroyNode(panel);

        const EffectsConfig withBlur = comp.effectsConfig();
        EffectsConfig noBlur = withBlur;
        noBlur.blurEnabled = false;
        comp.setEffectsConfig(noBlur);
        QVERIFY(chipBlurs().empty());
        QCOMPARE(comp.decorationStyle().chipColor, comp.decorationPalette().surface);
        QCOMPARE(comp.decorationStyle().chipColor[3], 1.0f);
        comp.setEffectsConfig(withBlur);
        comp.setTabIndicatorConfig(bars);
    }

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
    const QString ipcGid = winIpc.createGroup(s1).value(QStringLiteral("id")).toString();
    QVERIFY(ipcGid.startsWith(QStringLiteral("group:")));
    QVERIFY(winIpc.addToGroup(ipcGid, s2));
    QVERIFY(winIpc.addToGroup(ipcGid, s3));
    const QVariantList groups = winIpc.listGroups();
    QCOMPARE(groups.size(), 1);
    QCOMPARE(groups.front().toMap().value(QStringLiteral("id")).toString(), ipcGid);
    QCOMPARE(groups.front().toMap().value(QStringLiteral("windowCount")).toInt(), 3);
    // The indicator is a part of the group.
    const RectI groupFrame = comp.viewFrameGeometry(v1);
    QVERIFY(groupFrame != comp.views().hot(v1)->geometry);
    QCOMPARE(groups.front().toMap().value(QStringLiteral("x")).toInt(), groupFrame.x);
    QCOMPARE(groups.front().toMap().value(QStringLiteral("width")).toInt(), groupFrame.width);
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
    (void)comp.executeBindAction("tab-group-prev");
    QCOMPARE(comp.activeView(), v2);
    (void)comp.executeBindAction("tab-group-ungroup");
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
    (void)comp.executeBindAction("tag-view code");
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
    QCOMPARE(comp.activeProjectName(), std::string_view("kernel-dev"));

    // Mutate state heavily AND shrink the monitor profile from 2560x1440 to 1280x720.
    comp.setActiveProjectName({});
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
    QCOMPARE(comp.activeProjectName(), std::string_view("kernel-dev"));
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

void TestPhase14Workspaces::zeroCopyPipPortalsClickMoveResizeAndIpc()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    comp.setDecorationMode(DecorationMode::ClientSide);
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
        OutputSpec{"DP-2", 1920, 1080, 60000, -1920, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    EffectsConfig fx = comp.effectsConfig();
    fx.animationsEnabled = false;
    comp.setEffectsConfig(fx);

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("Video");

    // Make v1 a genuinely direct-scanout-eligible full-output dma-buf surface on DP-1.
    const ViewId v1 = createMappedTestView(comp, dp1, ws1, RectI{0, 0, 1920, 1080}, "Editor");
    const ViewId v2 = createMappedTestView(comp, dp1, ws2, RectI{100, 80, 960, 540}, "LiveStream");
    QVERIFY(v1.isValid() && v2.isValid());
    const SurfaceId s1 = comp.views().hot(v1)->surface;
    const SurfaceId s2 = comp.views().hot(v2)->surface;
    const auto showOpaqueDmabuf = [&](SurfaceId surface, std::uint64_t buffer) {
        if (SurfaceHot* const hot = comp.surfaces().hot(surface)) {
            hot->committed.isSinglePixel = false;
            hot->committed.isDmabuf = true;
            hot->committed.drmFormat = 0x34325258u; // DRM_FORMAT_XRGB8888
            hot->committed.buffer = BufferId{(std::uint64_t{1} << 32) | buffer};
        }
        if (SurfaceCold* const cold = comp.surfaces().cold(surface)) {
            cold->committedRegions.opaqueRegion.clear();
            cold->committedRegions.opaqueRegion.add(RectI{0, 0, 1920, 1080});
        }
    };
    showOpaqueDmabuf(s1, 101u);
    // Give v2 a real buffer-backed surface to verify DrawOpKind::TexturedSurface in the portal draw.
    if (SurfaceHot* const sh2 = comp.surfaces().hot(s2)) {
        sh2->committed.isSinglePixel = false;
        sh2->committed.isShm = true;
        sh2->committed.shmFormat = WL_SHM_FORMAT_XRGB8888;
        sh2->committed.buffer = BufferId{(std::uint64_t{1} << 32) | 202u};
    }
    comp.focusView(v1);

    // Before any portal exists (and with software cursor on DP-2), DP-1 must be genuinely direct-scanout eligible.
    DecorationStyle ds = comp.decorationStyle();
    ds.cornerRadii = {0, 0, 0, 0};
    comp.setDecorationStyle(ds);
    QVERIFY(comp.setViewFullscreen(v1, true));
    comp.syncViewDecorations(v1);
    comp.injectPointerMotionAbsolute(1, -500.0, 500.0);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);
    {
        FrameArena arena;
        OutputFramePlan prePlan(arena.resource());
        comp.buildOutputPlan(dp1, 1, prePlan);
        QCOMPARE(prePlan.directScanout.status, DirectScanoutStatus::Candidate);
    }

    // Create a zero-copy live PiP portal mirroring v2 (on ws2) while viewing ws1.
    PlacementControllerOptions pOpts;
    pOpts.enableInProcessOverlays = false;
    pOpts.enableEffectsRuntime = false;
    pOpts.discoverSystemEffectPacks = false;
    PlacementController placement(&comp, pOpts);
    QVERIFY(placement.start());
    const auto stopPlacement = qScopeGuard([&]() {
        placement.stop();
    });
    WindowsIpcTarget winIpc(&comp, &placement, nullptr);
    QSignalSpy portalSpy(&winIpc, &WindowsIpcTarget::portalsChanged);

    // Negative IPC checks must fail cleanly without creating portals.
    QVERIFY(winIpc.createPortal(QStringLiteral("999999"), 100, 100, 320, 180).isEmpty());
    QVERIFY(!winIpc.removePortal(QStringLiteral("portal:999999")));
    QVERIFY(!winIpc.removePortal(QString()));

    const QVariantMap portal = winIpc.createPortal(QString::number(v2.raw), 1400, 760, 384, 216);
    const QString portalIdStr = portal.value(QStringLiteral("id")).toString();
    QVERIFY(portalIdStr.startsWith(QStringLiteral("portal:")));
    QCOMPARE(portal.value(QStringLiteral("x")).toInt(), 1400);
    QCOMPARE(portal.value(QStringLiteral("y")).toInt(), 760);
    QCOMPARE(portal.value(QStringLiteral("width")).toInt(), 384);
    QCOMPARE(portal.value(QStringLiteral("height")).toInt(), 216);
    QCOMPARE(winIpc.listPortals().size(), 1);
    QVERIFY(comp.hasVisiblePortalMirrorOnOutput(dp1));
    QVERIFY(portalSpy.count() >= 1);
    QVERIFY(!winIpc.setPortalGeometry(portalIdStr, 100, 100, 0, 100));

    // Verify buildOutputPlan emits TexturedSurface with matching SurfaceId and BufferId,
    // and disables direct scanout while the portal is visible.
    {
        FrameArena arena;
        OutputFramePlan plan(arena.resource());
        comp.buildOutputPlan(dp1, 1, plan);
        QCOMPARE(plan.directScanout.status, DirectScanoutStatus::Ineligible);
        bool sawTexturedPortalDraw = false;
        for (const QuadDrawItem& item : plan.draws) {
            if (item.op == DrawOpKind::TexturedSurface && item.dstPixels == RectI{1400, 760, 384, 216}
                && item.surface == s2 && item.buffer == BufferId{(std::uint64_t{1} << 32) | 202u}) {
                sawTexturedPortalDraw = true;
                break;
            }
        }
        QVERIFY(sawTexturedPortalDraw);
    }
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);

    // Drag portal body by (+40, -30) -> moves portal cleanly.
    comp.injectPointerMotionAbsolute(10, 1500.0, 820.0);
    // Hovering a portal must clear underlying surface pointer focus.
    QVERIFY(!comp.input().pointerFocus().isValid());
    comp.injectPointerButton(11, 272, true);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::PortalMove);
    comp.injectPointerMotionAbsolute(12, 1540.0, 790.0);
    comp.injectPointerButton(13, 272, false);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
    QCOMPARE(comp.portalMirrors().front().geometry, (RectI{1440, 730, 384, 216}));

    // Cancelling a portal move grab restores startGeometry.
    comp.injectPointerMotionAbsolute(14, 1500.0, 800.0);
    comp.injectPointerButton(15, 272, true);
    comp.injectPointerMotionAbsolute(16, 1600.0, 850.0);
    QCOMPARE(comp.portalMirrors().front().geometry, (RectI{1540, 780, 384, 216}));
    comp.endInteractiveGrab(/*cancelled=*/true);
    comp.injectPointerButton(17, 272, false);
    QCOMPARE(comp.portalMirrors().front().geometry, (RectI{1440, 730, 384, 216}));

    // Drag bottom-right resize handle by (+50, +30) -> resizes portal cleanly.
    const RectI movedGeom = comp.portalMirrors().front().geometry;
    const double handleX = static_cast<double>(movedGeom.right() - 4);
    const double handleY = static_cast<double>(movedGeom.bottom() - 4);
    comp.injectPointerMotionAbsolute(20, handleX, handleY);
    comp.injectPointerButton(21, 272, true);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::PortalResize);
    comp.injectPointerMotionAbsolute(22, handleX + 50.0, handleY + 30.0);
    comp.injectPointerButton(23, 272, false);
    QCOMPARE(comp.portalMirrors().front().geometry, (RectI{1440, 730, 434, 246}));

    // Plain click on portal body (< 6px drag) jumps directly to v2's workspace and focuses v2.
    QCOMPARE(comp.activeWorkspace(), ws1);
    comp.injectPointerMotionAbsolute(30, 1500.0, 800.0);
    comp.injectPointerButton(31, 272, true);
    comp.injectPointerButton(32, 272, false);
    QCOMPARE(comp.activeWorkspace(), ws2);
    QCOMPARE(comp.activeView(), v2);

    // Exercise size clamping, negative multi-output coordinates, removePortal("portal:<id>"), togglePortal, and bind.
    QVERIFY(winIpc.setPortalGeometry(portalIdStr, -600, 120, 50, 2000));
    QCOMPARE(comp.portalMirrors().front().geometry,
             (RectI{-600, 120, PortalMirror::kMinWidth, PortalMirror::kMaxHeight}));
    QVERIFY(winIpc.removePortal(portalIdStr));
    QVERIFY(comp.portalMirrors().empty());

    // After removing the portal (with cursor on DP-2 and switch slide settled), direct scanout returns to Candidate.
    QVERIFY(comp.activateWorkspace(ws1));
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    comp.injectPointerMotionAbsolute(35, -500.0, 500.0);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);

    // A tab indicator is not in the scene. The window under it must not go to the display without it.
    QVERIFY(comp.setViewFullscreen(v1, false));
    QVERIFY(comp.setViewGeometry(v1, RectI{0, 0, 1920, 1080}));
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);
    const ViewId tab = createMappedTestView(comp, dp1, ws1, RectI{0, 0, 1920, 1080}, "Tab");
    const TabGroupId tabs = comp.createTabGroup(v1);
    QVERIFY(comp.addViewToTabGroup(tabs, tab));
    QVERIFY(comp.activateTabInGroup(tabs, v1));
    const TabIndicatorConfig indicator = comp.tabIndicatorConfig();
    for (const TabIndicatorStyle style : {TabIndicatorStyle::Bar, TabIndicatorStyle::Chips}) {
        TabIndicatorConfig shown = indicator;
        shown.enabled = true;
        shown.style = style;
        comp.setTabIndicatorConfig(shown);
        QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);
        shown.enabled = false;
        comp.setTabIndicatorConfig(shown);
        QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);
    }
    comp.setTabIndicatorConfig(indicator);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);

    // A window above the group covers the indicator too, so that window can go to the display.
    const ViewId game = createMappedTestView(comp, dp1, ws1, RectI{0, 0, 1920, 1080}, "Game");
    showOpaqueDmabuf(comp.views().hot(game)->surface, 303u);
    QVERIFY(comp.setViewFullscreen(game, true));
    comp.raiseView(game);
    comp.syncViewDecorations(game);
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);
    const auto isAboveIn = [&](const std::pmr::vector<QuadDrawItem>& draws, NodeId node, std::int32_t shiftX) {
        RectI bar;
        std::vector<RectI> segments;
        const bool shown = comp.computeTabIndicatorLayout(tabs, bar, segments);
        const auto last = [&](const auto& matches) {
            return std::find_if(draws.rbegin(), draws.rend(), matches);
        };
        const auto chip = last([&](const QuadDrawItem& item) {
            return shown && item.op == DrawOpKind::SolidRect
                && item.dstPixels == segments.front().translated(shiftX, 0);
        });
        const auto window = last([&](const QuadDrawItem& item) {
            return item.node == node;
        });
        return chip == draws.rend() || window == draws.rend() ? std::nullopt : std::optional(chip < window);
    };
    const auto nodeOf = [&](SurfaceId surface) {
        return comp.surfaces().hot(surface)->contentNode;
    };
    const auto indicatorIsAbove = [&](NodeId node) {
        FrameArena arena;
        OutputFramePlan plan(arena.resource());
        OutputDamageRing::DamageList all;
        all.add(comp.outputs().hot(dp1)->logicalGeometry);
        buildOutputFramePlan(comp, dp1, all, SoftwareCursorState{}, DebugRenderMode::None, comp.backgroundColor(),
                             arena, plan);
        return isAboveIn(plan.draws, node, 0);
    };
    QCOMPARE(indicatorIsAbove(nodeOf(comp.views().hot(game)->surface)), std::optional(false));
    const auto fillChild = [&](SurfaceId child, const RectI& geometry) {
        SurfaceHot* const hot = comp.surfaces().hot(child);
        hot->committed.mapped = true;
        hot->committed.surfaceWidth = geometry.width;
        hot->committed.surfaceHeight = geometry.height;
        hot->committed.bufferWidth = geometry.width;
        hot->committed.bufferHeight = geometry.height;
        comp.scene().setGeometry(hot->containerNode, geometry);
        comp.scene().setGeometry(hot->contentNode, RectI{0, 0, geometry.width, geometry.height});
        comp.scene().setEnabled(hot->containerNode, true);
        comp.scene().setEnabled(hot->contentNode, true);
        showOpaqueDmabuf(child, 304u);
    };
    // A player with black bars around the picture. The left one covers the indicator.
    SurfaceHot* const player = comp.surfaces().hot(comp.views().hot(game)->surface);
    player->committed.isDmabuf = false;
    player->committed.buffer = {};
    player->committed.isSinglePixel = true;
    player->committed.singlePixelRgba = {0.0f, 0.0f, 0.0f, 1.0f};
    const SurfaceId film = comp.createSurface(nullptr);
    QVERIFY(comp.createSubsurface(film, comp.views().hot(game)->surface, nullptr).isValid());
    fillChild(film, RectI{240, 0, 1440, 1080});
    const DirectScanoutPlan filmPlan = comp.evaluateOutputDirectScanout(dp1);
    QCOMPARE(filmPlan.status, DirectScanoutStatus::Candidate);
    QCOMPARE(filmPlan.surface, film);
    QCOMPARE(filmPlan.dstPixels, (RectI{240, 0, 1440, 1080}));
    RectI hiddenBar;
    std::vector<RectI> hiddenSegments;
    QVERIFY(comp.computeTabIndicatorLayout(tabs, hiddenBar, hiddenSegments));
    QVERIFY(!hiddenBar.intersects(filmPlan.dstPixels));
    comp.destroySurface(film);
    comp.raiseView(v1);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);
    const SurfaceId content = comp.views().hot(v1)->surface;
    QCOMPARE(indicatorIsAbove(nodeOf(content)), std::optional(true));

    // The picture of a player is a subsurface over the window. The indicator is above that too, and below a popup.
    const SurfaceId picture = comp.createSurface(nullptr);
    QVERIFY(comp.createSubsurface(picture, content, nullptr).isValid());
    fillChild(picture, RectI{0, 0, 1920, 1080});
    QCOMPARE(indicatorIsAbove(nodeOf(picture)), std::optional(true));
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);
    const SurfaceId menu = comp.createSurface(nullptr);
    const RectI menuRect{0, 0, 200, 100};
    QVERIFY(comp.createXdgPopup(comp.createXdgSurface(menu, nullptr), comp.surfaces().hot(content)->xdgSurface,
                                positionerAt(menuRect), nullptr)
                .isValid());
    fillChild(menu, menuRect);
    QCOMPARE(indicatorIsAbove(nodeOf(menu)), std::optional(false));
    QCOMPARE(indicatorIsAbove(nodeOf(picture)), std::optional(true));

    // A subsurface that comes while the popup is open is still below it, and so below the indicator.
    const SurfaceId late = comp.createSurface(nullptr);
    QVERIFY(comp.createSubsurface(late, content, nullptr).isValid());
    fillChild(late, RectI{0, 300, 100, 100});
    QCOMPARE(indicatorIsAbove(nodeOf(late)), std::optional(true));
    QCOMPARE(indicatorIsAbove(nodeOf(menu)), std::optional(false));

    // The dim of a window without the focus is above its indicator too, with and without a popup.
    const WindowBehaviorConfig behavior = comp.windowBehaviorConfig();
    WindowBehaviorConfig dimmed = behavior;
    dimmed.inactiveDimStrength = 0.4f;
    comp.setWindowBehaviorConfig(dimmed);
    // An active fullscreen window would cover the group.
    QVERIFY(comp.setViewFullscreen(game, false));
    comp.focusView(game);
    comp.raiseView(v1);
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    comp.syncViewDecorations(v1);
    const NodeId dim = comp.views().hot(v1)->ssdDimOverlayNode;
    QVERIFY(dim.isValid());
    for (const bool popupShown : {false, true}) {
        comp.scene().setEnabled(comp.surfaces().hot(menu)->containerNode, popupShown);
        QCOMPARE(indicatorIsAbove(dim), std::optional(false));
        QCOMPARE(indicatorIsAbove(nodeOf(picture)), std::optional(true));
    }

    // The scroll of a strip has the same order. The indicator moves with its column, and stays with a floating window.
    StripScrollState moving;
    moving.output = dp1;
    moving.offsetLogicalPx = 120.0;
    moving.active = true;
    comp.setOutputStripScrollState(dp1, moving);
    for (const auto& [floating, popupShown] :
         {std::pair{false, false}, std::pair{false, true}, std::pair{true, false}, std::pair{true, true}}) {
        comp.scene().setEnabled(comp.surfaces().hot(menu)->containerNode, popupShown);
        comp.views().hot(v1)->floating = floating;
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildStripScrollPlan(dp1, arena, plan);
        const auto& draws = floating ? plan.outputPasses.front().draws : plan.offscreenPasses.back().draws;
        const std::int32_t shift = floating ? 0 : 120;
        QCOMPARE(isAboveIn(draws, nodeOf(picture), shift), std::optional(true));
        QCOMPARE(isAboveIn(draws, nodeOf(menu), shift), popupShown ? std::optional(false) : std::nullopt);
        QCOMPARE(isAboveIn(draws, dim, shift), std::optional(false));
    }
    comp.views().hot(v1)->floating = false;
    comp.clearOutputStripScrollState(dp1);

    // The desktop peek and the overview show a group with its indicator, also when another workspace is active.
    comp.scene().setEnabled(comp.surfaces().hot(menu)->containerNode, true);
    comp.setDesktopPeek(true);
    {
        FrameArena arena;
        FramePlan plan(arena.resource());
        comp.buildDesktopPeekPlan(dp1, arena, plan);
        const auto& draws = plan.offscreenPasses.front().draws;
        QCOMPARE(isAboveIn(draws, nodeOf(picture), 0), std::optional(true));
        QCOMPARE(isAboveIn(draws, nodeOf(menu), 0), std::optional(false));
    }
    comp.setDesktopPeek(false);
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    comp.setWorkspaceOverview(true);
    for (const bool shown : {true, false}) {
        TabIndicatorConfig config = indicator;
        config.enabled = shown;
        comp.setTabIndicatorConfig(config);
        for (const WorkspaceId active : {ws1, ws2}) {
            QVERIFY(comp.activateWorkspace(active));
            comp.selectOverviewWorkspace(ws1);
            comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
            FrameArena arena;
            FramePlan plan(arena.resource());
            comp.buildWorkspaceStreamPlan(dp1, arena, plan);
            QCOMPARE(plan.offscreenPasses.size(), std::size_t{1});
            const bool drawn = std::ranges::any_of(plan.offscreenPasses, [&](const OffscreenPassPlan& pass) {
                // The edge of the selected window has the same color and an opening.
                return std::ranges::any_of(pass.draws, [&](const QuadDrawItem& item) {
                    return item.op == DrawOpKind::SolidRect && item.cutoutPixels.isEmpty()
                        && item.colorRgba == comp.decorationStyle().accentColor;
                });
            });
            QCOMPARE(drawn, shown);
        }
    }
    comp.setWorkspaceOverview(false);
    comp.setTabIndicatorConfig(indicator);
    QVERIFY(comp.activateWorkspace(ws1));
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    comp.setWindowBehaviorConfig(behavior);
    comp.focusView(v1);
    comp.destroySurface(late);
    comp.destroySurface(menu);
    comp.destroySurface(picture);
    comp.destroySurface(comp.views().hot(game)->surface);
    QVERIFY(comp.removeViewFromTabGroup(tab));
    comp.destroySurface(comp.views().hot(tab)->surface);
    QVERIFY(comp.setViewFullscreen(v1, true));

    // The scroll of a strip and the desktop peek draw frames of their own.
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);
    StripScrollState scroll;
    scroll.output = dp1;
    scroll.offsetLogicalPx = 120.0;
    scroll.active = true;
    comp.setOutputStripScrollState(dp1, scroll);
    QVERIFY(comp.activeStripScrollForOutput(dp1) != nullptr);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);
    comp.clearOutputStripScrollState(dp1);
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Candidate);
    EffectsConfig animated = fx;
    animated.animationsEnabled = true;
    comp.setEffectsConfig(animated);
    comp.setDesktopPeek(true);
    QVERIFY(comp.isDesktopPeekActive());
    QCOMPARE(comp.evaluateOutputDirectScanout(dp1).status, DirectScanoutStatus::Ineligible);
    comp.setDesktopPeek(false);
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    comp.setEffectsConfig(fx);
    QVERIFY(!comp.isDesktopPeekActive());

    // Exercise IPC togglePortal and bind action toggle-pip.
    QVERIFY(winIpc.togglePortal(QString::number(v2.raw)));
    QCOMPARE(comp.portalMirrors().size(), std::size_t{1});
    QVERIFY(winIpc.togglePortal(QString::number(v2.raw)));
    QVERIFY(comp.portalMirrors().empty());

    QVERIFY(isValidCompositorAction("toggle-pip"));
    QVERIFY(comp.activateWorkspace(ws2));
    comp.advanceEffects(comp.currentMonotonicNs() + 5'000'000'000ULL);
    comp.focusView(v2);
    (void)comp.executeBindAction("toggle-pip");
    QCOMPARE(comp.portalMirrors().size(), std::size_t{1});
    (void)comp.executeBindAction("toggle-pip");
    QVERIFY(comp.portalMirrors().empty());

    // Destroying the mirrored source view cleans up the portal and any active portal grab.
    QVERIFY(!winIpc.createPortal(QString::number(v2.raw), 1400, 760, 384, 216).isEmpty());
    comp.injectPointerMotionAbsolute(40, 1500.0, 820.0);
    comp.injectPointerButton(41, 272, true);
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::PortalMove);
    comp.destroySurface(s2);
    QVERIFY(comp.portalMirrors().empty());
    QCOMPARE(comp.interactiveGrab().kind, InteractiveGrabKind::None);
}

void TestPhase14Workspaces::interactiveOverviewDragAcrossWorkspacesTagsAndGroups()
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
    const WorkspaceId ws2 = comp.createWorkspace("WS2");

    const ViewId v1 = createMappedTestView(comp, dp1, ws1, RectI{900, 540, 400, 300}, "Win1");
    const ViewId v2 = createMappedTestView(comp, dp1, ws1, RectI{900, 120, 640, 360}, "Win2");
    const ViewId v3 = createMappedTestView(comp, dp1, ws2, RectI{80, 80, 640, 480}, "Win3");
    QVERIFY(v1.isValid() && v2.isValid() && v3.isValid());
    QVERIFY(comp.addViewTag(v3, "code"));

    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());

    // Compute exact overview tile rectangles to drive pointer coordinates deterministically.
    std::vector<WorkspaceStreamTile> tiles;
    const OutputHot* const oh = comp.outputs().hot(dp1);
    QVERIFY(oh != nullptr);
    comp.computeOverviewTiles(dp1, tiles);
    QCOMPARE(tiles.size(), std::size_t{3});

    std::vector<OverviewTagPill> pills;
    QVERIFY(comp.computeOverviewTagPills(dp1, pills));
    QCOMPARE(pills.size(), std::size_t{1});
    QCOMPARE(pills[0].tag, std::string("code"));

    auto windowCenterInTile = [&](const WorkspaceStreamTile& tile, ViewId vid) -> std::pair<double, double> {
        const RectI g = comp.views().hot(vid)->geometry;
        const double cx = tile.dstRect.x + static_cast<double>(tile.insetX)
            + (static_cast<double>(g.x + g.width / 2 - oh->logicalGeometry.x)) * static_cast<double>(tile.zoomScale);
        const double cy = tile.dstRect.y + static_cast<double>(tile.insetY)
            + (static_cast<double>(g.y + g.height / 2 - oh->logicalGeometry.y)) * static_cast<double>(tile.zoomScale);
        return {cx, cy};
    };

    // 1. Drag v1 from the large workspace onto the small card of ws2 -> moves v1 to ws2 while keeping overview open.
    const auto [v1X, v1Y] = windowCenterInTile(tiles[0], v1);
    const double ws2EmptyX = static_cast<double>(tiles[2].dstRect.right() - 24);
    const double ws2EmptyY = static_cast<double>(tiles[2].dstRect.bottom() - 24);
    comp.injectPointerMotionAbsolute(10, v1X, v1Y);
    comp.injectPointerButton(11, 272, true);
    const auto showsThumbAt = [&](double x, double y) {
        FrameArena arena;
        FramePlan ovPlan(arena.resource());
        comp.buildWorkspaceStreamPlan(dp1, arena, ovPlan);
        const RectI expectedThumb{
            static_cast<std::int32_t>(std::lround(x)) - 120,
            static_cast<std::int32_t>(std::lround(y)) - 75,
            240,
            150,
        };
        return ovPlan.outputPasses.size() == 1
            && std::ranges::contains(ovPlan.outputPasses[0].draws, expectedThumb, &QuadDrawItem::dstPixels);
    };
    // The window follows the pointer. At another workspace the interface shows its card.
    comp.injectPointerMotionAbsolute(12, v1X - 100.0, v1Y);
    QVERIFY(comp.overviewDrag().dragging);
    QVERIFY(showsThumbAt(v1X - 100.0, v1Y));
    comp.injectPointerMotionAbsolute(12, ws2EmptyX, ws2EmptyY);
    QVERIFY(comp.overviewDrag().dragging);
    QCOMPARE(comp.overviewDrag().draggedView, v1);
    QCOMPARE(comp.overviewDrag().hoverWorkspace, ws2);
    QVERIFY(!showsThumbAt(ws2EmptyX, ws2EmptyY));

    comp.injectPointerButton(13, 272, false);
    QVERIFY(comp.isWorkspaceOverview());
    QCOMPARE(comp.views().hot(v1)->workspace, ws2);

    // 2. Drag v2 from ws1 tile onto the "code" tag dock pill -> adds "code" tag to v2.
    const auto [v2X, v2Y] = windowCenterInTile(tiles[0], v2);
    const double pillX = static_cast<double>(pills[0].rect.x + pills[0].rect.width / 2);
    const double pillY = static_cast<double>(pills[0].rect.y + pills[0].rect.height / 2);
    comp.injectPointerMotionAbsolute(20, v2X, v2Y);
    comp.injectPointerButton(21, 272, true);
    comp.injectPointerMotionAbsolute(22, pillX, pillY);
    QCOMPARE(comp.overviewDrag().hoverTag, std::string("code"));
    comp.injectPointerButton(23, 272, false);
    QCOMPARE(comp.viewTags(v2), std::vector<std::string>{"code"});

    // 3. Drag v2 to ws2, select ws2, and drag v2 onto v3 there -> merges into a tab group with v3.
    comp.injectPointerMotionAbsolute(24, v2X, v2Y);
    comp.injectPointerButton(25, 272, true);
    comp.injectPointerMotionAbsolute(26, ws2EmptyX, ws2EmptyY);
    comp.injectPointerButton(27, 272, false);
    QCOMPARE(comp.views().hot(v2)->workspace, ws2);
    comp.injectPointerButton(28, 272, true);
    comp.injectPointerButton(29, 272, false);
    QCOMPARE(comp.overviewSelectedWorkspace(), ws2);
    const auto [v3X, v3Y] = windowCenterInTile(tiles[0], v3);
    comp.injectPointerMotionAbsolute(30, v2X, v2Y);
    comp.injectPointerButton(31, 272, true);
    comp.injectPointerMotionAbsolute(32, v3X, v3Y);
    QCOMPARE(comp.overviewDrag().hoverView, v3);
    comp.injectPointerButton(33, 272, false);
    QCOMPARE(comp.views().hot(v2)->workspace, ws2);
    QVERIFY(comp.views().hot(v2)->tabGroup.isValid());
    QCOMPARE(comp.views().hot(v2)->tabGroup, comp.views().hot(v3)->tabGroup);

    // 4. Cancelling an active overview drag leaves overview state clean.
    const auto [v1Ws2X, v1Ws2Y] = windowCenterInTile(tiles[0], v1);
    comp.injectPointerMotionAbsolute(35, v1Ws2X, v1Ws2Y);
    comp.injectPointerButton(36, 272, true);
    comp.injectPointerMotionAbsolute(37, tiles[1].dstRect.x + 20.0, tiles[1].dstRect.y + 20.0);
    QVERIFY(comp.overviewDrag().dragging);
    comp.cancelOverviewDrag();
    QVERIFY(!comp.overviewDrag().active);
    comp.injectPointerButton(38, 272, false);
    QCOMPARE(comp.views().hot(v1)->workspace, ws2);

    // 5. Plain click on tag pill exits overview and toggles active tag filter.
    comp.injectPointerMotionAbsolute(40, pillX, pillY);
    comp.injectPointerButton(41, 272, true);
    comp.injectPointerButton(42, 272, false);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeTagsForOutput(dp1), std::vector<std::string>{"code"});
    QVERIFY(comp.toggleActiveTag("code", dp1));

    // 6. Plain click on window thumbnail exits overview, activates ws2, and focuses v1.
    comp.setWorkspaceOverview(true);
    QVERIFY(comp.isWorkspaceOverview());
    comp.injectPointerMotionAbsolute(47, ws2EmptyX, ws2EmptyY);
    comp.injectPointerButton(48, 272, true);
    comp.injectPointerButton(49, 272, false);
    comp.injectPointerMotionAbsolute(50, v1Ws2X, v1Ws2Y);
    comp.injectPointerButton(51, 272, true);
    comp.injectPointerButton(52, 272, false);
    QVERIFY(!comp.isWorkspaceOverview());
    QCOMPARE(comp.activeWorkspace(), ws2);
    QCOMPARE(comp.activeView(), v1);
}

void TestPhase14Workspaces::perWindowAndPerTagCapturePrivacyRedaction()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"DP-1", 1280, 720, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();

    // Base blue window underneath, private red window directly on top of it.
    const ViewId vPublic = createMappedTestView(comp, dp1, ws1, RectI{0, 0, 640, 480}, "PublicBase");
    const ViewId vSecret = createMappedTestView(comp, dp1, ws1, RectI{0, 0, 640, 480}, "SecretTop");
    const ViewId vTagged = createMappedTestView(comp, dp1, ws1, RectI{700, 40, 300, 200}, "TaggedSecret");
    QVERIFY(vPublic.isValid() && vSecret.isValid() && vTagged.isValid());
    comp.raiseView(vSecret);

    // Attach a mapped wl_subsurface to vSecret to verify subsurface omission under Omit mode.
    const SurfaceId secSurf = comp.views().hot(vSecret)->surface;
    const SurfaceId subSurf = comp.createSurface(nullptr);
    QVERIFY(subSurf.isValid());
    const SubsurfaceId subId = comp.createSubsurface(subSurf, secSurf, nullptr);
    QVERIFY(subId.isValid());
    if (SurfaceHot* const subSh = comp.surfaces().hot(subSurf)) {
        subSh->committed.mapped = true;
        subSh->committed.isSinglePixel = true;
        subSh->committed.singlePixelRgba = {0.9f, 0.1f, 0.9f, 1.0f};
        subSh->committed.surfaceWidth = 120;
        subSh->committed.surfaceHeight = 80;
        subSh->committed.bufferWidth = 120;
        subSh->committed.bufferHeight = 80;
        comp.scene().setGeometry(subSh->containerNode, RectI{20, 20, 120, 80});
        comp.scene().setGeometry(subSh->contentNode, RectI{0, 0, 120, 80});
        comp.scene().setEnabled(subSh->containerNode, true);
        comp.scene().setEnabled(subSh->contentNode, true);
    }

    WindowsIpcTarget winIpc(&comp, nullptr, nullptr);
    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);

    // Per-window privacy + negative IPC checks.
    QVERIFY(!comp.hasAnyScreencastPrivacyTargets());
    QVERIFY(!winIpc.setPrivate(QStringLiteral("999999"), true));
    QVERIFY(!wsIpc.setTagPrivate(QStringLiteral("bad/tag"), true));
    QVERIFY(winIpc.setPrivate(QString::number(vSecret.raw), true));
    QVERIFY(comp.isViewPrivate(vSecret));
    QVERIFY(comp.isViewBlockedFromScreencast(vSecret));
    QVERIFY(comp.isDrawEntryBlockedFromScreencast(ViewId{}, subSurf));
    QVERIFY(comp.hasAnyScreencastPrivacyTargets());

    // Per-tag privacy.
    QVERIFY(comp.addViewTag(vTagged, "vault"));
    QVERIFY(wsIpc.setTagPrivate(QStringLiteral("vault"), true));
    QCOMPARE(wsIpc.privateTags(), QStringList{QStringLiteral("vault")});
    QVERIFY(comp.isViewBlockedFromScreencast(vTagged));
    QVERIFY(!comp.isViewBlockedFromScreencast(vPublic));

    // WindowsIpcTarget::list exposes both private and blockedFromCapture flags accurately.
    const QVariantList listed = winIpc.list();
    bool checkedSecretMeta = false;
    bool checkedTaggedMeta = false;
    for (const QVariant& item : listed) {
        const QVariantMap map = item.toMap();
        const QString title = map.value(QStringLiteral("title")).toString();
        if (title == QStringLiteral("SecretTop")) {
            QVERIFY(map.value(QStringLiteral("private")).toBool());
            QVERIFY(map.value(QStringLiteral("blockedFromCapture")).toBool());
            checkedSecretMeta = true;
        } else if (title == QStringLiteral("TaggedSecret")) {
            QVERIFY(!map.value(QStringLiteral("private")).toBool());
            QVERIFY(map.value(QStringLiteral("blockedFromCapture")).toBool());
            checkedTaggedMeta = true;
        }
    }
    QVERIFY(checkedSecretMeta);
    QVERIFY(checkedTaggedMeta);

    // Redaction mode IPC validation.
    QVERIFY(wsIpc.setPrivacyRedactionMode(QStringLiteral("omit")));
    QCOMPARE(wsIpc.privacyRedactionMode().value(QStringLiteral("mode")).toString(), QStringLiteral("omit"));
    QVERIFY(wsIpc.setPrivacyRedactionMode(QStringLiteral("blur")));
    QCOMPARE(wsIpc.privacyRedactionMode().value(QStringLiteral("mode")).toString(), QStringLiteral("blur"));
    QVERIFY(!wsIpc.setPrivacyRedactionMode(QStringLiteral("invalid")));
    QCOMPARE(wsIpc.privacyRedactionMode().value(QStringLiteral("mode")).toString(), QStringLiteral("blur"));

    // Create a PiP portal mirroring vSecret. Omit pass must omit vSecret, its subsurface, vTagged,
    // and the secret PiP portal while keeping vPublic visible underneath.
    QVERIFY(comp.createPortalMirror(vSecret, RectI{800, 400, 320, 180}) != 0);
    const SurfaceId pubSurf = comp.views().hot(vPublic)->surface;
    const SurfaceId tagSurf = comp.views().hot(vTagged)->surface;

    // Normal display pass baseline must include vSecret, its subsurface, vTagged, and the portal.
    {
        FrameArena arena;
        OutputFramePlan basePlan(arena.resource());
        comp.buildOutputPlan(dp1, 1, basePlan);
        bool sawSecret = false;
        bool sawSub = false;
        bool sawTagged = false;
        bool sawPortal = false;
        for (const QuadDrawItem& item : basePlan.draws) {
            if (item.surface == secSurf) {
                sawSecret = true;
            }
            if (item.surface == subSurf) {
                sawSub = true;
            }
            if (item.surface == tagSurf) {
                sawTagged = true;
            }
            if (item.dstPixels == RectI{800, 400, 320, 180}) {
                sawPortal = true;
            }
        }
        QVERIFY(sawSecret);
        QVERIFY(sawSub);
        QVERIFY(sawTagged);
        QVERIFY(sawPortal);
    }

    comp.setCapturingWithoutPrivateViews(true);
    {
        FrameArena arena;
        OutputFramePlan plan(arena.resource());
        comp.buildOutputPlan(dp1, 1, plan);
        bool sawPublic = false;
        bool sawSecret = false;
        bool sawSub = false;
        bool sawTagged = false;
        bool sawPortal = false;
        for (const QuadDrawItem& item : plan.draws) {
            if (item.surface == pubSurf) {
                sawPublic = true;
            }
            if (item.surface == secSurf) {
                sawSecret = true;
            }
            if (item.surface == subSurf) {
                sawSub = true;
            }
            if (item.surface == tagSurf) {
                sawTagged = true;
            }
            if (item.dstPixels == RectI{800, 400, 320, 180}) {
                sawPortal = true;
            }
        }
        QVERIFY(sawPublic);
        QVERIFY(!sawSecret);
        QVERIFY(!sawSub);
        QVERIFY(!sawTagged);
        QVERIFY(!sawPortal);
    }
    comp.setCapturingWithoutPrivateViews(false);

    // Clearing the private tag unblocks vTagged.
    QVERIFY(wsIpc.setTagPrivate(QStringLiteral("vault"), false));
    QVERIFY(wsIpc.privateTags().isEmpty());
    QVERIFY(!comp.isViewBlockedFromScreencast(vTagged));

    // Bind action toggle-private flips activeView privacy.
    QVERIFY(isValidCompositorAction("toggle-private"));
    comp.focusView(vSecret);
    (void)comp.executeBindAction("toggle-private");
    QVERIFY(!comp.isViewPrivate(vSecret));
    (void)comp.executeBindAction("toggle-private");
    QVERIFY(comp.isViewPrivate(vSecret));
}

void TestPhase14Workspaces::smartDropdownScratchpads()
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

    const OutputId dp1 = comp.outputs().ids()[0];
    const OutputId dp2 = comp.outputs().ids()[1];
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("Work", dp1);
    const WorkspaceId ws3 = comp.createWorkspace("Temp", dp1);
    QVERIFY(ws2.isValid() && ws3.isValid());

    const ViewId vGlobal = createMappedTestView(comp, dp1, ws1, RectI{100, 100, 800, 500}, "GlobalTerm");
    const ViewId vWs = createMappedTestView(comp, dp1, ws2, RectI{120, 120, 760, 480}, "WsTerm");
    const ViewId vProj = createMappedTestView(comp, dp1, ws1, RectI{140, 140, 720, 460}, "ProjTerm");
    const ViewId vWsTemp = createMappedTestView(comp, dp1, ws3, RectI{160, 160, 640, 420}, "TempTerm");
    const ViewId vShielded =
        comp.createXwaylandView(SurfaceId{}, RectI{50, 50, 300, 200}, "Shielded", "org.test.Shielded", ViewSizeHints{});
    comp.setXwaylandViewMapped(vShielded, true);
    QVERIFY(vGlobal.isValid() && vWs.isValid() && vProj.isValid() && vWsTemp.isValid() && vShielded.isValid());

    PlacementControllerOptions opts;
    opts.enableInProcessOverlays = false;
    opts.enableEffectsRuntime = false;
    opts.discoverSystemEffectPacks = false;
    PlacementController placement(&comp, opts);
    QVERIFY(placement.start());
    const auto placementGuard = qScopeGuard([&]() {
        placement.stop();
    });
    WindowsIpcTarget winIpc(&comp, &placement, nullptr);
    QSignalSpy padSpy(&winIpc, &WindowsIpcTarget::scratchpadsChanged);

    // Invalid names, scopes, missing project, unknown window, and rule-shielded views are rejected cleanly.
    QVERIFY(!comp.bindScratchpad("bad/name", vGlobal));
    QVERIFY(!comp.bindScratchpad("..", vGlobal));
    QVERIFY(!comp.bindScratchpad("term", vGlobal, ScratchpadScope::Project, ""));
    QVERIFY(!comp.bindScratchpad("shield", vShielded));
    QVERIFY(!winIpc.bindScratchpad(QStringLiteral("term"), QString::number(vGlobal.raw), QStringLiteral("invalid")));
    QVERIFY(!winIpc.bindScratchpad(QStringLiteral("term"), QStringLiteral("999999"), QStringLiteral("global")));
    QVERIFY(!winIpc.unbindScratchpad(QStringLiteral("nonexistent")));
    QVERIFY(!winIpc.toggleScratchpad(QStringLiteral("nonexistent")));
    QVERIFY(!winIpc.showScratchpad(QStringLiteral("nonexistent")));

    // Bind global, workspace-scoped (on ws2), and project-scoped ("alpha") all under name "term".
    QVERIFY(winIpc.bindScratchpad(QStringLiteral("term"), QString::number(vGlobal.raw), QStringLiteral("global")));
    QVERIFY(winIpc.bindScratchpad(QStringLiteral("term"), QString::number(vWs.raw), QStringLiteral("workspace")));
    QVERIFY(winIpc.bindScratchpad(QStringLiteral("term"), QString::number(vProj.raw), QStringLiteral("project"),
                                  QStringLiteral("alpha")));
    QVERIFY(comp.bindScratchpad("temp", vWsTemp, ScratchpadScope::Workspace));
    QCOMPARE(comp.scratchpads().size(), std::size_t{4});
    QVERIFY(padSpy.count() >= 4);
    QCOMPARE(comp.scratchpadNameForView(vGlobal), std::string_view("term"));

    // WindowsIpcTarget::list() exposes the "scratchpad" field accurately.
    bool sawGlobalInList = false;
    for (const QVariant& item : winIpc.list()) {
        const QVariantMap map = item.toMap();
        if (map.value(QStringLiteral("title")).toString() == QStringLiteral("GlobalTerm")) {
            QCOMPARE(map.value(QStringLiteral("scratchpad")).toString(), QStringLiteral("term"));
            sawGlobalInList = true;
        }
    }
    QVERIFY(sawGlobalInList);

    // On ws1 with no active project, hide/show/toggle targets vGlobal (and show works even under an active tag filter).
    QVERIFY(winIpc.hideScratchpad(QStringLiteral("term")));
    QVERIFY(comp.views().hot(vGlobal)->minimized);
    QVERIFY(comp.toggleActiveTag("unrelated-tag", dp1));
    QVERIFY(winIpc.showScratchpad(QStringLiteral("term")));
    QVERIFY(!comp.views().hot(vGlobal)->minimized);
    QVERIFY(comp.views().hot(vGlobal)->floating);
    QCOMPARE(comp.activeView(), vGlobal);
    // Toggle hides and shows cleanly under the active tag filter.
    QVERIFY(winIpc.toggleScratchpad(QStringLiteral("term")));
    QVERIFY(comp.views().hot(vGlobal)->minimized);
    QVERIFY(winIpc.toggleScratchpad(QStringLiteral("term")));
    QVERIFY(!comp.views().hot(vGlobal)->minimized);
    comp.clearActiveTags(dp1);

    // Session lock blocks show/hide/toggle.
    comp.setSessionLocked(true);
    QVERIFY(!comp.hideScratchpad("term"));
    QVERIFY(!comp.showScratchpad("term"));
    QVERIFY(!comp.toggleScratchpad("term"));
    QVERIFY(!comp.views().hot(vGlobal)->minimized);
    comp.setSessionLocked(false);

    // Switching to ws2 makes workspace-scoped vWs take precedence over vGlobal.
    QVERIFY(comp.activateWorkspace(ws2, dp1));
    QVERIFY(comp.hideScratchpad("term"));
    QVERIFY(comp.views().hot(vWs)->minimized);
    QVERIFY(!comp.views().hot(vGlobal)->minimized);
    QVERIFY(comp.showScratchpad("term"));
    QVERIFY(!comp.views().hot(vWs)->minimized);
    QCOMPARE(comp.activeView(), vWs);

    // Moving ws2 to dp2 in PerOutput mode preserves its workspace-scoped scratchpad.
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
    QVERIFY(comp.assignWorkspaceToOutput(ws2, dp2));
    QCOMPARE(comp.scratchpadNameForView(vWs), std::string_view("term"));
    comp.setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
    QVERIFY(comp.activateWorkspace(ws2, dp1));

    // Removing ws3 cleans up ws3's workspace-scoped scratchpad "temp".
    QVERIFY(comp.removeWorkspace(ws3));
    QVERIFY(comp.scratchpadNameForView(vWsTemp).empty());
    QCOMPARE(comp.scratchpads().size(), std::size_t{3});

    // Setting active project "alpha" makes project-scoped vProj take highest precedence even on ws2.
    comp.setActiveProjectName("alpha");
    QCOMPARE(comp.activeProjectName(), std::string_view("alpha"));
    QVERIFY(comp.showScratchpad("term"));
    QCOMPARE(comp.activeView(), vProj);
    QVERIFY(comp.isViewOnWorkspace(vProj, ws2));

    // Bind action `scratchpad term` toggles the active-priority scratchpad.
    QVERIFY(isValidCompositorAction("scratchpad term"));
    QVERIFY(!isValidCompositorAction("scratchpad ../escape"));
    QVERIFY(!isValidCompositorAction("scratchpad two words"));
    (void)comp.executeBindAction("scratchpad term");
    QVERIFY(comp.views().hot(vProj)->minimized);
    (void)comp.executeBindAction("scratchpad term");
    QVERIFY(!comp.views().hot(vProj)->minimized);

    // Unbinding "term" removes the highest-precedence project-scoped entry (vProj) while keeping vWs and vGlobal.
    QVERIFY(winIpc.unbindScratchpad(QStringLiteral("term")));
    QVERIFY(comp.scratchpadNameForView(vProj).empty());
    QCOMPARE(comp.scratchpadNameForView(vWs), std::string_view("term"));
    QCOMPARE(comp.scratchpads().size(), std::size_t{2});

    // Destroying vWs's surface triggers Compositor::clearViewEffects automatic scratchpad cleanup.
    const SurfaceId wsSurf = comp.views().hot(vWs)->surface;
    QVERIFY(wsSurf.isValid());
    comp.destroySurface(wsSurf);
    QCOMPARE(comp.scratchpads().size(), std::size_t{1});

    const QVariantList pads = winIpc.listScratchpads();
    QCOMPARE(pads.size(), 1);
    const QVariantMap onlyPad = pads.first().toMap();
    QCOMPARE(onlyPad.value(QStringLiteral("name")).toString(), QStringLiteral("term"));
    QCOMPARE(onlyPad.value(QStringLiteral("scope")).toString(), QStringLiteral("global"));
    QCOMPARE(onlyPad.value(QStringLiteral("windowId")).toString(),
             QString::fromStdString(comp.views().cold(vGlobal)->stableId));
    QCOMPARE(onlyPad.value(QStringLiteral("workspace")).toInt(), 0);
}

void TestPhase14Workspaces::directionalFocusNavigation()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();

    // 2x2 grid of windows on ws1.
    const ViewId vTL = createMappedTestView(comp, dp1, ws1, RectI{20, 20, 900, 500}, "TopLeft");
    const ViewId vTR = createMappedTestView(comp, dp1, ws1, RectI{960, 20, 900, 500}, "TopRight");
    const ViewId vBL = createMappedTestView(comp, dp1, ws1, RectI{20, 550, 900, 500}, "BottomLeft");
    const ViewId vBR = createMappedTestView(comp, dp1, ws1, RectI{960, 550, 900, 500}, "BottomRight");
    QVERIFY(vTL.isValid() && vTR.isValid() && vBL.isValid() && vBR.isValid());

    WindowsIpcTarget winIpc(&comp, nullptr, nullptr);

    comp.focusView(vTL);
    QCOMPARE(comp.activeView(), vTL);

    // Boundary left/up from TopLeft changes nothing (Afterglow then keeps the focus).
    QVERIFY(!winIpc.focusDirection(QStringLiteral("left")).value(QStringLiteral("changed")).toBool());
    QVERIFY(!winIpc.focusDirection(QStringLiteral("up")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vTL);

    // Move right -> TopRight, down -> BottomRight, left -> BottomLeft, up -> TopLeft.
    QVERIFY(winIpc.focusDirection(QStringLiteral("right")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vTR);
    QVERIFY(!winIpc.focusDirection(QStringLiteral("right")).value(QStringLiteral("changed")).toBool());

    QVERIFY(winIpc.focusDirection(QStringLiteral("down")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vBR);
    QVERIFY(!winIpc.focusDirection(QStringLiteral("down")).value(QStringLiteral("changed")).toBool());

    QVERIFY(winIpc.focusDirection(QStringLiteral("left")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vBL);

    QVERIFY(winIpc.focusDirection(QStringLiteral("up")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vTL);

    // Minimized neighbors and inactive tabs in a tab group are skipped.
    QVERIFY(comp.setViewMinimized(vTR, true));
    QVERIFY(winIpc.focusDirection(QStringLiteral("right")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vBR);
    QVERIFY(comp.setViewMinimized(vTR, false));

    const ViewId vInactiveTab = createMappedTestView(comp, dp1, ws1, RectI{960, 20, 900, 500}, "HiddenTab");
    const TabGroupId gid = comp.createTabGroup(vTR);
    QVERIFY(gid.isValid());
    QVERIFY(comp.addViewToTabGroup(gid, vInactiveTab));
    comp.focusView(vTL);
    QVERIFY(winIpc.focusDirection(QStringLiteral("right")).value(QStringLiteral("changed")).toBool());
    QCOMPARE(comp.activeView(), vTR);

    // Session lock returns false and does not change focus.
    comp.setSessionLocked(true);
    QVERIFY(!comp.focusViewInDirection(WorkspaceDirection::Left));
    QCOMPARE(comp.activeView(), vTR);
    comp.setSessionLocked(false);

    // Empty active view fallback raises and focuses the topmost visible candidate cleanly.
    comp.focusView(ViewId{});
    QVERIFY(!comp.activeView().isValid());
    QVERIFY(comp.focusViewInDirection(WorkspaceDirection::Right));
    QVERIFY(comp.activeView().isValid());
    QVERIFY(!comp.views().hot(comp.activeView())->minimized);

    // Unknown direction rejected.
    QVERIFY(!winIpc.focusDirection(QStringLiteral("diagonal")).value(QStringLiteral("changed")).toBool());

    // Bind actions work cleanly.
    QVERIFY(isValidCompositorAction("focus-left"));
    QVERIFY(isValidCompositorAction("focus-right"));
    QVERIFY(isValidCompositorAction("focus-up"));
    QVERIFY(isValidCompositorAction("focus-down"));
    comp.focusView(vTL);
    (void)comp.executeBindAction("focus-right");
    QCOMPARE(comp.activeView(), vTR);
    (void)comp.executeBindAction("focus-left");
    QCOMPARE(comp.activeView(), vTL);
}

namespace {

/// Alt+Tab and its keys on a compositor with the default binds.
struct SwitchFixture
{
    static constexpr std::uint32_t kEsc = 1;
    static constexpr std::uint32_t kTab = 15;
    static constexpr std::uint32_t kAboveTab = 41;
    static constexpr std::uint32_t kShift = 42;
    static constexpr std::uint32_t kAlt = 56;
    static constexpr std::uint32_t kLeft = 105;
    static constexpr std::uint32_t kRight = 106;

    ScopedRuntimeDir runtimeDir;
    Compositor comp;
    std::uint32_t now = 100;

    ~SwitchFixture()
    {
        comp.shutdown();
    }

    bool init(std::vector<OutputSpec> specs)
    {
        if (!runtimeDir.isValid() || !comp.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return false;
        }
        PhosphorConfigManager config(QStringLiteral("/nonexistent/config.json"));
        config.applyTo(comp);
        return true;
    }

    ViewId open(OutputId output, std::string title, const char* appId = "app")
    {
        const ViewId view = createMappedTestView(comp, output, comp.activeWorkspaceForOutput(output),
                                                 RectI{20, 20, 400, 300}, std::move(title));
        comp.views().cold(view)->appId = appId;
        comp.focusView(view);
        return view;
    }

    void key(std::uint32_t code, bool pressed)
    {
        comp.injectKey(now++, code, pressed);
    }

    void tap(std::uint32_t code)
    {
        key(code, true);
        key(code, false);
    }
};

} // namespace

void TestPhase14Workspaces::windowSwitch()
{
    using Views = std::vector<ViewId>;
    SwitchFixture f;
    QVERIFY(f.init({OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}}));
    Compositor& comp = f.comp;
    const OutputId output = comp.outputs().ids().front();
    const ViewId a = f.open(output, "A");
    const ViewId b = f.open(output, "B");
    const ViewId c = f.open(output, "C");

    // A fast press changes between the last two windows.
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    QVERIFY(comp.windowSwitch().active);
    QCOMPARE(comp.windowSwitch().views, (Views{c, b, a}));
    QCOMPARE(comp.windowSwitch().current, std::size_t{1});
    QCOMPARE(comp.activeView(), c);
    f.key(f.kAlt, false);
    QVERIFY(!comp.windowSwitch().active);
    QCOMPARE(comp.activeView(), b);

    // Tab, Shift+Tab and the arrow keys move, and the ends of the row meet. The list keeps its order.
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    QCOMPARE(comp.windowSwitch().views, (Views{b, c, a}));
    f.tap(f.kTab);
    QCOMPARE(comp.windowSwitch().current, std::size_t{2});
    f.tap(f.kTab);
    QCOMPARE(comp.windowSwitch().current, std::size_t{0});
    f.key(f.kShift, true);
    f.tap(f.kTab);
    f.key(f.kShift, false);
    QCOMPARE(comp.windowSwitch().current, std::size_t{2});
    f.tap(f.kLeft);
    QCOMPARE(comp.windowSwitch().current, std::size_t{1});
    f.tap(f.kRight);
    QCOMPARE(comp.windowSwitch().current, std::size_t{2});
    // Escape cancels, and the release of Alt does nothing then.
    f.tap(f.kEsc);
    QVERIFY(!comp.windowSwitch().active);
    f.key(f.kAlt, false);
    QCOMPARE(comp.activeView(), b);

    // A minimized window is in the list and comes back.
    QVERIFY(comp.setViewMinimized(c, true));
    comp.focusView(b);
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    QCOMPARE(comp.windowSwitch().views, (Views{b, c, a}));
    f.key(f.kAlt, false);
    QVERIFY(!comp.views().hot(c)->minimized);
    QCOMPARE(comp.activeView(), c);

    // The selected window closes, and nothing reads the list before the release.
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    comp.views().hot(b)->mapped = false;
    f.key(f.kAlt, false);
    QCOMPARE(comp.activeView(), a);
    comp.views().hot(b)->mapped = true;
    comp.focusView(b);
    comp.focusView(c);
    comp.focusView(a);
    comp.focusView(b);
    comp.focusView(c);

    // The selected window closes: the one after it takes its place.
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    QCOMPARE(comp.windowSwitch().views, (Views{c, b, a}));
    comp.views().hot(b)->mapped = false;
    QCOMPARE(comp.windowSwitch().views, (Views{c, a}));
    QCOMPARE(comp.windowSwitch().current, std::size_t{1});
    // A window before the selected one closes: the selection stays on its window.
    comp.views().hot(b)->mapped = true;
    f.key(f.kAlt, false);
    QCOMPARE(comp.activeView(), a);
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    f.tap(f.kTab);
    const ViewId selected = comp.windowSwitch().views[2];
    comp.views().hot(comp.windowSwitch().views[1])->mapped = false;
    QCOMPARE(comp.windowSwitch().views[comp.windowSwitch().current], selected);
    f.key(f.kAlt, false);
    QCOMPARE(comp.activeView(), selected);

    // A click picks a window, and a press beside the switcher cancels.
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    const ViewId front = comp.windowSwitch().views[0];
    comp.selectWindowSwitch(front);
    comp.endWindowSwitch(true);
    QCOMPARE(comp.activeView(), front);
    f.tap(f.kTab);
    QVERIFY(comp.windowSwitch().active);
    comp.injectPointerMotionAbsolute(f.now++, 1900.0, 1000.0);
    comp.injectPointerButton(f.now++, BTN_LEFT, true);
    comp.injectPointerButton(f.now++, BTN_LEFT, false);
    QVERIFY(!comp.windowSwitch().active);
    f.key(f.kAlt, false);

    // Without a held key, the action gives the focus to the last used window immediately.
    comp.focusView(a);
    comp.focusView(c);
    (void)comp.executeBindAction("switch-windows");
    QVERIFY(!comp.windowSwitch().active);
    QCOMPARE(comp.activeView(), a);

    // A locked session has no switcher, and a lock ends one.
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    QVERIFY(comp.windowSwitch().active);
    comp.setSessionLocked(true);
    QVERIFY(!comp.windowSwitch().active);
    f.tap(f.kTab);
    QVERIFY(!comp.windowSwitch().active);
    f.key(f.kAlt, false);
}

/// The switch has the key that the user gave it, and a held key moves on.
void TestPhase14Workspaces::windowSwitchKeys()
{
    constexpr std::uint32_t kW = 17;
    constexpr std::uint32_t kSuper = 125;
    SwitchFixture f;
    QVERIFY(f.init({OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}}));
    Compositor& comp = f.comp;
    const OutputId output = comp.outputs().ids().front();
    for (const char* const title : {"A", "B", "C", "D"}) {
        (void)f.open(output, title);
    }
    Keybind bind;
    QVERIFY(parseKeyCombo("Super+W", bind.mods, bind.keysym));
    bind.id = "user-switch";
    bind.action = "switch-windows";
    comp.input().addUserBind(bind);
    f.key(kSuper, true);
    f.tap(kW);
    f.tap(kW);
    QCOMPARE(comp.windowSwitch().current, std::size_t{2});
    f.tap(f.kEsc);
    f.key(kSuper, false);

    // Each held key moves again and again, not only the first one, and it stops the one before it.
    const auto repeat = [&] {
        comp.input().advanceKeybindRepeat(std::numeric_limits<std::uint64_t>::max() / 2, false);
    };
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    f.key(f.kTab, true);
    QCOMPARE(comp.windowSwitch().current, std::size_t{2});
    repeat();
    QCOMPARE(comp.windowSwitch().current, std::size_t{3});
    f.key(f.kLeft, true);
    QCOMPARE(comp.windowSwitch().current, std::size_t{2});
    repeat();
    QCOMPARE(comp.windowSwitch().current, std::size_t{1});
    f.key(f.kLeft, false);
    repeat();
    QCOMPARE(comp.windowSwitch().current, std::size_t{1});
    f.key(f.kTab, false);
    f.key(f.kAlt, false);

    // The bind of the key above Tab is a conflict for an app that asks for its keysym.
    QVERIFY(comp.input().hasCompositorKeyBind(ModAlt, 0x60 /* grave on a US keyboard */));
    QVERIFY(!comp.input().hasCompositorKeyBind(ModAlt, 0x61));
}

/// The key above Tab goes through the windows of the app that has the focus.
void TestPhase14Workspaces::windowSwitchOfOneApp()
{
    SwitchFixture f;
    QVERIFY(f.init({OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}}));
    const OutputId output = f.comp.outputs().ids().front();
    const ViewId first = f.open(output, "First", "browser");
    const ViewId other = f.open(output, "Other", "editor");
    const ViewId second = f.open(output, "Second", "browser");
    f.key(f.kAlt, true);
    f.tap(f.kAboveTab);
    QCOMPARE(f.comp.windowSwitch().views, (std::vector<ViewId>{second, first}));
    f.key(f.kAlt, false);
    QCOMPARE(f.comp.activeView(), first);
    f.comp.focusView(other);
    f.key(f.kAlt, true);
    f.tap(f.kAboveTab);
    f.key(f.kAlt, false);
    QCOMPARE(f.comp.activeView(), other);
}

/// The list has the windows of the workspaces that the outputs show, and no others.
void TestPhase14Workspaces::windowSwitchOnTwoOutputs()
{
    SwitchFixture f;
    QVERIFY(f.init(
        {OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}, OutputSpec{"DP-2", 1920, 1080, 60000, 1920, 0, 1.0}}));
    Compositor& comp = f.comp;
    const OutputId left = comp.outputs().ids()[0];
    const OutputId right = comp.outputs().ids()[1];
    const ViewId a = f.open(left, "A");
    const ViewId b = f.open(right, "B");
    const ViewId hidden = f.open(left, "Hidden");
    const WorkspaceId away = comp.createWorkspace("Away");
    QVERIFY(away.isValid());
    QVERIFY(comp.moveViewToWorkspace(hidden, away));
    comp.focusView(b);
    f.key(f.kAlt, true);
    f.tap(f.kTab);
    QCOMPARE(comp.windowSwitch().views, (std::vector<ViewId>{b, a}));
    QCOMPARE(comp.windowSwitch().output, right);
    QVERIFY(comp.removeOutput(right));
    QVERIFY2(!comp.windowSwitch().active, "the output of the switcher went away");
    f.key(f.kAlt, false);
}

void TestPhase14Workspaces::focusHistoryStepsAndMoveToTheNextWorkspace()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId output = comp.outputs().ids().front();
    const WorkspaceId first = comp.activeWorkspace();
    const ViewId a = createMappedTestView(comp, output, first, RectI{20, 20, 400, 300}, "A");
    const ViewId b = createMappedTestView(comp, output, first, RectI{60, 60, 400, 300}, "B");
    const ViewId c = createMappedTestView(comp, output, first, RectI{90, 90, 400, 300}, "C");
    for (const char* const action :
         {"focus-last", "focus-next", "focus-prev", "move-to-workspace-next", "move-to-workspace-prev"}) {
        QVERIFY2(isValidCompositorAction(action), action);
    }

    // The last used window changes places with the active one, wherever it is in the stack.
    comp.focusView(a);
    comp.focusView(b);
    comp.focusView(c);
    comp.focusView(a);
    (void)comp.executeBindAction("focus-last");
    QCOMPARE(comp.activeView(), c);
    (void)comp.executeBindAction("focus-last");
    QCOMPARE(comp.activeView(), a);

    // A minimized window is not a target: the one before it is.
    QVERIFY(comp.setViewMinimized(c, true));
    comp.focusView(a);
    (void)comp.executeBindAction("focus-last");
    QCOMPARE(comp.activeView(), b);
    QVERIFY(comp.setViewMinimized(c, false));

    // The steps keep the order in which the windows opened, although each one raises a window.
    comp.focusView(a);
    for (const ViewId expected : {b, c, a}) {
        (void)comp.executeBindAction("focus-next");
        QCOMPARE(comp.activeView(), expected);
    }
    (void)comp.executeBindAction("focus-prev");
    QCOMPARE(comp.activeView(), c);

    comp.setSessionLocked(true);
    QVERIFY(!comp.focusLastView());
    QVERIFY(!comp.focusAdjacentView(1));
    comp.setSessionLocked(false);

    // The window goes one workspace on, keeps the focus, and comes back.
    comp.focusView(a);
    comp.setWorkspaceConfig(WorkspaceConfig{.dynamic = true}); // An empty workspace is at the end.
    (void)comp.executeBindAction("move-to-workspace-next");
    const WorkspaceId second = comp.activeWorkspace();
    QVERIFY(second != first);
    QCOMPARE(comp.views().hot(a)->workspace, second);
    QCOMPARE(comp.activeView(), a);
    (void)comp.executeBindAction("move-to-workspace-prev");
    QCOMPARE(comp.activeWorkspace(), first);
    QCOMPARE(comp.views().hot(a)->workspace, first);
    // Nothing is before the first workspace.
    (void)comp.executeBindAction("move-to-workspace-prev");
    QCOMPARE(comp.activeWorkspace(), first);
}

void TestPhase14Workspaces::liveSnapshotListsTheOutputsThatShowAFullscreenWindow()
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

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    const WorkspaceId ws2 = comp.createWorkspace("Empty");
    QVERIFY(ws2.isValid());
    const ViewId view = createMappedTestView(comp, dp1, ws1, RectI{40, 40, 700, 500}, "Video");
    QVERIFY(view.isValid());

    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);
    const auto fullscreenOutputs = [&wsIpc] {
        const QVariantMap snap = wsIpc.liveSnapshot();
        return snap.contains(QStringLiteral("fullscreenOutputs"))
            ? snap.value(QStringLiteral("fullscreenOutputs")).toStringList()
            : QStringList{QStringLiteral("missing")};
    };
    QCOMPARE(fullscreenOutputs(), QStringList{});

    QVERIFY(comp.setViewFullscreen(view, true, /*forceConfigure=*/true));
    QCOMPARE(fullscreenOutputs(), QStringList{QStringLiteral("DP-1")});

    // The window still covers an output that sleeps. No event tells a client that the output woke up.
    QVERIFY(comp.setOutputPowerMode(dp1, false));
    QVERIFY(!comp.outputHasFullscreenView(dp1));
    QCOMPARE(fullscreenOutputs(), QStringList{QStringLiteral("DP-1")});
    QVERIFY(comp.setOutputPowerMode(dp1, true));

    // The window stays fullscreen on a workspace that no output shows.
    QVERIFY(comp.activateWorkspace(ws2, dp1));
    QVERIFY(comp.isViewFullscreen(view));
    QCOMPARE(fullscreenOutputs(), QStringList{});

    QVERIFY(comp.activateWorkspace(ws1, dp1));
    QCOMPARE(fullscreenOutputs(), QStringList{QStringLiteral("DP-1")});
    QVERIFY(comp.setViewFullscreen(view, false, /*forceConfigure=*/true));
    QCOMPARE(fullscreenOutputs(), QStringList{});

    const OutputId dp2 = comp.outputs().ids().back();
    const ViewId other = createMappedTestView(comp, dp2, ws1, RectI{1960, 40, 700, 500}, "Slides");
    QVERIFY(other.isValid());
    QVERIFY(comp.setViewFullscreen(other, true, /*forceConfigure=*/true));
    QCOMPARE(fullscreenOutputs(), QStringList{QStringLiteral("DP-2")});
}

// The output of the active window, and without one the output below the pointer.
void TestPhase14Workspaces::liveSnapshotTellsTheActiveOutput()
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
    PlacementControllerOptions pOpts;
    pOpts.enableInProcessOverlays = false;
    pOpts.enableEffectsRuntime = false;
    pOpts.discoverSystemEffectPacks = false;
    PlacementController placement(&comp, pOpts);
    QVERIFY(placement.start());
    const auto stopPlacement = qScopeGuard([&placement]() {
        placement.stop();
    });
    WorkspacesIpcTarget wsIpc(&comp, &placement, nullptr);
    QSignalSpy changed(&wsIpc, &WorkspacesIpcTarget::activeOutputChanged);
    const auto activeOutput = [&wsIpc] {
        return wsIpc.liveSnapshot().value(QStringLiteral("activeOutput")).toString();
    };

    comp.injectPointerMotionAbsolute(5, 100.0, 100.0);
    changed.clear();
    comp.injectPointerMotionRelative(10, 1900.0, 0.0);
    QCOMPARE(activeOutput(), QStringLiteral("DP-2"));
    QCOMPARE(changed.count(), 1);
    changed.clear();
    comp.injectPointerMotionAbsolute(20, 100.0, 100.0);
    QCOMPARE(activeOutput(), QStringLiteral("DP-1"));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.first().first().toString(), QStringLiteral("DP-1"));
    // A motion on the same output is no change.
    comp.injectPointerMotionAbsolute(30, 200.0, 100.0);
    QCOMPARE(changed.count(), 1);
    // The outputs change their places below a pointer that stays, and then it jumps.
    const OutputId dp1 = comp.outputs().ids().front();
    QVERIFY(comp.setOutputPosition(dp1, 3840, 0));
    QVERIFY(comp.setOutputPosition(comp.outputs().ids().back(), 0, 0));
    QCOMPARE(activeOutput(), QStringLiteral("DP-2"));
    changed.clear();
    comp.injectPointerMotionAbsolute(35, 4000.0, 100.0);
    QCOMPARE(activeOutput(), QStringLiteral("DP-1"));
    QCOMPARE(changed.count(), 1);
    QVERIFY(comp.setOutputPosition(dp1, 0, 0));
    QVERIFY(comp.setOutputPosition(comp.outputs().ids().back(), 1920, 0));
    comp.injectPointerMotionAbsolute(38, 200.0, 100.0);

    const OutputId dp2 = comp.outputs().ids().back();
    const ViewId view = createMappedTestView(comp, dp2, comp.activeWorkspace(), RectI{1960, 40, 700, 500}, "Editor");
    QVERIFY(view.isValid());
    comp.focusView(view);
    QCOMPARE(comp.activeView(), view);
    QCOMPARE(activeOutput(), QStringLiteral("DP-2"));

    // The active window counts, wherever the pointer goes.
    changed.clear();
    comp.injectPointerMotionAbsolute(40, 2000.0, 700.0);
    comp.injectPointerMotionAbsolute(50, 200.0, 100.0);
    QCOMPARE(comp.activeView(), view);
    QCOMPARE(changed.count(), 0);
    comp.focusView(ViewId{});
    QCOMPARE(activeOutput(), QStringLiteral("DP-1"));
    comp.injectPointerMotionAbsolute(60, 2000.0, 900.0);
    QCOMPARE(activeOutput(), QStringLiteral("DP-2"));
    QCOMPARE(changed.count(), 1);
}

void TestPhase14Workspaces::liveSnapshotIpc()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1920, 1080, 60000, 0, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    QVERIFY(comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Scroll));

    const ViewId v1 = createMappedTestView(comp, dp1, ws1, RectI{40, 40, 700, 500}, "Editor");
    const ViewId v2 = createMappedTestView(comp, dp1, ws1, RectI{780, 40, 700, 500}, "Terminal");
    QVERIFY(v1.isValid() && v2.isValid());
    QVERIFY(comp.addViewTag(v1, "code"));
    QVERIFY(comp.toggleActiveTag("code", dp1));
    const TabGroupId gid = comp.createTabGroup(v1);
    QVERIFY(gid.isValid());
    QVERIFY(comp.addViewToTabGroup(gid, v2));
    QVERIFY(comp.createPortalMirror(v1, RectI{1400, 800, 320, 180}) != 0);
    QVERIFY(comp.bindScratchpad("drop", v2));
    comp.setActiveProjectName("phosphor");
    QVERIFY(comp.setViewUrgent(v2, true));

    const QString id1 = QString::fromStdString(comp.views().cold(v1)->stableId);
    const QString id2 = QString::fromStdString(comp.views().cold(v2)->stableId);

    WorkspacesIpcTarget wsIpc(&comp, nullptr, nullptr);
    const QVariantMap snap = wsIpc.liveSnapshot();
    QCOMPARE(snap.value(QStringLiteral("activeWorkspace")).toInt(), 1);
    QCOMPARE(snap.value(QStringLiteral("activeProject")).toString(), QStringLiteral("phosphor"));

    const QVariantList workspaces = snap.value(QStringLiteral("workspaces")).toList();
    QCOMPARE(workspaces.size(), 1);
    QCOMPARE(workspaces.first().toMap().value(QStringLiteral("layoutMode")).toString(), QStringLiteral("scroll"));

    const QVariantMap tags = snap.value(QStringLiteral("tags")).toMap();
    QVERIFY(tags.value(QStringLiteral("tagViewActive")).toBool());
    QCOMPARE(tags.value(QStringLiteral("activeTags")).toStringList(), QStringList{QStringLiteral("code")});

    const QVariantList windows = snap.value(QStringLiteral("windows")).toList();
    QCOMPARE(windows.size(), 2);
    bool checkedV1 = false;
    bool checkedV2 = false;
    for (const QVariant& item : windows) {
        const QVariantMap wm = item.toMap();
        if (wm.value(QStringLiteral("stableId")).toString() == id1) {
            QCOMPARE(wm.value(QStringLiteral("tags")).toStringList(), QStringList{QStringLiteral("code")});
            QVERIFY(wm.value(QStringLiteral("tabGroup")).toString().startsWith(QLatin1String("group:")));
            QCOMPARE(wm.value(QStringLiteral("tabCount")).toInt(), 2);
            QCOMPARE(wm.value(QStringLiteral("urgent")), QVariant(false));
            checkedV1 = true;
        } else if (wm.value(QStringLiteral("stableId")).toString() == id2) {
            QCOMPARE(wm.value(QStringLiteral("scratchpad")).toString(), QStringLiteral("drop"));
            QCOMPARE(wm.value(QStringLiteral("urgent")), QVariant(true));
            checkedV2 = true;
        }
    }
    QVERIFY(checkedV1 && checkedV2);

    const QVariantList tabGroups = snap.value(QStringLiteral("tabGroups")).toList();
    QCOMPARE(tabGroups.size(), 1);
    QCOMPARE(tabGroups.first().toMap().value(QStringLiteral("activeWindow")).toString(), id1);
    QCOMPARE(tabGroups.first().toMap().value(QStringLiteral("windowCount")).toInt(), 2);

    const QVariantList portals = snap.value(QStringLiteral("portals")).toList();
    QCOMPARE(portals.size(), 1);
    QCOMPARE(portals.first().toMap().value(QStringLiteral("windowId")).toString(), id1);
    QCOMPARE(portals.first().toMap().value(QStringLiteral("width")).toInt(), 320);

    const QVariantList scratchpads = snap.value(QStringLiteral("scratchpads")).toList();
    QCOMPARE(scratchpads.size(), 1);
    const QVariantMap spMap = scratchpads.first().toMap();
    QCOMPARE(spMap.value(QStringLiteral("name")).toString(), QStringLiteral("drop"));
    QCOMPARE(spMap.value(QStringLiteral("scope")).toString(), QStringLiteral("global"));
    QCOMPARE(spMap.value(QStringLiteral("windowId")).toString(), id2);
}

void TestPhase14Workspaces::scrollingOffscreenColumnsNotClampedOnDecorationOrWorkAreaChange()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{
        OutputSpec{"DP-1", 1600, 900, 60000, 0, 0, 1.0},
    };
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    DecorationStyle style = comp.decorationStyle();
    style.enabled = true;
    style.titleBarHeight = 36;
    style.borderWidth = 2;
    comp.setDecorationStyle(style);
    comp.setDecorationMode(DecorationMode::ServerSide);

    PlacementControllerOptions pOpts;
    pOpts.enableInProcessOverlays = false;
    pOpts.enableEffectsRuntime = false;
    pOpts.discoverSystemEffectPacks = false;
    PlacementController placement(&comp, pOpts);
    QVERIFY(placement.start());
    const auto stopPlacement = qScopeGuard([&]() {
        placement.stop();
    });

    const OutputId dp1 = comp.outputs().ids().front();
    const WorkspaceId ws1 = comp.activeWorkspace();
    QVERIFY(comp.setWorkspaceLayoutMode(ws1, WorkspaceLayoutMode::Scroll));

    // Create 3 scrolling SSD columns, with col3 positioned off-screen beyond usableArea.right().
    const ViewId col1 = createMappedTestView(comp, dp1, ws1, RectI{16, 80, 760, 780}, "Col1");
    const ViewId col2 = createMappedTestView(comp, dp1, ws1, RectI{800, 80, 760, 780}, "Col2");
    const ViewId col3 = createMappedTestView(comp, dp1, ws1, RectI{1680, 80, 760, 780}, "Col3");
    const ViewId floater = createMappedTestView(comp, dp1, ws1, RectI{100, 10, 500, 300}, "Float");
    QVERIFY(col1.isValid() && col2.isValid() && col3.isValid() && floater.isValid());

    for (const ViewId vid : {col1, col2, col3, floater}) {
        comp.setViewServerDecorations(vid, true);
    }
    comp.views().hot(floater)->floating = true;
    // Restore exact off-screen coordinate for col3 after enabling SSD.
    QVERIFY(comp.setViewGeometry(col3, RectI{1680, 80, 760, 780}, false));
    QVERIFY(comp.setViewGeometry(floater, RectI{100, 10, 500, 300}, false));

    QVERIFY(placement.isViewManagedByPlacement(col1));
    QVERIFY(placement.isViewManagedByPlacement(col2));
    QVERIFY(placement.isViewManagedByPlacement(col3));
    QVERIFY(!placement.isViewManagedByPlacement(floater));

    // Changing DecorationStyle must not pull the off-screen scrolling column into usableArea,
    // while the floating SSD view is clamped so its titlebar stays visible.
    DecorationStyle tallerStyle = style;
    tallerStyle.titleBarHeight = 48;
    comp.setDecorationStyle(tallerStyle);

    QCOMPARE(comp.views().hot(col3)->geometry.x, 1680);
    QVERIFY(comp.viewFrameGeometry(floater).y >= 0);
    QVERIFY(comp.views().hot(floater)->geometry.y >= tallerStyle.resolvedTitleBarHeight() + tallerStyle.borderWidth);
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase14Workspaces tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_workspaces.moc"
