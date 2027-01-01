// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <cstdio>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "OverlayTestClients.h"

#include <PhosphorEngine/IPlacementModePlugin.h>
#include <PhosphorEngine/PlacementEngineBase.h>
#include <PhosphorEngine/PlacementModeDescriptor.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorZones/ScrollingTemplate.h>
#include <QElapsedTimer>
#include <QColor>
#include <QAccessible>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QSignalSpy>
#include <QtPlugin>
#include <QtTest>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <linux/input-event-codes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <ranges>
#include <utility>
#include <vector>

using namespace Phosphor;
using namespace Phosphor::OverlayTest;

/// The labels, the controls and the menu of the overview, as the user, the keyboard and a screen reader get them.
class TestPhase7cOverview : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// The overview speaks when it opens and when a key selects something, on one output only. It is silent while it
    /// closes.
    void testOverviewSpeaksOnOneOutput()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });

        OutputSpec left;
        left.name = "HEADLESS-1";
        left.width = 1280;
        left.height = 720;
        OutputSpec right = left;
        right.name = "HEADLESS-2";
        right.x = 1280;
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{left, right})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c");
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        QVERIFY(controller.runtime()->settingsService()->setSetting(QStringLiteral("animationsEnabled"), true));
        auto stopController = qScopeGuard([&]() {
            controller.stop();
        });

        WorkspaceConfig perOutput = comp.workspaceConfig();
        perOutput.mode = WorkspaceSwitchMode::PerOutput;
        comp.setWorkspaceConfig(perOutput);
        comp.setReducedMotion(false);
        const OutputId first = comp.outputs().ids()[0];
        const OutputId second = comp.outputs().ids()[1];
        QVERIFY(comp.createWorkspace("Mail", first).isValid());

        std::uint64_t clock = 1'000'000'000;
        comp.setClockOverrideNs(clock);
        std::uint32_t now = 1000;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderNextFrame(gpu, renderer, comp, now);
                QCoreApplication::processEvents();
                now += 16;
                clock += 16'000'000;
                comp.setClockOverrideNs(clock);
            }
        };
        const auto tap = [&](std::uint32_t code) {
            comp.injectKey(now, code, true);
            comp.injectKey(now + 1, code, false);
            frames(2);
        };
        comp.injectPointerMotionAbsolute(now, 600.0, 300.0);

        // Two windows are the tabs of one group, and the one behind wants attention.
        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF334455u, "one"));
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF554433u, ""));
        const std::vector<ViewId> views(comp.views().ids().begin(), comp.views().ids().end());
        QCOMPARE(views.size(), std::size_t{2});
        const TabGroupId group = comp.createTabGroup(views[0]);
        QVERIFY(group.isValid());
        QVERIFY(comp.addViewToTabGroup(group, views[1]));
        // The compositor guesses the width of a chip from the number of letters, and these are wide.
        const std::string tag = "mmmmmmmmmm";
        const qreal guess = 7.0 * static_cast<qreal>(tag.size()) + 32.0;
        QVERIFY(comp.addViewTag(views[0], tag));
        QVERIFY(comp.addViewTag(views[1], tag));
        // Where the placement is on, a window in no zone is a card.
        QVERIFY(comp.setWorkspaceLayoutMode(comp.activeWorkspaceForOutput(first), WorkspaceLayoutMode::Off));
        frames(2);

        static QStringList spoken;
        spoken.clear();
        const auto oldHandler = QAccessible::installUpdateHandler([](QAccessibleEvent* event) {
            if (event->type() == QAccessible::Announcement) {
                spoken.append(static_cast<QAccessibleAnnouncementEvent*>(event)->message());
            }
        });
        const auto endHandler = qScopeGuard([oldHandler] {
            QAccessible::installUpdateHandler(oldHandler);
        });
        OverviewView* const view = controller.overviewView();
        // The place of the selected workspace, as the overview says it.
        const auto placeOn = [&](OutputId output) {
            const OverviewModel* const model = view->model(output);
            const QString name =
                model->workspaces().at(model->selected()).toMap().value(QStringLiteral("name")).toString();
            const QString number = QString::number(model->selected() + 1);
            return (name.isEmpty() ? QStringLiteral("Workspace ") + number : name) + QStringLiteral(", ") + number
                + QStringLiteral(" of ") + QString::number(model->workspaces().size());
        };

        // The windows of the overview: the controls of each output, then the labels too.
        const auto parts = [] {
            return std::ranges::count_if(QGuiApplication::allWindows(), [](QWindow* window) {
                auto* const quick = qobject_cast<QQuickWindow*>(window);
                // An on-screen message can show too, and it is no part of the overview.
                return quick && quick->isVisible()
                    && std::ranges::any_of(quick->contentItem()->childItems(), [](const QQuickItem* item) {
                           return item->property("overview").isValid();
                       });
            });
        };
        // Time goes on between the key and the frame that shows it, so the zoom has begun in the first frame.
        const auto wait = [&] {
            clock += 9'000'000;
            comp.setClockOverrideNs(clock);
        };
        QCOMPARE(parts(), 0);
        comp.setWorkspaceOverview(true);
        wait();
        // The time for all items is not in one frame, so the second one makes the labels.
        frames(1);
        QVERIFY(view->model(first));
        QVERIFY(view->model(first)->progress() > 0.0);
        QCOMPARE(parts(), 2);
        QCOMPARE(spoken, QStringList());
        frames(1);
        QCOMPARE(parts(), 4);
        // The labels measured the chip in this frame, and it has its width at once.
        const auto chipWidth = [&] {
            const QVariantList chips = view->model(first)->chips();
            return chips.isEmpty() ? 0.0 : chips.front().toMap().value(QStringLiteral("width")).toReal();
        };
        const qreal measured = chipWidth();
        QVERIFY(measured > guess);
        const std::vector<OverviewWindow> shown = comp.overviewSections(first).windows;
        QCOMPARE(shown.size(), std::size_t{1});
        const ViewId front = shown.front().view;
        const ViewId behind = front == views[0] ? views[1] : views[0];
        const auto titleOf = [&](ViewId of) {
            return of == views[0] ? QStringLiteral("one") : QStringLiteral("Window with no title");
        };
        QVERIFY(comp.isOverviewAnimating());
        QCOMPARE(spoken, QStringList{placeOn(first) + QStringLiteral(", ") + titleOf(front)});
        frames(1);
        QCOMPARE(chipWidth(), measured);
        frames(60);
        QVERIFY(!comp.isOverviewAnimating());
        QCOMPARE(spoken.size(), 1);

        // The chips and the names of the small workspaces follow the text size, and the layout makes room for the
        // names. Four cards share the height, so a taller name makes the picture smaller.
        const auto nameRoom = [&] {
            const OverviewLayout layout = comp.overviewSections(first).layout;
            const double shape = static_cast<double>(layout.area.height) / layout.area.width;
            const int picture = qRound((layout.card.width - 2 * kOverviewCardPadding) * shape);
            return layout.card.height - 2 * kOverviewCardPadding - kOverviewNameGap - picture;
        };
        QCOMPARE(nameRoom(), 14);
        comp.setInterfaceTextScale(1.15f);
        frames(3);
        QVERIFY(chipWidth() > measured);
        QCOMPARE(nameRoom(), 16);
        comp.setInterfaceTextScale(1.0f);
        frames(3);
        QCOMPARE(chipWidth(), measured);
        QCOMPARE(nameRoom(), 14);
        // Nothing is new for a screen reader.
        QCOMPARE(spoken.size(), 1);

        // The names of both tabs are there one time.
        comp.views().hot(behind)->urgent = true;
        frames(1);
        QStringList tabs;
        QList<QAccessibleInterface*> open;
        for (QWindow* const window : QGuiApplication::allWindows()) {
            if (window->isVisible() && qobject_cast<QQuickWindow*>(window)) {
                open.append(QAccessible::queryAccessibleInterface(window));
            }
        }
        while (!open.isEmpty()) {
            QAccessibleInterface* const entry = open.takeLast();
            QVERIFY(entry);
            const bool isWindow =
                entry->role() == QAccessible::ListItem && entry->text(QAccessible::Name) == titleOf(front);
            for (int i = 0; i < entry->childCount(); ++i) {
                open.append(entry->child(i));
                for (int tab = 0; isWindow && tab < entry->child(i)->childCount(); ++tab) {
                    QCOMPARE(entry->child(i)->role(), QAccessible::PageTabList);
                    QAccessibleInterface* const item = entry->child(i)->child(tab);
                    tabs.append(item->text(QAccessible::Name) + item->text(QAccessible::Description));
                }
            }
        }
        // A press on a tab opens the window of that tab.
        const OverviewSections pressed = comp.overviewSections(first);
        const RectI picture = pressed.layout.picture;
        const RectI frame = pressed.windows.front().frame;
        const double zoom = static_cast<double>(picture.width) / pressed.layout.area.width;
        std::vector<ViewId> hits;
        for (int x = 0; x < static_cast<int>(frame.width * zoom); x += 2) {
            // The middle of the row of tabs, which is below the title.
            const OverviewHit hit =
                comp.overviewHitAt(picture.x + (frame.x - pressed.layout.area.x) * zoom + x,
                                   picture.y + (frame.y - pressed.layout.area.y) * zoom + 2 + 36 + 13);
            if (hit.tab.isValid() && !std::ranges::contains(hits, hit.tab)) {
                hits.push_back(hit.tab);
            }
        }
        QCOMPARE(hits.size(), std::size_t{2});
        QVERIFY(std::ranges::contains(hits, front) && std::ranges::contains(hits, behind));
        tabs.sort();
        QStringList wanted{titleOf(front), titleOf(behind) + QStringLiteral("Needs attention")};
        wanted.sort();
        QCOMPARE(tabs, wanted);

        // Tab goes to the controls, which speak for themselves. The way back tells the window again.
        tap(KEY_TAB);
        QCOMPARE(spoken.size(), 1);
        comp.setOverviewControlsFocus({});
        frames(1);
        QCOMPARE(spoken.size(), 2);
        QCOMPARE(spoken.back(), titleOf(front) + QStringLiteral(", needs attention"));

        tap(KEY_PAGEDOWN);
        QCOMPARE(spoken.size(), 3);
        QCOMPARE(spoken.back(), QStringLiteral("Mail, 2 of 2, no windows"));
        // The selection stays on its output until the next key, and Enter opens it from there.
        comp.injectPointerMotionAbsolute(now, 1900.0, 300.0);
        frames(2);
        QCOMPARE(spoken.size(), 3);
        tap(KEY_ENTER);
        QVERIFY(!comp.isWorkspaceOverview());
        QVERIFY(comp.isOverviewAnimating());
        frames(60);
        QVERIFY(!view->model(first));
        QCOMPARE(spoken.size(), 3);

        // Escape goes back to the workspace of the start without a word. The overview speaks when it opens again on its
        // way.
        comp.injectPointerMotionAbsolute(now, 600.0, 300.0);
        comp.setWorkspaceOverview(true);
        frames(60);
        QCOMPARE(spoken.size(), 4);
        QCOMPARE(spoken.back(), QStringLiteral("Mail, 2 of 2, no windows"));
        tap(KEY_PAGEUP);
        QCOMPARE(spoken.size(), 5);
        tap(KEY_ESC);
        QVERIFY(comp.isOverviewAnimating());
        QCOMPARE(spoken.size(), 5);
        comp.setWorkspaceOverview(true);
        frames(1);
        QCOMPARE(spoken.size(), 6);
        QCOMPARE(spoken.back(), QStringLiteral("Mail, 2 of 2, no windows"));

        // A key brings the selection to the output below the pointer, and only this output speaks.
        frames(60);
        comp.injectPointerMotionAbsolute(now, 1900.0, 300.0);
        frames(1);
        QCOMPARE(spoken.size(), 6);
        tap(KEY_LEFT);
        QCOMPARE(spoken.size(), 7);
        QCOMPARE(spoken.back(), placeOn(second) + QStringLiteral(", no windows"));
        // The new name comes when the field closes.
        tap(KEY_F2);
        QCOMPARE(spoken.size(), 7);
        QVERIFY(view->model(second)->finishRename(QStringLiteral("Notes")));
        frames(2);
        QCOMPARE(spoken.size(), 8);
        QVERIFY(spoken.back().startsWith(QStringLiteral("Notes, ")));
        comp.setWorkspaceOverview(false);
        frames(60);
        QCOMPARE(spoken.size(), 8);

        // A swipe can rest after its first step. The labels come in the next frame also then.
        QCOMPARE(parts(), 0);
        comp.injectPointerSwipeBegin(now, 4);
        comp.injectPointerSwipeUpdate(now, 0.0, -60.0);
        QVERIFY(comp.isOverviewInteractiveZoom());
        frames(1);
        QVERIFY(view->model(first)->progress() > 0.0);
        QCOMPARE(parts(), 2);
        QVERIFY(renderNextFrame(gpu, renderer, comp, now) > 0);
        QCOMPARE(parts(), 4);
        comp.injectPointerSwipeEnd(now, true);
        frames(60);
        QVERIFY(!view->model(first));

        // The name field is above the labels, so they come before it, also in the first frame.
        comp.setWorkspaceOverview(true);
        wait();
        comp.injectKey(now, KEY_F2, true);
        comp.injectKey(now, KEY_F2, false);
        frames(1);
        QVERIFY(view->model(second)->renamed() >= 0);
        QCOMPARE(parts(), 4);
        comp.setWorkspaceOverview(false);
        frames(60);

        // The controls went away below the pointer. With focus that follows the mouse, the window keeps the focus,
        // because the pointer did not move.
        QVERIFY(comp.activateWorkspace(comp.views().hot(front)->workspace));
        comp.focusView(front);
        const FocusConfig oldFocus = comp.input().focusConfig();
        FocusConfig follow = oldFocus;
        follow.policy = FocusPolicy::FollowMouse;
        follow.focusFollowsMouseDelayMs = 0;
        comp.input().setFocusConfig(follow);
        comp.setWorkspaceOverview(true);
        frames(60);
        const RectI controls = view->controlsGeometry(first);
        comp.injectPointerMotionAbsolute(now, controls.x + controls.width / 2, controls.y + controls.height / 2);
        frames(1);
        comp.setWorkspaceOverview(false);
        frames(60);
        QVERIFY(!view->model(first));
        QCOMPARE(comp.activeView(), front);
        comp.input().setFocusConfig(oldFocus);

        // With reduced motion, the first frame is the last one: it has all parts, and each at its place.
        // The controls come below the pointer, and they hear of it although it does not move.
        struct EnterFilter : QObject
        {
            int entered = 0;
            bool eventFilter(QObject* object, QEvent* event) override
            {
                entered += event->type() == QEvent::Enter && qobject_cast<QQuickWindow*>(object);
                return false;
            }
        } enters;
        qApp->installEventFilter(&enters);
        comp.setReducedMotion(true);
        comp.setWorkspaceOverview(true);
        frames(1);
        QCOMPARE(parts(), 4);
        QCOMPARE(enters.entered, 1);
        const QRectF firstPicture = view->model(first)->picture();
        const RectI place = view->controlsGeometry(first);
        frames(3);
        QCOMPARE(view->model(first)->picture(), firstPicture);
        QCOMPARE(view->controlsGeometry(first), place);
        comp.setWorkspaceOverview(false);
        frames(2);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    void testOverviewShowsATagAgain_data()
    {
        QTest::addColumn<QByteArray>("font");
        QTest::addColumn<char>("letterOfTags");
        QTest::newRow("wide letters") << QByteArray() << 'm';
        QTest::newRow("narrow letters") << QByteArray() << 'i';
        QTest::newRow("a font with other widths") << QByteArray("JetBrains Mono") << 'i';
    }

    /// A tag that has no room at a larger text size shows again at the old one.
    void testOverviewShowsATagAgain()
    {
        QFETCH(const QByteArray, font);
        QFETCH(const char, letterOfTags);
        QTest::failOnWarning(QRegularExpression(QStringLiteral("qrc:/phosphor/overview/")));
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 1280;
        outSpec.height = 720;
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c");
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        QVERIFY(controller.runtime()->settingsService()->setSetting(QStringLiteral("animationsEnabled"), false));
        auto stopController = qScopeGuard([&]() {
            controller.stop();
        });

        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF334455u, "bg-app"));
        const ViewId window = comp.views().ids().front();
        std::uint32_t now = 16;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderNextFrame(gpu, renderer, comp, now);
                QCoreApplication::processEvents();
                now += 16;
            }
        };
        comp.setInterfaceFont(font.toStdString());
        comp.setWorkspaceOverview(true);
        frames(5);
        OverviewModel* const model = controller.overviewView()->model(comp.outputs().ids().front());
        QVERIFY(model != nullptr);
        // The tags fill the row up to about one letter. A tag that the compositor knows stays, so each one counts.
        constexpr int kTags = 9;
        qreal room = 1280.0 - 2 * 24.0 + 6.0;
        int tags = 0;
        const auto text = [letterOfTags](int letters) {
            return std::string(static_cast<std::size_t>(letters), letterOfTags);
        };
        // Shows one more tag and returns the width of its chip, or 0 when it does not show.
        const auto widthOfNew = [&](const std::string& tag) {
            qreal width = 0.0;
            if (comp.addViewTag(window, tag)) {
                frames(5);
                const QVariantList chips = model->chips();
                for (const QVariant& chip : chips) {
                    if (chips.size() == tags + 1
                        && chip.toMap().value(QStringLiteral("text")).toString().toStdString() == tag) {
                        width = chip.toMap().value(QStringLiteral("width")).toReal();
                    }
                }
            }
            ++tags;
            room -= width + 6.0;
            return width;
        };
        // The width of a chip is a whole number, so a few letters tell the width of one letter badly. The first and the
        // third tag have many letters between them. They give a width that is not less than the real one, with each
        // font.
        constexpr int kFew = 4;
        const qreal few = widthOfNew("b" + text(kFew));
        const qreal more = widthOfNew("b" + text(2 * kFew));
        QVERIFY(few > 0.0 && more > few);
        const int many = 2 * kFew + std::max(1, static_cast<int>((140.0 - more) / ((more - few + 1.0) / kFew)));
        const qreal letter = (widthOfNew("b" + text(many)) - few + 1.0) / (many - kFew);
        QVERIFY(letter > 1.0);
        while (tags < kTags) {
            // The last tag has the letters of the measured ones in another order, so its width is known best.
            const qreal width = room / (kTags - tags) - 6.0;
            const std::string letters = text(kFew + static_cast<int>(std::floor((width - 1.0 - few) / letter)));
            const std::string tag = tags == kTags - 1 ? letters + "b" : static_cast<char>('b' + tags) + letters;
            QVERIFY2(widthOfNew(tag) > 0.0, tag.c_str());
        }

        comp.setInterfaceTextScale(1.15f);
        frames(5);
        QVERIFY(model->chips().size() < kTags);
        comp.setInterfaceTextScale(1.0f);
        frames(5);
        QCOMPARE(model->chips().size(), kTags);
    }

    /// The overview shows the names of the user, the chips and the controls, and they work with the pointer and
    /// the keyboard.
    void testOverviewLabelsChipsModeAndRename()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("qrc:/phosphor/overview/")));
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 1280;
        outSpec.height = 720;
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c");
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        QVERIFY(controller.runtime()->settingsService()->setSetting(QStringLiteral("animationsEnabled"), false));
        auto stopController = qScopeGuard([&]() {
            controller.stop();
        });

        const OutputId output = comp.outputs().ids().front();
        const WorkspaceId first = comp.activeWorkspace();
        const WorkspaceId second = comp.createWorkspace("Mail");
        QVERIFY(second.isValid());
        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF334455u, "bg-app"));
        QVERIFY(comp.addViewTag(comp.views().ids().front(), "web"));
        // Where the placement is on, a window in no zone is a card.
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Off));

        std::uint32_t now = 16;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderNextFrame(gpu, renderer, comp, now);
                QCoreApplication::processEvents();
                now += 16;
            }
        };
        OverviewView* const view = controller.overviewView();
        QVERIFY(view != nullptr);
        frames(1);
        QVERIFY2(!view->model(output), "nothing shows while the overview is closed");

        comp.setWorkspaceOverview(true);
        frames(3);
        OverviewModel* const model = view->model(output);
        QVERIFY(model != nullptr);
        QCOMPARE(model->progress(), 1.0);
        // The icons of windows in no zone are in one row inside a small workspace, and a number tells of the others.
        const auto looseRow = [view](QSize size, qsizetype count) {
            QQmlComponent component(&view->engine(),
                                    QUrl(QStringLiteral("qrc:/phosphor/overview/OverviewWorkspace.qml")));
            QStringList icons;
            icons.resize(count);
            const QVariantMap shown{{QStringLiteral("name"), QString()},
                                    {QStringLiteral("urgent"), false},
                                    {QStringLiteral("windows"), QVariantList()},
                                    {QStringLiteral("looseIcons"), icons}};
            const std::unique_ptr<QObject> object(
                component.createWithInitialProperties({{QStringLiteral("workspace"), shown},
                                                       {QStringLiteral("number"), 1},
                                                       {QStringLiteral("width"), size.width()},
                                                       {QStringLiteral("height"), size.height()}}));
            auto* const card = qobject_cast<QQuickItem*>(object.get());
            auto* const row = card ? card->findChild<QQuickItem*>(QStringLiteral("looseIcons")) : nullptr;
            const auto* const more = row ? row->findChild<QQuickItem*>(QStringLiteral("moreIcons")) : nullptr;
            if (!more) {
                return component.errorString();
            }
            row->ensurePolished();
            const auto children = row->childItems();
            const auto icon = std::ranges::count(children, QStringLiteral("looseIcon"), &QObject::objectName);
            const bool isInside = !row->isVisible() || (row->x() >= 6 && row->x() + row->width() <= size.width() - 6);
            return QStringLiteral("%1 icons%2%3")
                .arg(icon)
                .arg(more->isVisible() ? QStringLiteral(", ") + more->property("text").toString() : QString(),
                     isInside ? QString() : QStringLiteral(", not inside"));
        };
        const QSize beside(221, 137);
        const QSize below(125, 220); // on an upright output
        QCOMPARE(looseRow(beside, 0), QStringLiteral("0 icons"));
        QCOMPARE(looseRow(beside, 6), QStringLiteral("6 icons"));
        QCOMPARE(looseRow(beside, 7), QStringLiteral("7 icons"));
        QCOMPARE(looseRow(beside, 8), QStringLiteral("6 icons, +2"));
        QCOMPARE(looseRow(below, 4), QStringLiteral("4 icons"));
        QCOMPARE(looseRow(below, 6), QStringLiteral("3 icons, +3"));

        // The large workspace shows the title of its window, and each small one has its windows.
        QCOMPARE(model->selected(), 0);
        QCOMPARE(model->windows().size(), 1);
        const QVariantMap window = model->windows().front().toMap();
        QVERIFY(window.value(QStringLiteral("selected")).toBool());
        QCOMPARE(window.value(QStringLiteral("header")).toList().size(), 1);
        // The ground of a title and of its tabs leaves the edge free, which is 2 px below the pointer.
        const auto groundOf = [view, &window](bool isHovered) {
            QVariantMap shown = window;
            shown.insert(QStringLiteral("selected"), false);
            shown.insert(QStringLiteral("edge"), isHovered ? 2.0 : 1.0);
            shown.insert(QStringLiteral("tabs"),
                         QVariantList{QVariantMap{{QStringLiteral("title"), QStringLiteral("a")},
                                                  {QStringLiteral("spokenTitle"), QStringLiteral("a")},
                                                  {QStringLiteral("current"), true},
                                                  {QStringLiteral("urgent"), false}}});
            QQmlComponent component(&view->engine(), QUrl(QStringLiteral("qrc:/phosphor/overview/OverviewTitle.qml")));
            const std::unique_ptr<QObject> object(component.createWithInitialProperties(
                {{QStringLiteral("window"), shown}, {QStringLiteral("index"), 0}}));
            const auto* const title = qobject_cast<QQuickItem*>(object.get());
            QList<QRectF> places;
            // A delegate is a visual child, and not a child object.
            for (const QString& name : {QStringLiteral("titleGround"), QStringLiteral("tabsGround")}) {
                QList<QQuickItem*> left = title ? title->childItems() : QList<QQuickItem*>();
                while (!left.isEmpty()) {
                    const QQuickItem* const item = left.takeFirst();
                    left.append(item->childItems());
                    if (item->objectName() == name) {
                        const QRectF at = item->mapRectToItem(title, item->boundingRect());
                        places.append(QRectF(at.x(), at.y(), title->width() - at.right(), at.bottom()));
                    }
                }
            }
            return places;
        };
        QCOMPARE(groundOf(false), (QList<QRectF>{QRectF(1, 1, 1, 37), QRectF(1, 37, 1, 63)}));
        QCOMPARE(groundOf(true), (QList<QRectF>{QRectF(2, 2, 2, 37), QRectF(2, 37, 2, 63)}));
        QCOMPARE(model->workspaces().size(), 2);
        const auto workspace = [model](int index) {
            return model->workspaces().at(index).toMap();
        };
        QCOMPARE(workspace(0).value(QStringLiteral("windows")).toList().size(), 1);
        QVERIFY(workspace(0).value(QStringLiteral("name")).toString().isEmpty());
        QCOMPARE(workspace(1).value(QStringLiteral("windows")).toList().size(), 0);
        QCOMPARE(workspace(1).value(QStringLiteral("name")).toString(), QStringLiteral("Mail"));
        QCOMPARE(model->chips().size(), 1);
        QCOMPARE(model->chips().front().toMap().value(QStringLiteral("text")).toString(), QStringLiteral("web"));

        // A small card without a workspace has an entry with the same parts, so it reads no missing value.
        QVariantMap noWorkspace;
        const auto windowsNow = QGuiApplication::allWindows();
        for (QWindow* const shown : windowsNow) {
            auto* const quick = qobject_cast<QQuickWindow*>(shown);
            QList<QQuickItem*> items;
            if (quick) {
                items.append(quick->contentItem());
            }
            while (!items.isEmpty()) {
                const QQuickItem* const item = items.takeFirst();
                items.append(item->childItems());
                if (const QVariant entry = item->property("_noWorkspace"); entry.isValid()) {
                    noWorkspace = entry.toMap();
                }
            }
        }
        QCOMPARE(noWorkspace.keys(), workspace(0).keys());
        // A workspace can go away while the overview is open.
        const WorkspaceId third = comp.createWorkspace("Third");
        QVERIFY(third.isValid());
        frames(2);
        QCOMPARE(model->workspaces().size(), 3);
        QVERIFY(comp.removeWorkspace(third));
        frames(2);
        QCOMPARE(model->workspaces().size(), 2);

        // The control has four equal choices only by their text, so the test asks the items for their places.
        const auto placeOf = [&](const QString& text) -> std::optional<QPointF> {
            QQuickItem* found = nullptr;
            const RectI controls = view->controlsGeometry(output);
            const auto windows = QGuiApplication::allWindows();
            for (QWindow* const window : windows) {
                auto* const quick = qobject_cast<QQuickWindow*>(window);
                // The message of the last layout change can still show, and it has the name of the mode too.
                const bool hasControls =
                    quick && std::ranges::any_of(quick->contentItem()->childItems(), [](const QQuickItem* item) {
                        return QByteArray(item->metaObject()->className()).startsWith("OverviewControls");
                    });
                if (!hasControls || !quick->isVisible()) {
                    continue;
                }
                // A delegate is a visual child of its row, and not a child object.
                QList<QQuickItem*> items{quick->contentItem()};
                while (!items.isEmpty()) {
                    QQuickItem* const item = items.takeLast();
                    if (item->property("text").toString() == text && item->isVisible()) {
                        found = item;
                    }
                    items.append(item->childItems());
                }
            }
            if (!found) {
                return std::nullopt;
            }
            return found->mapToScene(QPointF(found->width() / 2, found->height() / 2))
                + QPointF(controls.x, controls.y);
        };
        const auto pressText = [&](const QString& text) {
            const std::optional<QPointF> place = placeOf(text);
            if (!place) {
                return false;
            }
            comp.injectPointerMotionAbsolute(now, place->x(), place->y());
            comp.injectPointerButton(now, BTN_LEFT, true);
            comp.injectPointerButton(now + 1, BTN_LEFT, false);
            frames(2);
            return true;
        };
        QVERIFY(pressText(QStringLiteral("Scrolling")));
        QCOMPARE(comp.workspaceLayoutMode(first), WorkspaceLayoutMode::Scroll);
        QCOMPARE(model->mode(), QStringLiteral("scrolling"));
        QVERIFY2(comp.isWorkspaceOverview(), "a press on a control keeps the overview open");
        QVERIFY(pressText(QStringLiteral("Off")));
        QCOMPARE(comp.workspaceLayoutMode(first), WorkspaceLayoutMode::Off);
        QCOMPARE(controller.runningLayoutMode(first), WorkspaceLayoutMode::Default);
        QCOMPARE(model->mode(), QStringLiteral("off"));
        const std::optional<QPointF> placeBefore = placeOf(QStringLiteral("Snapping"));
        QVERIFY(placeBefore);
        QVERIFY(model->refusal().isEmpty());
        QVERIFY(pressText(QStringLiteral("Autotile")));
        QCOMPARE(controller.runningLayoutMode(first), WorkspaceLayoutMode::Autotile);
        QCOMPARE(model->mode(), QStringLiteral("autotile"));

        QVERIFY(model->refusal().isEmpty());

        // A message tells why a mode does not run. It moves no control, and its button removes it.
        const auto setScrollingOff = [&](bool off) {
            const QStringList screens = off ? QStringList{controller.screenIdForOutput(output)} : QStringList{};
            return controller.runtime()->settings()->setDisabledMonitors(PhosphorZones::AssignmentEntry::Scrolling,
                                                                         screens);
        };
        const QString reason = QStringLiteral("Scrolling is off for this screen");
        QVERIFY(setScrollingOff(true));
        QVERIFY(pressText(QStringLiteral("Scrolling")));
        QCOMPARE(model->mode(), QStringLiteral("autotile"));
        QCOMPARE(model->refusal(), reason);
        QCOMPARE(placeOf(QStringLiteral("Snapping")), placeBefore);
        QVERIFY(pressText(reason));
        QCOMPARE(model->refusal(), reason);
        QVERIFY2(comp.isWorkspaceOverview(), "a press on the message keeps the overview open");
        QVERIFY(pressText(QStringLiteral("Dismiss")));
        QVERIFY(model->refusal().isEmpty());
        QVERIFY(comp.isWorkspaceOverview());
        QCOMPARE(placeOf(QStringLiteral("Snapping")), placeBefore);

        // Tab gives the keyboard to the controls. An arrow key changes the mode there, and a key that no control uses
        // is for the overview.
        const auto tap = [&](std::uint32_t code) {
            comp.injectKey(now, code, true);
            comp.injectKey(now + 1, code, false);
            frames(3);
        };
        const auto tapBack = [&] {
            comp.injectKey(now, KEY_LEFTSHIFT, true);
            tap(KEY_TAB);
            comp.injectKey(now, KEY_LEFTSHIFT, false);
        };
        // The controls that show the ring of the keyboard.
        const auto ringItems = [] {
            QList<QQuickItem*> found;
            const auto allWindows = QGuiApplication::allWindows();
            for (QWindow* const window : allWindows) {
                auto* const quick = qobject_cast<QQuickWindow*>(window);
                QList<QQuickItem*> items;
                if (quick && quick->isVisible()) {
                    items.append(quick->contentItem());
                }
                while (!items.isEmpty()) {
                    QQuickItem* const item = items.takeLast();
                    if (item->property("visualFocus").toBool()) {
                        found.append(item);
                    }
                    items.append(item->childItems());
                }
            }
            return found;
        };
        const auto focusRings = [&] {
            return ringItems().size();
        };
        QCOMPARE(focusRings(), 0);
        tap(KEY_TAB);
        QVERIFY(model->hasControlsFocus());
        QCOMPARE(focusRings(), 1);
        tap(KEY_LEFT);
        QCOMPARE(model->mode(), QStringLiteral("snapping"));
        tap(KEY_RIGHT);
        QCOMPARE(model->mode(), QStringLiteral("autotile"));
        tap(KEY_PAGEDOWN);
        QCOMPARE(model->selected(), 1);
        tap(KEY_PAGEUP);
        QCOMPARE(model->selected(), 0);
        // The message comes before the mode in the order of Tab. When it goes with its workspace, the mode has the
        // focus.
        QVERIFY(setScrollingOff(true));
        model->pickMode(QStringLiteral("scrolling"));
        frames(2);
        QCOMPARE(model->refusal(), reason);
        tapBack();
        QVERIFY(model->hasControlsFocus());
        tap(KEY_PAGEDOWN);
        QCOMPARE(model->selected(), 1);
        QVERIFY(model->refusal().isEmpty());
        QVERIFY(model->hasControlsFocus());
        QCOMPARE(focusRings(), 1);
        QVERIFY(setScrollingOff(false));
        tap(KEY_PAGEUP);
        QCOMPARE(model->selected(), 0);
        // The mode and two actions, and then the windows again.
        tap(KEY_TAB);
        tap(KEY_TAB);
        QVERIFY(model->hasControlsFocus());
        tap(KEY_TAB);
        QVERIFY(!model->hasControlsFocus());
        QVERIFY(model->hasCursor());
        QCOMPARE(focusRings(), 0);

        // Shift+Tab comes to the last control. It shows its ring also when a press gave it the focus before.
        tapBack();
        QVERIFY(model->hasControlsFocus());
        QCOMPARE(focusRings(), 1);
        QQuickItem* const last = ringItems().front();
        tap(KEY_TAB);
        QVERIFY(!model->hasControlsFocus());
        last->forceActiveFocus(Qt::MouseFocusReason);
        QCOMPARE(focusRings(), 0);
        tapBack();
        QCOMPARE(ringItems(), QList<QQuickItem*>{last});
        // A shortcut with a digit or F2 is not for the overview.
        QVERIFY(!model->passKey(Qt::Key_1, Qt::ControlModifier));
        QVERIFY(!model->passKey(Qt::Key_F2, Qt::ControlModifier));
        QCOMPARE(model->renamed(), -1);
        QVERIFY(comp.isWorkspaceOverview());
        tap(KEY_TAB);
        QVERIFY(!model->hasControlsFocus());

        // On a split output, "Off" acts on one part, and the control shows the mode of that part.
        const QString screen = controller.screenIdForOutput(comp.primaryOutput());
        PhosphorScreens::VirtualScreenConfig split{screen, {}};
        for (int i = 0; i < 2; ++i) {
            split.screens.append({PhosphorIdentity::VirtualScreenId::make(screen, i), screen, QString::number(i),
                                  QRectF(i * 0.5, 0, 0.5, 1), i});
        }
        auto* const screens = controller.runtime()->screenManager();
        QVERIFY(screens->setVirtualScreenConfig(screen, split));
        frames(2);
        const QString part = controller.partInUse(first, comp.primaryOutput());
        QVERIFY(!part.isEmpty());
        QVERIFY(QStringList({split.screens[0].id, split.screens[1].id}).contains(model->part()));
        QCOMPARE(model->part(), part);
        QVERIFY(pressText(QStringLiteral("Off")));
        QCOMPARE(comp.workspaceLayoutMode(first), WorkspaceLayoutMode::Autotile);
        for (const auto& def : std::as_const(split.screens)) {
            QCOMPARE(controller.isPartOff(first, def.id), def.id == part);
        }
        QVERIFY(screens->setVirtualScreenConfig(screen, PhosphorScreens::VirtualScreenConfig{screen, {}}));
        frames(2);
        QCOMPARE(model->mode(), QStringLiteral("autotile"));

        // F2 gives the selected workspace a name.
        const auto type = [&](std::uint32_t code) {
            comp.injectKey(now, code, true);
            comp.injectKey(now + 1, code, false);
        };
        type(KEY_F2);
        frames(3);
        QVERIFY(controller.overlayManager()->hasExclusiveKeyboardOverlay());
        type(KEY_W);
        type(KEY_E);
        type(KEY_B);
        type(KEY_ENTER);
        frames(2);
        QCOMPARE(QString::fromStdString(comp.workspaces().cold(first)->name), QStringLiteral("web"));
        QVERIFY(!controller.overlayManager()->hasExclusiveKeyboardOverlay());
        QVERIFY(comp.isWorkspaceOverview());
        QCOMPARE(workspace(0).value(QStringLiteral("name")).toString(), QStringLiteral("web"));

        // The Menu key opens the menu of the selected window. Escape closes only the menu.
        const auto openMenu = [&] {
            type(KEY_COMPOSE);
            frames(3);
        };
        const ViewId menuView = comp.overviewSections(output).selectedView;
        QVERIFY(menuView.isValid());
        openMenu();
        QVERIFY(controller.overlayManager()->hasExclusiveKeyboardOverlay());
        QVERIFY(!model->hasCursor());
        QVariantMap menu = model->menu();
        QCOMPARE(menu.value(QStringLiteral("title")).toString(), QStringLiteral("bg-app"));
        QCOMPARE(menu.value(QStringLiteral("workspaces")).toStringList().first(), QStringLiteral("web"));
        QCOMPARE(menu.value(QStringLiteral("workspace")).toInt(), 0);
        QVERIFY(menu.value(QStringLiteral("zones")).toList().isEmpty());
        // A new title keeps the rows, because the user can hold one of them.
        const auto rowOf = [&](const QString& text) {
            QPointer<QQuickItem> found;
            for (QList<QQuickItem*> items{controller.overlayManager()->exclusiveKeyboardWindow()->contentItem()};
                 !items.isEmpty();) {
                QQuickItem* const item = items.takeFirst();
                items.append(item->childItems());
                if (item->property("text").toString() == text) {
                    found = item;
                }
            }
            return found;
        };
        const QPointer<QQuickItem> row = rowOf(QStringLiteral("Open"));
        QVERIFY(row);
        comp.views().cold(menuView)->title = "Another title";
        frames(2);
        QCOMPARE(model->menu().value(QStringLiteral("title")).toString(), QStringLiteral("Another title"));
        QCOMPARE(rowOf(QStringLiteral("Open")), row);
        comp.views().cold(menuView)->title.clear();
        // A window that gets the focus does not hear of the key that the menu used.
        comp.injectKey(now, KEY_ESC, true);
        QVERIFY(comp.isKeyOverviewConsumed(KEY_ESC));
        comp.injectKey(now, KEY_ESC, false);
        QVERIFY(!comp.isKeyOverviewConsumed(KEY_ESC));
        frames(2);
        QVERIFY(model->menu().isEmpty());
        QVERIFY(!controller.overlayManager()->hasExclusiveKeyboardOverlay());
        QVERIFY(comp.isWorkspaceOverview());
        // The second entry has the workspaces, and the window goes to the second one. The overview stays.
        openMenu();
        type(KEY_DOWN);
        type(KEY_DOWN);
        type(KEY_RIGHT);
        type(KEY_DOWN);
        type(KEY_ENTER);
        frames(2);
        QCOMPARE(comp.views().hot(menuView)->workspace, second);
        QVERIFY(model->menu().isEmpty());
        QVERIFY(comp.isWorkspaceOverview());
        QVERIFY(comp.moveViewToWorkspace(menuView, first));
        comp.selectOverviewWorkspace(first);
        frames(2);
        // A press beside the menu only closes it, and the overview has the input again at once.
        openMenu();
        comp.injectPointerMotionAbsolute(now, 3, 3);
        comp.injectPointerButton(now, BTN_LEFT, true);
        comp.injectPointerButton(now + 1, BTN_LEFT, false);
        frames(1);
        QVERIFY(model->menu().isEmpty());
        QVERIFY(comp.isWorkspaceOverview());
        QVERIFY(!controller.overlayManager()->hasExclusiveKeyboardOverlay());
        // The menu goes away with its window.
        openMenu();
        QVERIFY(!model->menu().isEmpty());
        QVERIFY(comp.setViewMinimized(menuView, true));
        frames(2);
        QVERIFY(!comp.workspaceStream().overviewMenuView.isValid());
        QVERIFY(comp.setViewMinimized(menuView, false));
        frames(2);

        // A name that is too long keeps the field and the old name.
        type(KEY_F2);
        frames(3);
        QVERIFY(!model->finishRename(QString(200, QLatin1Char('x'))));
        for (int i = 0; i < 140; ++i) {
            type(KEY_X);
        }
        type(KEY_ENTER);
        frames(2);
        QVERIFY(controller.overlayManager()->hasExclusiveKeyboardOverlay());
        // The window shows the full focus ring of the field with the error.
        QQuickWindow* const nameWindow = controller.overlayManager()->exclusiveKeyboardWindow();
        const QRectF nameBounds(QPointF(0, 0), QSizeF(nameWindow->size()));
        int rings = 0;
        for (QList<QQuickItem*> items{nameWindow->contentItem()}; !items.isEmpty();) {
            QQuickItem* const item = items.takeFirst();
            items.append(item->childItems());
            if (item->isVisible() && QByteArray(item->metaObject()->className()).startsWith("FocusRing")) {
                ++rings;
                QVERIFY(nameBounds.contains(item->mapRectToScene(QRectF(0, 0, item->width(), item->height()))));
            }
        }
        QCOMPARE(rings, 1);
        QCOMPARE(QString::fromStdString(comp.workspaces().cold(first)->name), QStringLiteral("web"));
        model->cancelRename();
        frames(2);

        // The settings turn the placement of the workspace off. A press on the mode that it has turns it on again, and
        // a start or a new output does not.
        auto* const settings = controller.runtime()->settings();
        using Mode = PhosphorZones::AssignmentEntry::Mode;
        const QString entry = controller.screenIdForOutput(output) + QStringLiteral("/1");
        const QString connector = QStringLiteral("HEADLESS-1/1");
        settings->setDisabledDesktops(Mode::Autotile, {entry, connector});
        frames(2);
        // The engine snaps where the settings turn off only the tiling.
        QCOMPARE(model->mode(), QStringLiteral("snapping"));
        settings->setDisabledDesktops(Mode::Snapping, {entry, connector});
        QVERIFY(comp.addOutput(OutputSpec{.name = "HEADLESS-2", .width = 640, .height = 480, .x = 4000}).isValid());
        frames(2);
        QVERIFY(settings->disabledDesktops(Mode::Autotile).contains(entry));
        QCOMPARE(model->mode(), QStringLiteral("off"));
        // A stored mode that comes back is no choice either.
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Scroll, {}, /*chosen=*/false));
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Autotile, {}, /*chosen=*/false));
        QVERIFY(settings->disabledDesktops(Mode::Autotile).contains(entry));
        model->pickMode(QStringLiteral("tiling"));
        frames(2);
        QVERIFY(!settings->disabledDesktops(Mode::Autotile).contains(entry));
        QVERIFY(!settings->disabledDesktops(Mode::Autotile).contains(connector));
        QVERIFY(!settings->disabledDesktops(Mode::Snapping).contains(entry));
        QCOMPARE(model->mode(), QStringLiteral("autotile"));

        // An action has no target on an output with no window.
        QVERIFY(controller.runPlacementAction(QStringLiteral("retile"), output));
        QVERIFY(!controller.runPlacementAction(QStringLiteral("retile"), comp.outputByName("HEADLESS-2")));
        QVERIFY(comp.removeOutput(comp.outputByName("HEADLESS-2")));
        frames(2);

        // An engine that the settings turn off is no choice.
        const auto enabledModeIds = [](const QVariantList& entries) {
            QStringList ids;
            for (const QVariant& entry : entries) {
                const QVariantMap map = entry.toMap();
                if (map.value(QStringLiteral("enabled")).toBool()) {
                    ids.append(map.value(QStringLiteral("id")).toString());
                }
            }
            return ids;
        };
        QCOMPARE(model->modes().size(), 3);
        QCOMPARE(enabledModeIds(model->modes()),
                 (QStringList{QStringLiteral("snapping"), QStringLiteral("autotile"), QStringLiteral("scrolling")}));
        controller.runtime()->settings()->setScrollingEnabled(false);
        frames(2);
        QVERIFY(!enabledModeIds(model->modes()).contains(QStringLiteral("scrolling")));
        QSignalSpy modeSpy(model, &OverviewModel::modeChanged);
        model->pickMode(QStringLiteral("scrolling"));
        QVERIFY2(modeSpy.count() > 0, "the control returns to the mode that runs");
        QVERIFY(model->mode() != QStringLiteral("scrolling"));
        controller.runtime()->settings()->setScrollingEnabled(true);
        frames(2);

        // Escape leaves the name as it is.
        type(KEY_F2);
        frames(3);
        type(KEY_X);
        type(KEY_ESC);
        frames(2);
        QCOMPARE(QString::fromStdString(comp.workspaces().cold(first)->name), QStringLiteral("web"));
        QVERIFY(comp.isWorkspaceOverview());

        // An empty zone shows only the parts that no window covers.
        auto* const layouts = controller.runtime()->layoutService();
        const QString columns = layouts->createLayout(QStringLiteral("TwoColumns"), QStringLiteral("columns"));
        layouts->setAssignmentEntry(controller.screenIdForOutput(output), 1, QString(), 0, columns, QString());
        layouts->applyAssignmentChanges();
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Snap));
        // The window is in no zone, so it is a card and not in the picture.
        const ViewId loose = comp.views().ids().front();
        frames(2);
        QCOMPARE(model->windows().size(), 0);
        QCOMPARE(model->cards().size(), 1);
        const QVariantMap card = model->cards().front().toMap();
        QCOMPARE(card.value(QStringLiteral("app")).toString(), QString::fromStdString(comp.views().cold(loose)->appId));
        QVERIFY(card.value(QStringLiteral("selected")).toBool());
        QVERIFY(!model->cardRow().isEmpty());
        QVERIFY(model->cardArrows().isEmpty());
        QCOMPARE(workspace(0).value(QStringLiteral("windows")).toList().size(), 0);
        // No window has a place, so the small workspace shows the icon of this one.
        QCOMPARE(workspace(0).value(QStringLiteral("looseIcons")).toStringList(),
                 QStringList{card.value(QStringLiteral("icon")).toString()});
        {
            // The icons keep their order when another window comes to the front. A minimized window has no icon.
            std::array<SimpleClient, 2> others;
            const std::array<const char*, 2> apps{"second-app", "third-app"};
            std::vector<ViewId> views{loose};
            for (std::size_t i = 0; i < others.size(); ++i) {
                QVERIFY(others[i].connect(comp.display().socketName()));
                pump(comp, {&client, &others[i]});
                QVERIFY(mapToplevel(comp, others[i], 320, 240, 0xFF556677u, apps[i]));
                views.push_back(comp.stackingOrder().back());
            }
            frames(2);
            const auto iconsNow = [&] {
                return workspace(0).value(QStringLiteral("looseIcons")).toStringList();
            };
            const QStringList icons = iconsNow();
            QCOMPARE(icons.size(), 3);
            QCOMPARE(icons.front(), card.value(QStringLiteral("icon")).toString());
            QCOMPARE(QSet<QString>(icons.cbegin(), icons.cend()).size(), 3);
            for (const ViewId front : views) {
                comp.raiseView(front);
                comp.focusView(front);
                frames(2);
                QCOMPARE(iconsNow(), icons);
            }
            QVERIFY(comp.setViewMinimized(views[1], true));
            frames(2);
            QCOMPARE(iconsNow(), (QStringList{icons[0], icons[2]}));
            QCOMPARE(model->cards().size(), 2);
            QVERIFY(comp.setViewMinimized(views[1], false));
            frames(2);
            QCOMPARE(iconsNow(), icons);
            for (SimpleClient& other : others) {
                other.disconnect();
            }
            pump(comp, {&client});
            comp.focusView(loose);
            frames(2);
            QCOMPARE(iconsNow().size(), 1);
        }
        const qsizetype zoneCount = model->zones().size();
        QVERIFY(zoneCount > 1);
        // The selected window goes to a zone, and the overview stays.
        model->fillZone(0);
        pump(comp, {&client});
        frames(2);
        QVERIFY(comp.isWorkspaceOverview());
        QVERIFY(model->cards().isEmpty());
        QCOMPARE(workspace(0).value(QStringLiteral("windows")).toList().size(), 1);
        QVERIFY(workspace(0).value(QStringLiteral("looseIcons")).toStringList().isEmpty());
        QCOMPARE(model->zones().size(), zoneCount);
        QVERIFY(model->zones().front().toMap().value(QStringLiteral("occupied")).toBool());
        // The menu marks the zone of the window, and puts the window in another one.
        const auto markedZones = [&] {
            QList<bool> marked;
            for (const QVariant& zone : model->menu().value(QStringLiteral("zones")).toList()) {
                marked.append(zone.toMap().value(QStringLiteral("current")).toBool());
            }
            return marked;
        };
        openMenu();
        QCOMPARE(markedZones(), (QList<bool>{true, false, false}));
        for (const QString& text :
             {QStringLiteral("Open"), QStringLiteral("Move to workspace"), QStringLiteral("Place in zone"),
              model->menu().value(QStringLiteral("title")).toString()}) {
            QVERIFY2(rowOf(text), qPrintable(text));
        }
        model->placeMenuWindow(1);
        pump(comp, {&client});
        frames(2);
        QCOMPARE(markedZones(), (QList<bool>{false, true, false}));
        model->placeMenuWindow(0);
        pump(comp, {&client});
        frames(2);
        QCOMPARE(markedZones(), (QList<bool>{true, false, false}));
        type(KEY_ESC);
        frames(2);
        // The layout can still wait for the client. When that wait ended, it would take the window to its zone.
        comp.layoutTransactions().removeView(comp, loose);
        QVERIFY(comp.setViewGeometry(loose, RectI{400, 150, 480, 360}));
        frames(2);
        const auto rectOf = [](const QVariant& entry) {
            const QVariantMap map = entry.toMap();
            return QRectF(map.value(QStringLiteral("x")).toReal(), map.value(QStringLiteral("y")).toReal(),
                          map.value(QStringLiteral("width")).toReal(), map.value(QStringLiteral("height")).toReal());
        };
        const auto area = [](const QRectF& rect) {
            return rect.width() * rect.height();
        };
        QCOMPARE(model->windows().size(), 1);
        const QRectF covering = rectOf(model->windows().front());
        QVERIFY(!model->zones().isEmpty());
        for (const QVariant& zone : model->zones()) {
            if (zone.toMap().value(QStringLiteral("occupied")).toBool()) {
                QVERIFY(zone.toMap().value(QStringLiteral("parts")).toList().isEmpty());
                continue;
            }
            const QRectF place = rectOf(zone);
            const QRectF covered = place.intersected(covering);
            QVERIFY(!covered.isEmpty());
            qreal shown = 0.0;
            for (const QVariant& zonePart : zone.toMap().value(QStringLiteral("parts")).toList()) {
                const QRectF rect = rectOf(zonePart).translated(place.topLeft());
                QVERIFY(!rect.intersects(covering));
                shown += area(rect);
            }
            QCOMPARE(shown, area(place) - area(covered));
        }

        // An action is for the window that the arrow keys selected, and not for the one that had the focus.
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Autotile));
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF554433u, "bg-second"));
        pump(comp, {&client});
        frames(3);
        // The clients of this test never draw a new size, so a layout change ends when its time is over. A window that
        // moves later would leave the pointer.
        const auto endLayoutChange = [&] {
            QElapsedTimer waited;
            waited.start();
            while (comp.layoutTransactions().hasActiveTransaction() && waited.elapsed() < 10000) {
                frames(1);
            }
            return !comp.layoutTransactions().hasActiveTransaction();
        };
        QVERIFY(endLayoutChange());
        QCOMPARE(model->windows().size(), 2);
        // The title leaves place for the edge, which is wide for the selected window and below the pointer.
        const auto quietEdgeNow = [&] {
            qreal edge = 0.0;
            const QVariantList windows = model->windows();
            for (const QVariant& entry : windows) {
                const QVariantMap shown = entry.toMap();
                const qreal width = shown.value(QStringLiteral("edge")).toDouble();
                if (!shown.value(QStringLiteral("selected")).toBool()) {
                    edge = width;
                } else if (width != 2.0) {
                    return -1.0;
                }
            }
            return edge;
        };
        const auto quietEdge = [&](QPointF pointer) {
            comp.injectPointerMotionAbsolute(now, pointer.x(), pointer.y());
            frames(1);
            return quietEdgeNow();
        };
        const QVariantList shownWindows = model->windows();
        const auto quietAt = std::ranges::find_if(shownWindows, [](const QVariant& entry) {
            return !entry.toMap().value(QStringLiteral("selected")).toBool();
        });
        QVERIFY(quietAt != shownWindows.end());
        // Pick a point inside an uncovered part of the unselected window so a cascaded selected window above it cannot
        // intercept the overview hit test.
        const QVariantList quietHeader = quietAt->toMap().value(QStringLiteral("header")).toList();
        QVERIFY(!quietHeader.isEmpty());
        const QPointF quietCenter =
            model->picture().topLeft() + rectOf(*quietAt).topLeft() + rectOf(quietHeader.front()).center();
        QCOMPARE(quietEdge(QPointF(3, 600)), 1.0);
        QCOMPARE(quietEdge(quietCenter), 2.0);
        // The menu covers the windows. When it closes or starts to fade out, the same frame marks the window again, and
        // the pointer does not have to move. It can also never have moved on the menu.
        const auto isMenuShown = [] {
            const auto shown = QGuiApplication::allWindows();
            return std::ranges::any_of(shown, [](QWindow* window) {
                const auto* const quick = qobject_cast<QQuickWindow*>(window);
                const auto parts =
                    quick && quick->isVisible() ? quick->contentItem()->childItems() : QList<QQuickItem*>();
                return !parts.isEmpty() && parts.front()->property("busy").isValid();
            });
        };
        for (const bool isReduced : {true, false}) {
            QVERIFY(view->motion()->setProperty("reduced", isReduced));
            for (const bool movesOnMenu : {true, false}) {
                openMenu();
                QVERIFY(!model->menu().isEmpty());
                QVERIFY(isMenuShown());
                if (movesOnMenu) {
                    comp.injectPointerMotionAbsolute(now, quietCenter.x() + 1, quietCenter.y());
                    frames(1);
                }
                QCOMPARE(quietEdgeNow(), 1.0);
                type(KEY_ESC);
                frames(1);
                QVERIFY(model->menu().isEmpty());
                QCOMPARE(quietEdgeNow(), 2.0);
                for (int i = 0; i < 40 && isMenuShown(); ++i) {
                    frames(1);
                }
                QVERIFY(!isMenuShown());
                QCOMPARE(quietEdgeNow(), 2.0);
            }
        }
        QVERIFY(view->motion()->setProperty("reduced", comp.isReducedMotion()));
        QCOMPARE(quietEdge(QPointF(3, 600)), 1.0);
        const ViewId focused = comp.overviewSections(output).selectedView;
        tap(KEY_LEFT);
        if (comp.overviewSections(output).selectedView == focused) {
            tap(KEY_RIGHT);
        }
        QCOMPARE(model->selected(), 0);
        const ViewId chosen = comp.overviewSections(output).selectedView;
        QVERIFY(chosen.isValid() && chosen != focused);
        model->runAction(QStringLiteral("promote"));
        QElapsedTimer sincePromote;
        sincePromote.start();
        // The checks of the selection below failed one time in a full run. This tells the state at each step of them.
        QStringList steps;
        const auto note = [&](const char* step) {
            const OverviewSections now = comp.overviewSections(output);
            const WorkspaceId shown =
                now.selected < now.workspaces.size() ? now.workspaces[now.selected] : WorkspaceId{};
            QString text = QStringLiteral("%1, %2 ms after the promote: selected %3, active %4, workspace %5 of %6")
                               .arg(QLatin1String(step))
                               .arg(sincePromote.elapsed())
                               .arg(now.selectedView.raw)
                               .arg(comp.activeView().raw)
                               .arg(now.selected + 1)
                               .arg(now.workspaces.size());
            text += QStringLiteral(", mode %1, running %2, overview %3, controls %4, layout waits %5, timed out %6")
                        .arg(static_cast<int>(comp.workspaceLayoutMode(shown)))
                        .arg(static_cast<int>(controller.runningLayoutMode(shown)))
                        .arg(comp.isWorkspaceOverview())
                        .arg(comp.workspaceStream().overviewControlsOutput.isValid())
                        .arg(comp.layoutTransactions().hasActiveTransaction())
                        .arg(comp.layoutTransactions().timedOutCount());
            for (const OverviewWindow& window : now.windows) {
                text += QStringLiteral(", window %1 at %2,%3 %4x%5")
                            .arg(window.view.raw)
                            .arg(window.frame.x)
                            .arg(window.frame.y)
                            .arg(window.frame.width)
                            .arg(window.frame.height);
            }
            steps.append(text);
        };
        const auto tellSteps = qScopeGuard([&] {
            if (QTest::currentTestFailed()) {
                note("at the failure");
                std::fprintf(stderr, "focused %llu, chosen %llu\n%s\n", static_cast<unsigned long long>(focused.raw),
                             static_cast<unsigned long long>(chosen.raw), qPrintable(steps.join(QLatin1Char('\n'))));
            }
        });
        note("promote");
        QCOMPARE(comp.activeView(), chosen);

        // "Open" goes to the window and closes the overview.
        QVERIFY(endLayoutChange());
        note("layout done");
        // The pointer is on a part that the window draws, and not on a row of the menu, which would take the selection.
        const ViewHot* const chosenHot = comp.views().hot(chosen);
        const RectI chosenAt = chosenHot->geometry;
        const auto& drawn = comp.surfaces().hot(chosenHot->surface)->committed;
        comp.injectPointerMotionAbsolute(now, chosenAt.x + std::min(chosenAt.width, drawn.surfaceWidth) - 4,
                                         chosenAt.y + std::min(chosenAt.height, drawn.surfaceHeight) - 4);
        openMenu();
        QVERIFY(!comp.input().pointerFocus().isValid());
        type(KEY_DOWN);
        type(KEY_ENTER);
        QVERIFY(!comp.isWorkspaceOverview());
        QCOMPARE(comp.activeView(), chosen);
        frames(2);
        // The menu went away below the pointer, so the window has the pointer now.
        QVERIFY(comp.input().pointerFocus().isValid());
        QVERIFY(!view->model(output));

        // A screen reader hears the workspace and the window that the keys select. These windows have no title, so it
        // hears their application ids.
        static QStringList spoken;
        spoken.clear();
        const auto oldHandler = QAccessible::installUpdateHandler([](QAccessibleEvent* event) {
            if (event->type() == QAccessible::Announcement) {
                spoken.append(static_cast<QAccessibleAnnouncementEvent*>(event)->message());
            }
        });
        const auto endHandler = qScopeGuard([oldHandler] {
            QAccessible::installUpdateHandler(oldHandler);
        });
        const auto idOf = [&comp](ViewId of) {
            return QString::fromStdString(comp.views().cold(of)->appId);
        };
        comp.views().hot(focused)->urgent = true;
        comp.setWorkspaceOverview(true);
        frames(3);
        OverviewModel* const spokenModel = view->model(output);
        QVERIFY(spokenModel);
        note("overview opened again");
        QCOMPARE(spoken, QStringList{QStringLiteral("web, 1 of 2, ") + idOf(chosen)});
        tap(KEY_LEFT);
        note("Left");
        if (comp.overviewSections(output).selectedView == chosen) {
            tap(KEY_RIGHT);
            note("Right");
        }
        QCOMPARE(comp.overviewSections(output).selectedView, focused);
        QCOMPARE(spoken.size(), 2);
        QCOMPARE(spoken.back(), idOf(focused) + QStringLiteral(", needs attention"));
        frames(2);
        QCOMPARE(spoken.size(), 2);

        // It hears the reason when a mode does not run.
        QVERIFY(setScrollingOff(true));
        spokenModel->pickMode(QStringLiteral("scrolling"));
        frames(2);
        QCOMPARE(spoken.size(), 3);
        QCOMPARE(spoken.back(), reason);
        QVERIFY(setScrollingOff(false));

        // The entries of the overview, each as its role, its name and its description.
        const auto entries = [] {
            std::vector<std::pair<QString, QAccessibleInterface*>> found;
            QList<QAccessibleInterface*> open;
            const auto windows = QGuiApplication::allWindows();
            for (QWindow* const window : windows) {
                if (window->isVisible() && qobject_cast<QQuickWindow*>(window)) {
                    open.append(QAccessible::queryAccessibleInterface(window));
                }
            }
            while (!open.isEmpty()) {
                QAccessibleInterface* const entry = open.takeLast();
                if (!entry) {
                    continue;
                }
                found.emplace_back(QStringLiteral("%1|").arg(entry->role()) + entry->text(QAccessible::Name)
                                       + QLatin1Char('|') + entry->text(QAccessible::Description),
                                   entry);
                for (int i = 0; i < entry->childCount(); ++i) {
                    open.append(entry->child(i));
                }
            }
            return found;
        };
        const auto entryOf = [&entries](QAccessible::Role role, const QString& name, const QString& description = {}) {
            QAccessibleInterface* result = nullptr;
            const QString wanted = QStringLiteral("%1|").arg(role) + name + QLatin1Char('|') + description;
            int count = 0;
            for (const auto& [text, entry] : entries()) {
                if (text == wanted) {
                    result = entry;
                    ++count;
                }
            }
            return count == 1 ? result : nullptr;
        };
        const auto dump = qScopeGuard([&entries] {
            if (QTest::currentTestFailed()) {
                for (const auto& entry : entries()) {
                    qInfo() << entry.first;
                }
            }
        });
        QVERIFY(entryOf(QAccessible::AlertMessage, reason));
        QVERIFY(entryOf(QAccessible::Grouping, QStringLiteral("web, 1 of 2")));
        QVERIFY(entryOf(QAccessible::List, QStringLiteral("Windows")));
        QVERIFY(entryOf(QAccessible::List, QStringLiteral("Workspaces")));
        QAccessibleInterface* const chosenEntry = entryOf(QAccessible::ListItem, idOf(chosen));
        QVERIFY(chosenEntry);
        QVERIFY(!chosenEntry->state().selected);
        QAccessibleInterface* const focusedEntry =
            entryOf(QAccessible::ListItem, idOf(focused), QStringLiteral("Needs attention"));
        QVERIFY(focusedEntry);
        QVERIFY(focusedEntry->state().selected);
        QVERIFY(
            entryOf(QAccessible::ListItem, QStringLiteral("web, 1 of 2"), QStringLiteral("A window needs attention")));
        QAccessibleInterface* const mail = entryOf(QAccessible::ListItem, QStringLiteral("Mail, 2 of 2"));
        QVERIFY(mail);
        QVERIFY(entryOf(QAccessible::Grouping, QStringLiteral("Overview")));
        QVERIFY(entryOf(QAccessible::StaticText, QStringLiteral("web")));
        // A picture, a text or a chip inside an entry is no entry of its own.
        for (const auto& [text, entry] : entries()) {
            const QAccessible::Role role = entry->role();
            QVERIFY2(role != QAccessible::Graphic, qPrintable(text));
            QVERIFY2(role != QAccessible::ListItem || entry->childCount() == 0, qPrintable(text));
            QVERIFY2(role == QAccessible::Window || !entry->text(QAccessible::Name).isEmpty(), qPrintable(text));
        }

        // A reader can select a workspace and open a window.
        const auto press = [&frames](QAccessibleInterface* entry) {
            QVERIFY(entry && entry->actionInterface());
            entry->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
            frames(2);
        };
        press(mail);
        QCOMPARE(spokenModel->selected(), 1);
        QCOMPARE(spoken.back(), QStringLiteral("Mail, 2 of 2, no windows"));
        press(
            entryOf(QAccessible::ListItem, QStringLiteral("web, 1 of 2"), QStringLiteral("A window needs attention")));
        QCOMPARE(spokenModel->selected(), 0);
        press(entryOf(QAccessible::ListItem, idOf(focused), QStringLiteral("Needs attention")));
        QVERIFY(!comp.isWorkspaceOverview());
        QCOMPARE(comp.activeView(), focused);
        QVERIFY(!view->model(output));

        // The title of each window ends at the pixel where the compositor draws the edge, also at a fractional scale.
        for (const double scale : {1.0, 1.25, 1.5, 1.75}) {
            QVERIFY(comp.setOutputScale(output, scale));
            comp.setWorkspaceOverview(true);
            frames(3);
            const OverviewModel* const scaled = view->model(output);
            QVERIFY(scaled);
            QCOMPARE(comp.workspaceStream().overviewProgress, 1.0f);
            // Some of these places are in the middle between two pixels of the picture.
            const RectI screen = comp.outputs().hot(output)->logicalGeometry;
            for (int step = 0; step < 24; ++step) {
                QVERIFY(comp.setViewGeometry(comp.views().ids().front(),
                                             RectI{screen.width / 2 - 12 + step, 100 + step, 301 + step, 260}));
                view->sync();
                FrameArena arena;
                FramePlan plan(arena.resource());
                comp.buildWorkspaceStreamPlan(output, arena, plan);
                QCOMPARE(plan.offscreenPasses.size(), std::size_t{1});
                const auto& draws = plan.outputPasses.front().draws;
                const auto picture = std::ranges::find(draws, DrawOpKind::OffscreenTexture, &QuadDrawItem::op);
                QVERIFY(picture != draws.end());
                // The draw has only a part of the picture, so its first pixel comes from the texture coordinates.
                const std::array<float, 4>& uv = picture->srcUv;
                const QPoint origin(qRound(picture->dstPixels.x - uv[0] * picture->dstPixels.width / (uv[2] - uv[0])),
                                    qRound(picture->dstPixels.y - uv[1] * picture->dstPixels.height / (uv[3] - uv[1])));
                QList<QRect> edges;
                QList<int> widths;
                for (const QuadDrawItem& item : plan.offscreenPasses.front().draws) {
                    const QRect place =
                        QRect(item.dstPixels.x, item.dstPixels.y, item.dstPixels.width, item.dstPixels.height)
                            .translated(origin);
                    // A quiet edge has two draws at one place.
                    if (item.op == DrawOpKind::SolidRect && !item.cutoutPixels.isEmpty()) {
                        if (edges.isEmpty() || edges.back() != place) {
                            edges.append(place);
                            widths.append(0);
                        }
                        // The last one is on top.
                        widths.back() = item.cutoutPixels.x - item.dstPixels.x;
                    }
                }
                QList<QRect> titles;
                QList<int> titleEdges;
                for (const QVariant& window : scaled->windows()) {
                    const QRectF place = rectOf(window).translated(scaled->picture().topLeft());
                    const QRectF pixels(place.topLeft() * scale, place.size() * scale);
                    QCOMPARE(pixels, QRectF(pixels.toRect()));
                    titles.append(pixels.toRect());
                    const qreal edge = window.toMap().value(QStringLiteral("edge")).toReal() * scale;
                    QCOMPARE(edge, std::round(edge));
                    titleEdges.append(qRound(edge));
                }
                QVERIFY(!titles.isEmpty());
                QCOMPARE(titles, edges);
                QCOMPARE(titleEdges, widths);
            }
            comp.setWorkspaceOverview(false);
            frames(2);
        }
        QVERIFY(comp.setOutputScale(output, 1.0));
        frames(2);

        // The title bars follow the scheme while the session runs. A color that the user set stays.
        QObject* const theme = view->theme();
        QVERIFY(theme);
        const auto hex = [](const std::array<float, 4>& color) {
            return QColor::fromRgbF(color[0], color[1], color[2], color[3]).name(QColor::HexArgb);
        };
        const auto role = [theme](const char* name) {
            return theme->property(name).value<QColor>().name(QColor::HexArgb);
        };
        DecorationStyle style = DecorationStyle::phosphorPreset();
        style.inactiveTitleColor = {1.0f, 0.0f, 0.0f, 1.0f};
        comp.setDecorationStyle(style);
        const QString darkCard = role("card");
        QCOMPARE(hex(comp.decorationStyle().activeTitleColor), darkCard);
        theme->setProperty("scheme", QStringLiteral("light"));
        QTRY_COMPARE(hex(comp.decorationStyle().activeTitleColor), role("card"));
        QVERIFY(role("card") != darkCard);
        QCOMPARE(hex(comp.decorationStyle().textColor), role("text"));
        QCOMPARE(hex(comp.decorationStyle().activeBorderColor), role("accent"));
        QCOMPARE(hex(comp.decorationStyle().inactiveTitleColor), QStringLiteral("#ffff0000"));
        theme->setProperty("scheme", QStringLiteral("dark"));
        QTRY_COMPARE(hex(comp.decorationStyle().activeTitleColor), darkCard);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});

        // The menu names the parts of a split output, because they can have zones with the same number.
        split.screens[0].displayName = QStringLiteral("Screen 1");
        split.screens[1].displayName = QStringLiteral("Desk");
        QVERIFY(screens->setVirtualScreenConfig(screen, split));
        for (const auto& def : std::as_const(split.screens)) {
            layouts->setAssignmentEntry(def.id, 1, QString(), 0, columns, QString());
        }
        layouts->applyAssignmentChanges();
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Snap));
        comp.setWorkspaceOverview(true);
        frames(3);
        type(KEY_COMPOSE);
        frames(3);
        QStringList partNames;
        for (const QVariant& zone : view->model(output)->menu().value(QStringLiteral("zones")).toList()) {
            partNames.append(zone.toMap().value(QStringLiteral("part")).toString());
        }
        QCOMPARE(partNames,
                 (QStringList{QStringLiteral("left part"), QStringLiteral("left part"), QStringLiteral("left part"),
                              QStringLiteral("Desk"), QStringLiteral("Desk"), QStringLiteral("Desk")}));
        // The third entry has the zones, and the line between the parts takes no key.
        for (int i = 0; i < 3; ++i) {
            type(KEY_DOWN);
        }
        type(KEY_RIGHT);
        frames(2);
        QVERIFY(rowOf(QStringLiteral("Zone 1, left part")));
        QVERIFY(rowOf(QStringLiteral("Zone 2, Desk")));
        const ViewId moved = comp.workspaceStream().overviewMenuView;
        for (int i = 0; i < 3; ++i) {
            type(KEY_DOWN);
        }
        type(KEY_ENTER);
        pump(comp, {&client});
        frames(2);
        const std::vector<OverviewZone> partZones = comp.overviewSections(output).zones;
        QCOMPARE(partZones.size(), std::size_t{6});
        QVERIFY(controller.isInZone(moved, partZones[3]));
        QVERIFY(!controller.isInZone(moved, partZones[0]));
        comp.setWorkspaceOverview(false);
        frames(2);

        // The controller can go while the overview and its name field show.
        comp.setWorkspaceOverview(true);
        frames(3);
        type(KEY_F2);
        frames(3);
        QVERIFY(controller.overlayManager()->hasExclusiveKeyboardOverlay());
        controller.stop();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents();
    }

    /// No frame of the opening makes many items on all outputs together, and the small workspaces come the nearest ones
    /// first. With reduced motion and with a name field, all of them come at once.
    void testOverviewMakesFewItemsInEachFrame()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1280;
        spec.height = 720;
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c");
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        QVERIFY(controller.runtime()->settingsService()->setSetting(QStringLiteral("animationsEnabled"), true));
        auto stopController = qScopeGuard([&]() {
            controller.stop();
        });
        comp.setReducedMotion(false);

        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        std::vector<WorkspaceId> ids = comp.workspaces().ids();
        while (ids.size() < 12) {
            ids.push_back(comp.createWorkspace());
        }
        for (const WorkspaceId id : ids) {
            QVERIFY(comp.activateWorkspace(id));
            QVERIFY(comp.setWorkspaceLayoutMode(id, WorkspaceLayoutMode::Autotile));
            for (int window = 0; window < 3; ++window) {
                QVERIFY(mapToplevel(comp, client, 320, 240, 0xFF334455u, "window"));
            }
        }
        QVERIFY(comp.activateWorkspace(ids[5]));

        // The windows had the real time, and the clock of the zoom does not go back.
        std::uint64_t clock = comp.currentMonotonicNs();
        comp.setClockOverrideNs(clock);
        std::uint32_t now = 1000;
        const auto frame = [&] {
            const std::uint32_t rendered = renderNextFrame(gpu, renderer, comp, now);
            QCoreApplication::processEvents();
            now += 16;
            clock += 16'000'000;
            comp.setClockOverrideNs(clock);
            return rendered;
        };
        const auto wait = [&] {
            clock += 9'000'000;
            comp.setClockOverrideNs(clock);
        };
        struct Column
        {
            int items = 0; ///< Of the labels with the small workspaces, on all outputs
            std::vector<QQuickItem*> made;
            std::vector<QQuickItem*> places;
        };
        const auto column = [] {
            Column found;
            const auto walk = [&found](auto&& self, QQuickItem* item) -> void {
                ++found.items;
                if (item->objectName() == QLatin1String("smallWorkspace")) {
                    found.places.push_back(item);
                    if (!item->childItems().isEmpty()) {
                        found.made.push_back(item);
                    }
                }
                for (QQuickItem* const child : item->childItems()) {
                    self(self, child);
                }
            };
            for (QWindow* const window : QGuiApplication::allWindows()) {
                auto* const quick = qobject_cast<QQuickWindow*>(window);
                if (!quick || !quick->isVisible()) {
                    continue;
                }
                const int items = found.items;
                const std::size_t places = found.places.size();
                walk(walk, quick->contentItem());
                if (found.places.size() == places) {
                    found.items = items;
                }
            }
            return found;
        };
        const auto distance = [](const QQuickItem* item) {
            return std::abs(item->property("index").toInt() - 5);
        };
        const auto close = [&] {
            comp.setWorkspaceOverview(false);
            for (int i = 0; i < 60; ++i) {
                frame();
            }
            QVERIFY(column().places.empty());
        };
        for (int i = 0; i < 10; ++i) {
            frame();
        }

        // The controls come first, then the labels with no small workspace, and then some workspaces in each frame.
        comp.setWorkspaceOverview(true);
        wait();
        frame();
        QVERIFY(column().places.empty());
        frame();
        Column last = column();
        QCOMPARE(last.places.size(), ids.size());
        QVERIFY(last.made.empty());
        int steps = 0;
        while (last.made.size() < ids.size()) {
            QVERIFY2(++steps <= 6, "The small workspaces come too late");
            frame();
            Column next = column();
            QVERIFY(next.made.size() > last.made.size());
            const int added = next.items - last.items;
            QVERIFY2(added <= 200, qPrintable(QStringLiteral("A frame made %1 items").arg(added)));
            const int farthest = std::ranges::max(next.made | std::views::transform(distance));
            for (const QQuickItem* const place : next.places) {
                QVERIFY(std::ranges::contains(next.made, place) || distance(place) > farthest);
            }
            for (const QQuickItem* const place : next.made) {
                QVERIFY(std::ranges::contains(last.made, place) || place->opacity() < 1.0);
            }
            last = std::move(next);
        }
        QVERIFY(steps > 1);
        const auto progress = [&] {
            return controller.overviewView()->model(comp.outputs().ids()[0])->progress();
        };
        QVERIFY(progress() > 0.0 && progress() < 1.0);
        // Those that came later than the labels fade in.
        const auto isWhole = [&] {
            frame();
            const Column shown = column();
            return progress() == 1.0 && shown.made.size() == ids.size()
                && std::ranges::all_of(shown.made, [](const QQuickItem* place) {
                       return place->opacity() == 1.0;
                   });
        };
        QTRY_VERIFY(isWhole());
        close();

        // A swipe can rest after its first step. All workspaces come also then, and then the frames end.
        comp.injectPointerSwipeBegin(now, 4);
        comp.injectPointerSwipeUpdate(now, 0.0, -60.0);
        QVERIFY(comp.isOverviewInteractiveZoom());
        frame();
        frame();
        QCOMPARE(column().places.size(), ids.size());
        for (std::size_t made = 0; made < ids.size();) {
            frame();
            const std::size_t next = column().made.size();
            QVERIFY2(next > made, "A frame of the resting swipe made no workspace");
            made = next;
        }
        int rest = 0;
        while (frame() > 0) {
            QVERIFY2(++rest <= 30, "The frames do not end");
        }
        QVERIFY(progress() > 0.0 && progress() < 1.0);
        comp.injectPointerSwipeEnd(now, true);
        close();

        // The name field is in a small workspace.
        comp.setWorkspaceOverview(true);
        wait();
        comp.injectKey(now, KEY_F2, true);
        comp.injectKey(now, KEY_F2, false);
        frame();
        QCOMPARE(column().made.size(), ids.size());
        close();

        // It can also open while some workspaces wait. Those come at once and do not fade in.
        comp.setWorkspaceOverview(true);
        wait();
        for (int i = 0; i < 3; ++i) {
            frame();
        }
        last = column();
        QVERIFY(!last.made.empty() && last.made.size() < ids.size());
        comp.injectKey(now, KEY_F2, true);
        comp.injectKey(now, KEY_F2, false);
        frame();
        Column named = column();
        QCOMPARE(named.made.size(), ids.size());
        for (const QQuickItem* const place : named.made) {
            QVERIFY(std::ranges::contains(last.made, place) || place->opacity() == 1.0);
        }
        close();

        // The selection moves far away while some workspaces wait.
        comp.setWorkspaceOverview(true);
        wait();
        for (int i = 0; i < 3; ++i) {
            frame();
        }
        last = column();
        QVERIFY(last.made.size() < ids.size());
        controller.overviewView()->model(comp.outputs().ids()[0])->selectWorkspace(11);
        for (steps = 0; last.made.size() < ids.size();) {
            QVERIFY2(++steps <= 8, "The small workspaces come too late after the selection moved");
            frame();
            Column next = column();
            QVERIFY(next.items - last.items <= 200);
            for (const QQuickItem* const place : last.made) {
                QVERIFY(std::ranges::contains(next.made, place));
            }
            last = std::move(next);
        }
        close();

        comp.setReducedMotion(true);
        comp.injectPointerSwipeBegin(now, 4);
        comp.injectPointerSwipeUpdate(now, 0.0, -60.0);
        frame();
        QVERIFY(progress() > 0.0 && progress() < 1.0);
        last = column();
        QCOMPARE(last.made.size(), ids.size());
        for (const QQuickItem* const place : last.made) {
            QCOMPARE(place->opacity(), 1.0);
        }
        comp.injectPointerSwipeEnd(now, true);
        close();
        comp.setWorkspaceOverview(true);
        frame();
        last = column();
        QCOMPARE(last.made.size(), ids.size());
        for (const QQuickItem* const place : last.made) {
            QCOMPARE(place->opacity(), 1.0);
        }
        close();

        // Two outputs open the overview in the same frame.
        comp.setReducedMotion(false);
        QVERIFY(comp.addOutput(OutputSpec{.name = "HEADLESS-2", .width = 1280, .height = 720, .x = 1280}).isValid());
        QVERIFY(comp.activateWorkspace(ids[5]));
        for (int i = 0; i < 10; ++i) {
            frame();
        }
        comp.setWorkspaceOverview(true);
        wait();
        frame();
        frame();
        last = column();
        const std::size_t all = last.places.size();
        QCOMPARE(all, 2 * ids.size());
        QVERIFY(last.made.empty());
        for (steps = 0; last.made.size() < all;) {
            QVERIFY2(++steps <= 12, "The small workspaces of two outputs come too late");
            frame();
            Column next = column();
            QVERIFY(next.made.size() > last.made.size());
            const int added = next.items - last.items;
            QVERIFY2(added <= 200, qPrintable(QStringLiteral("A frame made %1 items on two outputs").arg(added)));
            last = std::move(next);
        }
        close();
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// "Edit the layout" works on an empty workspace in snapping and scrolling modes and dismisses the overview on
    /// success. When Mullion cannot start, the overview stays open and shows a refusal message.
    void testOverviewEditLayoutAction()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });

        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1280;
        spec.height = 720;
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        bool shouldSucceed = true;
        QString launchedProgram;
        QStringList launchedArgs;
        int launchCount = 0;

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c-edit-layout");
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;
        opts.editorLauncher = [&](const QString& program, const QStringList& args, const QProcessEnvironment&) {
            launchedProgram = program;
            launchedArgs = args;
            ++launchCount;
            return shouldSucceed;
        };
        opts.editorExecutableResolver = []() {
            return QStringLiteral("/usr/bin/mullion");
        };
        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        auto stopController = qScopeGuard([&]() {
            controller.stop();
        });

        const OutputId output = comp.outputs().ids().front();
        const WorkspaceId first = comp.activeWorkspace();
        const QString screenId = controller.screenIdForOutput(output);
        QVERIFY(!screenId.isEmpty());
        QVERIFY(comp.views().ids().empty());

        std::uint32_t now = 100;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderNextFrame(gpu, renderer, comp, now);
                QCoreApplication::processEvents();
                now += 16;
            }
        };
        const auto hasActionButton = [](const QString& text) {
            const auto windows = QGuiApplication::allWindows();
            for (QWindow* const window : windows) {
                auto* const quick = qobject_cast<QQuickWindow*>(window);
                const bool hasControls =
                    quick && std::ranges::any_of(quick->contentItem()->childItems(), [](const QQuickItem* item) {
                        return QByteArray(item->metaObject()->className()).startsWith("OverviewControls");
                    });
                if (!hasControls || !quick->isVisible()) {
                    continue;
                }
                QList<QQuickItem*> items{quick->contentItem()};
                while (!items.isEmpty()) {
                    QQuickItem* const item = items.takeLast();
                    if (item->property("text").toString() == text && item->isEnabled() && item->isVisible()
                        && item->parentItem() && item->parentItem()->isEnabled()) {
                        return true;
                    }
                    items.append(item->childItems());
                }
            }
            return false;
        };

        auto* const layouts = controller.runtime()->layoutService();
        QVERIFY(layouts != nullptr);
        const QString columns = layouts->createLayout(QStringLiteral("TwoColumns"), QStringLiteral("columns"));
        QVERIFY(!columns.isEmpty());
        layouts->setAssignmentEntry(screenId, 1, QString(), 0, columns, QString());
        layouts->applyAssignmentChanges();
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Snap));

        // On an empty snapping workspace, "Edit the layout" succeeds and dismisses the overview.
        comp.setWorkspaceOverview(true);
        frames(3);
        OverviewView* const view = controller.overviewView();
        QVERIFY(view != nullptr);
        OverviewModel* model = view->model(output);
        QVERIFY(model != nullptr);
        QCOMPARE(model->mode(), QStringLiteral("snapping"));
        QVERIFY(hasActionButton(QStringLiteral("Edit the layout")));

        model->runAction(QStringLiteral("edit-layout"));
        QCOMPARE(launchCount, 1);
        QCOMPARE(launchedProgram, QStringLiteral("/usr/bin/mullion"));
        QCOMPARE(launchedArgs,
                 (QStringList{QStringLiteral("--layout"), columns, QStringLiteral("--screen"), screenId}));
        QVERIFY(!comp.isWorkspaceOverview());
        frames(2);

        // When Mullion fails to start, the overview stays open and surfaces a refusal message.
        shouldSucceed = false;
        comp.setWorkspaceOverview(true);
        frames(3);
        model = view->model(output);
        QVERIFY(model != nullptr);
        QSignalSpy refusedSpy(model, &OverviewModel::refused);
        model->runAction(QStringLiteral("edit-layout"));
        QCOMPARE(launchCount, 2);
        QVERIFY(comp.isWorkspaceOverview());
        const QString expectedRefusal = QStringLiteral("Mullion is missing or cannot start");
        QCOMPARE(model->refusal(), expectedRefusal);
        QCOMPARE(refusedSpy.count(), 1);
        QCOMPARE(refusedSpy.first().first().toString(), expectedRefusal);
        frames(2);
        QCOMPARE(model->refusal(), expectedRefusal);

        // Empty workspace in scrolling mode without a template launches with --new-scrolling-template.
        shouldSucceed = true;
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Scroll));
        frames(3);
        QCOMPARE(model->mode(), QStringLiteral("scrolling"));
        QVERIFY(model->refusal().isEmpty());
        QVERIFY(hasActionButton(QStringLiteral("Edit the layout")));

        model->runAction(QStringLiteral("edit-layout"));
        QCOMPARE(launchCount, 3);
        QCOMPARE(launchedArgs, (QStringList{QStringLiteral("--new-scrolling-template")}));
        QVERIFY(!comp.isWorkspaceOverview());
        frames(2);

        // With an assigned scrolling template, "Edit the layout" opens that template.
        PhosphorZones::ScrollingTemplate templ;
        templ.name = QStringLiteral("Overview Scroll Template");
        templ.columns = {{0.6, 0}, {0.4, 1}};
        const QString templateId = layouts->saveScrollingTemplate(
            QString::fromUtf8(QJsonDocument(templ.toJson()).toJson(QJsonDocument::Compact)));
        QVERIFY(!templateId.isEmpty());
        layouts->setScrollingTemplateLayout(screenId, 1, QString(), templateId);
        layouts->applyAssignmentChanges();

        comp.setWorkspaceOverview(true);
        frames(3);
        model = view->model(output);
        QVERIFY(model != nullptr);
        QCOMPARE(model->mode(), QStringLiteral("scrolling"));
        model->runAction(QStringLiteral("edit-layout"));
        QCOMPARE(launchCount, 4);
        QCOMPARE(launchedArgs, (QStringList{QStringLiteral("--scrolling-template"), templateId}));
        QVERIFY(!comp.isWorkspaceOverview());
        frames(2);

        // Non-snapping, non-scrolling modes fall back to screen-only editor launch without --layout.
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Autotile));
        frames(2);
        QVERIFY(controller.runPlacementAction(QStringLiteral("edit-layout"), output));
        QCOMPARE(launchCount, 5);
        QCOMPARE(launchedArgs, (QStringList{QStringLiteral("--screen"), screenId}));

        // On an empty split workspace, resting the pointer over OverviewControls keeps the inspected part instead of
        // picking the part behind it.
        const QString rightLayout = layouts->createLayout(QStringLiteral("RightSplitLayout"), QStringLiteral("grid"));
        QVERIFY(!rightLayout.isEmpty());
        PhosphorScreens::VirtualScreenConfig split{screenId, {}};
        for (int i = 0; i < 2; ++i) {
            split.screens.append({PhosphorIdentity::VirtualScreenId::make(screenId, i), screenId, QString::number(i),
                                  QRectF(i * 0.5, 0, 0.5, 1), i});
        }
        auto* const screens = controller.runtime()->screenManager();
        QVERIFY(screens != nullptr);
        QVERIFY(screens->setVirtualScreenConfig(screenId, split));
        const QString leftPart = split.screens[0].id;
        const QString rightPart = split.screens[1].id;
        layouts->setAssignmentEntry(leftPart, 1, QString(), 0, columns, QString());
        layouts->setAssignmentEntry(rightPart, 1, QString(), 0, rightLayout, QString());
        layouts->applyAssignmentChanges();
        QVERIFY(comp.setWorkspaceLayoutMode(first, WorkspaceLayoutMode::Snap));

        comp.injectPointerMotionAbsolute(now, 1000.0, 100.0);
        comp.setWorkspaceOverview(true);
        frames(3);
        model = view->model(output);
        QVERIFY(model != nullptr);
        QCOMPARE(model->part(), rightPart);
        const RectI controls = view->controlsGeometry(output);
        QVERIFY(!controls.isEmpty());
        QVERIFY(controls.x < 640);
        comp.injectPointerMotionAbsolute(now, controls.x + 8.0, controls.y + controls.height / 2.0);
        frames(2);
        QCOMPARE(controller.partInUse(first, output), leftPart);
        QCOMPARE(model->part(), rightPart);

        model->runAction(QStringLiteral("edit-layout"));
        QCOMPARE(launchCount, 6);
        QCOMPARE(launchedArgs,
                 (QStringList{QStringLiteral("--layout"), rightLayout, QStringLiteral("--screen"), rightPart}));
        QVERIFY(!comp.isWorkspaceOverview());
        frames(2);

        // Selecting a second workspace in the overview and running "edit-layout" keeps that workspace active after the
        // overview closes.
        QVERIFY(screens->setVirtualScreenConfig(screenId, PhosphorScreens::VirtualScreenConfig{screenId, {}}));
        const WorkspaceId second = comp.createWorkspace("Second");
        QVERIFY(second.isValid());
        QVERIFY(comp.setWorkspaceLayoutMode(second, WorkspaceLayoutMode::Snap));
        QCOMPARE(comp.activeWorkspace(), first);
        comp.setWorkspaceOverview(true);
        frames(3);
        model = view->model(output);
        QVERIFY(model != nullptr);
        model->selectWorkspace(1);
        frames(2);
        QCOMPARE(model->selected(), 1);
        model->runAction(QStringLiteral("edit-layout"));
        QCOMPARE(launchCount, 7);
        QVERIFY(!comp.isWorkspaceOverview());
        frames(2);
        QCOMPARE(comp.activeWorkspace(), second);

        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// Overview controls adapt dynamically to loaded mode plugins, handle zero plugins cleanly, and dispatch custom
    /// plugin overview actions to PlacementEngineBase::invokeModeAction().
    void testDynamicModePluginsAndModelessOverview()
    {
        struct MockActionState
        {
            int invokeCount = 0;
            QString lastActionId;
            QString lastScreenId;
        };

        class MockOverviewModeEngine final : public PhosphorEngine::PlacementEngineBase
        {
        public:
            MockOverviewModeEngine(std::shared_ptr<MockActionState> state, QObject* parent = nullptr)
                : PlacementEngineBase(parent)
                , m_state(std::move(state))
            {
            }

            QString modeId() const override
            {
                return QStringLiteral("monocle-mock");
            }
            QString engineId() const override
            {
                return QStringLiteral("monocle-mock");
            }
            bool isEnabled() const noexcept override
            {
                return !m_activeScreens.isEmpty();
            }
            bool isMasterEnabled() const override
            {
                return true;
            }
            PhosphorEngine::LayoutSupport layoutSupport() const override
            {
                return PhosphorEngine::LayoutSupport::None;
            }
            bool isActiveOnScreen(const QString& screenId) const override
            {
                return m_activeScreens.contains(screenId);
            }
            QSet<QString> activeScreens() const override
            {
                return m_activeScreens;
            }
            void setActiveScreens(const QSet<QString>& screens) override
            {
                m_activeScreens = screens;
            }
            bool shouldClaimContext(const PhosphorEngine::ContextClaimQuery& query) const override
            {
                return !query.contextDisabled && query.assignedModeId == QLatin1String("monocle-mock");
            }
            QVariantMap invokeModeAction(const QString& actionId, const QVariantMap& params) override
            {
                if (actionId == QLatin1String("monocle-cycle")) {
                    ++m_state->invokeCount;
                    m_state->lastActionId = actionId;
                    m_state->lastScreenId = params.value(QStringLiteral("screenId")).toString();
                    return {{QStringLiteral("handled"), true}};
                }
                return {{QStringLiteral("handled"), false}};
            }
            void windowOpened(const QString&, const QString&, int, int) override
            {
            }
            void windowClosed(const QString&) override
            {
            }
            void windowFocused(const QString&, const QString&) override
            {
            }
            bool isWindowTracked(const QString&) const override
            {
                return false;
            }
            bool isWindowTiled(const QString&) const override
            {
                return false;
            }
            QString heldScreenForWindow(const QString&) const override
            {
                return {};
            }
            QString screenForTrackedWindow(const QString&) const override
            {
                return {};
            }
            bool isWindowFloating(const QString&) const override
            {
                return false;
            }
            QStringList floatingWindows() const override
            {
                return {};
            }
            using PlacementEngineBase::managedWindowOrder;
            QStringList managedWindowOrder(const QString&) const override
            {
                return {};
            }
            QString managedFocusedWindow(const QString&) const override
            {
                return {};
            }
            void toggleWindowFloat(const QString&, const QString&) override
            {
            }
            void setWindowFloat(const QString&, bool, const QString&) override
            {
            }
            void focusInDirection(const QString&, const PhosphorEngine::NavigationContext&) override
            {
            }
            void moveFocusedInDirection(const QString&, const PhosphorEngine::NavigationContext&) override
            {
            }
            void swapFocusedInDirection(const QString&, const PhosphorEngine::NavigationContext&) override
            {
            }
            void moveFocusedToPosition(int, const PhosphorEngine::NavigationContext&) override
            {
            }
            void rotateWindows(bool, const PhosphorEngine::NavigationContext&) override
            {
            }
            void reapplyLayout(const PhosphorEngine::NavigationContext&) override
            {
            }
            void snapAllWindows(const PhosphorEngine::NavigationContext&) override
            {
            }
            void cycleFocus(bool, const PhosphorEngine::NavigationContext&) override
            {
            }
            void pushToEmptyZone(const PhosphorEngine::NavigationContext&) override
            {
            }
            void restoreFocusedWindow(const PhosphorEngine::NavigationContext&) override
            {
            }
            void toggleFocusedFloat(const PhosphorEngine::NavigationContext&) override
            {
            }
            void saveState() override
            {
            }
            void loadState() override
            {
            }
            PhosphorEngine::IPlacementState* stateForScreen(const QString&) override
            {
                return nullptr;
            }
            const PhosphorEngine::IPlacementState* stateForScreen(const QString&) const override
            {
                return nullptr;
            }

        private:
            std::shared_ptr<MockActionState> m_state;
            QSet<QString> m_activeScreens;
        };

        class MockOverviewModePlugin final : public PhosphorEngine::IPlacementModePlugin
        {
        public:
            explicit MockOverviewModePlugin(std::shared_ptr<MockActionState> state)
                : m_state(std::move(state))
            {
            }

            PhosphorEngine::PlacementModeDescriptor descriptor() const override
            {
                return PhosphorEngine::PlacementModeDescriptor{
                    .id = QStringLiteral("monocle-mock"),
                    .apiVersion = PhosphorEngine::PlacementModeDescriptor::CurrentApiVersion,
                    .name = QStringLiteral("Monocle"),
                    .description = QStringLiteral("Mock fourth mode for overview verification"),
                    .icon = QStringLiteral("view-fullscreen"),
                    .order = 40,
                    .layoutIdPrefix = QString(),
                    .supportsLayouts = false,
                    .layoutSupport = PhosphorEngine::LayoutSupport::None,
                    .dragModel = PhosphorEngine::PlacementModeDragModel::Passthrough,
                    .requiresHostCapabilities = {},
                    .optionalHostCapabilities = {},
                    .settingsModuleId = QStringLiteral("placement"),
                    .defaultEnabled = true,
                    .fallbackEligible = false,
                    .shortcutScope = QStringLiteral("monocle-mock"),
                    .overviewActions =
                        {
                            PhosphorEngine::PlacementModeOverviewAction{
                                .id = QStringLiteral("monocle-cycle"),
                                .icon = QStringLiteral("view-refresh"),
                                .label = QStringLiteral("Cycle Monocle"),
                            },
                        },
                };
            }

            std::unique_ptr<PhosphorEngine::PlacementEngineBase>
            createEngine(const PhosphorEngine::PlacementModeServices&, QObject* parent) const override
            {
                return std::make_unique<MockOverviewModeEngine>(m_state, parent);
            }

        private:
            std::shared_ptr<MockActionState> m_state;
        };

        QTest::failOnWarning(QRegularExpression(QStringLiteral("qrc:/phosphor/overview/")));

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });

        const auto modeIdsOf = [](const QVariantList& entries) {
            QStringList ids;
            for (const QVariant& entry : entries) {
                ids.append(entry.toMap().value(QStringLiteral("id")).toString());
            }
            return ids;
        };

        struct DynamicScenario
        {
            GpuDevice& gpu;
            Renderer& renderer;
            ScopedTestEnv env;
            QpaSyncObserverCtx obsCtx;
            Compositor comp;
            OutputId output;
            std::unique_ptr<PlacementController> controller;
            OverviewView* view = nullptr;
            OverviewModel* model = nullptr;
            std::uint64_t clock = 1'000'000'000;
            std::uint32_t now = 1000;
            bool compInitialized = false;

            DynamicScenario(GpuDevice& g, Renderer& r)
                : gpu(g)
                , renderer(r)
                , obsCtx{&r}
            {
            }

            DynamicScenario(const DynamicScenario&) = delete;
            DynamicScenario& operator=(const DynamicScenario&) = delete;

            ~DynamicScenario()
            {
                if (compInitialized) {
                    comp.setWorkspaceOverview(false);
                    frames(2);
                }
                if (controller) {
                    controller->stop();
                    controller.reset();
                }
                if (compInitialized) {
                    comp.shutdown();
                }
            }

            [[nodiscard]] bool start(const QStringList& pluginSearchDirs,
                                     const QList<std::shared_ptr<PhosphorEngine::IPlacementModePlugin>>& extraPlugins)
            {
                if (!env.dir.isValid()) {
                    return false;
                }
                OutputSpec spec;
                spec.name = "HEADLESS-1";
                spec.width = 1280;
                spec.height = 720;
                comp.setObserver(CompositorObserver{
                    &obsCtx,
                    &syncQpaOutputAdded,
                    &syncQpaOutputUpdated,
                    &syncQpaOutputRemoved,
                    &syncQpaSurfaceDestroyed,
                });
                if (!comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec}))) {
                    return false;
                }
                compInitialized = true;
                output = comp.primaryOutput();
                if (!output.isValid()) {
                    return false;
                }
                comp.setReducedMotion(true);

                PlacementControllerOptions options;
                options.appDirectoryName = QStringLiteral("test-phosphor-p7c-dynamic");
                options.enableInProcessOverlays = true;
                options.enableEffectsRuntime = false;
                options.gpuDevice = &gpu;
                options.renderer = &renderer;
                options.pluginSearchDirs = pluginSearchDirs;
                options.modePlugins = extraPlugins;
                controller = std::make_unique<PlacementController>(&comp, options);
                if (!controller->start()) {
                    return false;
                }

                comp.setClockOverrideNs(clock);
                comp.setWorkspaceOverview(true);
                frames(3);
                view = controller->overviewView();
                if (!view) {
                    return false;
                }
                model = view->model(output);
                return model != nullptr;
            }

            void frames(int count)
            {
                for (int i = 0; i < count; ++i) {
                    (void)renderNextFrame(gpu, renderer, comp, now);
                    QCoreApplication::processEvents();
                    now += 16;
                    clock += 16'000'000;
                    comp.setClockOverrideNs(clock);
                }
            }

            void tap(std::uint32_t code)
            {
                comp.injectKey(now, code, true);
                comp.injectKey(now + 1, code, false);
                frames(3);
            }

            void tapBacktab()
            {
                comp.injectKey(now, KEY_LEFTSHIFT, true);
                tap(KEY_TAB);
                comp.injectKey(now, KEY_LEFTSHIFT, false);
            }

            [[nodiscard]] int nameRoom() const
            {
                const OverviewLayout layout = comp.overviewSections(output).layout;
                const double shape = static_cast<double>(layout.area.height) / layout.area.width;
                const int picture = qRound((layout.card.width - 2 * kOverviewCardPadding) * shape);
                return layout.card.height - 2 * kOverviewCardPadding - kOverviewNameGap - picture;
            }

            [[nodiscard]] std::optional<QPointF> placeOf(const QString& text) const
            {
                QQuickItem* found = nullptr;
                const RectI controls = view->controlsGeometry(output);
                for (QWindow* const window : QGuiApplication::allWindows()) {
                    auto* const quick = qobject_cast<QQuickWindow*>(window);
                    const bool hasControls =
                        quick && std::ranges::any_of(quick->contentItem()->childItems(), [](const QQuickItem* item) {
                            return QByteArray(item->metaObject()->className()).startsWith("OverviewControls");
                        });
                    if (!hasControls || !quick->isVisible()) {
                        continue;
                    }
                    QList<QQuickItem*> items{quick->contentItem()};
                    while (!items.isEmpty()) {
                        QQuickItem* const item = items.takeLast();
                        if (item->property("text").toString() == text && item->isVisible() && item->isEnabled()
                            && item->opacity() > 0.0) {
                            found = item;
                        }
                        items.append(item->childItems());
                    }
                }
                if (!found) {
                    return std::nullopt;
                }
                return found->mapToScene(QPointF(found->width() / 2, found->height() / 2))
                    + QPointF(controls.x, controls.y);
            }

            [[nodiscard]] bool pressText(const QString& text)
            {
                const std::optional<QPointF> place = placeOf(text);
                if (!place) {
                    return false;
                }
                comp.injectPointerMotionAbsolute(now, place->x(), place->y());
                comp.injectPointerButton(now, BTN_LEFT, true);
                comp.injectPointerButton(now + 1, BTN_LEFT, false);
                frames(2);
                return true;
            }
        };

        const QString buildPluginDir = resolvePlacementPluginDir();
        QVERIFY2(QDir(buildPluginDir).exists(), qPrintable(buildPluginDir));

        // 1. Omitting scrolling.so hides scrolling from OverviewModel::modes cleanly.
        {
            QTemporaryDir partialDir;
            QVERIFY(partialDir.isValid());
            for (const QString& pluginFile : {QStringLiteral("snapping.so"), QStringLiteral("autotile.so")}) {
                const QString src = QDir(buildPluginDir).filePath(pluginFile);
                QVERIFY2(QFile::exists(src), qPrintable(src));
                QVERIFY(QFile::copy(src, partialDir.filePath(pluginFile)));
            }
            DynamicScenario scenario(gpu, renderer);
            QVERIFY(scenario.start({partialDir.path()}, {}));
            QCOMPARE(modeIdsOf(scenario.model->modes()),
                     (QStringList{QStringLiteral("snapping"), QStringLiteral("autotile")}));
            scenario.model->pickMode(QStringLiteral("autotile"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("autotile"));
            scenario.model->pickMode(QStringLiteral("scrolling"));
            scenario.frames(2);
            QVERIFY(scenario.model->mode() != QStringLiteral("scrolling"));
        }

        // 2. Zero placement mode plugins loaded runs modeless without crash, input trap, or stale text metrics.
        {
            QTemporaryDir emptyDir;
            QVERIFY(emptyDir.isValid());
            DynamicScenario scenario(gpu, renderer);
            QVERIFY(scenario.start({emptyDir.path()}, {}));
            QVERIFY(scenario.model->modes().isEmpty());
            QVERIFY(scenario.model->mode().isEmpty());
            QVERIFY(scenario.view->controlsGeometry(scenario.output).isEmpty());

            scenario.tap(KEY_TAB);
            QVERIFY(!scenario.model->hasControlsFocus());

            // Modeless overview still updates nameRoom() when interfaceTextScale changes.
            QCOMPARE(scenario.nameRoom(), 14);
            scenario.comp.setInterfaceTextScale(1.15f);
            scenario.frames(3);
            QCOMPARE(scenario.nameRoom(), 16);
            scenario.comp.setInterfaceTextScale(1.0f);
            scenario.frames(3);
            QCOMPARE(scenario.nameRoom(), 14);
        }

        // 3. A custom fourth mode plugin renders its segment and action button, supports Tab/Backtab traversal, and
        // round-trips cleanly back to built-in modes and Off.
        {
            auto actionState = std::make_shared<MockActionState>();
            auto mockPlugin = std::make_shared<MockOverviewModePlugin>(actionState);
            DynamicScenario scenario(gpu, renderer);
            QVERIFY(scenario.start({}, {mockPlugin}));
            QCOMPARE(modeIdsOf(scenario.model->modes()),
                     (QStringList{QStringLiteral("snapping"), QStringLiteral("autotile"), QStringLiteral("scrolling"),
                                  QStringLiteral("monocle-mock")}));
            const QVariantMap fourth = scenario.model->modes().last().toMap();
            QCOMPARE(fourth.value(QStringLiteral("name")).toString(), QStringLiteral("Monocle"));
            const QVariantList fourthActions = fourth.value(QStringLiteral("overviewActions")).toList();
            QCOMPARE(fourthActions.size(), 1);
            QCOMPARE(fourthActions.first().toMap().value(QStringLiteral("id")).toString(),
                     QStringLiteral("monocle-cycle"));

            // Click rendered "Monocle" segment, then click rendered "Cycle Monocle" button.
            QVERIFY(scenario.placeOf(QStringLiteral("Monocle")).has_value());
            QVERIFY(scenario.pressText(QStringLiteral("Monocle")));
            QCOMPARE(scenario.model->mode(), QStringLiteral("monocle-mock"));
            QVERIFY(scenario.placeOf(QStringLiteral("Cycle Monocle")).has_value());
            QVERIFY(scenario.pressText(QStringLiteral("Cycle Monocle")));
            QCOMPARE(actionState->invokeCount, 1);
            QCOMPARE(actionState->lastActionId, QStringLiteral("monocle-cycle"));
            QCOMPARE(actionState->lastScreenId, scenario.controller->screenIdForOutput(scenario.output));

            // Tab enters the mode selector, next Tab moves to "Cycle Monocle", next Tab returns to windows.
            scenario.tap(KEY_TAB);
            QVERIFY(scenario.model->hasControlsFocus());
            scenario.tap(KEY_TAB);
            QVERIFY(scenario.model->hasControlsFocus());
            scenario.tap(KEY_TAB);
            QVERIFY(!scenario.model->hasControlsFocus());

            // Shift+Tab enters from the end ("Cycle Monocle"), previous Shift+Tab goes to mode selector, then out.
            scenario.tapBacktab();
            QVERIFY(scenario.model->hasControlsFocus());
            scenario.tapBacktab();
            QVERIFY(scenario.model->hasControlsFocus());
            scenario.tapBacktab();
            QVERIFY(!scenario.model->hasControlsFocus());

            // Round-trip from monocle-mock back to snapping, autotile, and off, and from off back to monocle-mock.
            scenario.model->pickMode(QStringLiteral("snapping"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("snapping"));

            scenario.model->pickMode(QStringLiteral("monocle-mock"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("monocle-mock"));

            scenario.model->pickMode(QStringLiteral("autotile"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("autotile"));

            scenario.model->pickMode(QStringLiteral("monocle-mock"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("monocle-mock"));

            scenario.model->pickMode(QStringLiteral("off"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("off"));

            scenario.model->pickMode(QStringLiteral("monocle-mock"));
            scenario.frames(2);
            QCOMPARE(scenario.model->mode(), QStringLiteral("monocle-mock"));
        }

        // 4. Disabling all loaded modes in settings while controls are focused releases focus cleanly without trapping
        // keyboard navigation or leaving an interactive overlay behind.
        {
            DynamicScenario scenario(gpu, renderer);
            QVERIFY(scenario.start({}, {}));
            scenario.tap(KEY_TAB);
            QVERIFY(scenario.model->hasControlsFocus());

            auto* const settings = scenario.controller->runtime()->settings();
            QVERIFY(settings != nullptr);
            settings->setSnappingEnabled(false);
            settings->setAutotileEnabled(false);
            settings->setScrollingEnabled(false);
            scenario.frames(3);

            QVERIFY(!scenario.model->hasControlsFocus());
            QVERIFY(scenario.view->controlsGeometry(scenario.output).isEmpty());
            scenario.tap(KEY_TAB);
            QVERIFY(!scenario.model->hasControlsFocus());
        }

        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }
};

int main(int argc, char* argv[])
{
    ScopedTestEnv bootEnv;
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase7cOverview tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase7c_overview.moc"
