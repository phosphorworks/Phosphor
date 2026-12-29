// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionLockClients.h"

#include "commit-timing-v1-client-protocol.h"
#include "fifo-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"

using namespace Phosphor;
using namespace Phosphor::LockTest;

namespace {

/// The globals that the shared client does not bind.
struct Globals
{
    Globals(Client& client, Compositor& comp)
        : m_registry(wl_display_get_registry(client.display))
    {
        static const wl_registry_listener kListener = {
            .global =
                [](void* d, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t) {
                    auto* const self = static_cast<Globals*>(d);
                    const std::string_view interface = iface;
                    if (interface == wp_fifo_manager_v1_interface.name) {
                        self->fifo = static_cast<wp_fifo_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_fifo_manager_v1_interface, 1));
                    } else if (interface == wp_commit_timing_manager_v1_interface.name) {
                        self->timing = static_cast<wp_commit_timing_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_commit_timing_manager_v1_interface, 1));
                    } else if (interface == zxdg_decoration_manager_v1_interface.name) {
                        self->decoration = static_cast<zxdg_decoration_manager_v1*>(
                            wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(m_registry, &kListener, this);
        client.pump(comp);
    }

    Globals(const Globals&) = delete;
    Globals& operator=(const Globals&) = delete;

    ~Globals()
    {
        if (fifo) {
            wp_fifo_manager_v1_destroy(fifo);
        }
        if (timing) {
            wp_commit_timing_manager_v1_destroy(timing);
        }
        if (decoration) {
            zxdg_decoration_manager_v1_destroy(decoration);
        }
        wl_registry_destroy(m_registry);
    }

    wp_fifo_manager_v1* fifo = nullptr;
    wp_commit_timing_manager_v1* timing = nullptr;
    zxdg_decoration_manager_v1* decoration = nullptr;

private:
    wl_registry* m_registry = nullptr;
};

/// A surface whose commits wait behind a barrier of fifo-v1 until its output presents a frame.
class WaitingSurface
{
public:
    WaitingSurface(Session& session, Client& client, Globals& globals)
        : surface(wl_compositor_create_surface(client.compositor))
        , m_session(session)
        , m_client(client)
        , m_fifo(wp_fifo_manager_v1_get_fifo(globals.fifo, surface))
    {
        wl_surface_set_user_data(surface, &m_name);
        pump();
        id = session.comp.surfaces().ids().back();
    }

    WaitingSurface(const WaitingSurface&) = delete;
    WaitingSurface& operator=(const WaitingSurface&) = delete;

    ~WaitingSurface()
    {
        wp_fifo_v1_destroy(m_fifo);
        wl_surface_destroy(surface);
        for (wl_buffer* const buffer : m_buffers) {
            wl_buffer_destroy(buffer);
        }
    }

    void pump()
    {
        m_client.pump(m_session.comp);
    }

    void attachFrame(std::int32_t width = 300, std::int32_t height = 200)
    {
        m_buffers.push_back(m_client.createBuffer(width, height));
        wl_surface_attach(surface, m_buffers.back(), 0, 0);
    }

    /// Commits, and the later commits wait.
    void commitWithBarrier()
    {
        wp_fifo_v1_set_barrier(m_fifo);
        wl_surface_commit(surface);
    }

    void commitThatWaits()
    {
        wp_fifo_v1_wait_barrier(m_fifo);
        wl_surface_commit(surface);
    }

    /// Does one step for each letter. `f` commits a frame, `n` commits a null buffer, `c` commits no buffer. `F` and
    /// `N` attach a frame or a null buffer without a commit.
    void perform(const QString& steps)
    {
        for (const QChar step : steps) {
            if (step.toLower() == u'f') {
                attachFrame();
            } else if (step.toLower() == u'n') {
                wl_surface_attach(surface, nullptr, 0, 0);
            }
            if (step.isLower()) {
                commitThatWaits();
            }
        }
        pump();
    }

    /// The output presents frames until no commit waits for one.
    void presentFrames()
    {
        for (int frame = 0; frame < 4; ++frame) {
            m_session.advance(Second / 60);
            m_session.comp.applyCommits();
            m_session.comp.runVisibilityAndDamage();
            m_session.comp.commitOutputFrame(m_session.comp.outputs().ids().front(), 1, m_session.nowNs);
            m_session.comp.finishFrame(static_cast<std::uint32_t>(m_session.nowNs / 1'000'000));
            pump();
        }
    }

    [[nodiscard]] wl_buffer* newestBuffer() const
    {
        return m_buffers.back();
    }

    [[nodiscard]] std::size_t waiting() const
    {
        return m_session.comp.commitQueues().pendingCount(id);
    }

    [[nodiscard]] const CommittedSurfaceHot& committed() const
    {
        return m_session.comp.surfaces().hot(id)->committed;
    }

    wl_surface* surface = nullptr;
    SurfaceId id;

private:
    Session& m_session;
    Client& m_client;
    std::string m_name = "waiting";
    wp_fifo_v1* m_fifo = nullptr;
    std::vector<wl_buffer*> m_buffers;
};

/// An xdg_surface that acknowledges each configure.
struct ShellSurface
{
    ShellSurface(Client& client, wl_surface* surface)
        : xdg(xdg_wm_base_get_xdg_surface(client.wmBase, surface))
    {
        static const xdg_surface_listener kSurface = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t serial) {
                    ++static_cast<ShellSurface*>(d)->configures;
                    xdg_surface_ack_configure(xs, serial);
                },
        };
        xdg_surface_add_listener(xdg, &kSurface, this);
    }

    ShellSurface(const ShellSurface&) = delete;
    ShellSurface& operator=(const ShellSurface&) = delete;

    ~ShellSurface()
    {
        dropRole();
        xdg_surface_destroy(xdg);
    }

    void makeToplevel()
    {
        toplevel = xdg_surface_get_toplevel(xdg);
        static const xdg_toplevel_listener kToplevel = []() {
            xdg_toplevel_listener l{};
            l.configure = [](void* d, xdg_toplevel*, std::int32_t width, std::int32_t, wl_array*) {
                static_cast<ShellSurface*>(d)->configuredWidth = width;
            };
            l.close = [](void*, xdg_toplevel*) { };
            return l;
        }();
        xdg_toplevel_add_listener(toplevel, &kToplevel, this);
    }

    void makePopup(Client& client, xdg_surface* parent)
    {
        xdg_positioner* const positioner = xdg_wm_base_create_positioner(client.wmBase);
        xdg_positioner_set_size(positioner, 200, 100);
        xdg_positioner_set_anchor_rect(positioner, 10, 10, 1, 1);
        popup = xdg_surface_get_popup(xdg, parent, positioner);
        xdg_positioner_destroy(positioner);
        static const xdg_popup_listener kPopup = []() {
            xdg_popup_listener l{};
            l.configure = [](void*, xdg_popup*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { };
            l.popup_done = [](void*, xdg_popup*) { };
            l.repositioned = [](void*, xdg_popup*, std::uint32_t) { };
            return l;
        }();
        xdg_popup_add_listener(popup, &kPopup, nullptr);
    }

    void dropRole()
    {
        if (toplevel) {
            xdg_toplevel_destroy(toplevel);
            toplevel = nullptr;
        }
        if (popup) {
            xdg_popup_destroy(popup);
            popup = nullptr;
        }
    }

    xdg_surface* xdg = nullptr;
    xdg_toplevel* toplevel = nullptr;
    xdg_popup* popup = nullptr;
    int configures = 0;
    std::int32_t configuredWidth = -1;
};

/// The error that ended the connection of the client, such as "xdg_wm_base 4", or nothing.
QString protocolError(const Client& client)
{
    if (wl_display_get_error(client.display) == 0) {
        return {};
    }
    const wl_interface* interface = nullptr;
    const std::uint32_t code = wl_display_get_protocol_error(client.display, &interface, nullptr);
    return QStringLiteral("%1 %2").arg(QLatin1String(interface ? interface->name : "?")).arg(code);
}

} // namespace

/// A commit can wait for a frame, a fence or a time. A request that depends on the buffer of the surface follows the
/// commits that the client sent, and not those that applied.
class TestWaitingCommits : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aNewShellSurfaceNeedsASurfaceWithoutABuffer_data()
    {
        QTest::addColumn<bool>("hadWindow");
        QTest::addColumn<QString>("steps");
        QTest::addColumn<bool>("allowed");
        // The surface had a window that shows a frame.
        QTest::newRow("window, null waits") << true << "n" << true;
        QTest::newRow("window, null waits behind a frame") << true << "fn" << true;
        QTest::newRow("window, several commits, null last") << true << "fnfn" << true;
        QTest::newRow("window, commit without a buffer after null") << true << "fnc" << true;
        QTest::newRow("window, no null") << true << "" << false;
        QTest::newRow("window, frame waits") << true << "f" << false;
        QTest::newRow("window, frame waits behind null") << true << "nf" << false;
        QTest::newRow("window, frame attached after null") << true << "fnF" << false;
        // The frame is still the committed one.
        QTest::newRow("window, null without a commit") << true << "N" << false;
        // The surface is new and no buffer applied.
        QTest::newRow("new, nothing") << false << "" << true;
        QTest::newRow("new, commit without a buffer waits") << false << "c" << true;
        QTest::newRow("new, null waits behind a frame") << false << "fn" << true;
        QTest::newRow("new, frame only waits") << false << "f" << false;
        QTest::newRow("new, commit without a buffer after a frame") << false << "fc" << false;
        QTest::newRow("new, frame only attached") << false << "F" << false;
    }
    void aNewShellSurfaceNeedsASurfaceWithoutABuffer()
    {
        QFETCH(bool, hadWindow);
        QFETCH(QString, steps);
        QFETCH(bool, allowed);
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        if (hadWindow) {
            ShellSurface old(client, surface.surface);
            old.makeToplevel();
            wl_surface_commit(surface.surface);
            surface.pump();
            surface.attachFrame();
            surface.commitWithBarrier();
            surface.pump();
            QVERIFY(surface.committed().mapped);
        } else {
            surface.commitWithBarrier();
        }
        surface.perform(steps);
        const auto commits = std::ranges::count_if(steps, [](QChar step) {
            return step.isLower();
        });
        QCOMPARE(surface.waiting(), static_cast<std::size_t>(commits));

        ShellSurface shell(client, surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), allowed ? QString() : QStringLiteral("xdg_wm_base 4"));
        if (!allowed) {
            return;
        }
        // The old commits have no effect on the new window. It opens as each other one.
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QCOMPARE(surface.waiting(), std::size_t{0});
        QCOMPARE(shell.configures, 1);
        QVERIFY(!surface.committed().mapped);
        surface.attachFrame(120, 80);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
        QCOMPARE(surface.committed().surfaceWidth, 120);
    }

    /// The gate of a commit that applied early must not hold a later commit.
    void aLaterCommitOfTheNewWindowPassesItsGate()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo && globals.timing);
        WaitingSurface surface(s, client, globals);
        surface.commitWithBarrier();
        surface.perform(QStringLiteral("fn"));
        QCOMPARE(surface.waiting(), std::size_t{2});
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();

        // A null buffer with a barrier waits for its time, and the next commit waits for that barrier. A null buffer
        // sets no barrier, so no frame releases the next commit.
        wp_commit_timer_v1* const timer = wp_commit_timing_manager_v1_get_timer(globals.timing, surface.surface);
        const std::uint64_t second = s.nowNs / Second + 1;
        wp_commit_timer_v1_set_timestamp(timer, 0, static_cast<std::uint32_t>(second), 0);
        wl_surface_attach(surface.surface, nullptr, 0, 0);
        surface.commitWithBarrier();
        surface.commitThatWaits();
        surface.pump();
        QCOMPARE(surface.waiting(), std::size_t{2});
        s.advance(2 * Second);
        s.comp.applyCommits();
        surface.pump();
        QCOMPARE(surface.waiting(), std::size_t{0});
        wp_commit_timer_v1_destroy(timer);
    }

    /// An xdg_surface can get a new toplevel when the old one is gone.
    void aNewToplevelOfTheSameShellSurfaceStartsClean()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        surface.attachFrame();
        surface.commitWithBarrier();
        surface.perform(QStringLiteral("f"));
        shell.dropRole();
        surface.perform(QStringLiteral("n"));
        QCOMPARE(surface.waiting(), std::size_t{2});
        const int before = shell.configures;
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QCOMPARE(surface.waiting(), std::size_t{0});
        QVERIFY(!surface.committed().mapped);
        QCOMPARE(shell.configures, before + 1);
    }

    /// The end of a role unmaps the surface. The next role object of the same xdg_surface needs a configure, also when
    /// the client sent no null buffer.
    void aNewRoleOfTheSameShellSurfaceGetsAConfigure_data()
    {
        QTest::addColumn<bool>("popup");
        QTest::addColumn<QString>("steps");
        QTest::newRow("window") << false << "";
        QTest::newRow("window, frame waits") << false << "f";
        QTest::newRow("window, scale in the first commit") << false << "S";
        QTest::newRow("window, frame applies between the roles") << false << "fP";
        QTest::newRow("window, null waits") << false << "n";
        QTest::newRow("menu") << true << "";
        QTest::newRow("menu, frame waits") << true << "f";
        QTest::newRow("menu, scale in the first commit") << true << "S";
        QTest::newRow("menu, frame applies between the roles") << true << "fP";
        QTest::newRow("menu, null waits") << true << "n";
    }
    void aNewRoleOfTheSameShellSurfaceGetsAConfigure()
    {
        QFETCH(bool, popup);
        QFETCH(QString, steps);
        Session s;
        QVERIFY(s.init());
        Globals globals(s.oldClient, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, s.oldClient, globals);
        ShellSurface shell(s.oldClient, surface.surface);
        const auto open = [&]() {
            if (popup) {
                shell.makePopup(s.oldClient, s.oldWindow->xdgSurface());
                // Before its first frame, each menu can take the grab.
                xdg_popup_grab(shell.popup, s.oldClient.seat, s.oldClient.lastButtonSerial);
            } else {
                shell.makeToplevel();
            }
            wl_surface_commit(surface.surface);
            surface.pump();
        };
        open();
        QCOMPARE(shell.configures, 1);
        surface.attachFrame();
        surface.commitWithBarrier();
        const bool appliesBetween = steps.endsWith(u'P');
        surface.perform(appliesBetween ? steps.chopped(1) : steps == QLatin1String("S") ? QString() : steps);
        QVERIFY(surface.committed().mapped);
        shell.dropRole();
        surface.pump();
        if (appliesBetween) {
            surface.presentFrames();
            QCOMPARE(surface.waiting(), std::size_t{0});
        }
        if (steps == QLatin1String("S")) {
            // The old buffer is still there, and a new scale does not show it.
            wl_surface_set_buffer_scale(surface.surface, 1);
        }
        open();
        QCOMPARE(protocolError(s.oldClient), QString());
        QCOMPARE(shell.configures, 2);
        QVERIFY(!surface.committed().mapped);
        surface.attachFrame(120, 80);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(s.oldClient), QString());
        QVERIFY(surface.committed().mapped);
        QCOMPARE(surface.committed().surfaceWidth, 120);
    }

    /// An answer to the old role that no commit carried is not an answer to the new one.
    void aNewRoleDoesNotTakeTheAnswerOfTheOldOne()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        // The client answered this configure, and did not commit.
        QCOMPARE(shell.configures, 1);
        shell.dropRole();
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(shell.configures, 2);
        const XdgSurfaceId id = s.comp.surfaces().hot(surface.id)->xdgSurface;
        QVERIFY(!s.comp.xdgSurfaces().hot(id)->configured);
    }

    /// The client waits for the configure that answers its first commit after the null buffer. It would take a
    /// configure that comes sooner as that answer, and draw too soon.
    void aHiddenWindowGetsNoConfigureBeforeTheNullBufferApplies_data()
    {
        QTest::addColumn<QString>("change");
        for (const char* const change :
             {"focus", "decoration", "maximize", "resize", "reconfigure", "size of client"}) {
            QTest::newRow(change) << QString::fromLatin1(change);
        }
    }
    void aHiddenWindowGetsNoConfigureBeforeTheNullBufferApplies()
    {
        QFETCH(QString, change);
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo && globals.decoration);
        WaitingSurface surface(s, client, globals);
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        surface.attachFrame();
        surface.commitWithBarrier();
        surface.pump();
        const auto views = s.comp.views().ids();
        const auto it = std::ranges::find_if(views, [&](ViewId id) {
            return s.comp.views().hot(id)->surface == surface.id;
        });
        QVERIFY(it != views.end());
        const ViewId view = *it;
        if (change == QLatin1String("size of client")) {
            QVERIFY(s.comp.setViewMaximized(view, true));
        }
        s.comp.focusView(change == QLatin1String("focus") ? s.oldView : view);
        surface.pump();
        surface.perform(QStringLiteral("nc"));
        QCOMPARE(surface.waiting(), std::size_t{2});

        const int before = shell.configures;
        zxdg_toplevel_decoration_v1* decoration = nullptr;
        const auto guard = qScopeGuard([&decoration]() {
            if (decoration) {
                zxdg_toplevel_decoration_v1_destroy(decoration);
            }
        });
        if (change == QLatin1String("focus")) {
            s.comp.focusView(view);
        } else if (change == QLatin1String("decoration")) {
            decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(globals.decoration, shell.toplevel);
        } else if (change == QLatin1String("maximize")) {
            QVERIFY(s.comp.setViewMaximized(view, true));
        } else if (change == QLatin1String("resize")) {
            QVERIFY(s.comp.setViewGeometry(view, RectI{50, 50, 500, 400}));
        } else if (change == QLatin1String("reconfigure")) {
            s.comp.requestAllViewsReconfigure();
        } else {
            QVERIFY(s.comp.setViewMaximized(view, false));
        }
        surface.pump();
        QCOMPARE(surface.waiting(), std::size_t{2});
        QCOMPARE(shell.configures, before);

        surface.presentFrames();
        QCOMPARE(surface.waiting(), std::size_t{0});
        QCOMPARE(protocolError(client), QString());
        QCOMPARE(shell.configures, before + 1);
        surface.attachFrame();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
    }

    /// The area of a maximized window is not a size of its own, also when the state ends and starts while the null
    /// buffer waits.
    void aMaximizedAreaDoesNotBecomeTheSizeOfAHiddenWindow()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        xdg_toplevel_set_maximized(shell.toplevel);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(shell.configuredWidth, 1280);
        surface.attachFrame(1280, 720);
        surface.commitWithBarrier();
        surface.pump();
        const auto views = s.comp.views().ids();
        const auto it = std::ranges::find_if(views, [&](ViewId id) {
            return s.comp.views().hot(id)->surface == surface.id;
        });
        QVERIFY(it != views.end());
        const ViewId view = *it;
        surface.perform(QStringLiteral("nc"));
        QVERIFY(s.comp.setViewMaximized(view, false));
        QVERIFY(s.comp.setViewMaximized(view, true));
        surface.presentFrames();
        QCOMPARE(protocolError(client), QString());
        QCOMPARE(surface.waiting(), std::size_t{0});
        // The null buffer ended the state. The client chooses the size, and the window has no place of its own.
        QCOMPARE(shell.configuredWidth, 0);
        QCOMPARE(s.comp.views().hot(view)->geometry.width, 0);
    }

    /// As above, for a commit without a buffer that waits between two null buffers.
    void onlyTheLastOfTwoNullBuffersStartsAConfigure()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        surface.attachFrame();
        surface.commitWithBarrier();
        surface.pump();
        const int before = shell.configures;
        surface.perform(QStringLiteral("ncnc"));
        QCOMPARE(surface.waiting(), std::size_t{4});
        surface.presentFrames();
        QCOMPARE(surface.waiting(), std::size_t{0});
        QCOMPARE(shell.configures, before + 1);
        surface.attachFrame();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
    }

    /// A commit that waits for its time applies early too, and the client gets its buffer back once.
    void aFrameThatWaitsForItsTimeGoesBackOnce()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo && globals.timing);
        WaitingSurface surface(s, client, globals);
        wp_commit_timer_v1* const timer = wp_commit_timing_manager_v1_get_timer(globals.timing, surface.surface);
        const std::uint64_t second = s.nowNs / Second + 5;
        wp_commit_timer_v1_set_timestamp(timer, 0, static_cast<std::uint32_t>(second), 0);
        surface.attachFrame();
        int releases = 0;
        static const wl_buffer_listener kBuffer = {
            .release =
                [](void* d, wl_buffer*) {
                    ++*static_cast<int*>(d);
                },
        };
        wl_buffer_add_listener(surface.newestBuffer(), &kBuffer, &releases);
        int callbacks = 0;
        static const wl_callback_listener kFrame = {
            .done =
                [](void* d, wl_callback* callback, std::uint32_t) {
                    ++*static_cast<int*>(d);
                    wl_callback_destroy(callback);
                },
        };
        wl_callback_add_listener(wl_surface_frame(surface.surface), &kFrame, &callbacks);
        wl_surface_commit(surface.surface);
        wl_surface_attach(surface.surface, nullptr, 0, 0);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(surface.waiting(), std::size_t{2});
        QCOMPARE(releases, 0);

        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QCOMPARE(surface.waiting(), std::size_t{0});
        QCOMPARE(shell.configures, 1);
        surface.attachFrame();
        wl_surface_commit(surface.surface);
        surface.pump();
        QVERIFY(surface.committed().mapped);
        // The time of the old commit comes, and it has no effect.
        s.advance(10 * Second);
        surface.presentFrames();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
        QCOMPARE(releases, 1);
        QCOMPARE(callbacks, 1);
        wp_commit_timer_v1_destroy(timer);
    }

    /// As for a window: a panel that hides waits for the answer to its next first commit.
    void aHiddenPanelGetsNoConfigureBeforeTheNullBufferApplies()
    {
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        struct Seen
        {
            int configures = 0;
            std::uint32_t width = 0;
        } seen;
        zwlr_layer_surface_v1* const layer = zwlr_layer_shell_v1_get_layer_surface(
            client.layerShell, surface.surface, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel");
        const auto guard = qScopeGuard([layer]() {
            zwlr_layer_surface_v1_destroy(layer);
        });
        static const zwlr_layer_surface_v1_listener kListener = {
            .configure =
                [](void* d, zwlr_layer_surface_v1* self, std::uint32_t serial, std::uint32_t width, std::uint32_t) {
                    auto* const all = static_cast<Seen*>(d);
                    ++all->configures;
                    all->width = width;
                    zwlr_layer_surface_v1_ack_configure(self, serial);
                },
            .closed = [](void*, zwlr_layer_surface_v1*) { },
        };
        zwlr_layer_surface_v1_add_listener(layer, &kListener, &seen);
        // The panel is as wide as its output.
        zwlr_layer_surface_v1_set_size(layer, 0, 40);
        zwlr_layer_surface_v1_set_anchor(layer,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                                             | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(seen.width, 1280u);
        surface.attachFrame(1280, 40);
        surface.commitWithBarrier();
        surface.pump();
        surface.perform(QStringLiteral("nc"));
        QCOMPARE(surface.waiting(), std::size_t{2});

        const int before = seen.configures;
        QVERIFY(s.comp.resizeOutput(s.comp.outputs().ids().front(), 1600, 900, 1.0));
        surface.pump();
        QCOMPARE(surface.waiting(), std::size_t{2});
        QCOMPARE(seen.configures, before);

        surface.presentFrames();
        QCOMPARE(surface.waiting(), std::size_t{0});
        QCOMPARE(seen.configures, before + 1);
        QCOMPARE(seen.width, 1600u);
        surface.attachFrame(1600, 40);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
    }

    void aPanelCanShowAgain_data()
    {
        QTest::addColumn<QString>("steps");
        QTest::addColumn<QString>("error");
        QTest::newRow("null waits") << "n" << "";
        QTest::newRow("null waits behind a frame") << "fn" << "";
        QTest::newRow("frame waits behind null")
            << "nf" << QStringLiteral("zwlr_layer_shell_v1 %1").arg(ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED);
    }
    void aPanelCanShowAgain()
    {
        QFETCH(QString, steps);
        QFETCH(QString, error);
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, client, globals);
        int configures = 0;
        const auto create = [&]() {
            zwlr_layer_surface_v1* const layer = zwlr_layer_shell_v1_get_layer_surface(
                client.layerShell, surface.surface, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel");
            static const zwlr_layer_surface_v1_listener kListener = {
                .configure =
                    [](void* d, zwlr_layer_surface_v1* self, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                        ++*static_cast<int*>(d);
                        zwlr_layer_surface_v1_ack_configure(self, serial);
                    },
                .closed = [](void*, zwlr_layer_surface_v1*) { },
            };
            zwlr_layer_surface_v1_add_listener(layer, &kListener, &configures);
            zwlr_layer_surface_v1_set_size(layer, 300, 200);
            wl_surface_commit(surface.surface);
            surface.pump();
            return layer;
        };
        zwlr_layer_surface_v1* layer = create();
        surface.attachFrame();
        surface.commitWithBarrier();
        surface.pump();
        QVERIFY(surface.committed().mapped);
        zwlr_layer_surface_v1_destroy(layer);
        surface.perform(steps);
        QCOMPARE(surface.waiting(), static_cast<std::size_t>(steps.size()));

        const int before = configures;
        layer = create();
        const auto guard = qScopeGuard([&layer]() {
            zwlr_layer_surface_v1_destroy(layer);
        });
        QCOMPARE(protocolError(client), error);
        if (!error.isEmpty()) {
            return;
        }
        QCOMPARE(configures, before + 1);
        QVERIFY(!surface.committed().mapped);
        surface.attachFrame();
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
    }

    void aLockSurfaceCanShowAgain_data()
    {
        QTest::addColumn<QString>("steps");
        QTest::addColumn<QString>("error");
        QTest::newRow("null waits") << "n" << "";
        QTest::newRow("null waits behind a frame") << "fn" << "";
        QTest::newRow("frame waits behind null")
            << "nf" << QStringLiteral("ext_session_lock_v1 %1").arg(EXT_SESSION_LOCK_V1_ERROR_ALREADY_CONSTRUCTED);
    }
    void aLockSurfaceCanShowAgain()
    {
        QFETCH(QString, steps);
        QFETCH(QString, error);
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo);
        ext_session_lock_v1* const lock = ext_session_lock_manager_v1_lock(client.lockManager);
        static const ext_session_lock_v1_listener kLock = {
            .locked = [](void*, ext_session_lock_v1*) { },
            .finished = [](void*, ext_session_lock_v1*) { },
        };
        ext_session_lock_v1_add_listener(lock, &kLock, nullptr);
        WaitingSurface surface(s, client, globals);
        int configures = 0;
        const auto create = [&]() {
            ext_session_lock_surface_v1* const pane =
                ext_session_lock_v1_get_lock_surface(lock, surface.surface, client.outputs.front());
            static const ext_session_lock_surface_v1_listener kSurface = {
                .configure =
                    [](void* d, ext_session_lock_surface_v1* self, std::uint32_t serial, std::uint32_t, std::uint32_t) {
                        ++*static_cast<int*>(d);
                        ext_session_lock_surface_v1_ack_configure(self, serial);
                    },
            };
            ext_session_lock_surface_v1_add_listener(pane, &kSurface, &configures);
            surface.pump();
            return pane;
        };
        ext_session_lock_surface_v1* pane = create();
        const auto guard = qScopeGuard([&pane, lock]() {
            ext_session_lock_surface_v1_destroy(pane);
            ext_session_lock_v1_destroy(lock);
        });
        QCOMPARE(configures, 1);
        surface.attachFrame(1280, 720);
        surface.commitWithBarrier();
        surface.pump();
        QVERIFY(surface.committed().mapped);
        ext_session_lock_surface_v1_destroy(pane);
        surface.perform(steps);
        QCOMPARE(surface.waiting(), static_cast<std::size_t>(steps.size()));

        pane = create();
        QCOMPARE(protocolError(client), error);
        if (!error.isEmpty()) {
            return;
        }
        QCOMPARE(configures, 2);
        surface.attachFrame(1280, 720);
        wl_surface_commit(surface.surface);
        surface.pump();
        QCOMPARE(protocolError(client), QString());
        QVERIFY(surface.committed().mapped);
        QCOMPARE(surface.waiting(), std::size_t{0});
    }

    /// Version 1 of xdg-decoration allows a new decoration only before the first buffer of the window.
    void aDecorationNeedsAWindowWithoutABuffer_data()
    {
        QTest::addColumn<bool>("shown");
        QTest::addColumn<QString>("steps");
        QTest::addColumn<bool>("allowed");
        QTest::newRow("shown") << true << "" << false;
        QTest::newRow("shown, null waits") << true << "n" << true;
        QTest::newRow("shown, null waits behind a frame") << true << "fn" << true;
        QTest::newRow("not shown") << false << "" << true;
        QTest::newRow("not shown, frame waits") << false << "f" << false;
    }
    void aDecorationNeedsAWindowWithoutABuffer()
    {
        QFETCH(bool, shown);
        QFETCH(QString, steps);
        QFETCH(bool, allowed);
        Session s;
        QVERIFY(s.init());
        Client client;
        QVERIFY(client.connect(s.comp));
        Globals globals(client, s.comp);
        QVERIFY(globals.fifo && globals.decoration);
        WaitingSurface surface(s, client, globals);
        ShellSurface shell(client, surface.surface);
        shell.makeToplevel();
        wl_surface_commit(surface.surface);
        surface.pump();
        if (shown) {
            surface.attachFrame();
        }
        surface.commitWithBarrier();
        surface.perform(steps);
        QCOMPARE(surface.committed().mapped, shown);
        QCOMPARE(surface.waiting(), static_cast<std::size_t>(steps.size()));
        zxdg_toplevel_decoration_v1* const decoration =
            zxdg_decoration_manager_v1_get_toplevel_decoration(globals.decoration, shell.toplevel);
        const auto guard = qScopeGuard([decoration]() {
            zxdg_toplevel_decoration_v1_destroy(decoration);
        });
        surface.pump();
        QCOMPARE(protocolError(client),
                 allowed ? QString()
                         : QStringLiteral("zxdg_decoration_manager_v1 %1")
                               .arg(ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER));
    }

    /// A menu can take the grab only before it shows.
    void aGrabNeedsAMenuThatIsNotShown_data()
    {
        QTest::addColumn<bool>("shown");
        QTest::addColumn<QString>("steps");
        QTest::addColumn<bool>("allowed");
        QTest::newRow("shown") << true << "" << false;
        QTest::newRow("shown, null waits") << true << "n" << true;
        QTest::newRow("not shown") << false << "" << true;
        QTest::newRow("not shown, frame waits") << false << "f" << false;
        QTest::newRow("not shown, frame attached") << false << "F" << true;
    }
    void aGrabNeedsAMenuThatIsNotShown()
    {
        QFETCH(bool, shown);
        QFETCH(QString, steps);
        QFETCH(bool, allowed);
        Session s;
        QVERIFY(s.init());
        Globals globals(s.oldClient, s.comp);
        QVERIFY(globals.fifo);
        WaitingSurface surface(s, s.oldClient, globals);
        ShellSurface shell(s.oldClient, surface.surface);
        shell.makePopup(s.oldClient, s.oldWindow->xdgSurface());
        wl_surface_commit(surface.surface);
        surface.pump();
        if (shown) {
            surface.attachFrame(200, 100);
        }
        surface.commitWithBarrier();
        surface.perform(steps);
        QCOMPARE(surface.committed().mapped, shown);
        xdg_popup_grab(shell.popup, s.oldClient.seat, s.oldClient.lastButtonSerial);
        surface.pump();
        QCOMPARE(protocolError(s.oldClient),
                 allowed ? QString() : QStringLiteral("xdg_popup %1").arg(XDG_POPUP_ERROR_INVALID_GRAB));
    }
};

QTEST_GUILESS_MAIN(TestWaitingCommits)

#include "test_waiting_commits.moc"
