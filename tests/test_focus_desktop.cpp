// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

#include <memory>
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

/// A question of the desktop, which covers the screen. It takes the keyboard, and then it is on demand if @p released.
std::unique_ptr<Desktop> ask(Session& s, bool released)
{
    auto question = std::make_unique<Desktop>(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
    question->setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    s.pump();
    if (released) {
        question->takeKeyboardOnDemand();
        s.pump();
    }
    return question;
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

    /// A question of the desktop, or a launcher, takes the keyboard. After it, the user works on the desktop again.
    void theDesktopGetsTheKeyboardBack_data()
    {
        QTest::addColumn<bool>("exclusive");
        QTest::addColumn<bool>("released");
        QTest::addColumn<bool>("hasWindow");
        for (const bool hasWindow : {false, true}) {
            const char* const where = hasWindow ? "a window" : "no window";
            QTest::addRow("exclusive, %s", where) << true << false << hasWindow;
            QTest::addRow("exclusive at first, %s", where) << true << true << hasWindow;
            QTest::addRow("clicked, %s", where) << false << false << hasWindow;
        }
    }
    void theDesktopGetsTheKeyboardBack()
    {
        QFETCH(const bool, exclusive);
        QFETCH(const bool, released);
        QFETCH(const bool, hasWindow);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        if (!hasWindow) {
            QVERIFY(s.comp.setViewMinimized(s.oldView, true));
            s.pump();
        }
        QVERIFY(run(s, "focus-desktop"));
        {
            Desktop question(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
            if (exclusive) {
                question.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
                s.pump();
            } else {
                clickOnDesktop(s);
            }
            QCOMPARE(s.comp.input().keyboardFocus(), question.id);
            if (released) {
                question.takeKeyboardOnDemand();
                s.pump();
                QCOMPARE(s.comp.input().keyboardFocus(), question.id);
            }
        }
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The next question has a surface of its own, and the first one goes away after it came.
    void theDesktopGetsTheKeyboardBackAfterTwoQuestions()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        auto first = ask(s, /*released=*/false);
        const auto second = ask(s, /*released=*/false);
        QCOMPARE(s.comp.input().keyboardFocus(), second->id);
        first.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), second->id);
        second->setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The user went to a window since then, with a click or from a launcher that still had the keyboard.
    void aWindowThatTheUserChoseKeepsTheKeyboard_data()
    {
        QTest::addColumn<bool>("released");
        QTest::newRow("from a launcher") << false;
        QTest::newRow("beside a question") << true;
    }
    void aWindowThatTheUserChoseKeepsTheKeyboard()
    {
        QFETCH(const bool, released);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        {
            Desktop launcher(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
            launcher.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
            s.pump();
            if (released) {
                launcher.takeKeyboardOnDemand();
                s.pump();
            }
            s.comp.focusView(s.oldView);
            QCOMPARE(s.comp.input().keyboardFocus(), released ? s.surfaceOf(s.oldView) : launcher.id);
        }
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The session locks while a question of the desktop is open. Lambent hides the question during the lock.
    void theDesktopGetsTheKeyboardBackAfterALock_data()
    {
        QTest::addColumn<bool>("hides");
        QTest::addColumn<bool>("released");
        for (const bool hides : {false, true}) {
            for (const bool released : {false, true}) {
                QTest::addRow("%s, %s", hides ? "the question hides" : "the question stays",
                              released ? "on demand" : "exclusive")
                    << hides << released;
            }
        }
    }
    void theDesktopGetsTheKeyboardBackAfterALock()
    {
        QFETCH(const bool, hides);
        QFETCH(const bool, released);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        auto question = ask(s, released);
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        QVERIFY(s.comp.input().keyboardFocus() != question->id);
        if (hides) {
            question.reset();
            s.pump();
        }
        lock.unlock(s.comp);
        s.pump();
        if (hides) {
            QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
            question = ask(s, released);
        }
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        question.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The user goes from the question to the desktop of another monitor.
    void theLastDesktopGetsTheKeyboardBack()
    {
        Session s;
        QVERIFY(s.init(2));
        const Desktop left(s, Background, 0);
        const Desktop right(s, Background, 1);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
        auto question = ask(s, /*released=*/true);
        clickOnDesktop(s, 1900.0);
        QCOMPARE(s.comp.input().keyboardFocus(), right.id);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        question.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), right.id);
    }

    /// The question was on a monitor that goes away, with the window that the user had before the desktop.
    void theMonitorOfTheQuestionGoesAway()
    {
        Session s;
        QVERIFY(s.init(2));
        s.comp.setWorkspaceConfig(WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .count = 1});
        const OutputId away = s.comp.outputByName("OUT-2");
        QVERIFY(s.openNew());
        QVERIFY(s.comp.moveViewToOutput(s.newView, away));
        s.comp.focusView(s.newView);
        const Desktop left(s, Background, 0);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
        QCOMPARE(s.comp.activeView(), s.newView);
        Desktop question(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, 1);
        question.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), question.id);
        QVERIFY(s.comp.removeOutput(away));
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
    }

    /// A click beside the panels gives the keys to the overview, and no older panel takes them.
    void aClickInTheOverviewTakesTheKeyboardFromThePanels()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        const Desktop older(s, ZWLR_LAYER_SHELL_V1_LAYER_TOP, 0, true, 200);
        Desktop newer(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, 0, true, 100);
        QVERIFY(s.comp.setViewMinimized(s.oldView, true));
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        s.comp.setWorkspaceOverview(true);
        clickOnDesktop(s, 640.0, BTN_LEFT, 150.0);
        QCOMPARE(s.comp.input().keyboardFocus(), older.id);
        clickOnDesktop(s, 640.0, BTN_LEFT, 50.0);
        QCOMPARE(s.comp.input().keyboardFocus(), newer.id);
        s.comp.injectPointerMotionAbsolute(2, 640.0, 600.0);
        s.comp.injectPointerButton(3, BTN_LEFT, true);
        QCOMPARE(s.comp.input().keyboardFocus(), SurfaceId{});
        // A panel changes something.
        newer.takeKeyboardOnDemand();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The user goes to a workspace, so its window gets the keyboard and not the desktop.
    void aWorkspaceSwitchGivesTheKeyboardToItsWindow()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        const WorkspaceId here = s.comp.activeWorkspace();
        const WorkspaceId other = s.comp.createWorkspace("Other");
        QVERIFY(s.comp.moveViewToWorkspace(s.oldView, other));
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(s.comp.activateWorkspace(other));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));

        // A window on the workspace that nobody sees closes.
        QVERIFY(s.comp.activateWorkspace(here));
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        s.oldWindow->close();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// Nobody sees the desktop any more, so it does not get the keyboard back.
    void aCoveredDesktopDoesNotGetTheKeyboardBack()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        {
            Desktop question(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
            question.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
            s.pump();
            QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
            s.pump();
        }
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The user looks at the fullscreen window, and the other desktop had the keyboard only before.
    void aFullscreenWindowGetsTheKeyboardAndNotTheOtherDesktop()
    {
        Session s;
        QVERIFY(s.init(2));
        const Desktop left(s, Background, 0);
        const Desktop right(s, Background, 1);
        clickOnDesktop(s, 1900.0);
        QCOMPARE(s.comp.input().keyboardFocus(), right.id);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
        QVERIFY(run(s, "fullscreen"));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The same when the other desktop comes next only after a question, a lock or a panel.
    void aCoveredSurfaceDoesNotPassTheKeyboardOn_data()
    {
        QTest::addColumn<QString>("what");
        for (const char* const what : {"question", "lock", "panel"}) {
            QTest::newRow(what) << QString::fromLatin1(what);
        }
    }
    void aCoveredSurfaceDoesNotPassTheKeyboardOn()
    {
        QFETCH(const QString, what);
        Session s;
        QVERIFY(s.init(2));
        const Desktop left(s, Background, 0);
        const Desktop right(s, Background, 1);
        clickOnDesktop(s, 1900.0);
        QCOMPARE(s.comp.input().keyboardFocus(), right.id);
        if (what == QLatin1String("panel")) {
            const Desktop panel(s, ZWLR_LAYER_SHELL_V1_LAYER_TOP, 0, true, 40);
            clickOnDesktop(s, 640.0, BTN_LEFT, 20.0);
            QCOMPARE(s.comp.input().keyboardFocus(), panel.id);
            QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
            s.pump();
            s.comp.applyCommits();
            QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
            return;
        }
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
        if (what == QLatin1String("lock")) {
            LockScreen lock;
            QVERIFY(lock.lock(s.comp));
            QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
            s.pump();
            lock.unlock(s.comp);
        } else {
            auto question = ask(s, /*released=*/false);
            QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
            s.pump();
            QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        }
        s.pump();
        s.comp.applyCommits();
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// An overlay of Phosphor, such as the list of the shortcuts, takes the keyboard for a moment.
    void anOverlayOfPhosphorGivesTheKeyboardBack_data()
    {
        QTest::addColumn<bool>("hasQuestion");
        QTest::addColumn<bool>("choosesWindow");
        QTest::newRow("to the desktop") << false << false;
        QTest::newRow("to a question") << true << false;
        QTest::newRow("to the chosen window") << false << true;
    }
    void anOverlayOfPhosphorGivesTheKeyboardBack()
    {
        QFETCH(const bool, hasQuestion);
        QFETCH(const bool, choosesWindow);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        std::unique_ptr<Desktop> question;
        if (hasQuestion) {
            question = ask(s, /*released=*/true);
            QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        }
        bool isOpen = true;
        OverlayInputHooks hooks;
        hooks.userData = &isOpen;
        hooks.hasExclusiveKeyboard = [](void* d) {
            return *static_cast<bool*>(d);
        };
        s.comp.setOverlayInputHooks(hooks);
        const auto reset = qScopeGuard([&s] {
            s.comp.setOverlayInputHooks({});
        });
        s.comp.refreshKeyboardFocus();
        QVERIFY(!s.comp.input().keyboardFocus().isValid());
        if (choosesWindow) {
            s.comp.focusView(s.oldView);
        }
        isOpen = false;
        s.comp.refreshKeyboardFocus();
        QCOMPARE(s.comp.input().keyboardFocus(),
                 choosesWindow     ? s.surfaceOf(s.oldView)
                     : hasQuestion ? question->id
                                   : desktop.id);
        question.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), choosesWindow ? s.surfaceOf(s.oldView) : desktop.id);
    }

    void aTagSwitchGivesTheKeyboardToTheWindow()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewTags(s.oldView, std::vector<std::string>{"one"}));
        QVERIFY(s.comp.setViewTags(s.newView, std::vector<std::string>{"two"}));
        QVERIFY(s.comp.setActiveTags(std::vector<std::string>{"one"}));
        s.comp.focusView(s.oldView);
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(s.comp.setActiveTags(std::vector<std::string>{"two"}));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));

        // Over a tag with no window.
        clickOnDesktop(s);
        QVERIFY(s.comp.setActiveTags(std::vector<std::string>{"empty"}));
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(!s.comp.activeView().isValid());
        QVERIFY(s.comp.setActiveTags(std::vector<std::string>{"one"}));
        QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.oldView));
    }

    /// The lock starts or ends while another surface has the keyboard for itself, or while a window covers the desktop
    /// for a moment.
    void theLockForgetsNoSurface_data()
    {
        QTest::addColumn<bool>("overlay");
        QTest::newRow("an overlay of Phosphor is open at the unlock") << true;
        QTest::newRow("a window is fullscreen during the lock") << false;
    }
    void theLockForgetsNoSurface()
    {
        QFETCH(const bool, overlay);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        auto question = ask(s, /*released=*/true);
        bool isOpen = false;
        OverlayInputHooks hooks;
        hooks.userData = &isOpen;
        hooks.hasExclusiveKeyboard = [](void* d) {
            return *static_cast<bool*>(d);
        };
        s.comp.setOverlayInputHooks(hooks);
        const auto reset = qScopeGuard([&s] {
            s.comp.setOverlayInputHooks({});
        });
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        if (overlay) {
            isOpen = true;
        } else {
            QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
            // A commit of a layer surface looks at the surfaces that wait.
            question->takeKeyboardOnDemand();
            s.pump();
            QVERIFY(s.comp.setViewFullscreen(s.oldView, false));
            s.pump();
        }
        lock.unlock(s.comp);
        s.pump();
        if (overlay) {
            QVERIFY(s.comp.input().keyboardFocus() != question->id);
            isOpen = false;
            s.comp.refreshKeyboardFocus();
        }
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        question.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// A fullscreen window on the other output closes, and the panel there shows again. That picks the surface under a
    /// pointer that did not move.
    void aPointerThatRestsAfterAFullscreenWindowDoesNotTakeTheKeyboard_data()
    {
        QTest::addColumn<bool>("overWindow");
        QTest::newRow("over a window") << true;
        QTest::newRow("over the desktop") << false;
    }
    void aPointerThatRestsAfterAFullscreenWindowDoesNotTakeTheKeyboard()
    {
        QFETCH(const bool, overWindow);
        Session s;
        QVERIFY(s.init(2));
        const Desktop left(s, Background, 0);
        const Desktop right(s, Background, 1);
        const Panel panel(s.newClient, 0, 1280, 40, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, s.newClient.outputs.back());
        s.pump();
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewGeometry(s.newView, RectI{1500, 100, 300, 200}));
        Window covering(s.oldClient, "covering");
        const ViewId coveringView = s.map(s.oldClient, covering);
        QVERIFY(coveringView.isValid());
        QVERIFY(s.comp.setViewFullscreen(coveringView, true, false, s.comp.outputs().ids().back()));
        s.pump();
        s.comp.applyCommits();
        s.comp.injectPointerMotionAbsolute(2, overWindow ? 1600.0 : 2200.0, overWindow ? 200.0 : 600.0);
        s.comp.focusView(s.oldView);
        setPolicy(s, FocusPolicy::FollowMouse);
        QVERIFY(run(s, "focus-desktop"));
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
        covering.close();
        s.pump();
        s.comp.applyCommits();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), left.id);
    }

    /// The bar takes the keyboard for a drawer, closes it, and is on demand again for another one.
    void aSurfaceThatGaveUpTheKeyboardDoesNotGetItBack()
    {
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(run(s, "focus-desktop"));
        Desktop bar(s, ZWLR_LAYER_SHELL_V1_LAYER_TOP);
        bar.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), bar.id);
        auto question = ask(s, /*released=*/false);
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        bar.setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        s.pump();
        bar.takeKeyboardOnDemand();
        s.pump();
        question.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// On the way to the question, the pointer crosses a window that is not the active one.
    void thePointerOnItsWayToAQuestionChoosesNoWindow_data()
    {
        QTest::addColumn<unsigned>("delayMs");
        QTest::newRow("at once") << 0U;
        QTest::newRow("with a delay") << 200U;
    }
    void thePointerOnItsWayToAQuestionChoosesNoWindow()
    {
        QFETCH(const unsigned, delayMs);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        s.comp.focusView(s.oldView);
        QVERIFY(run(s, "focus-desktop"));
        setPolicy(s, FocusPolicy::Sloppy, delayMs);
        // It is small, so that the windows are beside it.
        auto question = std::make_unique<Desktop>(s, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, 0, true, 40);
        question->setKeyboard(ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        s.pump();
        s.comp.injectPointerMotionAbsolute(4, 800.0, 200.0);
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        // The answer comes from the keyboard, while the pointer is still over the window.
        question.reset();
        s.pump();
        s.advance(Second);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The window that closes was the active one, and the placement engine or a plugin chooses the next one.
    void aWindowThatAnObserverChoosesLeavesTheDesktopTheKeyboard()
    {
        struct Choice
        {
            Compositor* comp;
            ViewId to;
        };
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        s.comp.focusView(s.oldView);
        QVERIFY(run(s, "focus-desktop"));
        Choice choice{&s.comp, s.newView};
        PlacementObserver observer;
        observer.userData = &choice;
        observer.onViewUnmapped = [](void* d, ViewId) {
            const Choice& chosen = *static_cast<Choice*>(d);
            chosen.comp->focusView(chosen.to);
        };
        s.comp.setPlacementObserver(observer);
        const auto reset = qScopeGuard([&s] {
            s.comp.setPlacementObserver(PlacementObserver{});
        });
        s.oldWindow->close();
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    void aWindowThatClosesDuringAQuestion_data()
    {
        QTest::addColumn<bool>("released");
        QTest::newRow("exclusive") << false;
        QTest::newRow("on demand") << true;
    }
    void aWindowThatClosesDuringAQuestion()
    {
        QFETCH(const bool, released);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        QVERIFY(s.openNew());
        s.comp.focusView(s.oldView);
        QVERIFY(run(s, "focus-desktop"));
        auto question = ask(s, released);
        s.oldWindow->close();
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);
        QCOMPARE(s.comp.input().keyboardFocus(), question->id);
        question.reset();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
    }

    /// The double click of an icon was lost: the keyboard left the desktop between the two clicks.
    void aWindowThatClosesLeavesTheDesktopTheKeyboard_data()
    {
        QTest::addColumn<bool>("isLast");
        QTest::newRow("the last window") << true;
        QTest::newRow("one of two windows") << false;
    }
    void aWindowThatClosesLeavesTheDesktopTheKeyboard()
    {
        QFETCH(const bool, isLast);
        Session s;
        QVERIFY(s.init());
        const Desktop desktop(s);
        if (!isLast) {
            QVERIFY(s.openNew());
            s.comp.focusView(s.oldView);
        }
        clickOnDesktop(s);
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        s.clearLogs();
        s.oldWindow->close();
        s.pump();
        s.comp.applyCommits();
        s.pump();
        QCOMPARE(s.comp.input().keyboardFocus(), desktop.id);
        QVERIFY(!s.newClient.events.contains(QStringLiteral("keyboard leave panel")));
        // The other window is the active one now, and the action gives it the keyboard.
        QCOMPARE(s.comp.activeView(), isLast ? ViewId{} : s.newView);
        if (!isLast) {
            QVERIFY(run(s, "focus-desktop"));
            QCOMPARE(s.comp.input().keyboardFocus(), s.surfaceOf(s.newView));
        }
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
