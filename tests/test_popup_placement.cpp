// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

#include <core/FramePlan.h>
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
            l.popup_done = [](void* d, xdg_popup*) {
                ++static_cast<Popup*>(d)->dismissals;
            };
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
    /// How often the compositor asked the client to close the menu. The client here does not obey.
    int dismissals = 0;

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

/// The wallpaper or the desktop icons: a surface that fills a screen of @p width x @p height, below the windows.
struct Desktop : Panel
{
    explicit Desktop(Client& client, std::uint32_t layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
                     wl_output* output = nullptr, std::int32_t width = 1280, std::int32_t height = 720)
        : Panel(client, /*exclusiveZone=*/-1, width, height, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, output, layer)
    {
    }
};

/// "layer 0" for a surface of the background, "window", "lock", or "menu 0" for the first menu that opened.
QString nameOf(const Compositor& comp, SurfaceId surface)
{
    const SurfaceHot* const sh = comp.surfaces().hot(surface);
    if (!sh) {
        return QStringLiteral("nothing");
    }
    if (const LayerSurfaceHot* const layer = comp.layerSurfaces().hot(sh->layerSurface)) {
        return QStringLiteral("layer %1").arg(layer->layer);
    }
    if (sh->role == SurfaceRole::XdgPopup) {
        int index = 0;
        for (const SurfaceId id : comp.surfaces().ids()) {
            if (id == surface) {
                break;
            }
            index += comp.surfaces().hot(id)->role == SurfaceRole::XdgPopup ? 1 : 0;
        }
        return QStringLiteral("menu %1").arg(index);
    }
    return sh->role == SurfaceRole::SessionLock ? QStringLiteral("lock") : QStringLiteral("window");
}

/// The surfaces on the screens from the back to the front.
QString drawn(const Compositor& comp)
{
    std::pmr::vector<DrawListEntry> entries;
    comp.scene().flattenAll(entries);
    QStringList names;
    for (const DrawListEntry& entry : entries) {
        if (entry.kind == NodeKind::Surface) {
            names.append(nameOf(comp, entry.surface));
        }
    }
    return names.join(QStringLiteral(", "));
}

/// The surface that gets the input at this place.
QString under(const Compositor& comp, double x, double y)
{
    double localX = 0.0;
    double localY = 0.0;
    return nameOf(comp, comp.surfaceAt(x, y, localX, localY));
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

    void aMenuOfTheDesktopIsInFrontOfTheWindows_data()
    {
        QTest::addColumn<unsigned>("layer");
        QTest::addColumn<bool>("floating");
        QTest::newRow("background, floating") << unsigned(ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) << true;
        QTest::newRow("background, tiled") << unsigned(ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) << false;
        QTest::newRow("bottom, floating") << unsigned(ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) << true;
        QTest::newRow("bottom, tiled") << unsigned(ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) << false;
    }
    void aMenuOfTheDesktopIsInFrontOfTheWindows()
    {
        QFETCH(unsigned, layer);
        QFETCH(bool, floating);
        Session s;
        QVERIFY(s.init());
        QVERIFY(s.comp.setViewFloating(s.oldView, floating));
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 60, 300, 200}));
        Desktop desktop(s.newClient, layer);
        Panel top(s.newClient);
        Panel overlay(s.newClient, 0, 160, 720, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, nullptr,
                      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
        s.pump();
        s.pump();
        // It is at (150, 21), and the inner menu at (300, 82).
        Popup menu(s.newClient, nullptr, menuBelow({150, 20, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        menu.show(s.comp);
        Popup inner(s.newClient, menu.xdgSurface(), menuBelow({150, 60, 1, 1}, 200, 100, 0));
        inner.show(s.comp);
        QCOMPARE(drawn(s.comp), QStringLiteral("layer %1, window, menu 0, menu 1, layer 2, layer 3").arg(layer));
        QCOMPARE(under(s.comp, 200.0, 80.0), QStringLiteral("menu 0"));
        QCOMPARE(under(s.comp, 340.0, 100.0), QStringLiteral("menu 1"));
        QCOMPARE(under(s.comp, 380.0, 240.0), QStringLiteral("window"));
        QCOMPARE(under(s.comp, 800.0, 600.0), QStringLiteral("layer %1").arg(layer));
        QCOMPARE(under(s.comp, 200.0, 30.0), QStringLiteral("layer 2"));
        QCOMPARE(under(s.comp, 155.0, 80.0), QStringLiteral("layer 3"));
    }

    /// A menu of the desktop over the part of a window that a crop cuts off.
    void theCropOfAWindowDoesNotCutAMenuOfTheDesktop()
    {
        RectI crop{300, 0, 980, 720};
        Session s;
        QVERIFY(s.init());
        const auto endOfCrop = qScopeGuard([&] {
            s.comp.setPlacementObserver(PlacementObserver{});
        });
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 60, 300, 200}));
        s.comp.setPlacementObserver(PlacementObserver{
            .userData = &crop,
            .viewCrop =
                [](void* data, ViewId) {
                    return *static_cast<const RectI*>(data);
                },
        });
        Desktop desktop(s.newClient);
        s.pump();
        s.pump();
        // It is at (150, 21), and the edge of the crop goes through it.
        Popup menu(s.newClient, nullptr, menuBelow({150, 20, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        menu.show(s.comp);
        s.comp.applyCommits();
        std::pmr::vector<DrawListEntry> entries;
        s.comp.scene().flatten(s.comp.scene().root(), RectI{0, 0, 1280, 720}, entries);
        QStringList names;
        for (const DrawListEntry& entry : entries) {
            if (entry.kind == NodeKind::Surface) {
                names.append(nameOf(s.comp, entry.surface));
                QCOMPARE(entry.crop, names.last() == QLatin1String("window") ? crop : RectI{});
            }
        }
        QCOMPARE(names.join(QStringLiteral(", ")), QStringLiteral("layer 0, window, menu 0"));
        QCOMPARE(under(s.comp, 200.0, 80.0), QStringLiteral("menu 0"));
        QCOMPARE(under(s.comp, 320.0, 80.0), QStringLiteral("menu 0"));
        QCOMPARE(under(s.comp, 200.0, 200.0), QStringLiteral("layer 0"));
        QCOMPARE(under(s.comp, 350.0, 200.0), QStringLiteral("window"));
    }

    /// The title bar is a part of the compositor, so the menu must win there too.
    void aMenuOfTheDesktopIsInFrontOfATitleBar()
    {
        Session s;
        QVERIFY(s.init());
        (void)s.comp.setViewServerDecorations(s.oldView, true);
        QVERIFY(s.comp.views().hot(s.oldView)->serverDecorations);
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{100, 200, 300, 200}));
        Desktop desktop(s.newClient);
        s.pump();
        ViewId decorated;
        QVERIFY(s.comp.hitTestDecoration(200.0, 190.0, decorated) != DecorationHitPart::None);
        Popup menu(s.newClient, nullptr, menuBelow({150, 150, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        menu.show(s.comp);
        s.clearLogs();
        s.comp.injectPointerMotionAbsolute(2, 200.0, 190.0);
        s.comp.injectPointerButton(3, BTN_LEFT, true);
        s.comp.injectPointerButton(3, BTN_LEFT, false);
        s.pump();
        QCOMPARE(s.newClient.events.filter(QStringLiteral("enter menu")).size(), 1);
        QCOMPARE(s.newClient.events.count(QStringLiteral("button")), 2);
    }

    void menusOfAPanelAndOfAWindowKeepTheirPlace()
    {
        Session s;
        QVERIFY(s.init());
        Panel first(s.newClient);
        s.pump();
        Panel second(s.newClient, 0, 160, 720, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        s.pump();
        s.pump();
        Popup ofPanel(s.newClient, nullptr, menuBelow({100, 20, 1, 1}, 200, 100, 0));
        first.adopt(ofPanel.popup());
        ofPanel.show(s.comp);
        Popup ofWindow(s.oldClient, s.oldWindow->xdgSurface(), menuBelow({20, 0, 1, 1}, 200, 150, 0));
        ofWindow.show(s.comp);
        // The menu of the first panel stays below the second panel.
        QCOMPARE(drawn(s.comp), QStringLiteral("window, menu 1, layer 2, menu 0, layer 2"));
        QCOMPARE(under(s.comp, 130.0, 110.0), QStringLiteral("layer 2"));
        QCOMPARE(under(s.comp, 200.0, 110.0), QStringLiteral("menu 0"));
        QCOMPARE(under(s.comp, 200.0, 200.0), QStringLiteral("menu 1"));
    }

    void aMenuOfTheDesktopIsNotOnTheLockScreen()
    {
        Session s;
        QVERIFY(s.init());
        Desktop desktop(s.newClient);
        s.pump();
        Popup menu(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        menu.show(s.comp);
        QCOMPARE(under(s.comp, 200.0, 180.0), QStringLiteral("menu 0"));
        LockScreen lock;
        QVERIFY(lock.lock(s.comp));
        Popup late(s.newClient, nullptr, menuBelow({500, 130, 1, 1}, 200, 100, 0));
        desktop.adopt(late.popup());
        late.show(s.comp);
        QCOMPARE(drawn(s.comp), QStringLiteral("lock"));
        s.clearLogs();
        for (const double x : {200.0, 550.0}) {
            QCOMPARE(under(s.comp, x, 180.0), QStringLiteral("lock"));
            s.comp.injectPointerMotionAbsolute(2, x, 180.0);
            s.comp.injectPointerButton(3, BTN_LEFT, true);
            s.comp.injectPointerButton(3, BTN_LEFT, false);
        }
        s.type(KEY_A);
        s.pump();
        QCOMPARE(s.newClient.events, QStringList{});
        lock.unlock(s.comp);
        menu.settle(s.comp);
        QCOMPARE(drawn(s.comp), QStringLiteral("layer 0, window, menu 0, menu 1"));
    }

    void aFullscreenWindowCoversTheMenusOfTheDesktop()
    {
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        Desktop desktop(s.newClient, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, s.newClient.outputs[0]);
        Desktop other(s.newClient, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, s.newClient.outputs[1]);
        s.pump();
        Popup menu(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        menu.show(s.comp);
        Popup onOther(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0));
        other.adopt(onOther.popup());
        onOther.show(s.comp);
        QCOMPARE(drawn(s.comp), QStringLiteral("layer 0, layer 1, window, menu 0, menu 1"));
        s.comp.injectPointerMotionAbsolute(2, 200.0, 180.0);
        s.pump();

        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.oldClient.pump(s.comp);
        s.oldWindow->show(1280, 720);
        s.clearLogs();
        menu.settle(s.comp);
        s.pump();
        QCOMPARE(s.comp.activeView(), s.oldView);
        QCOMPARE(drawn(s.comp), QStringLiteral("layer 0, menu 0, layer 1, window, menu 1"));
        QCOMPARE(under(s.comp, 200.0, 180.0), QStringLiteral("window"));
        QCOMPARE(menu.dismissals, 1);
        QCOMPARE(onOther.dismissals, 0);
        s.clearLogs();
        s.comp.injectPointerMotionAbsolute(3, 210.0, 180.0);
        s.pump();
        QCOMPARE(s.newClient.events, QStringList{});
        QCOMPARE(s.oldClient.events, QStringList{QStringLiteral("motion")});

        // Also a menu that opens now stays behind the window.
        Popup late(s.newClient, nullptr, menuBelow({500, 130, 1, 1}, 200, 100, 0));
        desktop.adopt(late.popup());
        late.show(s.comp);
        QCOMPARE(under(s.comp, 550.0, 180.0), QStringLiteral("window"));

        QVERIFY(s.comp.setViewFullscreen(s.oldView, false));
        s.oldClient.pump(s.comp);
        s.oldWindow->show(300, 200);
        s.pump();
        late.settle(s.comp);
        QCOMPARE(under(s.comp, 550.0, 180.0), QStringLiteral("menu 2"));
        QCOMPARE(under(s.comp, 200.0, 180.0), QStringLiteral("menu 0"));
    }

    void aMenuOfTheDesktopStaysOnItsScreen()
    {
        Session s;
        QVERIFY(s.init(/*outputCount=*/2));
        QVERIFY(s.comp.setOutputScale(s.comp.outputByName("OUT-2"), 1.25));
        // The second screen is at (1280, 0) and has 1024x576.
        QVERIFY(s.comp.setViewGeometry(s.oldView, RectI{1980, 370, 300, 200}));
        Desktop desktop(s.newClient, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, s.newClient.outputs[1], 1024, 576);
        s.pump();
        s.pump();
        const struct
        {
            RectI button;
            std::uint32_t adjustments;
            RectI expected;
        } menus[] = {{{710, 380, 10, 10}, FlipX | FlipY, {1990, 390, 200, 100}},
                     {{1000, 560, 10, 10}, FlipX | FlipY, {2090, 460, 200, 100}},
                     {{1000, 560, 10, 10}, SlideX | SlideY, {2104, 476, 200, 100}}};
        for (const auto& [button, adjustments, expected] : menus) {
            Popup menu(s.newClient, nullptr, menuBelow(button, 200, 100, adjustments));
            desktop.adopt(menu.popup());
            menu.show(s.comp);
            QCOMPARE(onScreen(s.comp), expected);
            QCOMPARE(under(s.comp, expected.x + 50, expected.y + 50), QStringLiteral("menu 0"));
        }
    }

    void theDesktopKeepsTheKeyboardAfterItsMenu()
    {
        Session s;
        QVERIFY(s.init());
        Desktop desktop(s.newClient);
        desktop.takeKeyboardOnDemand();
        s.pump();
        const auto click = [&](double x, double y) {
            s.comp.injectPointerMotionAbsolute(2, x, y);
            s.comp.injectPointerButton(3, BTN_LEFT, true);
            s.comp.injectPointerButton(3, BTN_LEFT, false);
            s.pump();
        };
        click(800.0, 600.0);
        QVERIFY(s.newClient.events.contains(QStringLiteral("keyboard enter panel")));
        {
            // The menu is over the window.
            Popup menu(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0), /*grabs=*/true);
            desktop.adopt(menu.popup());
            menu.show(s.comp);
            click(200.0, 180.0);
        }
        s.pump();
        s.comp.applyCommits();
        s.clearLogs();
        s.type(KEY_A);
        s.pump();
        QCOMPARE(s.newClient.events.filter(QStringLiteral("key ")).size(), 2);
        QCOMPARE(s.oldClient.events.filter(QStringLiteral("key ")).size(), 0);
    }

    void aMenuFollowsTheLayerOfItsSurface()
    {
        Session s;
        QVERIFY(s.init());
        const std::size_t before = s.comp.scene().nodeCount();
        {
            auto desktop = std::make_unique<Desktop>(s.newClient);
            s.pump();
            Popup menu(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0));
            desktop->adopt(menu.popup());
            menu.show(s.comp);
            Popup inner(s.newClient, menu.xdgSurface(), menuBelow({150, 60, 1, 1}, 200, 100, 0));
            inner.show(s.comp);
            QCOMPARE(drawn(s.comp), QStringLiteral("layer 0, window, menu 0, menu 1"));
            desktop->setLayer(ZWLR_LAYER_SHELL_V1_LAYER_TOP);
            menu.settle(s.comp);
            // As a menu of a panel, it is below a panel that is in front of its own one.
            Panel panel(s.newClient, 0, 1280, 160);
            s.pump();
            QCOMPARE(drawn(s.comp), QStringLiteral("window, layer 2, menu 0, menu 1, layer 2"));
            QCOMPARE(under(s.comp, 200.0, 150.0), QStringLiteral("layer 2"));
            desktop->setLayer(ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
            menu.settle(s.comp);
            QCOMPARE(drawn(s.comp), QStringLiteral("layer 1, window, menu 0, menu 1, layer 2"));
            QCOMPARE(under(s.comp, 200.0, 180.0), QStringLiteral("menu 0"));

            desktop.reset();
            menu.settle(s.comp);
            QCOMPARE(menu.dismissals, 1);
            QCOMPARE(drawn(s.comp), QStringLiteral("window, layer 2"));
            QCOMPARE(under(s.comp, 200.0, 180.0), QStringLiteral("window"));
        }
        s.pump();
        QCOMPARE(s.comp.scene().nodeCount(), before);
    }

    /// A commit of the menu is no change of the desktop, so the glass above the desktop does not draw again for it.
    void theGlassShowsNoMenuOfTheDesktop()
    {
        Session s;
        QVERIFY(s.init());
        Desktop desktop(s.newClient);
        s.pump();
        s.comp.applyCommits();
        Popup menu(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        const std::uint64_t revision = s.comp.staticBackdropRevision();
        menu.show(s.comp);
        FrameArena arena;
        std::pmr::vector<QuadDrawItem> backdrop(arena.resource());
        s.comp.buildStaticBackdropDraws(s.comp.outputByName("OUT-1"), arena, backdrop);
        QCOMPARE(backdrop.size(), std::size_t{1});
        QCOMPARE(nameOf(s.comp, backdrop.front().surface), QStringLiteral("layer 0"));
        QCOMPARE(s.comp.staticBackdropRevision(), revision);
    }

    /// A menu behind a fullscreen window is in the picture for the glass, so the picture is new when the menu closes.
    void theGlassForgetsAMenuThatClosesBehindAFullscreenWindow_data()
    {
        QTest::addColumn<bool>("opensBefore");
        QTest::addColumn<bool>("submenu");
        QTest::newRow("open before") << true << false;
        QTest::newRow("open before, submenu") << true << true;
        QTest::newRow("opens behind") << false << false;
        QTest::newRow("opens behind, submenu") << false << true;
    }
    void theGlassForgetsAMenuThatClosesBehindAFullscreenWindow()
    {
        QFETCH(bool, opensBefore);
        QFETCH(bool, submenu);
        Session s;
        QVERIFY(s.init());
        Desktop desktop(s.newClient);
        s.pump();
        std::vector<std::unique_ptr<Popup>> menus;
        const auto open = [&] {
            const XdgPositionerHot rules = menuBelow({150, 60, 1, 1}, 200, 100, 0);
            menus.push_back(std::make_unique<Popup>(s.newClient, nullptr, rules));
            desktop.adopt(menus.back()->popup());
            menus.back()->show(s.comp);
            if (submenu) {
                menus.push_back(std::make_unique<Popup>(s.newClient, menus.front()->xdgSurface(), rules));
                menus.back()->show(s.comp);
            }
        };
        if (opensBefore) {
            open();
        }
        QVERIFY(s.comp.setViewFullscreen(s.oldView, true));
        s.oldClient.pump(s.comp);
        s.oldWindow->show(1280, 720);
        s.pump();
        s.comp.applyCommits();
        if (!opensBefore) {
            open();
        }
        const auto drawsForGlass = [&] {
            FrameArena arena;
            std::pmr::vector<QuadDrawItem> backdrop(arena.resource());
            s.comp.buildStaticBackdropDraws(s.comp.outputByName("OUT-1"), arena, backdrop);
            return backdrop.size();
        };
        while (!menus.empty()) {
            QCOMPARE(drawsForGlass(), menus.size() + 1);
            const std::uint64_t revision = s.comp.staticBackdropRevision();
            menus.pop_back();
            s.pump();
            QCOMPARE(drawsForGlass(), menus.size() + 1);
            QVERIFY(s.comp.staticBackdropRevision() != revision);
        }
    }

    /// Such a frame draws pictures of the desktop and of the windows, and the menu above them.
    void anAnimationKeepsTheMenuOfTheDesktopInFront_data()
    {
        QTest::addColumn<QString>("frame");
        QTest::addColumn<int>("inFrame");
        QTest::newRow("peek") << QStringLiteral("peek") << 1;
        QTest::newRow("scroll") << QStringLiteral("scroll") << 1;
        QTest::newRow("slide") << QStringLiteral("slide") << 1;
        // The overview takes the input of the desktop, so it shows no menu of it.
        QTest::newRow("overview") << QStringLiteral("overview") << 0;
    }
    void anAnimationKeepsTheMenuOfTheDesktopInFront()
    {
        QFETCH(QString, frame);
        QFETCH(int, inFrame);
        Session s;
        QVERIFY(s.init());
        Compositor& comp = s.comp;
        const OutputId output = comp.outputByName("OUT-1");
        Desktop desktop(s.newClient);
        Panel panel(s.newClient);
        s.pump();
        Popup menu(s.newClient, nullptr, menuBelow({150, 130, 1, 1}, 200, 100, 0));
        desktop.adopt(menu.popup());
        menu.show(comp);

        auto buildPlan = &Compositor::buildWorkspaceStreamPlan;
        if (frame == QLatin1String("peek")) {
            comp.setDesktopPeek(true);
            buildPlan = &Compositor::buildDesktopPeekPlan;
        } else if (frame == QLatin1String("scroll")) {
            StripScrollState scroll;
            scroll.output = output;
            scroll.offsetLogicalPx = 20.0;
            scroll.active = true;
            comp.setOutputStripScrollState(output, scroll);
            buildPlan = &Compositor::buildStripScrollPlan;
        } else if (frame == QLatin1String("slide")) {
            EffectsConfig effects = comp.effectsConfig();
            effects.animationsEnabled = true;
            effects.workspaceSwitchMs = 100;
            comp.setEffectsConfig(effects);
            QVERIFY(comp.activateWorkspace(comp.createWorkspace("next")));
            QCOMPARE(comp.workspaceStream().mode, WorkspaceStreamMode::SwitchSlide);
        } else {
            comp.setWorkspaceOverview(true);
        }

        FrameArena arena;
        FramePlan plan(arena.resource());
        (comp.*buildPlan)(output, arena, plan);
        const auto menusIn = [&](const auto& draws) {
            return static_cast<int>(std::ranges::count_if(draws, [&](const QuadDrawItem& item) {
                return nameOf(comp, item.surface) == QStringLiteral("menu 0");
            }));
        };
        QCOMPARE(plan.outputPasses.size(), std::size_t{1});
        QCOMPARE(menusIn(plan.outputPasses.front().draws), inFrame);
        // From the back to the front: the pictures and the windows, the menu, and the panel.
        QStringList order;
        for (const QuadDrawItem& item : plan.outputPasses.front().draws) {
            const QString name =
                item.op == DrawOpKind::OffscreenTexture ? QStringLiteral("window") : nameOf(comp, item.surface);
            if (name != QStringLiteral("nothing") && (order.isEmpty() || order.last() != name)) {
                order.append(name);
            }
        }
        if (inFrame == 1) {
            QCOMPARE(order.join(u','), QStringLiteral("window,menu 0,layer 2"));
        }
        for (const OffscreenPassPlan& pass : plan.offscreenPasses) {
            QCOMPARE(menusIn(pass.draws), 0);
        }
    }
};

QTEST_GUILESS_MAIN(TestPopupPlacement)

#include "test_popup_placement.moc"
