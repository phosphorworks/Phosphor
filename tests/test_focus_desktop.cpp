// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

#include <utility>

using namespace Phosphor;
using namespace Phosphor::LockTest;

namespace {

constexpr std::uint32_t Background = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
constexpr std::uint32_t Bottom = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;

/// The desktop icons: a surface that fills a screen below the windows and takes the keyboard after a click.
struct Desktop : Panel
{
    explicit Desktop(Session& s, std::uint32_t layer = Background, std::size_t output = 0, bool takesKeyboard = true,
                     std::int32_t height = 720)
        : Panel(s.newClient, /*exclusiveZone=*/-1, 1280, height, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
                s.newClient.outputs.at(output), layer)
    {
        if (takesKeyboard) {
            takeKeyboardOnDemand();
        }
        s.pump();
        s.pump();
        id = s.comp.layerSurfaces().hot(s.comp.layerSurfaces().ids().back())->surface;
    }

    SurfaceId id;
};

/// Runs an action, and tells if it changed something.
bool run(Session& s, const char* action)
{
    const auto changed = s.comp.executeBindAction(action);
    s.comp.applyCommits();
    s.pump();
    return changed.value_or(false);
}

void setPolicy(Session& s, FocusPolicy policy, std::uint32_t delayMs = 0)
{
    FocusConfig focus = s.comp.input().focusConfig();
    focus.policy = policy;
    focus.focusFollowsMouseDelayMs = delayMs;
    s.comp.setFocusConfig(focus);
}

/// A click on a place that no window covers.
void clickOnDesktop(Session& s, double x = 640.0, std::uint32_t button = BTN_LEFT, double y = 600.0)
{
    s.comp.injectPointerMotionAbsolute(2, x, y);
    s.comp.injectPointerButton(3, button, true);
    s.comp.injectPointerButton(3, button, false);
    s.pump();
}

} // namespace

/// The action focus-desktop gives the keyboard to the desktop icons, as a click on them does.
class TestFocusDesktop : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void theDesktopGetsTheKeys_data()
    {
        QTest::addColumn<unsigned>("layer");
        QTest::newRow("background") << unsigned(Background);
        QTest::newRow("bottom") << unsigned(Bottom);
    }
    void theDesktopGetsTheKeys()
    {
        QFETCH(const unsigned, layer);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s, layer);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        s.clearLogs();
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        s.type(KEY_A);
        s.pump();
        QCOMPARE(s.newClient.events.count(QStringLiteral("keyboard enter panel")), 1);
        QCOMPARE(s.newClient.events.count(QStringLiteral("key %1 1").arg(KEY_A)), 1);
        QVERIFY(s.oldClient.events.contains(QStringLiteral("keyboard leave old")));
        QVERIFY(s.oldClient.events.filter(QStringLiteral("key ")).isEmpty());

        // Commits of the desktop, as each move of the selection makes, do not take the keyboard away.
        s.comp.applyCommits();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    void theTopmostSurfaceGetsTheKeyboard()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop first(s);
        const Desktop second(s);
        const Desktop silent(s, Bottom, 0, false);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), second.id);
        s.comp.focusView(s.oldView);

        // Now the topmost one takes the keyboard, so a click gives it to the same surface.
        const Desktop widgets(s, Bottom);
        const Desktop late(s);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), widgets.id);
        s.comp.focusView(s.oldView);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), widgets.id);
    }

    void theActionUsesTheActiveOutput()
    {
        Session s;
        QVERIFY(s.init(2));
        const Desktop left(s, Background, 0);
        const Desktop right(s, Background, 1);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);

        // Without a window, it is the output of the pointer.
        s.oldWindow->close();
        s.pump();
        s.comp.applyCommits();
        QVERIFY(!s.comp.activeView().isValid());
        s.comp.focusView({});
        s.comp.injectPointerMotionAbsolute(2, 1900.0, 300.0);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), right.id);
    }

    void nothingHappensWithoutADesktopThatTakesTheKeyboard()
    {
        Session s;
        QVERIFY(s.init(2));
        const SurfaceId window = s.surfaceOf(s.oldView);
        QVERIFY(s.comp.executeBindAction("focus-desktop").has_value());
        QCOMPARE(s.comp.input().keyboardFocus(), window);
        const Desktop silent(s, Background, 0, false);
        const Desktop other(s, Background, 1);
        QVERIFY(!run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), window);
    }

    void aLockedSessionKeepsTheKeyboard()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        const SurfaceId before = s.comp.input().keyboardFocus();
        QCOMPARE(s.comp.executeBindAction("focus-desktop").error(), BindActionError::SessionLocked);
        QCOMPARE(s.comp.input().keyboardFocus(), before);
        lock.unlock(s.comp);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    void aSurfaceWithTheExclusiveKeyboardKeepsIt_data()
    {
        QTest::addColumn<unsigned>("layer");
        QTest::newRow("top") << unsigned(ZWLR_LAYER_SHELL_V1_LAYER_TOP);
        QTest::newRow("overlay") << unsigned(ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
    }
    void aSurfaceWithTheExclusiveKeyboardKeepsIt()
    {
        QFETCH(const unsigned, layer);
        Session s;
        QVERIFY(s.init());
        Desktop launcher(s, layer, 0, false);
        const Desktop desktop(s);
        launcher.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), launcher.id);
        const auto changed = s.comp.executeBindAction("focus-desktop");
        QVERIFY(changed.has_value());
        QVERIFY(!*changed);
        QCOMPARE(s.comp.input().keyboardFocus(), launcher.id);
    }

    void theOverviewKeepsTheKeyboard()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        s.comp.setWorkspaceOverview(true);
        const SurfaceId before = s.comp.input().keyboardFocus();
        const auto changed = s.comp.executeBindAction("focus-desktop");
        QVERIFY(changed.has_value());
        QVERIFY(!*changed);
        QCOMPARE(s.comp.input().keyboardFocus(), before);
    }

    /// Nobody sees the desktop below a fullscreen window, so it gets no key.
    void aFullscreenWindowCoversTheDesktop()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "fullscreen"));
        const auto changed = s.comp.executeBindAction("focus-desktop");
        QVERIFY(changed.has_value());
        QVERIFY(!*changed);
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QVERIFY(run(s, "fullscreen"));
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    void aFullscreenWindowOnAnotherOutputDoesNotMatter()
    {
        Session s;
        QVERIFY(s.init(2));
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewFullscreen(s.newView, true, false, s.comp.outputs().ids().back()));
        s.pump();
        s.comp.focusView(s.oldView);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The bug was there for a click too: the keys went on to the desktop that the window covered.
    void aWindowThatGoesFullscreenTakesTheKeyboardFromTheDesktop()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(run(s, "fullscreen"));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The pointer did not move, so what is below it does not matter.
    void aPointerThatRestsDoesNotTakeTheKeyboard_data()
    {
        QTest::addColumn<int>("policy");
        QTest::addColumn<bool>("overWindow");
        QTest::addColumn<bool>("withPanel");
        QTest::addColumn<bool>("withMenu");
        const int sloppy = static_cast<int>(FocusPolicy::Sloppy);
        const int follow = static_cast<int>(FocusPolicy::FollowMouse);
        QTest::newRow("sloppy, window") << sloppy << true << false << false;
        QTest::newRow("sloppy, window, a panel hides") << sloppy << true << true << false;
        QTest::newRow("sloppy, window, a menu closes") << sloppy << true << false << true;
        QTest::newRow("follow, window") << follow << true << false << false;
        QTest::newRow("follow, desktop") << follow << false << false << false;
        QTest::newRow("follow, desktop, a panel hides") << follow << false << true << false;
    }
    void aPointerThatRestsDoesNotTakeTheKeyboard()
    {
        QFETCH(const int, policy);
        QFETCH(const bool, overWindow);
        QFETCH(const bool, withPanel);
        QFETCH(const bool, withMenu);
        Session s;
        QVERIFY(s.init(2));
        const Desktop desktop(s);
        const Desktop other(s, Background, 1);
        std::unique_ptr<Panel> panel;
        if (withPanel) {
            panel = std::make_unique<Panel>(s.newClient, 0, 1280, 40, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
                                            s.newClient.outputs.front());
            s.pump();
        }
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewGeometry(s.newView, RectI{1500, 100, 300, 200}));
        s.comp.injectPointerMotionAbsolute(2, overWindow ? 1600.0 : 2200.0, overWindow ? 200.0 : 600.0);
        s.comp.focusView(s.oldView);
        setPolicy(s, static_cast<FocusPolicy>(policy));
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        std::unique_ptr<Menu> menu;
        if (withMenu) {
            menu = std::make_unique<Menu>(s.newClient, nullptr, 600, 400, desktop.layerSurface());
            s.pump();
            s.pump();
        }
        QVERIFY(run(s, "fullscreen"));
        QVERIFY(s.comp.isViewFullscreen(s.oldView));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QCOMPARE(s.comp.activeView(), s.oldView);
        if (withMenu) {
            QVERIFY(menu->dismissed);
        }
    }

    /// The window that does not show in front of it is the active one, as when the desktop never had the keyboard.
    void anotherWindowGoesFullscreen()
    {
        const auto focusAfter = [](bool fromDesktop) -> QString {
            Session s;
            if (!s.init()) {
                return QStringLiteral("no session");
            }
            const Desktop desktop(s);
            if (!s.openNew()) {
                return QStringLiteral("no window");
            }
            s.comp.focusView(s.oldView);
            if (fromDesktop && !run(s, "focus-desktop")) {
                return QStringLiteral("no focus");
            }
            (void)s.comp.setViewFullscreen(s.newView, true);
            s.pump();
            s.comp.applyCommits();
            const SurfaceId focus = s.comp.input().keyboardFocus();
            return focus == s.surfaceOf(s.oldView) ? QStringLiteral("old")
                : focus == s.surfaceOf(s.newView)  ? QStringLiteral("new")
                : focus == desktop.id              ? QStringLiteral("desktop")
                                                   : QStringLiteral("nothing");
        };
        const QString without = focusAfter(false);
        QVERIFY2(without == QLatin1String("old") || without == QLatin1String("new"), qPrintable(without));
        QCOMPARE(focusAfter(true), without);
    }

    void theActionsWorkWithAnOpenMenuOfTheDesktop()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        const Menu menu(s.newClient, nullptr, 600, 400, desktop.layerSurface());
        s.pump();
        s.pump();
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QVERIFY(!menu.dismissed);
    }

    void thePointerOverTheDesktopLeavesItTheKeyboard_data()
    {
        QTest::addColumn<unsigned>("delayMs");
        QTest::newRow("at once") << 0U;
        QTest::newRow("after a delay") << 200U;
    }
    void thePointerOverTheDesktopLeavesItTheKeyboard()
    {
        QFETCH(const unsigned, delayMs);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        s.comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
        setPolicy(s, FocusPolicy::FollowMouse, delayMs);
        QVERIFY(run(s, "focus-desktop"));
        s.comp.injectPointerMotionAbsolute(3, 640.0, 600.0);
        s.comp.injectPointerMotionAbsolute(4, 650.0, 610.0);
        s.advance(Second);
        s.comp.applyCommits();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// A right click or the menu key opens a menu. The pointer in it is still on the desktop.
    void thePointerInAMenuLeavesTheDesktopTheKeyboard_data()
    {
        QTest::addColumn<bool>("clicked");
        QTest::addColumn<unsigned>("delayMs");
        QTest::newRow("menu key") << false << 0U;
        QTest::newRow("menu key, delay") << false << 200U;
        QTest::newRow("right click") << true << 0U;
        QTest::newRow("right click, delay") << true << 200U;
    }
    void thePointerInAMenuLeavesTheDesktopTheKeyboard()
    {
        QFETCH(const bool, clicked);
        QFETCH(const unsigned, delayMs);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        setPolicy(s, FocusPolicy::FollowMouse, delayMs);
        if (clicked) {
            clickOnDesktop(s, 640.0, BTN_RIGHT);
        } else {
            QVERIFY(run(s, "focus-desktop"));
        }
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        // Without a delay, the motion to the place of the click took the focus from the window.
        const ViewId active = s.comp.activeView();
        const Menu menu(s.newClient, nullptr, 600, 400, desktop.layerSurface());
        s.pump();
        s.pump();
        s.clearLogs();
        s.comp.injectPointerMotionAbsolute(4, 650.0, 450.0);
        s.comp.injectPointerMotionAbsolute(5, 655.0, 455.0);
        s.pump();
        QVERIFY(s.newClient.events.contains(QStringLiteral("pointer enter menu")));
        s.advance(Second);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QCOMPARE(s.comp.activeView(), active);
    }

    /// The pointer went over another window, and its delay did not end before the desktop got the keyboard.
    void aWindowThatWaitsForTheFocusDoesNotTakeItFromTheDesktop_data()
    {
        QTest::addColumn<int>("policy");
        QTest::newRow("sloppy") << static_cast<int>(FocusPolicy::Sloppy);
        QTest::newRow("follow") << static_cast<int>(FocusPolicy::FollowMouse);
    }
    void aWindowThatWaitsForTheFocusDoesNotTakeItFromTheDesktop()
    {
        QFETCH(const int, policy);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        s.comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
        s.comp.focusView(s.oldView);
        setPolicy(s, static_cast<FocusPolicy>(policy), 200);
        s.comp.injectPointerMotionAbsolute(3, 800.0, 200.0);
        QCOMPARE(s.comp.activeView(), s.oldView);
        QVERIFY(run(s, "focus-desktop"));
        s.advance(Second);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    static void addPointerRows()
    {
        QTest::addColumn<int>("policy");
        QTest::addColumn<unsigned>("layer");
        QTest::addColumn<unsigned>("delayMs");
        for (const auto& [policyName, policy] :
             {std::pair{"sloppy", FocusPolicy::Sloppy}, std::pair{"follow", FocusPolicy::FollowMouse}}) {
            for (const auto& [layerName, layer] :
                 {std::pair{"desktop", Background}, std::pair{"panel", std::uint32_t{ZWLR_LAYER_SHELL_V1_LAYER_TOP}}}) {
                for (const unsigned delay : {0U, 200U}) {
                    QTest::addRow("%s, %s, delay %u", policyName, layerName, delay)
                        << static_cast<int>(policy) << unsigned(layer) << delay;
                }
            }
        }
    }

    /// A small push of the mouse is no wish to leave the desktop or a search field in a panel.
    void aMotionInsideTheActiveWindowDoesNotTakeTheKeyboard_data()
    {
        addPointerRows();
    }
    void aMotionInsideTheActiveWindowDoesNotTakeTheKeyboard()
    {
        QFETCH(const int, policy);
        QFETCH(const unsigned, layer);
        QFETCH(const unsigned, delayMs);
        Session s;
        QVERIFY(s.init());
        const Desktop surface(s, layer, 0, true, layer == Background ? 720 : 40);
        setPolicy(s, static_cast<FocusPolicy>(policy), delayMs);
        s.comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
        if (layer == Background) {
            QVERIFY(run(s, "focus-desktop"));
        } else {
            // The panel gets the keyboard while the pointer rests over the window, as with a click of a touch screen.
            s.comp.seat().setKeyboardFocus(surface.id);
        }
        QCOMPARE(s.comp.input().keyboardFocus(), surface.id);
        s.comp.injectPointerMotionAbsolute(3, 200.1, 200.0);
        s.advance(Second);
        s.comp.injectPointerMotionAbsolute(4, 260.0, 240.0);
        s.advance(Second);
        QCOMPARE(s.comp.input().keyboardFocus(), surface.id);
        QCOMPARE(s.comp.activeView(), s.oldView);
    }

    void aMotionInAWindowWithAModalDialogDoesNotTakeTheKeyboard_data()
    {
        addPointerRows();
    }
    void aMotionInAWindowWithAModalDialogDoesNotTakeTheKeyboard()
    {
        QFETCH(const int, policy);
        QFETCH(const unsigned, layer);
        QFETCH(const unsigned, delayMs);
        Session s;
        QVERIFY(s.init());
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        QVERIFY(s.comp.setViewGeometry(dialog, RectI{700, 100, 300, 200}));
        s.comp.setToplevelModal(s.comp.views().hot(dialog)->toplevel, true);
        const Desktop surface(s, layer, 0, true, layer == Background ? 720 : 40);
        setPolicy(s, static_cast<FocusPolicy>(policy), delayMs);
        s.comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
        s.advance(Second);
        s.comp.focusView(s.oldView);
        QCOMPARE(s.comp.activeView(), dialog);
        if (layer == Background) {
            QVERIFY(run(s, "focus-desktop"));
        } else {
            s.comp.seat().setKeyboardFocus(surface.id);
        }
        QCOMPARE(s.comp.input().keyboardFocus(), surface.id);
        s.comp.injectPointerMotionAbsolute(3, 200.1, 200.0);
        s.advance(Second);
        s.comp.injectPointerMotionAbsolute(4, 260.0, 240.0);
        s.advance(Second);
        QCOMPARE(s.comp.input().keyboardFocus(), surface.id);
        QCOMPARE(s.comp.activeView(), dialog);
    }

    void thePointerThatComesBackGivesTheWindowTheKeyboard_data()
    {
        addPointerRows();
    }
    void thePointerThatComesBackGivesTheWindowTheKeyboard()
    {
        QFETCH(const int, policy);
        QFETCH(const unsigned, layer);
        QFETCH(const unsigned, delayMs);
        constexpr std::uint64_t Ms = 1'000'000ULL;
        Session s;
        QVERIFY(s.init());
        const Desktop surface(s, layer, 0, true, layer == Background ? 720 : 40);
        setPolicy(s, static_cast<FocusPolicy>(policy), delayMs);
        s.comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
        clickOnDesktop(s, 640.0, BTN_LEFT, layer == Background ? 600.0 : 20.0);
        QCOMPARE(s.comp.input().keyboardFocus(), surface.id);
        s.advance(Second);
        s.comp.injectPointerMotionAbsolute(4, 200.0, 200.0);
        if (delayMs != 0) {
            // More motion in the window keeps the time of the first one.
            s.advance(120 * Ms);
            s.comp.injectPointerMotionAbsolute(5, 210.0, 210.0);
            QCOMPARE(s.comp.input().keyboardFocus(), surface.id);
            s.advance(90 * Ms);
        }
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QCOMPARE(s.comp.activeView(), s.oldView);
    }

    /// The compositor gives the exclusive keyboard only to the layers above the windows. Here it is as on demand.
    void aDesktopWithTheExclusiveKeyboardKeepsItAfterACommit_data()
    {
        QTest::addColumn<unsigned>("layer");
        QTest::newRow("background") << unsigned(Background);
        QTest::newRow("bottom") << unsigned(Bottom);
    }
    void aDesktopWithTheExclusiveKeyboardKeepsItAfterACommit()
    {
        QFETCH(const unsigned, layer);
        Session s;
        QVERIFY(s.init());
        Desktop desktop(s, layer, 0, false);
        desktop.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QVERIFY(run(s, "focus-desktop"));
        desktop.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        desktop.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// A user with only a keyboard must get back, also with one window, which was the active one all the time.
    void theOnlyWindowGetsTheKeyboardBack_data()
    {
        QTest::addColumn<QString>("action");
        QTest::addColumn<bool>("clicked");
        for (const char* const action : {"focus-last", "focus-next", "focus-prev", "focus-left", "focus-right",
                                         "focus-up", "focus-down", "switch-windows", "focus-desktop"}) {
            const QString name = QString::fromLatin1(action);
            QTest::newRow(qPrintable(name)) << name << false;
            QTest::newRow(qPrintable(name + QStringLiteral(" after a click"))) << name << true;
        }
    }
    void theOnlyWindowGetsTheKeyboardBack()
    {
        QFETCH(const QString, action);
        QFETCH(const bool, clicked);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        if (clicked) {
            clickOnDesktop(s);
        } else {
            QVERIFY(run(s, "focus-desktop"));
        }
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(run(s, qPrintable(action)));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
        QCOMPARE(s.comp.activeView(), s.oldView);
        // The window has the keyboard now, so nothing more happens.
        if (action != QLatin1String("focus-desktop")) {
            QVERIFY(!run(s, qPrintable(action)));
        }
    }

    /// The same from a panel that got the keyboard with a click.
    void theOnlyWindowGetsTheKeyboardBackFromAPanel_data()
    {
        QTest::addColumn<QString>("action");
        for (const char* const action : {"focus-last", "focus-next", "focus-prev", "focus-left", "focus-right",
                                         "focus-up", "focus-down", "switch-windows"}) {
            QTest::newRow(action) << QString::fromLatin1(action);
        }
    }
    void theOnlyWindowGetsTheKeyboardBackFromAPanel()
    {
        QFETCH(const QString, action);
        Session s;
        QVERIFY(s.init());
        const Desktop panel(s, ZWLR_LAYER_SHELL_V1_LAYER_TOP);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), panel.id);
        QVERIFY(run(s, qPrintable(action)));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    void aFocusActionDoesNotTakeTheExclusiveKeyboard_data()
    {
        QTest::addColumn<QString>("action");
        for (const char* const action : {"focus-last", "focus-next", "focus-left", "switch-windows"}) {
            QTest::newRow(action) << QString::fromLatin1(action);
        }
    }
    void aFocusActionDoesNotTakeTheExclusiveKeyboard()
    {
        QFETCH(const QString, action);
        Session s;
        QVERIFY(s.init());
        Desktop launcher(s, ZWLR_LAYER_SHELL_V1_LAYER_TOP, 0, false);
        launcher.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), launcher.id);
        QVERIFY(!run(s, qPrintable(action)));
        QCOMPARE(s.comp.input().keyboardFocus(), launcher.id);
    }

    /// The desktop is the last used place, so the first step goes to the window before it.
    void theWindowSwitchStartsAtTheLastUsedWindow_data()
    {
        QTest::addColumn<QString>("action");
        QTest::addColumn<bool>("clicked");
        QTest::addColumn<bool>("toLastUsed");
        QTest::newRow("forward") << QStringLiteral("switch-windows") << false << true;
        QTest::newRow("forward after a click") << QStringLiteral("switch-windows") << true << true;
        QTest::newRow("backward") << QStringLiteral("switch-windows-prev") << false << false;
        QTest::newRow("backward after a click") << QStringLiteral("switch-windows-prev") << true << false;
    }
    void theWindowSwitchStartsAtTheLastUsedWindow()
    {
        QFETCH(const QString, action);
        QFETCH(const bool, clicked);
        QFETCH(const bool, toLastUsed);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        s.comp.focusView(s.newView);
        if (clicked) {
            clickOnDesktop(s);
        } else {
            QVERIFY(run(s, "focus-desktop"));
        }
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(run(s, qPrintable(action)));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(toLastUsed ? s.newView : s.oldView));
    }

    void theLastUsedWindowIsTheOneBeforeTheDesktop_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("focus-last") << QStringLiteral("focus-last");
        QTest::newRow("focus-desktop") << QStringLiteral("focus-desktop");
    }
    void theLastUsedWindowIsTheOneBeforeTheDesktop()
    {
        QFETCH(const QString, action);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        s.comp.focusView(s.newView);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(run(s, qPrintable(action)));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        // From a window, focus-last still goes to the other one.
        QVERIFY(run(s, "focus-last"));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    void theDesktopKeepsTheKeyboardWithoutAWindow()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.comp.setViewMinimized(s.oldView, true));
        s.pump();
        QVERIFY(run(s, "focus-desktop"));
        QVERIFY(!run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// Windows that open and close do the same after the action and after a click.
    void windowsOpenAndCloseAsAfterAClick()
    {
        const auto focusAfterEachStep = [](bool clicked) -> QStringList {
            Session s;
            if (!s.init()) {
                return {};
            }
            const Desktop desktop(s);
            QStringList steps;
            const auto note = [&](const char* step) {
                s.comp.applyCommits();
                s.pump();
                const SurfaceId focus = s.comp.input().keyboardFocus();
                const char* const who = !focus.isValid() ? "nothing"
                    : focus == desktop.id                ? "desktop"
                    : focus == s.surfaceOf(s.oldView)    ? "old"
                    : focus == s.surfaceOf(s.newView)    ? "new"
                                                         : "other";
                steps.append(QStringLiteral("%1: %2").arg(QLatin1String(step), QLatin1String(who)));
            };
            const auto toDesktop = [&]() {
                if (clicked) {
                    clickOnDesktop(s);
                } else {
                    (void)run(s, "focus-desktop");
                }
            };
            toDesktop();
            note("desktop");
            (void)s.openNew();
            note("a window opens");
            s.comp.focusView(s.newView);
            toDesktop();
            note("desktop again");
            s.newWindow->close();
            s.pump();
            note("the active window closes");
            s.comp.focusView(s.oldView);
            (void)s.openNew();
            s.comp.focusView(s.newView);
            toDesktop();
            s.oldWindow->close();
            s.pump();
            note("another window closes");
            return steps;
        };
        const QStringList byAction = focusAfterEachStep(false);
        QCOMPARE(byAction.size(), 5);
        QCOMPARE(byAction.at(0), QStringLiteral("desktop: desktop"));
        QCOMPARE(byAction.at(2), QStringLiteral("desktop again: desktop"));
        QCOMPARE(byAction, focusAfterEachStep(true));
    }
};

QTEST_GUILESS_MAIN(TestFocusDesktop)

#include "test_focus_desktop.moc"
