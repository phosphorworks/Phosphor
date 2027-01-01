// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

using namespace Phosphor;
using namespace Phosphor::LockTest;

using Order = std::vector<ViewId>;

/// Which window covers which one: the layers of the windows, fullscreen, dialogs and menus.
class TestStacking : public QObject
{
    Q_OBJECT

    /// The stacking order, or an empty list when the nodes of the scene have another one.
    static Order orderOf(const Compositor& comp)
    {
        if (comp.stackingOrder().empty()) {
            return {};
        }
        Order drawn;
        const NodeId first = comp.views().hot(comp.stackingOrder().front())->viewRootNode;
        const NodeId parent = comp.scene().hot(first)->parent;
        for (NodeId node = comp.scene().hot(parent)->firstChild; node.isValid();
             node = comp.scene().hot(node)->nextSibling) {
            for (const ViewId view : comp.views().ids()) {
                if (comp.views().hot(view)->viewRootNode == node) {
                    drawn.push_back(view);
                }
            }
        }
        return drawn == comp.stackingOrder() ? drawn : Order{};
    }

    static void bringToFront(Compositor& comp, ViewId view)
    {
        comp.raiseView(view);
        comp.focusView(view);
    }

    /// The surfaces on the screen from the back to the front.
    static std::vector<SurfaceId> drawnSurfaces(const Compositor& comp)
    {
        std::pmr::vector<DrawListEntry> entries;
        comp.scene().flattenAll(entries);
        std::vector<SurfaceId> surfaces;
        for (const DrawListEntry& entry : entries) {
            if (entry.kind == NodeKind::Surface) {
                surfaces.push_back(entry.surface);
            }
        }
        return surfaces;
    }

    static SurfaceId hitAt(const Compositor& comp, double x, double y, ViewId& view)
    {
        double localX = 0.0;
        double localY = 0.0;
        return comp.surfaceAt(x, y, localX, localY, &view);
    }

private Q_SLOTS:
    void aWindowKeepsItsLayer()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew(/*asks=*/false));
        Compositor& comp = s.comp;
        const ViewId a = s.oldView;
        const ViewId b = s.newView;
        Window third(s.newClient, "third");
        const ViewId c = s.map(s.newClient, third);
        QCOMPARE(orderOf(comp), (Order{a, b, c}));
        comp.raiseView(a);
        QCOMPARE(orderOf(comp), (Order{b, c, a}));
        comp.lowerView(a);
        QCOMPARE(orderOf(comp), (Order{a, b, c}));

        QVERIFY(comp.setViewKeepAbove(a, true));
        QCOMPARE(orderOf(comp), (Order{b, c, a}));
        bringToFront(comp, b);
        QCOMPARE(orderOf(comp), (Order{c, b, a}));
        comp.lowerView(a);
        QCOMPARE(orderOf(comp), (Order{c, b, a}));

        // A new window comes below it.
        Window fourth(s.newClient, "fourth");
        const ViewId d = s.map(s.newClient, fourth);
        QCOMPARE(orderOf(comp), (Order{c, b, d, a}));

        QVERIFY(comp.setViewKeepBelow(d, true));
        bringToFront(comp, d);
        QCOMPARE(orderOf(comp), (Order{d, c, b, a}));
        QVERIFY(comp.setViewKeepBelow(d, false));
        QCOMPARE(orderOf(comp), (Order{c, b, d, a}));

        // It goes back to its place between the others: the user lowered it.
        QVERIFY(comp.setViewKeepAbove(a, false));
        QCOMPARE(orderOf(comp), (Order{a, c, b, d}));
    }

    /// The window that came to the front last gets the focus, and not the one that only stays above.
    void theLastWindowGetsTheFocusOfAClosedOne()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        QVERIFY(s.comp.setViewKeepAbove(s.oldView, true));
        Window third(s.newClient, "third");
        const ViewId c = s.map(s.newClient, third);
        bringToFront(s.comp, s.newView);
        bringToFront(s.comp, c);
        QCOMPARE(orderOf(s.comp), (Order{s.newView, c, s.oldView}));
        third.close();
        s.pump();
        QCOMPARE(s.comp.activeView(), s.newView);

        s.comp.focusView(ViewId{});
        QVERIFY(s.comp.focusViewInDirection(WorkspaceDirection::Left));
        QCOMPARE(s.comp.activeView(), s.newView);
    }

    /// The picture of a window that closes stays on the screen for the time of its animation.
    void aRaisedWindowCoversThePictureOfAClosedOne()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        QVERIFY(comp.setViewKeepAbove(s.oldView, true));
        const NodeId own = comp.views().hot(s.newView)->viewRootNode;
        const NodeId above = comp.views().hot(s.oldView)->viewRootNode;
        const NodeId picture = comp.scene().createNode(NodeKind::Snapshot, comp.scene().hot(own)->parent, "picture");
        QVERIFY(comp.scene().placeBefore(picture, above));
        comp.raiseView(s.newView);
        QCOMPARE(comp.scene().hot(own)->prevSibling, picture);
        QCOMPARE(comp.scene().hot(own)->nextSibling, above);

        // The picture is over the own window again. Another window that goes down leaves it there.
        QVERIFY(comp.setViewKeepAbove(s.oldView, false));
        comp.raiseView(s.oldView);
        QVERIFY(comp.scene().placeBefore(picture, above));
        comp.lowerView(s.oldView);
        QCOMPARE(orderOf(comp), (Order{s.oldView, s.newView}));
        QCOMPARE(comp.scene().hot(own)->nextSibling, picture);
    }

    void aDialogGoesWithItsParent()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        QVERIFY(comp.setViewKeepAbove(s.oldView, true));
        bringToFront(comp, dialog);
        bringToFront(comp, s.newView);
        QCOMPARE(orderOf(comp), (Order{s.newView, s.oldView, dialog}));

        s.oldWindow->close();
        s.pump();
        bringToFront(comp, s.newView);
        QCOMPARE(orderOf(comp), (Order{dialog, s.newView}));
    }

    /// A program can ignore the clicks on a window while its dialog is open. The dialog must not go behind it.
    void aWindowDoesNotCoverItsDialogs()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        const ViewId parent = s.oldView;
        const ViewId other = s.newView;
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        Window nestedWindow(s.oldClient, "nested");
        nestedWindow.setParent(dialogWindow);
        const ViewId nested = s.map(s.oldClient, nestedWindow);
        Window secondWindow(s.oldClient, "second");
        secondWindow.setParent(*s.oldWindow);
        const ViewId second = s.map(s.oldClient, secondWindow);
        bringToFront(comp, other);
        QCOMPARE(orderOf(comp), (Order{parent, dialog, nested, second, other}));

        // All dialogs come to the front with the window, in their order.
        bringToFront(comp, parent);
        QCOMPARE(orderOf(comp), (Order{other, parent, dialog, nested, second}));
        QCOMPARE(comp.raiseOrder().back(), parent);
        bringToFront(comp, dialog);
        QCOMPARE(orderOf(comp), (Order{other, parent, second, dialog, nested}));

        // Another window can come between them, until the window comes to the front again.
        bringToFront(comp, other);
        bringToFront(comp, second);
        QCOMPARE(orderOf(comp), (Order{parent, dialog, nested, other, second}));
        bringToFront(comp, parent);
        QCOMPARE(orderOf(comp), (Order{other, parent, dialog, nested, second}));

        // A dialog that goes to the back stays in front of its window.
        comp.lowerView(dialog);
        QCOMPARE(orderOf(comp), (Order{other, parent, dialog, nested, second}));

        // The picture of a window that closes does not stay in front of the dialogs.
        const NodeId top = comp.views().hot(second)->viewRootNode;
        const NodeId picture = comp.scene().createNode(NodeKind::Snapshot, comp.scene().hot(top)->parent, "picture");
        QCOMPARE(comp.scene().hot(top)->nextSibling, picture);
        comp.raiseView(parent);
        QVERIFY(!comp.scene().hot(top)->nextSibling.isValid());
    }

    void aModalDialogTakesTheFocusOfItsWindow_data()
    {
        QTest::addColumn<QString>("way");
        for (const char* const way :
             {"a click", "a click that raises nothing", "a motion", "the window switch", "a program", "the dock"}) {
            QTest::newRow(way) << QString::fromLatin1(way);
        }
    }
    /// The client ignores the input of a window with a modal dialog, so the keyboard must go to the dialog.
    void aModalDialogTakesTheFocusOfItsWindow()
    {
        QFETCH(const QString, way);
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        FocusConfig config = comp.input().focusConfig();
        config.raiseOnClick = way != QStringLiteral("a click that raises nothing");
        config.policy = way == QStringLiteral("a motion") ? FocusPolicy::FollowMouse : FocusPolicy::Click;
        config.focusFollowsMouseDelayMs = 0;
        comp.setFocusConfig(config);
        QVERIFY(comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        QVERIFY(comp.setViewGeometry(dialog, RectI{100, 400, 300, 200}));
        s.pump();
        const auto goToWindow = [&]() {
            bringToFront(comp, s.newView);
            s.pump();
            QCOMPARE(comp.activeView(), s.newView);
            comp.injectPointerMotionAbsolute(1, 20.0, 700.0);
            if (way.startsWith(QStringLiteral("a click"))) {
                comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
                comp.injectPointerButton(3, BTN_LEFT, true);
                comp.injectPointerButton(4, BTN_LEFT, false);
            } else if (way == QStringLiteral("a motion")) {
                comp.injectPointerMotionAbsolute(2, 200.0, 200.0);
                s.advance(Second);
                comp.advanceInputTimers(s.nowNs);
            } else if (way == QStringLiteral("the window switch")) {
                // Without a held key, one step chooses the next window of the list at once.
                for (int step = 1; step < 4 && comp.activeView() == s.newView; ++step) {
                    QVERIFY(comp.stepWindowSwitch(step, false));
                }
            } else if (way == QStringLiteral("a program")) {
                // The request needs a click of the user in the window that asks.
                comp.injectPointerMotionAbsolute(2, 800.0, 200.0);
                comp.injectPointerButton(3, BTN_LEFT, true);
                comp.injectPointerButton(4, BTN_LEFT, false);
                s.pump();
                s.oldWindow->askForFocus(comp, s.newWindow.get());
            } else {
                QVERIFY(comp.showAndFocusView(s.oldView));
            }
            s.pump();
        };
        // Without the modal state, the window takes the focus.
        bringToFront(comp, s.oldView);
        goToWindow();
        QCOMPARE(comp.activeView(), s.oldView);

        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        goToWindow();
        QCOMPARE(comp.activeView(), dialog);
        QCOMPARE(comp.input().keyboardFocus(), s.surfaceOf(dialog));

        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, false);
        bringToFront(comp, s.oldView);
        goToWindow();
        QCOMPARE(comp.activeView(), s.oldView);
    }

    void theLastModalDialogOfAChainTakesTheFocus()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        const auto setModal = [&comp](ViewId view, bool modal) {
            comp.setToplevelModal(comp.views().hot(view)->toplevel, modal);
        };
        Window firstWindow(s.oldClient, "first");
        firstWindow.setParent(*s.oldWindow);
        const ViewId first = s.map(s.oldClient, firstWindow);
        Window secondWindow(s.oldClient, "second");
        secondWindow.setParent(firstWindow);
        const ViewId second = s.map(s.oldClient, secondWindow);
        setModal(first, true);
        setModal(second, true);
        bringToFront(comp, s.newView);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), second);
        bringToFront(comp, first);
        QCOMPARE(comp.activeView(), second);

        // A dialog of the dialog that is not modal blocks nothing.
        setModal(second, false);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), first);

        // The ends of the chain give the focus back in turn, also with another window in front of the parent.
        setModal(second, true);
        bringToFront(comp, s.newView);
        comp.focusView(second);
        secondWindow.close();
        s.pump();
        QCOMPARE(comp.activeView(), first);
        bringToFront(comp, s.newView);
        comp.focusView(first);
        // Qt ends the dialog role, and with it the modal state, before it closes the window.
        comp.setToplevelModal(comp.views().hot(first)->toplevel, false, /*roleEnds=*/true);
        firstWindow.close();
        s.pump();
        QCOMPARE(comp.activeView(), s.oldView);
    }

    /// A dialog that is no longer modal closes as each other window.
    void aDialogThatIsNotModalAnyMoreGivesNothingBack()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, false);
        bringToFront(comp, s.newView);
        comp.focusView(dialog);
        dialogWindow.close();
        s.pump();
        QCOMPARE(comp.activeView(), s.newView);
    }

    /// A window does not lose the focus to a dialog that the user cannot see.
    void aHiddenModalDialogDoesNotTakeTheFocus()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), dialog);

        QVERIFY(comp.setViewMinimized(dialog, true));
        bringToFront(comp, s.newView);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), s.oldView);
        QVERIFY(comp.setViewMinimized(dialog, false));

        const WorkspaceId here = comp.views().hot(s.oldView)->workspace;
        const WorkspaceId other = comp.createWorkspace("other");
        QVERIFY(other.isValid() && other != here);
        QVERIFY(comp.moveViewToWorkspace(dialog, other));
        QVERIFY(comp.isViewVisibleOnActiveWorkspace(s.oldView));
        bringToFront(comp, s.newView);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), s.oldView);
    }

    /// The parent can come after the modal state, and it can close first.
    void aModalDialogFollowsItsParent()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window dialogWindow(s.oldClient, "dialog");
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), s.oldView);

        dialogWindow.setParent(*s.oldWindow);
        s.pump();
        bringToFront(comp, s.newView);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), dialog);

        s.oldWindow->close();
        s.pump();
        QCOMPARE(comp.activeView(), dialog);
        bringToFront(comp, s.newView);
        QCOMPARE(comp.activeView(), s.newView);
    }

    void aModalDialogTakesThePlaceOfItsWindowInTheSwitch()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        const ViewId parent = s.oldView;
        Window otherWindow(s.newClient, "other");
        const ViewId other = s.map(s.newClient, otherWindow);
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        // The dialog was used before the other windows.
        for (const ViewId view : {dialog, other, parent, s.newView}) {
            bringToFront(comp, view);
        }
        const auto listed = [&comp]() {
            // A held key keeps the list open.
            comp.injectKey(1, KEY_LEFTALT, true);
            const Order views = comp.stepWindowSwitch(1, false) ? comp.windowSwitch().views : Order{};
            comp.endWindowSwitch(false);
            comp.injectKey(2, KEY_LEFTALT, false);
            return views;
        };
        QCOMPARE(listed(), (Order{s.newView, parent, other, dialog}));

        const XdgToplevelId toplevel = comp.views().hot(dialog)->toplevel;
        comp.setToplevelModal(toplevel, true);
        QCOMPARE(listed(), (Order{s.newView, dialog, other}));

        // A minimized window has no entry of its own either.
        QVERIFY(comp.setViewMinimized(parent, true));
        QCOMPARE(listed(), (Order{s.newView, dialog, other}));
        QVERIFY(comp.setViewMinimized(parent, false));

        // The dialog goes away while the list is open.
        comp.injectKey(3, KEY_LEFTALT, true);
        QVERIFY(comp.stepWindowSwitch(1, false));
        QCOMPARE(comp.windowSwitch().current, std::size_t{1});
        QVERIFY(comp.setViewMinimized(dialog, true));
        QCOMPARE(comp.windowSwitch().views, (Order{s.newView, parent, other, dialog}));
        QCOMPARE(comp.windowSwitch().current, std::size_t{1});
        comp.endWindowSwitch(false);
        comp.injectKey(4, KEY_LEFTALT, false);
        QVERIFY(comp.setViewMinimized(dialog, false));

        // A dialog that the user cannot see does not stand for its window.
        QVERIFY(comp.setViewMinimized(dialog, true));
        QCOMPARE(listed(), (Order{s.newView, parent, other, dialog}));
        QVERIFY(comp.setViewMinimized(dialog, false));
        const WorkspaceId elsewhere = comp.createWorkspace("other");
        QVERIFY(elsewhere.isValid());
        QVERIFY(comp.moveViewToWorkspace(dialog, elsewhere));
        bringToFront(comp, s.newView);
        QCOMPARE(listed(), (Order{s.newView, parent, other}));
    }

    void aWindowStaysInTheSwitchWhenItsDialogsClose_data()
    {
        QTest::addColumn<bool>("isChain");
        QTest::newRow("a dialog of the dialog") << true;
        QTest::newRow("two dialogs of the window") << false;
    }
    void aWindowStaysInTheSwitchWhenItsDialogsClose()
    {
        QFETCH(const bool, isChain);
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window firstWindow(s.oldClient, "first");
        firstWindow.setParent(*s.oldWindow);
        const ViewId first = s.map(s.oldClient, firstWindow);
        Window secondWindow(s.oldClient, "second");
        secondWindow.setParent(isChain ? firstWindow : *s.oldWindow);
        const ViewId second = s.map(s.oldClient, secondWindow);
        for (const ViewId view : {s.oldView, first, second, s.newView}) {
            bringToFront(comp, view);
        }
        comp.setToplevelModal(comp.views().hot(first)->toplevel, true);
        comp.setToplevelModal(comp.views().hot(second)->toplevel, true);
        comp.injectKey(1, KEY_LEFTALT, true);
        QVERIFY(comp.stepWindowSwitch(1, false));
        QCOMPARE(comp.windowSwitch().views.at(1), second);
        QVERIFY(!std::ranges::contains(comp.windowSwitch().views, s.oldView));
        // The switcher reads the list after each change.
        secondWindow.close();
        s.pump();
        QCOMPARE(comp.windowSwitch().views, (Order{s.newView, first}));
        firstWindow.close();
        s.pump();
        QCOMPARE(comp.windowSwitch().views, (Order{s.newView, s.oldView}));
        comp.endWindowSwitch(false);
        comp.injectKey(2, KEY_LEFTALT, false);
    }

    /// The user is at a window when its modal dialog has the focus.
    void aWindowAsksForNoAttentionWhileItsModalDialogIsActive()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        bringToFront(comp, s.newView);
        const auto isUrgent = [&]() {
            return comp.views().hot(s.oldView)->urgent;
        };
        QVERIFY(comp.setViewUrgent(s.oldView, true));
        QVERIFY(comp.showAndFocusView(s.oldView));
        QCOMPARE(comp.activeView(), dialog);
        QVERIFY(!isUrgent());

        // The active window becomes a modal dialog of the window after the mark.
        const XdgToplevelId toplevel = comp.views().hot(dialog)->toplevel;
        comp.setToplevelModal(toplevel, false);
        QVERIFY(comp.setViewUrgent(s.oldView, true));
        comp.setToplevelModal(toplevel, true);
        QVERIFY(!isUrgent());
        comp.setToplevelParent(toplevel, {});
        QVERIFY(comp.setViewUrgent(s.oldView, true));
        comp.setToplevelParent(toplevel, comp.views().hot(s.oldView)->toplevel);
        QVERIFY(!isUrgent());
        QCOMPARE(comp.activeView(), dialog);

        // A request without a click of the user.
        s.oldWindow->askForFocus(comp);
        QCOMPARE(comp.activeView(), dialog);
        QVERIFY(!isUrgent());

        // The user is in the dialog that came to the front first.
        Window secondWindow(s.oldClient, "second");
        secondWindow.setParent(*s.oldWindow);
        const ViewId second = s.map(s.oldClient, secondWindow);
        comp.setToplevelModal(comp.views().hot(second)->toplevel, true);
        comp.raiseView(second);
        comp.focusView(dialog);
        QCOMPARE(comp.activeView(), dialog);
        s.oldWindow->askForFocus(comp);
        QCOMPARE(comp.activeView(), dialog);
        QVERIFY(!isUrgent());
        bringToFront(comp, s.newView);
        s.oldWindow->askForFocus(comp);
        QCOMPARE(comp.activeView(), s.newView);
        QVERIFY(isUrgent());
    }

    /// The dialog of another program gets its parent over xdg-foreign, maybe after it has the focus.
    void aForeignParentEndsTheMarkOfAWindow()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        bringToFront(comp, s.newView);
        const XdgToplevelId dialog = comp.views().hot(s.newView)->toplevel;
        comp.setToplevelModal(dialog, true);
        QVERIFY(comp.setViewUrgent(s.oldView, true));
        comp.setForeignParent(dialog, comp.views().hot(s.oldView)->toplevel);
        QVERIFY(!comp.views().hot(s.oldView)->urgent);
        QCOMPARE(comp.activeView(), s.newView);
        QVERIFY(!comp.setViewUrgent(s.oldView, true));
    }

    void aChainOfDialogsEndsTheMarkOfEachWindow()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window middleWindow(s.oldClient, "middle");
        middleWindow.setParent(*s.oldWindow);
        const ViewId middle = s.map(s.oldClient, middleWindow);
        Window lastWindow(s.oldClient, "last");
        lastWindow.setParent(middleWindow);
        const ViewId last = s.map(s.oldClient, lastWindow);
        bringToFront(comp, last);
        QCOMPARE(comp.activeView(), last);
        const XdgToplevelId middleToplevel = comp.views().hot(middle)->toplevel;
        const auto isUrgent = [&comp](ViewId view) {
            return comp.views().hot(view)->urgent;
        };
        comp.setToplevelModal(middleToplevel, true);
        QVERIFY(comp.setViewUrgent(s.oldView, true));
        QVERIFY(comp.setViewUrgent(middle, true));
        comp.setToplevelModal(comp.views().hot(last)->toplevel, true);
        QVERIFY(!isUrgent(middle));
        QVERIFY(!isUrgent(s.oldView));

        // The link in the middle changes, and the active dialog does not.
        comp.setToplevelModal(middleToplevel, false);
        QVERIFY(comp.setViewUrgent(s.oldView, true));
        comp.setToplevelModal(middleToplevel, true);
        QVERIFY(!isUrgent(s.oldView));
        QCOMPARE(comp.activeView(), last);
    }

    /// One step from the dialog goes to another window, and not back to the dialog.
    void aQuickSwitchLeavesAModalDialog()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        bringToFront(comp, s.newView);
        bringToFront(comp, s.oldView);
        bringToFront(comp, dialog);
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        QVERIFY(comp.stepWindowSwitch(1, false));
        QCOMPARE(comp.activeView(), s.newView);
        QVERIFY(comp.stepWindowSwitch(1, false));
        QCOMPARE(comp.activeView(), dialog);
    }

    /// The steps do not stop at a window that gives the focus back to its dialog.
    void theFocusStepsLeaveAModalDialog()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        QVERIFY(comp.setViewGeometry(s.oldView, RectI{400, 100, 200, 200}));
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        QVERIFY(comp.setViewGeometry(dialog, RectI{100, 100, 200, 200}));
        comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
        s.pump();
        bringToFront(comp, s.newView);
        bringToFront(comp, s.oldView);
        QCOMPARE(comp.activeView(), dialog);
        QVERIFY(comp.focusAdjacentView(1));
        QCOMPARE(comp.activeView(), s.newView);
        QVERIFY(comp.focusAdjacentView(1));
        QCOMPARE(comp.activeView(), dialog);
        QVERIFY(comp.focusLastView());
        QCOMPARE(comp.activeView(), s.newView);
        bringToFront(comp, dialog);
        QVERIFY(comp.focusViewInDirection(WorkspaceDirection::Right));
        QCOMPARE(comp.activeView(), s.newView);
    }

    /// An X11 client can make a ring of parents. No window of the ring is the dialog, but a dialog of it stays in
    /// front.
    void aRingOfParentsKeepsItsDialogs()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        const ViewId a = s.oldView;
        const ViewId b = s.newView;
        const auto toplevelOf = [&comp](ViewId view) {
            return comp.views().hot(view)->toplevel;
        };
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        comp.setToplevelParent(toplevelOf(a), toplevelOf(a));
        bringToFront(comp, a);
        QCOMPARE(orderOf(comp), (Order{b, a, dialog}));

        comp.setToplevelParent(toplevelOf(a), toplevelOf(b));
        comp.setToplevelParent(toplevelOf(b), toplevelOf(a));
        bringToFront(comp, b);
        QCOMPARE(orderOf(comp), (Order{a, b, dialog}));
        bringToFront(comp, a);
        QCOMPARE(orderOf(comp), (Order{b, a, dialog}));
    }

    /// A dialog that the user lowers stays in front of its window, which is new over a fullscreen window.
    void aLoweredDialogStaysWithItsNewWindow()
    {
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        QVERIFY(s.openNew(/*asks=*/false));
        Window dialogWindow(s.newClient, "dialog");
        dialogWindow.setParent(*s.newWindow);
        const ViewId dialog = s.map(s.newClient, dialogWindow);
        comp.focusView(full);
        QCOMPARE(orderOf(comp), (Order{full, s.newView, dialog}));
        comp.lowerView(dialog);
        QCOMPARE(orderOf(comp), (Order{full, s.newView, dialog}));
    }

    /// As in KWin: a fullscreen window covers a window that stays above only while it is active.
    void onlyAnActiveFullscreenWindowCoversAWindowThatStaysAbove()
    {
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        const ViewId above = s.oldView;
        const ViewId full = s.newView;
        QVERIFY(comp.setViewKeepAbove(above, true));
        Window third(s.oldClient, "third");
        const ViewId other = s.map(s.oldClient, third);
        QVERIFY(comp.setViewGeometry(other, RectI{500, 400, 300, 200}));
        s.pump();
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        QCOMPARE(orderOf(comp), (Order{other, above, full}));

        // Another window on this output becomes active. It covers the fullscreen window, also after a focus with no
        // raise.
        comp.focusView(other);
        QCOMPARE(orderOf(comp), (Order{other, full, above}));
        bringToFront(comp, other);
        QCOMPARE(orderOf(comp), (Order{full, other, above}));
        comp.focusView(above);
        QCOMPARE(orderOf(comp), (Order{full, other, above}));
        bringToFront(comp, full);
        QCOMPARE(orderOf(comp), (Order{other, above, full}));

        // An active window on another output changes nothing here.
        QVERIFY(comp.setViewGeometry(other, RectI{1500, 400, 300, 200}));
        s.pump();
        QVERIFY(comp.views().hot(other)->output != comp.views().hot(full)->output);
        bringToFront(comp, other);
        QCOMPARE(orderOf(comp), (Order{other, above, full}));

        // With the focus on no window, the last active one counts.
        comp.focusView(ViewId{});
        QCOMPARE(orderOf(comp), (Order{other, above, full}));

        // Its dialog comes above it, and it stays in front.
        Window dialogWindow(s.newClient, "dialog");
        dialogWindow.setParent(*s.newWindow);
        const ViewId dialog = s.map(s.newClient, dialogWindow);
        QVERIFY(comp.setViewGeometry(dialog, RectI{200, 200, 300, 200}));
        s.pump();
        bringToFront(comp, dialog);
        QCOMPARE(orderOf(comp), (Order{other, above, full, dialog}));

        // The window came to the front before the one on the other output did.
        QVERIFY(comp.setViewFullscreen(full, false));
        QCOMPARE(orderOf(comp), (Order{full, other, dialog, above}));
    }

    /// A program that opens a window without the focus must be visible. The window stays in front until the user goes
    /// to the fullscreen window.
    void aNewWindowStaysInFrontOfAFullscreenWindow_data()
    {
        QTest::addColumn<QString>("way");
        for (const char* const way : {"a click", "a click that raises nothing", "a choice in a list", "a motion",
                                      "a motion with a delay", "a click on its dialog"}) {
            QTest::newRow(way) << QString::fromLatin1(way);
        }
    }
    void aNewWindowStaysInFrontOfAFullscreenWindow()
    {
        QFETCH(const QString, way);
        const bool motion = way.startsWith(QStringLiteral("a motion"));
        const int delayMs = way == QStringLiteral("a motion with a delay") ? 200 : 0;
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        FocusConfig focus = comp.input().focusConfig();
        focus.raiseOnClick = way != QStringLiteral("a click that raises nothing");
        focus.policy = motion ? FocusPolicy::FollowMouse : FocusPolicy::Click;
        focus.focusFollowsMouseDelayMs = delayMs;
        comp.setFocusConfig(focus);
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        comp.injectPointerMotionAbsolute(1, 20.0, 700.0);
        QCOMPARE(comp.activeView(), full);

        QVERIFY(s.openNew(/*asks=*/false));
        comp.applyCommits();
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(orderOf(comp), (Order{full, s.newView}));
        ViewId view;
        QCOMPARE(hitAt(comp, 800.0, 200.0, view), s.surfaceOf(s.newView));

        // A second one, and a dialog of the fullscreen window, do not cover the first one for good.
        Window thirdWindow(s.newClient, "third");
        const ViewId third = s.map(s.newClient, thirdWindow);
        QVERIFY(comp.setViewGeometry(third, RectI{1000, 500, 200, 100}));
        s.pump();
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(orderOf(comp), (Order{full, s.newView, third}));
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        QVERIFY(comp.setViewGeometry(dialog, RectI{100, 300, 200, 100}));
        s.pump();
        QCOMPARE(orderOf(comp), (Order{full, s.newView, third, dialog}));

        if (motion) {
            // The focus goes to a new window, and back when the pointer moves over the fullscreen one.
            comp.injectPointerMotionAbsolute(2, 800.0, 200.0);
            s.advance(Second);
            comp.advanceInputTimers(s.nowNs);
            QCOMPARE(comp.activeView(), s.newView);
            comp.injectPointerMotionAbsolute(3, 20.0, 700.0);
            s.advance(Second);
            comp.advanceInputTimers(s.nowNs);
        } else if (way == QStringLiteral("a choice in a list")) {
            const Compositor::UserAct userActs(comp);
            QVERIFY(comp.showAndFocusView(full));
        } else {
            if (way == QStringLiteral("a click on its dialog")) {
                comp.injectPointerMotionAbsolute(2, 150.0, 350.0);
            }
            comp.injectPointerButton(3, BTN_LEFT, true);
            comp.injectPointerButton(4, BTN_LEFT, false);
        }
        QCOMPARE(comp.activeView(), way == QStringLiteral("a click on its dialog") ? dialog : full);
        const Order covered = orderOf(comp);
        QCOMPARE(covered.size(), std::size_t{4});
        QVERIFY(std::ranges::find(covered, full) > std::ranges::find(covered, s.newView));
        QVERIFY(std::ranges::find(covered, full) > std::ranges::find(covered, third));
        QCOMPARE(hitAt(comp, 800.0, 200.0, view), s.surfaceOf(full));
    }

    /// A program, a script and the placement engine raise and focus the fullscreen window too. The user did not choose
    /// it then.
    void onlyTheUserCoversANewWindow()
    {
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        // The program has the serial of a real click.
        comp.injectPointerMotionAbsolute(1, 20.0, 700.0);
        comp.injectPointerButton(2, BTN_LEFT, true);
        comp.injectPointerButton(3, BTN_LEFT, false);
        s.pump();
        QVERIFY(s.oldClient.lastButtonSerial != 0);
        QVERIFY(s.openNew(/*asks=*/false));
        QCOMPARE(orderOf(comp), (Order{full, s.newView}));
        bringToFront(comp, full);
        QVERIFY(comp.showAndFocusView(full));
        s.oldWindow->askForFocus(comp);
        s.oldWindow->askForFocus(comp, s.oldWindow.get());
        QVERIFY(comp.setViewFullscreen(full, false));
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(orderOf(comp), (Order{full, s.newView}));

        // Another window gets the focus, with and without a raise.
        comp.focusView(s.newView);
        QCOMPARE(orderOf(comp), (Order{full, s.newView}));
        comp.focusView(full);
        Window otherWindow(s.newClient, "other");
        const ViewId other = s.map(s.newClient, otherWindow);
        bringToFront(comp, full);
        bringToFront(comp, other);
        QCOMPARE(orderOf(comp), (Order{full, s.newView, other}));
        QVERIFY(comp.setViewMinimized(other, true));
        comp.focusView(full);

        // The user can lower it.
        comp.lowerView(s.newView);
        QCOMPARE(orderOf(comp).front(), s.newView);
    }

    /// The user clicks in another program, such as a notification, and that one brings the fullscreen window.
    void aClickInAnotherProgramCoversANewWindow()
    {
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        QVERIFY(s.openNew(/*asks=*/false));
        comp.injectPointerMotionAbsolute(1, 800.0, 200.0);
        comp.injectPointerButton(2, BTN_LEFT, true);
        comp.injectPointerButton(3, BTN_LEFT, false);
        s.pump();
        QCOMPARE(comp.activeView(), s.newView);
        s.oldWindow->askForFocus(comp, s.newWindow.get());
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(orderOf(comp), (Order{s.newView, full}));
    }

    /// The window switcher calls this from a queued call after the click of the user.
    void aChoiceInTheSwitcherCoversANewWindow()
    {
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        QVERIFY(s.openNew(/*asks=*/false));
        comp.focusView(s.newView);
        QCOMPARE(orderOf(comp), (Order{full, s.newView}));
        // With a held key the switcher waits for the choice, as for a click.
        comp.injectKey(1, KEY_LEFTALT, true);
        QVERIFY(comp.stepWindowSwitch(1));
        QVERIFY(comp.windowSwitch().active);
        comp.selectWindowSwitch(full);
        comp.endWindowSwitch(true);
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(orderOf(comp), (Order{s.newView, full}));
    }

    /// A game that opens covers the windows from before it. The next window is in front of the game.
    void aNewFullscreenWindowCoversTheOnesBefore()
    {
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        QVERIFY(s.openNew(/*asks=*/false));
        Window gameWindow(s.newClient, "game");
        const ViewId game = s.map(s.newClient, gameWindow);
        gameWindow.askForFocus(comp);
        QCOMPARE(comp.activeView(), game);
        QVERIFY(comp.setViewFullscreen(game, true));
        s.pump();
        QCOMPARE(orderOf(comp), (Order{full, s.newView, game}));
        Window lastWindow(s.newClient, "last");
        const ViewId last = s.map(s.newClient, lastWindow);
        QCOMPARE(orderOf(comp), (Order{full, s.newView, game, last}));
        bringToFront(comp, game);
        QCOMPARE(orderOf(comp), (Order{full, s.newView, game, last}));
    }

    /// A window that was open on another output for a while comes to the one of the fullscreen window.
    void aWindowThatMovesIsNotNew_data()
    {
        QTest::addColumn<QString>("way");
        QTest::newRow("a move") << QStringLiteral("a move");
        QTest::newRow("an output that goes away") << QStringLiteral("an output that goes away");
        QTest::newRow("a move while it opens") << QStringLiteral("a move while it opens");
        QTest::newRow("a move after a refused request") << QStringLiteral("a move after a refused request");
    }
    void aWindowThatMovesIsNotNew()
    {
        QFETCH(const QString, way);
        const bool refused = way == QStringLiteral("a move after a refused request");
        const bool opens = refused || way == QStringLiteral("a move while it opens");
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        s.advance(Second);
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        comp.applyCommits();
        const OutputId first = comp.views().hot(full)->output;
        FocusConfig focus = comp.input().focusConfig();
        focus.focusStealingPrevention = FocusStealingPrevention::Extreme;
        comp.setFocusConfig(focus);
        QVERIFY(s.openNew(/*asks=*/refused));
        const OutputId second = comp.outputs().ids().back();
        QVERIFY(second != first);
        QVERIFY(comp.moveViewToOutput(s.newView, second));
        comp.applyCommits();
        QCOMPARE(comp.views().hot(s.newView)->output, second);
        if (!opens) {
            s.advance(10 * Second);
            comp.applyCommits();
        }
        if (way == QStringLiteral("an output that goes away")) {
            QVERIFY(comp.removeOutput(second));
        } else {
            QVERIFY(comp.moveViewToOutput(s.newView, first));
        }
        comp.applyCommits();
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(comp.views().hot(s.newView)->output, first);
        QCOMPARE(orderOf(comp), (opens ? Order{full, s.newView} : Order{s.newView, full}));
    }

    /// The windows of another workspace were never over the fullscreen window.
    void aWindowOfAnotherWorkspaceIsNotNew_data()
    {
        QTest::addColumn<bool>("fullscreenMoves");
        QTest::newRow("the old window comes") << false;
        QTest::newRow("the fullscreen window comes") << true;
    }
    void aWindowOfAnotherWorkspaceIsNotNew()
    {
        QFETCH(const bool, fullscreenMoves);
        Session s;
        QVERIFY(s.init());
        s.advance(Second);
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        const WorkspaceId first = comp.activeWorkspace();
        const WorkspaceId second = comp.createWorkspace("second");
        QVERIFY(comp.activateWorkspace(second));
        QVERIFY(s.openNew());
        QVERIFY(comp.activateWorkspace(first));
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        comp.applyCommits();
        QVERIFY(comp.activateWorkspace(second));
        Window laterWindow(s.newClient, "later");
        const ViewId later = s.map(s.newClient, laterWindow);
        bringToFront(comp, s.newView);
        comp.applyCommits();
        s.advance(10 * Second);

        // A raise of the fullscreen window by a program does not change the order here, hidden or not.
        const auto oldOneIsInFront = [&] {
            const Order order = orderOf(comp);
            return std::ranges::find(order, s.newView) > std::ranges::find(order, later);
        };
        QVERIFY(oldOneIsInFront());
        comp.raiseView(full);
        QVERIFY(oldOneIsInFront());
        QVERIFY(comp.activateWorkspace(first));
        bringToFront(comp, full);
        QVERIFY(comp.activateWorkspace(second));
        QVERIFY(oldOneIsInFront());

        QVERIFY(comp.moveViewToWorkspace(fullscreenMoves ? full : later, fullscreenMoves ? second : first));
        QVERIFY(comp.activateWorkspace(fullscreenMoves ? second : first));
        comp.focusView(full);
        comp.applyCommits();
        QCOMPARE(comp.activeView(), full);
        const Order order = orderOf(comp);
        QVERIFY(std::ranges::find(order, full) > std::ranges::find(order, later));
    }

    /// A window that the user covered by a click stays behind when the other one becomes fullscreen.
    void aCoveredWindowIsNotNewForALaterFullscreenWindow_data()
    {
        QTest::addColumn<bool>("otherWorkspace");
        QTest::newRow("a fullscreen window on the same workspace") << false;
        QTest::newRow("a fullscreen window on another workspace") << true;
    }
    void aCoveredWindowIsNotNewForALaterFullscreenWindow()
    {
        QFETCH(const bool, otherWorkspace);
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        comp.applyCommits();
        if (otherWorkspace) {
            QVERIFY(comp.activateWorkspace(comp.createWorkspace("second")));
        }
        QVERIFY(s.openNew());
        const ViewId video = s.newView;
        Window toolWindow(s.oldClient, "tool");
        const ViewId tool = s.map(s.oldClient, toolWindow);
        QVERIFY(comp.setViewGeometry(tool, RectI{100, 500, 200, 100}));
        toolWindow.askForFocus(comp);
        QCOMPARE(comp.activeView(), tool);
        comp.applyCommits();
        comp.injectPointerMotionAbsolute(1, 800.0, 200.0);
        comp.injectPointerButton(2, BTN_LEFT, true);
        comp.injectPointerButton(3, BTN_LEFT, false);
        QCOMPARE(comp.activeView(), video);
        // The client asks for it, for example after a key press.
        QVERIFY(comp.setViewFullscreen(video, true));
        s.pump();
        comp.applyCommits();
        QCOMPARE(orderOf(comp), (Order{full, tool, video}));
    }

    /// Only a window that opened over a fullscreen window is new for it.
    void anOldWindowIsNotNewForAFullscreenWindow()
    {
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        Compositor& comp = s.comp;
        const ViewId full = s.oldView;
        bringToFront(comp, full);
        QVERIFY(comp.setViewFullscreen(full, true));
        s.pump();
        // This one opens while the other output has the fullscreen window.
        QVERIFY(s.openNew(/*asks=*/false));
        QVERIFY(comp.setViewGeometry(s.newView, RectI{1500, 400, 300, 200}));
        s.pump();
        comp.applyCommits();
        const OutputId second = comp.views().hot(s.newView)->output;
        QVERIFY(comp.views().hot(full)->output != second);
        QVERIFY(comp.moveViewToOutput(full, second));
        s.pump();
        comp.applyCommits();
        QCOMPARE(comp.activeView(), full);
        QCOMPARE(comp.views().hot(full)->output, second);
        QCOMPARE(orderOf(comp), (Order{s.newView, full}));
    }

    /// The window under a pointer at rest gets the focus when the picture changes. That is no choice of the user.
    void aPointerAtRestDoesNotCoverANewWindow_data()
    {
        QTest::addColumn<int>("delayMs");
        QTest::addColumn<bool>("raises");
        QTest::newRow("at once") << 0 << false;
        QTest::newRow("at once, with a raise") << 0 << true;
        QTest::newRow("after a delay") << 200 << false;
        QTest::newRow("after a delay, with a raise") << 200 << true;
    }
    void aPointerAtRestDoesNotCoverANewWindow()
    {
        QFETCH(const int, delayMs);
        QFETCH(const bool, raises);
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        FocusConfig focus = comp.input().focusConfig();
        focus.policy = FocusPolicy::FollowMouse;
        focus.focusFollowsMouseDelayMs = delayMs;
        focus.raiseOnFocus = raises;
        comp.setFocusConfig(focus);
        const auto wait = [&] {
            s.advance(Second);
            comp.advanceInputTimers(s.nowNs);
        };
        comp.injectPointerMotionAbsolute(1, 200.0, 500.0);
        wait();
        Panel panel(s.oldClient);
        s.pump();
        QVERIFY(comp.setViewFullscreen(s.oldView, true));
        s.pump();
        s.oldWindow->show(1280, 720);
        s.pump();
        QVERIFY(s.openNew());
        QCOMPARE(comp.activeView(), s.newView);
        // The commit hides the panel, and the compositor looks again for the window under the pointer.
        comp.applyCommits();
        wait();
        QCOMPARE(comp.activeView(), s.oldView);
        QCOMPARE(orderOf(comp), (Order{s.oldView, s.newView}));
        comp.injectPointerMotionAbsolute(2, 800.0, 200.0);
        wait();
        QCOMPARE(comp.activeView(), s.newView);
        comp.injectPointerMotionAbsolute(3, 200.0, 500.0);
        wait();
        QCOMPARE(orderOf(comp), (Order{s.newView, s.oldView}));
    }

    /// A menu is in front of all windows, for the eye and for the pointer. Its own window stays where it is.
    void aMenuIsInFrontOfAllWindows()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.openNew());
        Compositor& comp = s.comp;
        QVERIFY(comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
        QVERIFY(comp.setViewGeometry(s.newView, RectI{250, 100, 300, 200}));
        s.pump();
        QVERIFY(comp.setViewKeepAbove(s.newView, true));
        bringToFront(comp, s.oldView);
        const RectI own = comp.views().hot(s.oldView)->geometry;
        QCOMPARE(own, (RectI{100, 100, 300, 200}));
        ViewId view;
        QCOMPARE(hitAt(comp, 300.0, 180.0, view), s.surfaceOf(s.newView));

        {
            Menu menu(s.oldClient, s.oldWindow->xdgSurface(), 100, 20);
            s.pump();
            Menu inner(s.oldClient, menu.xdgSurface(), 150, 60);
            s.pump();
            const std::vector<SurfaceId> drawn = drawnSurfaces(comp);
            QCOMPARE(drawn.size(), std::size_t{4});
            QCOMPARE(drawn[0], s.surfaceOf(s.oldView));
            QCOMPARE(drawn[1], s.surfaceOf(s.newView));

            // The menu is at (200, 120), and the inner one at (350, 180).
            QCOMPARE(hitAt(comp, 300.0, 180.0, view), drawn[2]);
            QCOMPARE(view, s.oldView);
            QCOMPARE(hitAt(comp, 360.0, 230.0, view), drawn[3]);
            QCOMPARE(hitAt(comp, 500.0, 150.0, view), s.surfaceOf(s.newView));
            QCOMPARE(orderOf(comp), (Order{s.oldView, s.newView}));

            // The bar is in a layer above the menus.
            Panel panel(s.newClient);
            QVERIFY(comp.setViewGeometry(s.oldView, RectI{100, 0, 300, 200}));
            s.pump();
            QVERIFY(hitAt(comp, 310.0, 30.0, view) != drawn[2]);
            QCOMPARE(hitAt(comp, 310.0, 55.0, view), drawn[2]);
            QVERIFY(comp.setViewGeometry(s.oldView, own));
            s.pump();

            // The menus go with their window.
            QVERIFY(comp.setViewMinimized(s.oldView, true));
            QCOMPARE(hitAt(comp, 300.0, 180.0, view), s.surfaceOf(s.newView));
            QVERIFY(comp.setViewMinimized(s.oldView, false));
        }
        s.pump();
        QCOMPARE(drawnSurfaces(comp).size(), std::size_t{2});
        QCOMPARE(hitAt(comp, 300.0, 180.0, view), s.surfaceOf(s.newView));
    }
};

QTEST_GUILESS_MAIN(TestStacking)

#include "test_stacking.moc"
