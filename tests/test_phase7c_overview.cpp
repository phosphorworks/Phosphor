// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <placement/InProcessOverlayHost.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "OverlayTestClients.h"

#include <PhosphorEngineRuntime/Settings.h>
#include <QColor>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtPlugin>
#include <QtTest>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <linux/input-event-codes.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

using namespace Phosphor;
using namespace Phosphor::OverlayTest;

/// The labels, the controls and the menu of the overview, as the user, the keyboard and a screen reader get them.
class TestPhase7cOverview : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// The overview shows the names of the user, the chips and the controls, and they work with the pointer and
    /// the keyboard.
    void testOverviewLabelsChipsModeAndRename()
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
        QVERIFY(controller.setAnimationsEnabled(false));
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
        // The large workspace shows the title of its window, and each small one has its windows.
        QCOMPARE(model->selected(), 0);
        QCOMPARE(model->windows().size(), 1);
        const QVariantMap window = model->windows().front().toMap();
        QVERIFY(window.value(QStringLiteral("selected")).toBool());
        QCOMPARE(window.value(QStringLiteral("header")).toList().size(), 1);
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

        // The control has four equal choices only by their text, so the test asks the items for their places.
        const auto pressText = [&](const QString& text) {
            QQuickItem* found = nullptr;
            const RectI controls = view->controlsGeometry(output);
            const auto windows = QGuiApplication::allWindows();
            for (QWindow* const window : windows) {
                auto* const quick = qobject_cast<QQuickWindow*>(window);
                if (!quick || !quick->isVisible()) {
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
                return false;
            }
            const QPointF local = found->mapToScene(QPointF(found->width() / 2, found->height() / 2));
            comp.injectPointerMotionAbsolute(now, controls.x + local.x(), controls.y + local.y());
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
        QVERIFY(pressText(QStringLiteral("Tiling")));
        QCOMPARE(controller.runningLayoutMode(first), WorkspaceLayoutMode::Autotile);
        QCOMPARE(model->mode(), QStringLiteral("tiling"));

        // Tab gives the keyboard to the controls. An arrow key changes the mode there, and a key that no control uses
        // is for the overview.
        const auto tap = [&](std::uint32_t code) {
            comp.injectKey(now, code, true);
            comp.injectKey(now + 1, code, false);
            frames(3);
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
        QCOMPARE(model->mode(), QStringLiteral("tiling"));
        tap(KEY_PAGEDOWN);
        QCOMPARE(model->selected(), 1);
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
        const auto tapBack = [&] {
            comp.injectKey(now, KEY_LEFTSHIFT, true);
            tap(KEY_TAB);
            comp.injectKey(now, KEY_LEFTSHIFT, false);
        };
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
        QCOMPARE(model->mode(), QStringLiteral("tiling"));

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
        QCOMPARE(model->mode(), QStringLiteral("tiling"));

        // An action has no target on an output with no window.
        QVERIFY(controller.runPlacementAction(QStringLiteral("retile"), output));
        QVERIFY(!controller.runPlacementAction(QStringLiteral("retile"), comp.outputByName("HEADLESS-2")));
        QVERIFY(comp.removeOutput(comp.outputByName("HEADLESS-2")));
        frames(2);

        // An engine that the settings turn off is no choice.
        QCOMPARE(model->modes().size(), 4);
        controller.runtime()->settings()->setScrollingEnabled(false);
        frames(2);
        QVERIFY(!model->modes().contains(QStringLiteral("scrolling")));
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
        QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{400, 150, 480, 360}));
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
        QCOMPARE(model->windows().size(), 2);
        const ViewId focused = comp.overviewSections(output).selectedView;
        tap(KEY_LEFT);
        if (comp.overviewSections(output).selectedView == focused) {
            tap(KEY_RIGHT);
        }
        QCOMPARE(model->selected(), 0);
        const ViewId chosen = comp.overviewSections(output).selectedView;
        QVERIFY(chosen.isValid() && chosen != focused);
        model->runAction(QStringLiteral("promote"));
        QCOMPARE(comp.activeView(), chosen);

        comp.setWorkspaceOverview(false);
        frames(2);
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
                for (const QuadDrawItem& item : plan.offscreenPasses.front().draws) {
                    const QRect place =
                        QRect(item.dstPixels.x, item.dstPixels.y, item.dstPixels.width, item.dstPixels.height)
                            .translated(origin);
                    // A quiet edge has two draws at one place.
                    if (item.op == DrawOpKind::SolidRect && !item.cutoutPixels.isEmpty()
                        && (edges.isEmpty() || edges.back() != place)) {
                        edges.append(place);
                    }
                }
                QList<QRect> titles;
                for (const QVariant& window : scaled->windows()) {
                    const QRectF place = rectOf(window).translated(scaled->picture().topLeft());
                    const QRectF pixels(place.topLeft() * scale, place.size() * scale);
                    QCOMPARE(pixels, QRectF(pixels.toRect()));
                    titles.append(pixels.toRect());
                }
                QVERIFY(!titles.isEmpty());
                QCOMPARE(titles, edges);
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
