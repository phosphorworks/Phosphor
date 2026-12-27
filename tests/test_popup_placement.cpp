// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

#include <core/PopupPlacement.h>

namespace Phosphor {

/// For the message of a comparison that fails.
char* toString(const RectI& rect)
{
    return QTest::toString(QStringLiteral("%1,%2 %3x%4").arg(rect.x).arg(rect.y).arg(rect.width).arg(rect.height));
}

} // namespace Phosphor

using namespace Phosphor;
using namespace Phosphor::LockTest;

namespace {

constexpr std::uint32_t FlipX = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X;
constexpr std::uint32_t FlipY = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y;
constexpr std::uint32_t SlideX = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X;
constexpr std::uint32_t SlideY = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y;
constexpr std::uint32_t ResizeX = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X;
constexpr std::uint32_t ResizeY = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y;

/// A menu below its button: it starts at the lower left corner of @p button and grows to the right and down.
XdgPositionerHot menuBelow(const RectI& button, std::int32_t width, std::int32_t height, std::uint32_t adjustments)
{
    return XdgPositionerHot{.width = width,
                            .height = height,
                            .anchorRect = button,
                            .hasAnchorRect = true,
                            .anchor = XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                            .gravity = XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
                            .constraintAdjustment = adjustments};
}

/// A menu of a client. It draws the size of each configure.
class Popup
{
public:
    Popup(Client& client, xdg_surface* parent, const XdgPositionerHot& rules, bool grabs = false)
        : surface(wl_compositor_create_surface(client.compositor))
        , m_client(client)
        , m_xdgSurface(xdg_wm_base_get_xdg_surface(client.wmBase, surface))
    {
        wl_surface_set_user_data(surface, &m_name);
        static const xdg_surface_listener kSurface = {
            .configure =
                [](void* d, xdg_surface*, std::uint32_t serial) {
                    auto* const self = static_cast<Popup*>(d);
                    self->log.append(QStringLiteral("surface"));
                    self->serials.push_back(serial);
                    if (self->answers) {
                        self->answer(serial);
                    }
                },
        };
        xdg_surface_add_listener(m_xdgSurface, &kSurface, this);
        xdg_positioner* const positioner = create(rules);
        m_popup = xdg_surface_get_popup(m_xdgSurface, parent, positioner);
        xdg_positioner_destroy(positioner);
        static const xdg_popup_listener kPopup = []() {
            xdg_popup_listener l{};
            l.configure = [](void* d, xdg_popup*, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) {
                static_cast<Popup*>(d)->place = RectI{x, y, w, h};
                static_cast<Popup*>(d)->log.append(QStringLiteral("popup"));
            };
            l.popup_done = [](void*, xdg_popup*) { };
            l.repositioned = [](void* d, xdg_popup*, std::uint32_t token) {
                static_cast<Popup*>(d)->log.append(QStringLiteral("repositioned %1").arg(token));
            };
            return l;
        }();
        xdg_popup_add_listener(m_popup, &kPopup, this);
        if (grabs) {
            xdg_popup_grab(m_popup, client.seat, client.lastButtonSerial);
        }
    }

    Popup(const Popup&) = delete;
    Popup& operator=(const Popup&) = delete;

    ~Popup()
    {
        xdg_popup_destroy(m_popup);
        xdg_surface_destroy(m_xdgSurface);
        wl_surface_destroy(surface);
        if (m_buffer) {
            wl_buffer_destroy(m_buffer);
        }
    }

    void show(Compositor& comp)
    {
        wl_surface_commit(surface);
        settle(comp);
    }

    void reposition(Compositor& comp, const XdgPositionerHot& rules, std::uint32_t token)
    {
        xdg_positioner* const positioner = create(rules);
        xdg_popup_reposition(m_popup, positioner, token);
        xdg_positioner_destroy(positioner);
        settle(comp);
    }

    void answer(std::uint32_t serial)
    {
        xdg_surface_ack_configure(m_xdgSurface, serial);
        draw();
    }

    void hide(Compositor& comp)
    {
        wl_surface_attach(surface, nullptr, 0, 0);
        wl_surface_commit(surface);
        settle(comp);
    }

    void settle(Compositor& comp)
    {
        m_client.pump(comp);
        comp.applyCommits();
        m_client.pump(comp);
        comp.applyCommits();
    }

    [[nodiscard]] xdg_surface* xdgSurface() const
    {
        return m_xdgSurface;
    }
    [[nodiscard]] xdg_popup* popup() const
    {
        return m_popup;
    }

    wl_surface* surface = nullptr;
    RectI place;
    QStringList log;
    /// False for a client that is slow. The test calls answer() for it.
    bool answers = true;
    std::vector<std::uint32_t> serials;

private:
    xdg_positioner* create(const XdgPositionerHot& rules)
    {
        xdg_positioner* const p = xdg_wm_base_create_positioner(m_client.wmBase);
        xdg_positioner_set_size(p, rules.width, rules.height);
        xdg_positioner_set_anchor_rect(p, rules.anchorRect.x, rules.anchorRect.y, rules.anchorRect.width,
                                       rules.anchorRect.height);
        xdg_positioner_set_anchor(p, rules.anchor);
        xdg_positioner_set_gravity(p, rules.gravity);
        xdg_positioner_set_constraint_adjustment(p, rules.constraintAdjustment);
        xdg_positioner_set_offset(p, rules.offsetX, rules.offsetY);
        if (rules.reactive) {
            xdg_positioner_set_reactive(p);
        }
        return p;
    }

    void draw()
    {
        if (m_buffer) {
            wl_buffer_destroy(m_buffer);
        }
        m_buffer = m_client.createBuffer(place.width, place.height);
        wl_surface_attach(surface, m_buffer, 0, 0);
        wl_surface_commit(surface);
    }

    Client& m_client;
    std::string m_name = "menu";
    wl_buffer* m_buffer = nullptr;
    xdg_surface* m_xdgSurface = nullptr;
    xdg_popup* m_popup = nullptr;
};

/// The place on the screens of the popup with this index. The first one that opened has the index 0.
RectI onScreen(const Compositor& comp, std::size_t index = 0)
{
    std::size_t i = 0;
    for (const SurfaceId id : comp.surfaces().ids()) {
        const SurfaceHot* const sh = comp.surfaces().hot(id);
        if (sh->role == SurfaceRole::XdgPopup && i++ == index) {
            const RectI place = comp.scene().globalGeometry(sh->containerNode);
            return RectI{place.x, place.y, sh->committed.surfaceWidth, sh->committed.surfaceHeight};
        }
    }
    return {};
}

} // namespace

/// Where a menu opens when the screen has no room for it at the place that the client asks for.
class TestPopupPlacement : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void eachAxisUsesTheFirstAdjustmentThatFits_data()
    {
        QTest::addColumn<RectI>("button");
        QTest::addColumn<int>("width");
        QTest::addColumn<int>("height");
        QTest::addColumn<unsigned>("adjustments");
        QTest::addColumn<RectI>("expected");
        const unsigned all = FlipX | FlipY | SlideX | SlideY | ResizeX | ResizeY;
        const RectI middle{400, 300, 50, 20};
        const RectI corner{940, 570, 50, 20};
        // The area is 1000x600 at 0,0.
        QTest::newRow("room") << middle << 200 << 100 << all << RectI{400, 320, 200, 100};
        QTest::newRow("no adjustment") << corner << 200 << 100 << 0U << RectI{940, 590, 200, 100};
        QTest::newRow("flip x") << corner << 200 << 100 << unsigned(FlipX) << RectI{790, 590, 200, 100};
        QTest::newRow("flip y") << corner << 200 << 100 << unsigned(FlipY) << RectI{940, 470, 200, 100};
        QTest::newRow("slide x") << corner << 200 << 100 << unsigned(SlideX) << RectI{800, 590, 200, 100};
        QTest::newRow("slide y") << corner << 200 << 100 << unsigned(SlideY) << RectI{940, 500, 200, 100};
        QTest::newRow("resize x") << corner << 200 << 100 << unsigned(ResizeX) << RectI{940, 590, 60, 100};
        QTest::newRow("resize y") << corner << 200 << 100 << unsigned(ResizeY) << RectI{940, 590, 200, 10};
        QTest::newRow("flip before slide") << corner << 200 << 100 << all << RectI{790, 470, 200, 100};
        // A flip that does not fit does not count, so the slide starts at the first place.
        QTest::newRow("flip does not fit")
            << middle << 200 << 350 << unsigned(FlipY | SlideY) << RectI{400, 250, 200, 350};
        QTest::newRow("only a flip, does not fit")
            << middle << 200 << 350 << unsigned(FlipY) << RectI{400, 320, 200, 350};
        QTest::newRow("too high, slide") << middle << 200 << 900 << unsigned(SlideY) << RectI{400, 0, 200, 900};
        QTest::newRow("too high, slide and resize")
            << middle << 200 << 900 << unsigned(SlideY | ResizeY) << RectI{400, 0, 200, 600};
        QTest::newRow("too wide and too high") << middle << 1200 << 900 << all << RectI{0, 0, 1000, 600};
        QTest::newRow("left and above") << RectI{-80, -90, 50, 20} << 200 << 100 << unsigned(SlideX | SlideY)
                                        << RectI{0, 0, 200, 100};
        // A resize cannot help a popup that is outside.
        QTest::newRow("outside, resize") << RectI{1200, 10, 50, 20} << 200 << 100 << unsigned(ResizeX)
                                         << RectI{1200, 30, 200, 100};
    }
    void eachAxisUsesTheFirstAdjustmentThatFits()
    {
        QFETCH(RectI, button);
        QFETCH(int, width);
        QFETCH(int, height);
        QFETCH(unsigned, adjustments);
        QTEST(popupPlaceWithin(menuBelow(button, width, height, adjustments), RectI{0, 0, 1000, 600}), "expected");
    }

    void aFlipKeepsTheOffsetAndTurnsAnchorAndGravity()
    {
        XdgPositionerHot rules = menuBelow({900, 100, 60, 20}, 200, 100, FlipX);
        rules.anchor = XDG_POSITIONER_ANCHOR_TOP_RIGHT;
        rules.offsetX = 5;
        const RectI area{0, 0, 1000, 600};
        QCOMPARE(popupPlace(rules), (RectI{965, 100, 200, 100}));
        QCOMPARE(popupPlaceWithin(rules, area), (RectI{705, 100, 200, 100}));
        // A popup that grows to the left and is too wide shows its right end.
        rules.gravity = XDG_POSITIONER_GRAVITY_BOTTOM_LEFT;
        rules.width = 1500;
        rules.constraintAdjustment = SlideX;
        QCOMPARE(popupPlaceWithin(rules, area), (RectI{-500, 100, 1500, 100}));
    }

    /// The fault that a user sees: the menu of a button near the lower edge ends below the screen.
    void theLowerHalfOfAMenuIsReachable()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{900, 500, 300, 200}));
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({250, 170, 40, 20}, 200, 300, SlideX | SlideY),
                   /*grabs=*/true);
        menu.show(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{1080, 420, 200, 300}));
        s.clearLogs();
        s.comp.injectPointerMotionAbsolute(2, 1090.0, 710.0);
        s.pump();
        QVERIFY2(s.oldClient.events.contains(QStringLiteral("pointer enter menu")),
                 qPrintable(s.oldClient.events.join(u',')));
    }

    void aMenuInAMenuStaysOnTheScreenToo()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{900, 500, 300, 200}));
        const std::uint32_t all = FlipX | SlideX | SlideY;
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({250, 170, 40, 20}, 200, 300, SlideX | SlideY));
        menu.show(s.comp);
        XdgPositionerHot rules = menuBelow({0, 250, 200, 20}, 150, 200, all);
        rules.anchor = XDG_POSITIONER_ANCHOR_TOP_RIGHT;
        Popup inner(s.oldClient, menu.xdgSurface(), rules);
        inner.show(s.comp);
        // It opens on the left of its menu, and moves up.
        QCOMPARE(onScreen(s.comp, 1), (RectI{930, 520, 150, 200}));
        QCOMPARE(inner.place, (RectI{-150, 100, 150, 200}));
    }

    void aRepositionUsesOnlyTheNewRules()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{900, 500, 300, 200}));
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({0, 0, 40, 20}, 200, 100, SlideY));
        menu.show(s.comp);
        QCOMPARE(menu.place, (RectI{0, 20, 200, 100}));
        menu.log.clear();
        menu.reposition(s.comp, menuBelow({0, 0, 40, 20}, 200, 300, FlipY), 7);
        QCOMPARE(menu.log,
                 (QStringList{QStringLiteral("repositioned 7"), QStringLiteral("popup"), QStringLiteral("surface")}));
        QCOMPARE(onScreen(s.comp), (RectI{900, 200, 200, 300}));
        menu.reposition(s.comp, menuBelow({0, 0, 40, 20}, 200, 300, 0), 8);
        QCOMPARE(onScreen(s.comp), (RectI{900, 520, 200, 300}));
    }

    void onlyAReactiveMenuFollowsItsWindow()
    {
        for (const bool reactive : {false, true}) {
            Session s;
            QVERIFY(s.init());
            QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
            XdgPositionerHot rules = menuBelow({0, 0, 40, 20}, 200, 300, FlipY | SlideY);
            rules.reactive = reactive;
            Popup menu(s.oldClient, s.oldWindow->xdgSurface(), rules);
            menu.show(s.comp);
            QCOMPARE(menu.place, (RectI{0, 20, 200, 300}));
            menu.log.clear();
            // The place in the window stays, so the client gets nothing.
            QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{150, 120, 300, 200}));
            menu.settle(s.comp);
            QCOMPARE(menu.log, QStringList{});

            QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 500, 300, 200}));
            menu.settle(s.comp);
            menu.settle(s.comp);
            QCOMPARE(menu.log,
                     reactive ? (QStringList{QStringLiteral("popup"), QStringLiteral("surface")}) : QStringList{});
            QCOMPARE(onScreen(s.comp), reactive ? (RectI{100, 200, 200, 300}) : (RectI{100, 520, 200, 300}));
        }
    }

    void aPanelTakesItsPlaceButNotFromAFullscreenWindow()
    {
        Session s;
        QVERIFY(s.init());
        Panel panel(s.newClient, /*exclusiveZone=*/40);
        s.pump();
        s.pump();
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
        // A menu above its button, near the panel.
        XdgPositionerHot rules = menuBelow({0, 20, 40, 20}, 200, 100, SlideY);
        rules.anchor = XDG_POSITIONER_ANCHOR_TOP_LEFT;
        rules.gravity = XDG_POSITIONER_GRAVITY_TOP_RIGHT;
        {
            Popup menu(s.oldClient, s.oldWindow->xdgSurface(), rules);
            menu.show(s.comp);
            QCOMPARE(onScreen(s.comp), (RectI{100, 40, 200, 100}));
        }
        s.pump();
        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.oldClient.pump(s.comp);
        s.oldWindow->show(1280, 720);
        s.pump();
        rules.anchorRect.y = 60;
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), rules);
        menu.show(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{0, 0, 200, 100}));
        // Also a menu in a menu of the fullscreen window.
        rules.anchorRect.y = 10;
        Popup inner(s.oldClient, menu.xdgSurface(), rules);
        inner.show(s.comp);
        QCOMPARE(onScreen(s.comp, 1), (RectI{0, 0, 200, 100}));
    }

    void aDialogOfAFullscreenWindowHasTheWholeScreenToo()
    {
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        // A panel at the top edge of each screen.
        Panel first(s.newClient, 40, 1280, 40, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, s.newClient.outputs[0]);
        Panel second(s.newClient, 40, 1280, 40, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, s.newClient.outputs[1]);
        s.pump();
        s.pump();
        Window dialogWindow(s.oldClient, "dialog");
        dialogWindow.setParent(*s.oldWindow);
        const ViewId dialog = s.map(s.oldClient, dialogWindow);
        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.oldClient.pump(s.comp);
        s.oldWindow->show(1280, 720);
        s.pump();
        XdgPositionerHot rules = menuBelow({0, 20, 40, 20}, 200, 300, SlideY);
        rules.gravity = XDG_POSITIONER_GRAVITY_TOP_RIGHT;
        const struct
        {
            std::int32_t x;
            std::int32_t top;
        } places[] = {{100, 0}, {1400, 40}};
        for (const auto& [x, top] : places) {
            QVERIFY(s.comp.setViewGeometry(dialog, RectI{x, 100, 300, 200}));
            Popup menu(s.oldClient, dialogWindow.xdgSurface(), rules);
            menu.show(s.comp);
            QCOMPARE(onScreen(s.comp), (RectI{x, top, 200, 300}));
        }
    }

    void aMenuOfAPanelStaysOnTheScreen()
    {
        Session s;
        QVERIFY(s.init());
        Panel panel(s.newClient, /*exclusiveZone=*/40);
        s.pump();
        s.pump();
        // The button ends above the end of the panel. The menu can cover its own panel.
        Popup menu(s.newClient, nullptr, menuBelow({1200, 5, 60, 30}, 200, 300, FlipX | SlideX | SlideY));
        panel.adopt(menu.popup());
        menu.show(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{1060, 35, 200, 300}));
    }

    void aMenuInAWideSidePanelStaysAtItsButton()
    {
        Session s;
        QVERIFY(s.init());
        Panel top(s.oldClient, /*exclusiveZone=*/40);
        s.pump();
        Panel side(s.newClient, /*exclusiveZone=*/400, 400, 600, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        s.pump();
        s.pump();
        const std::uint32_t all = FlipX | SlideX | SlideY | ResizeX;
        Popup menu(s.newClient, nullptr, menuBelow({100, 50, 60, 30}, 200, 100, all));
        side.adopt(menu.popup());
        menu.show(s.comp);
        QCOMPARE(menu.place, (RectI{100, 80, 200, 100}));
        // The other panel stays free.
        XdgPositionerHot rules = menuBelow({100, 0, 60, 30}, 200, 300, all);
        rules.gravity = XDG_POSITIONER_GRAVITY_TOP_RIGHT;
        Popup upper(s.newClient, nullptr, rules);
        side.adopt(upper.popup());
        upper.show(s.comp);
        QCOMPARE(onScreen(s.comp, 1), (RectI{100, 40, 200, 300}));
    }

    void aSurfaceThatIgnoresPanelsHasTheWholeScreen()
    {
        Session s;
        QVERIFY(s.init());
        Panel bar(s.oldClient, /*exclusiveZone=*/40);
        s.pump();
        // It is at the left edge, far from the bar.
        Panel layer(s.newClient, /*exclusiveZone=*/-1, 600, 200, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        s.pump();
        s.pump();
        XdgPositionerHot rules = menuBelow({10, 50, 60, 30}, 200, 400, SlideY);
        rules.gravity = XDG_POSITIONER_GRAVITY_TOP_RIGHT;
        Popup menu(s.newClient, nullptr, rules);
        layer.adopt(menu.popup());
        menu.show(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{10, 0, 200, 400}));
    }

    void aReactiveMenuWithoutItsWindowGetsNothing()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 500, 300, 200}));
        XdgPositionerHot rules = menuBelow({0, 0, 40, 20}, 200, 300, SlideY);
        rules.reactive = true;
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), rules);
        menu.show(s.comp);
        QCOMPARE(menu.place, (RectI{0, -80, 200, 300}));
        menu.log.clear();
        s.oldWindow->hide();
        menu.settle(s.comp);
        QCOMPARE(menu.log, QStringList{});
    }

    /// The client answers the first configure when the window has moved again.
    void aSlowReactiveMenuFollowsItsWindow()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
        XdgPositionerHot rules = menuBelow({0, 0, 40, 20}, 200, 300, SlideY);
        rules.reactive = true;
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), rules);
        menu.show(s.comp);
        menu.answers = false;
        menu.serials.clear();
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 450, 300, 200}));
        menu.settle(s.comp);
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 500, 300, 200}));
        menu.settle(s.comp);
        QCOMPARE(menu.serials.size(), std::size_t{1});
        menu.answer(menu.serials.front());
        menu.settle(s.comp);
        QCOMPARE(onScreen(s.comp).y, 470);
        QCOMPARE(menu.serials.size(), std::size_t{2});
        menu.answer(menu.serials.back());
        menu.settle(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{100, 420, 200, 300}));
    }

    void aReactiveMenuInAMenuFollowsThePanels()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
        XdgPositionerHot rules = menuBelow({0, 0, 40, 20}, 200, 300, SlideY);
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), rules);
        menu.show(s.comp);
        rules = menuBelow({100, 0, 40, 20}, 200, 580, SlideY);
        rules.reactive = true;
        Popup inner(s.oldClient, menu.xdgSurface(), rules);
        inner.show(s.comp);
        QCOMPARE(onScreen(s.comp, 1), (RectI{200, 140, 200, 580}));
        Panel panel(s.newClient, /*exclusiveZone=*/40, 1280, 40, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
        s.pump();
        s.pump();
        inner.settle(s.comp);
        QCOMPARE(onScreen(s.comp, 1), (RectI{200, 100, 200, 580}));
    }

    void aMenuThatOpensAgainTakesTheRulesAndPlaceOfNow()
    {
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 100, 300, 200}));
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({0, 0, 40, 20}, 200, 300, 0));
        menu.reposition(s.comp, menuBelow({0, 0, 40, 20}, 200, 300, SlideY), 3);
        QCOMPARE(menu.log, QStringList{});
        menu.show(s.comp);
        QCOMPARE(menu.log.first(), QStringLiteral("repositioned 3"));
        QCOMPARE(onScreen(s.comp), (RectI{100, 120, 200, 300}));
        menu.hide(s.comp);
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 500, 300, 200}));
        menu.show(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{100, 420, 200, 300}));
    }

    /// The menu stays on the screen of its button, and the scale of that screen counts.
    void theScreenOfTheButtonCounts()
    {
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        const OutputId second = s.comp.outputByName("OUT-2");
        QVERIFY(s.comp.setOutputScale(second, 1.25));
        const RectI screen = s.comp.outputs().hot(second)->logicalGeometry;
        QCOMPARE(screen, (RectI{1280, 0, 1024, 576}));
        // Most of the window is on the first screen, and the button is on the second one.
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{1080, 400, 300, 170}));
        const std::uint32_t slides = SlideX | SlideY;
        Popup menu(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({250, 100, 40, 20}, 200, 300, slides));
        menu.show(s.comp);
        QCOMPARE(onScreen(s.comp), (RectI{1330, 276, 200, 300}));
        Popup other(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({150, 100, 40, 20}, 200, 300, slides));
        other.show(s.comp);
        QCOMPARE(onScreen(s.comp, 1), (RectI{1080, 420, 200, 300}));
    }
};

QTEST_GUILESS_MAIN(TestPopupPlacement)

#include "test_popup_placement.moc"
