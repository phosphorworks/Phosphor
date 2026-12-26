// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

using namespace Phosphor;
using namespace Phosphor::LockTest;

/// While the session is locked, the compositor records which window is active and tells no window about it. After the
/// unlock, the active window gets the focus. The end of the overview has the same rule for a pointer that rests.
class TestFocusWhileLocked : public QObject
{
    Q_OBJECT

    /// The focus follows the mouse at once, and the overview opens and closes with no animation.
    static bool followTheMouse(Session& s)
    {
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        focus.focusFollowsMouseDelayMs = 0;
        s.comp.setFocusConfig(focus);
        EffectsConfig fx = s.comp.effectsConfig();
        fx.animationsEnabled = false;
        s.comp.setEffectsConfig(fx);
        return s.comp.input().focusConfig().policy == FocusPolicy::FollowMouse;
    }

private Q_SLOTS:
    /// Each way that gives a window the focus. Nothing of it can reach a client before the unlock.
    void testNothingReachesAWindowWhileLocked_data()
    {
        QTest::addColumn<QString>("way");
        QTest::addColumn<int>("policy");
        for (const char* const way : {"request", "focus call", "back and forth", "old closes", "workspace", "taskbar",
                                      "taskbar, minimized", "taskbar, other workspace"}) {
            QTest::newRow(way) << QString::fromLatin1(way) << static_cast<int>(FocusPolicy::Click);
        }
        QTest::newRow("request, focus follows the pointer")
            << QStringLiteral("request") << static_cast<int>(FocusPolicy::FollowMouse);
        QTest::newRow("request, sloppy focus") << QStringLiteral("request") << static_cast<int>(FocusPolicy::Sloppy);
    }

    void testNothingReachesAWindowWhileLocked()
    {
        QFETCH(const QString, way);
        QFETCH(const int, policy);
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = static_cast<FocusPolicy>(policy);
        focus.warpMouseToFocus = true;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        s.comp.injectPointerButton(2, BTN_LEFT, true);
        s.comp.injectPointerButton(2, BTN_LEFT, false);
        s.pump();
        s.oldClient.copyText(s.comp);
        s.advance(2 * Second);
        s.clearLogs();

        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.pump();
        QVERIFY(lock.confirmed);
        QVERIFY(lock.client.events.contains(QStringLiteral("keyboard enter lock1")));
        const SurfaceId lockSurface = s.comp.input().keyboardFocus();
        // The windows lose the keyboard and the pointer with the lock.
        QCOMPARE(s.oldClient.events.count(QStringLiteral("keyboard leave old")), 1);
        QCOMPARE(s.oldClient.events.count(QStringLiteral("pointer leave old")), 1);
        s.clearLogs();

        const double lockPointerX = s.comp.input().pointerX();
        QVERIFY(s.openNew(way == QLatin1String("request")));
        Taskbar taskbar;
        if (way.startsWith(QLatin1String("taskbar"))) {
            if (way == QLatin1String("taskbar, minimized")) {
                QVERIFY(s.comp.setViewMinimized(s.newView, true));
            }
            if (way == QLatin1String("taskbar, other workspace")) {
                QVERIFY(s.comp.moveViewToWorkspace(s.newView, s.comp.createWorkspace("other")));
                QVERIFY(!s.comp.isViewVisibleOnActiveWorkspace(s.newView));
            }
            QVERIFY(taskbar.activate(s.comp, "new"));
            QVERIFY(!s.comp.views().hot(s.newView)->minimized);
            QVERIFY(s.comp.isViewVisibleOnActiveWorkspace(s.newView));
        } else if (way == QLatin1String("focus call")) {
            s.comp.focusView(s.newView);
        } else if (way == QLatin1String("back and forth")) {
            s.comp.focusView(s.newView);
            s.comp.focusView(s.oldView);
            s.comp.focusView(ViewId{});
            s.comp.focusView(s.newView);
        } else if (way == QLatin1String("old closes")) {
            s.oldWindow->close();
            s.pump();
        } else if (way == QLatin1String("workspace")) {
            const WorkspaceId other = s.comp.createWorkspace("other");
            QVERIFY(s.comp.moveViewToWorkspace(s.newView, other));
            QVERIFY(s.comp.activateWorkspace(other));
        }
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().pointerX(), lockPointerX);
        QCOMPARE(s.comp.input().keyboardFocus(), lockSurface);

        s.useAllInput();
        s.advance(Second);
        s.pump();
        lock.client.pump(s.comp);
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), lockSurface);
        QCOMPARE(s.oldClient.events, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
        QVERIFY(!s.newWindow->states.contains(QStringLiteral("active")));
        QVERIFY(!s.oldWindow->states.contains(QStringLiteral("inactive")));
        QCOMPARE(lock.client.events.count(QStringLiteral("key 30 1")), 1);

        s.comp.injectPointerMotionAbsolute(9, 1200.0, 700.0);
        s.clearLogs();
        lock.unlock(s.comp);
        s.pump();
        QVERIFY(!s.comp.isSessionLocked());
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QCOMPARE(s.newClient.events.count(QStringLiteral("keyboard enter new")), 1);
        QVERIFY(!s.oldClient.events.contains(QStringLiteral("keyboard enter old")));
        QCOMPARE(s.newClient.events.count(QStringLiteral("text input enter new")), 1);
        if (way != QLatin1String("old closes")) {
            QVERIFY(s.newClient.events.contains(QStringLiteral("clipboard offer")));
        }
        QCOMPARE(s.newWindow->states, QStringList{QStringLiteral("active")});
        if (way != QLatin1String("old closes")) {
            QCOMPARE(s.oldWindow->states, QStringList{QStringLiteral("inactive")});
        }
        s.type(KEY_B);
        s.pump();
        QCOMPARE(s.newClient.events.count(QStringLiteral("key 48 1")), 1);
        QVERIFY(!s.oldClient.events.contains(QStringLiteral("key 48 1")));
    }

    /// A lock during which nothing changes gives the old window its keyboard back and sends no new state.
    void testUnlockWithoutAChange()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew(false));
        s.clearLogs();
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        // The focus goes to the other window and comes back.
        s.comp.focusView(s.newView);
        s.comp.focusView(s.oldView);
        s.clearLogs();
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QCOMPARE(s.oldClient.events.count(QStringLiteral("keyboard enter old")), 1);
        QCOMPARE(s.oldWindow->states, QStringList());
        QCOMPARE(s.newWindow->states, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
    }

    void testTheUsualRulesDecide_data()
    {
        QTest::addColumn<QString>("request");
        QTest::addColumn<int>("prevention");
        QTest::addColumn<bool>("focused");
        const auto row = [](const char* name, const char* request, FocusStealingPrevention prevention, bool focused) {
            QTest::newRow(name) << QString::fromLatin1(request) << static_cast<int>(prevention) << focused;
        };
        row("none", "first", FocusStealingPrevention::None, true);
        row("low", "first", FocusStealingPrevention::Low, true);
        row("low, no request", "no request", FocusStealingPrevention::Low, false);
        row("low, second request", "second", FocusStealingPrevention::Low, false);
        row("low, the active window is fullscreen", "fullscreen", FocusStealingPrevention::Low, true);
        row("low, another workspace", "workspace", FocusStealingPrevention::Low, false);
        row("medium, the user typed before the lock", "typed before", FocusStealingPrevention::Medium, false);
        row("medium, the user types the password", "typed password", FocusStealingPrevention::Medium, true);
        row("high", "first", FocusStealingPrevention::High, false);
        row("high, with a token of the active window", "token", FocusStealingPrevention::High, true);
        row("extreme", "first", FocusStealingPrevention::Extreme, false);
    }

    /// The lock changes no rule: each row has the same result with a lock and without one.
    void testTheUsualRulesDecide()
    {
        QFETCH(const QString, request);
        QFETCH(const int, prevention);
        QFETCH(const bool, focused);
        for (const bool locks : {false, true}) {
            if (!locks && request == QLatin1String("typed password")) {
                continue;
            }
            Session s;
            QVERIFY(s.init());
            FocusConfig focus = s.comp.input().focusConfig();
            focus.focusStealingPrevention = static_cast<FocusStealingPrevention>(prevention);
            s.comp.setFocusConfig(focus);
            s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
            s.comp.injectPointerButton(2, BTN_LEFT, true);
            s.comp.injectPointerButton(2, BTN_LEFT, false);
            s.pump();
            QVERIFY(s.oldClient.lastButtonSerial != 0);
            s.advance(request == QLatin1String("typed before") ? Second / 10 : 5 * Second);
            if (request == QLatin1String("fullscreen")) {
                QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
                s.pump();
            }

            LockScreen lock;
            if (locks) {
                QVERIFY(lock.lock(s.comp));
            }
            if (request == QLatin1String("typed password")) {
                s.type(KEY_A);
            }
            QVERIFY(s.openNew(false));
            if (request == QLatin1String("workspace")) {
                QVERIFY(s.comp.moveViewToWorkspace(s.newView, s.comp.createWorkspace("other")));
            }
            if (request == QLatin1String("second")) {
                s.newWindow->askForFocus(s.comp);
                s.comp.focusView(s.oldView);
            }
            if (request != QLatin1String("no request")) {
                s.newWindow->askForFocus(s.comp, request == QLatin1String("token") ? s.oldWindow.get() : nullptr);
            }
            const bool urgent = !focused && request != QLatin1String("no request");
            QCOMPARE(s.comp.activeView(), focused ? s.newView : s.oldView);
            QCOMPARE(s.comp.views().hot(s.newView)->urgent, urgent);
            if (locks) {
                lock.unlock(s.comp);
            }
            s.pump();
            QCOMPARE(s.comp.activeView(), focused ? s.newView : s.oldView);
            QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.comp.activeView()));
            QCOMPARE(s.comp.views().hot(s.newView)->urgent, urgent);
            QCOMPARE(s.newWindow->activated, focused);
            QCOMPARE(s.oldWindow->activated, !focused);
        }
    }

    void testWindowsCloseBeforeTheUnlock_data()
    {
        QTest::addColumn<bool>("newCloses");
        QTest::addColumn<bool>("oldCloses");
        QTest::newRow("new") << true << false;
        QTest::newRow("old") << false << true;
        QTest::newRow("both") << true << true;
    }

    void testWindowsCloseBeforeTheUnlock()
    {
        QFETCH(const bool, newCloses);
        QFETCH(const bool, oldCloses);
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        QCOMPARE(s.comp.activeView(), s.newView);
        s.clearLogs();
        if (newCloses) {
            s.newWindow->close();
        }
        if (oldCloses) {
            s.oldWindow->close();
        }
        s.pump();
        const ViewId expected = !newCloses ? s.newView : !oldCloses ? s.oldView : ViewId{};
        QCOMPARE(s.comp.activeView(), expected);
        QCOMPARE(s.oldClient.events, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), expected);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(expected));
        if (!newCloses) {
            QVERIFY(s.newWindow->activated);
        } else if (!oldCloses) {
            QVERIFY(s.oldWindow->activated);
        }
    }

    /// The old window hides and shows again during the lock. It must not come back with the activated state.
    void testOldWindowShowsAgainWhileLocked()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        s.clearLogs();
        s.oldWindow->hide();
        s.pump();
        wl_surface_commit(s.oldWindow->surface);
        s.pump();
        s.oldWindow->show();
        s.pump();
        QVERIFY(s.comp.views().hot(s.oldView)->mapped);
        QCOMPARE(s.comp.activeView(), s.newView);
        QVERIFY(!s.oldWindow->activated);
        // The window gets the focus again, so the unlock has to send the state that it lost.
        s.comp.focusView(s.oldView);
        s.pump();
        QVERIFY(!s.oldWindow->activated);
        lock.unlock(s.comp);
        s.pump();
        QVERIFY(s.oldWindow->activated);
        QVERIFY(!s.newWindow->activated);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The last of several windows gets the focus, and the others hear nothing.
    void testSeveralNewWindows()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        Window second(s.newClient, "second");
        const ViewId secondView = s.map(s.newClient, second);
        second.askForFocus(s.comp);
        Window third(s.newClient, "third");
        const ViewId thirdView = s.map(s.newClient, third);
        third.askForFocus(s.comp);
        QCOMPARE(s.comp.activeView(), thirdView);
        QCOMPARE(s.newClient.events, QStringList());
        third.close();
        s.pump();
        QCOMPARE(s.comp.activeView(), secondView);
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(secondView));
        QCOMPARE(s.newClient.events.filter(QStringLiteral("keyboard enter")),
                 QStringList{QStringLiteral("keyboard enter second")});
        QVERIFY(second.activated);
        QVERIFY(!s.newWindow->states.contains(QStringLiteral("active")));
        QVERIFY(!s.oldWindow->activated);
    }

    /// The workspace changes while the session is locked, and the old window is no longer shown.
    void testWorkspaceChangesWhileLocked()
    {
        Session s;
        QVERIFY(s.init());
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.activateWorkspace(s.comp.createWorkspace("empty")));
        s.clearLogs();
        QCOMPARE(s.comp.activeView(), ViewId{});
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), ViewId{});
        QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
        QCOMPARE(s.oldClient.events, QStringList());
        QVERIFY(!s.oldWindow->activated);
    }

    /// The user types on the second output. A new window must not move the keyboard to the first lock surface.
    void testTwoOutputs()
    {
        Session s;
        QVERIFY(s.init(2));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.injectPointerMotionAbsolute(1, 1800.0, 300.0);
        s.comp.injectPointerButton(2, BTN_LEFT, true);
        s.comp.injectPointerButton(2, BTN_LEFT, false);
        lock.client.pump(s.comp);
        const QStringList enters = lock.client.events.filter(QStringLiteral("keyboard enter"));
        QCOMPARE(enters.size(), 2);
        const SurfaceId typedOn = s.comp.input().keyboardFocus();
        lock.redraw(s.comp);
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewGeometry(s.newView, RectI{1400, 100, 300, 200}));
        s.pump();
        lock.client.pump(s.comp);
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), typedOn);
        QCOMPARE(lock.client.events.filter(QStringLiteral("keyboard enter")), enters);
        QCOMPARE(s.newClient.events, QStringList());
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QVERIFY(s.newWindow->activated);
        QVERIFY(!s.oldWindow->activated);
    }

    void testLockClientCrashes_data()
    {
        QTest::addColumn<bool>("confirmed");
        QTest::newRow("after the lock is complete") << true;
        QTest::newRow("before the lock is complete") << false;
    }

    /// A crash keeps the session locked, also before the lock is complete. Nothing reaches the windows.
    void testLockClientCrashes()
    {
        QFETCH(const bool, confirmed);
        Session s;
        QVERIFY(s.init(1, confirmed));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QCOMPARE(lock.confirmed, confirmed);
        QVERIFY(s.openNew());
        s.clearLogs();
        lock.crash(s.comp);
        s.pump();
        QVERIFY(s.comp.isSessionLocked());
        QCOMPARE(s.comp.activeView(), s.newView);
        s.comp.focusView(s.oldView);
        s.comp.focusView(s.newView);
        s.useAllInput();
        QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
        QCOMPARE(s.oldClient.events, QStringList());
        QCOMPARE(s.newClient.events, QStringList());
        QVERIFY(!s.newWindow->activated);
        s.comp.setSessionLocked(false);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QCOMPARE(s.newClient.events.count(QStringLiteral("keyboard enter new")), 1);
        QVERIFY(s.newWindow->activated);
        QVERIFY(!s.oldWindow->activated);
    }

    /// The pointer rests over the old window. The unlock is no pointer motion, so the new window keeps the focus.
    void testPointerDoesNotTakeTheFocusBack_data()
    {
        QTest::addColumn<int>("delayMs");
        QTest::newRow("no delay") << 0;
        QTest::newRow("delay") << 200;
    }

    void testPointerDoesNotTakeTheFocusBack()
    {
        QFETCH(const int, delayMs);
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        focus.focusFollowsMouseDelayMs = static_cast<std::uint32_t>(delayMs);
        s.comp.setFocusConfig(focus);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        lock.unlock(s.comp);
        s.advance(Second);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().pointerFocus(), s.surfaceOf(s.oldView));
        s.comp.injectPointerMotionAbsolute(2, 210.0, 200.0);
        s.advance(Second);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
    }

    /// The rules refuse the focus to a new window that opens under the pointer. The unlock must not give it either.
    void testPointerGivesNoFocusToARefusedWindow()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::Sloppy;
        focus.focusStealingPrevention = FocusStealingPrevention::Extreme;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 800.0, 200.0);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        lock.unlock(s.comp);
        s.comp.applyCommits();
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
        QVERIFY(s.comp.views().hot(s.newView)->urgent);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The active window goes behind another tab during the lock. The tab that shows gets its own layout.
    void testActiveWindowIsAHiddenTab()
    {
        Session s;
        QVERIFY(s.init());
        KeyboardConfig kb = s.comp.input().keyboardConfig();
        kb.layout = "us,de";
        kb.perWindowLayout = true;
        QVERIFY(s.comp.setKeyboardConfig(kb));
        QVERIFY(s.openNew(false));
        QVERIFY(s.comp.input().keymap().setActiveGroup(1));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.input().keymap().setActiveGroup(0));
        const TabGroupId group = s.comp.createTabGroup(s.newView);
        QVERIFY(s.comp.addViewToTabGroup(group, s.oldView));
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        QCOMPARE(s.comp.input().keymap().wireState().group, 0U);
        QVERIFY(s.newWindow->activated);
        QVERIFY(!s.oldWindow->activated);
        // The hidden tab keeps its layout from before the lock.
        QVERIFY(s.comp.activateTabInGroup(group, s.oldView));
        QCOMPARE(s.comp.activeView(), s.oldView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 1U);
    }

    /// The pointer rests on no window, so no window is active. The unlock keeps it so.
    void testNoActiveWindowUnderThePointer()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        s.comp.injectPointerMotionAbsolute(2, 1200.0, 700.0);
        QCOMPARE(s.comp.activeView(), ViewId{});
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), ViewId{});
        QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
        QVERIFY(!s.oldWindow->activated);
    }

    /// The lock shows a panel that a fullscreen window hides. The unlock hides it again, under a pointer that rests.
    void testPanelUnderAFullscreenWindow()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        s.comp.setFocusConfig(focus);
        Panel panel(s.oldClient);
        s.pump();
        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        s.comp.applyCommits();
        const LayerSurfaceId panelId = s.comp.layerSurfaces().ids().front();
        QVERIFY(s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.oldView);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        s.comp.applyCommits();
        QVERIFY(!s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        lock.unlock(s.comp);
        s.comp.applyCommits();
        s.pump();
        QVERIFY(s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
    }

    /// The overview shows a panel that a fullscreen window hides. The panel hides again after the overview, and the
    /// window that the user chose keeps the focus until the pointer moves.
    void testPanelHidesAfterTheOverview()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(followTheMouse(s));
        Panel panel(s.oldClient);
        s.pump();
        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        QVERIFY(s.openNew());
        s.comp.applyCommits();
        const LayerSurfaceId panelId = s.comp.layerSurfaces().ids().front();
        QVERIFY(s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        s.comp.injectPointerMotionAbsolute(1, 800.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.newView);

        s.comp.setWorkspaceOverview(true);
        s.comp.applyCommits();
        QVERIFY(!s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        s.comp.focusView(s.oldView);
        s.comp.setWorkspaceOverview(false);
        QCOMPARE(s.comp.activeView(), s.oldView);
        s.comp.applyCommits();
        QVERIFY(s.comp.layerSurfaces().hot(panelId)->hiddenByFullscreen);
        QCOMPARE(s.comp.activeView(), s.oldView);
        s.comp.injectPointerMotionAbsolute(2, 801.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.newView);
    }

    void testDragEndsAfterTheOverview_data()
    {
        QTest::addColumn<bool>("bound");
        QTest::newRow("button of the drag") << false;
        QTest::newRow("button of a shortcut") << true;
    }
    /// A drag of data ends after the overview, with the release of the last button. The release is no motion either.
    void testDragEndsAfterTheOverview()
    {
        QFETCH(const bool, bound);
        Session s;
        QVERIFY(s.init());
        QVERIFY(followTheMouse(s));
        QVERIFY(s.openNew());
        if (bound) {
            Keybind bind;
            bind.id = "test-right";
            bind.trigger = BindTriggerKind::MouseButton;
            bind.mouseButton = BTN_RIGHT;
            bind.action = "zoom-out"; // Does nothing, because no zoom is active
            s.comp.input().addUserBind(std::move(bind));
        }
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.oldView);
        if (bound) {
            s.comp.injectPointerButton(2, BTN_RIGHT, true);
            QVERIFY(s.comp.input().isButtonSuppressed(BTN_RIGHT));
        }
        s.comp.injectPointerButton(3, BTN_LEFT, true);
        s.pump();
        wl_data_device_start_drag(s.oldClient.dataDevice, nullptr, s.oldWindow->surface, nullptr,
                                  s.oldClient.lastButtonSerial);
        s.pump();
        QVERIFY(s.comp.dataDevice().isDragActive());
        s.comp.injectPointerMotionAbsolute(4, 800.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.oldView);

        s.comp.setWorkspaceOverview(true);
        s.comp.setWorkspaceOverview(false);
        s.comp.injectPointerButton(5, BTN_LEFT, false);
        if (bound) {
            QVERIFY(s.comp.dataDevice().isDragActive());
            s.comp.injectPointerButton(6, BTN_RIGHT, false);
        }
        QVERIFY(!s.comp.dataDevice().isDragActive());
        QCOMPARE(s.comp.activeView(), s.oldView);
        s.comp.injectPointerMotionAbsolute(7, 801.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.newView);
    }

    /// The pointer goes to the new window with the unlock, as it does without a lock.
    void testPointerWarpsWithTheUnlock()
    {
        Session s;
        QVERIFY(s.init());
        FocusConfig focus = s.comp.input().focusConfig();
        focus.warpMouseToFocus = true;
        s.comp.setFocusConfig(focus);
        s.comp.injectPointerMotionAbsolute(1, 200.0, 200.0);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        QCOMPARE(s.comp.input().pointerX(), 200.0);
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().pointerX(), 850.0);
        QCOMPARE(s.comp.input().pointerFocus(), s.surfaceOf(s.newView));
    }

    /// Each window has its own keyboard layout. The lock screen keeps the layout that the user types with.
    void testKeyboardLayoutOfEachWindow()
    {
        Session s;
        QVERIFY(s.init());
        KeyboardConfig kb = s.comp.input().keyboardConfig();
        kb.layout = "us,de,fr";
        kb.perWindowLayout = true;
        QVERIFY(s.comp.setKeyboardConfig(kb));
        QVERIFY(s.comp.input().keymap().setActiveGroup(1));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.input().keymap().setActiveGroup(2));
        QVERIFY(s.openNew());
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 2U);
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.input().keymap().wireState().group, 0U);
        QCOMPARE(s.newClient.group, 0U);
        // The old window has the layout from before the lock, not the one of the lock screen.
        s.comp.focusView(s.oldView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 1U);
        // The window also gets its layout back when it stays active.
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        QVERIFY(s.comp.input().keymap().setActiveGroup(2));
        second.unlock(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
        QCOMPARE(s.comp.input().keymap().wireState().group, 1U);
    }

    /// An X11 window takes the X11 focus when it hears that it is active, so it hears it after the unlock.
    void testX11Window()
    {
        Session s;
        QVERIFY(s.init());
        std::vector<std::pair<ViewId, bool>> calls;
        XwaylandHooks hooks;
        hooks.userData = &calls;
        hooks.onViewActivated = [](void* d, ViewId view, bool active) {
            static_cast<std::vector<std::pair<ViewId, bool>>*>(d)->emplace_back(view, active);
        };
        s.comp.setXwaylandHooks(hooks);
        const auto resetHooks = qScopeGuard([&s] {
            s.comp.setXwaylandHooks(XwaylandHooks{});
        });
        const ViewId x11 =
            s.comp.createXwaylandView(SurfaceId{}, RectI{700, 100, 300, 200}, "X11", "app.x11", ViewSizeHints{});
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        s.comp.setXwaylandViewMapped(x11, true);
        s.comp.focusView(x11);
        QCOMPARE(s.comp.activeView(), x11);
        QVERIFY(calls.empty());
        lock.unlock(s.comp);
        s.pump();
        QCOMPARE(calls.size(), std::size_t{1});
        QCOMPARE(calls.front().first, x11);
        QVERIFY(calls.front().second);
        QVERIFY(!s.oldWindow->activated);

        // The X server takes the focus from a window that hides, so the unlock has to give it again.
        calls.clear();
        LockScreen second;
        QVERIFY(second.lock(s.comp));
        s.comp.focusView(s.oldView);
        QVERIFY(calls.empty());
        s.comp.setXwaylandViewMapped(x11, false);
        s.comp.setXwaylandViewMapped(x11, true);
        s.comp.focusView(x11);
        QCOMPARE(calls.size(), std::size_t{1});
        QVERIFY(!calls.front().second);
        second.unlock(s.comp);
        QCOMPARE(calls.size(), std::size_t{2});
        QCOMPARE(calls.back().first, x11);
        QVERIFY(calls.back().second);
        s.comp.destroyXwaylandView(x11);
    }

    /// The observers hear of the change at once, so that placement and plugins know which window is active.
    void testObserversHearOfTheChange()
    {
        Session s;
        QVERIFY(s.init());
        std::vector<ViewId> seen;
        PlacementObserver observer;
        observer.userData = &seen;
        observer.onViewFocusChanged = [](void* d, ViewId view) {
            static_cast<std::vector<ViewId>*>(d)->push_back(view);
        };
        s.comp.setPlacementObserver(observer);
        const auto resetObserver = qScopeGuard([&s] {
            s.comp.setPlacementObserver(PlacementObserver{});
        });
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.openNew());
        QCOMPARE(seen, std::vector<ViewId>{s.newView});
        lock.unlock(s.comp);
        QCOMPARE(seen, std::vector<ViewId>{s.newView});
    }
};

QTEST_GUILESS_MAIN(TestFocusWhileLocked)

#include "test_focus_while_locked.moc"
