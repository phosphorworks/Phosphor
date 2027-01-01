// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <gpu/SsdChromeCache.h>
#include <placement/InProcessOverlayHost.h>
#include <placement/OverlayPalette.h>
#include <placement/ThemeDecorations.h>
#include <placement/OverviewView.h>
#include <placement/PlacementController.h>
#include <placement/ShellCheatsheet.h>
#include <placement/SwitcherView.h>
#include <placement/WindowIconProvider.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorEngineRuntime/OverlayService.h>
#include <PhosphorRendering/ShaderEffect.h>

#include "OverlayTestClients.h"

#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorIpc/IpcCallContext.h>
#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>
#include <QLocalServer>
#include <QLocalSocket>
#include <QColor>
#include <QAccessible>
#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMouseEvent>
#include <QPalette>
#include <QPauseAnimation>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QVariantAnimation>
#include <QWheelEvent>
#include <QtPlugin>
#include <QtGui/qpa/qplatformtheme.h>
#include <QtTest>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <linux/input-event-codes.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <memory_resource>
#include <string>
#include <vector>

using namespace Phosphor;
using namespace Phosphor::OverlayTest;

namespace {

class OverlayEventRecorder final : public QObject
{
public:
    int moveCount = 0;
    int pressCount = 0;
    int releaseCount = 0;
    int wheelCount = 0;
    QPointF lastPressLocal;
    QPoint lastWheelAngleDelta;

    bool eventFilter(QObject* /*watched*/, QEvent* event) override
    {
        switch (event->type()) {
        case QEvent::MouseMove:
            ++moveCount;
            break;
        case QEvent::MouseButtonPress: {
            auto* me = static_cast<QMouseEvent*>(event);
            ++pressCount;
            lastPressLocal = me->position();
            break;
        }
        case QEvent::MouseButtonRelease:
            ++releaseCount;
            break;
        case QEvent::Wheel: {
            auto* we = static_cast<QWheelEvent*>(event);
            ++wheelCount;
            lastWheelAngleDelta = we->angleDelta();
            break;
        }
        default:
            break;
        }
        return false;
    }
};

QQuickItem* findCheatsheetContent(QQuickItem* item)
{
    if (!item) {
        return nullptr;
    }
    if (item->metaObject()->indexOfProperty("query") >= 0 && item->metaObject()->indexOfProperty("shortcuts") >= 0) {
        return item;
    }
    const auto children = item->childItems();
    for (QQuickItem* child : children) {
        if (QQuickItem* found = findCheatsheetContent(child)) {
            return found;
        }
    }
    return nullptr;
}

} // namespace

/// The part of the shell that shows the shortcuts.
class ShellFixture final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    Q_INVOKABLE void toggle(const QString& output)
    {
        screens.append(output);
        if (!error.isEmpty()) {
            sendErrorReply(error, QStringLiteral("The shell did not do this."));
        }
    }

    QStringList screens;
    QString error;
};

class TestPhase7cOverlays : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// The compositor finds the icon themes of the data directories, so a card
    /// for a window shows the icon of its application.
    void iconThemesComeFromTheDataDirectories()
    {
        auto* const integration = PhosphorPlatformIntegration::instance();
        QVERIFY(integration);
        ScopedTestEnv env;
        const QString icons =
            QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/icons");
        QVERIFY(QDir().mkpath(icons));
        // The second name stands for a theme in QT_QPA_PLATFORMTHEME that has no plugin.
        const QStringList names = integration->themeNames() + QStringList{QStringLiteral("no-such-theme")};
        QCOMPARE(names.size(), 2);
        for (const QString& name : names) {
            const std::unique_ptr<QPlatformTheme> theme(integration->createPlatformTheme(name));
            QVERIFY(theme);
            const QStringList paths = theme->themeHint(QPlatformTheme::IconThemeSearchPaths).toStringList();
            QVERIFY2(paths.contains(icons), qPrintable(paths.join(QLatin1Char(' '))));
            QCOMPARE(theme->themeHint(QPlatformTheme::SystemIconFallbackThemeName).toString(),
                     QStringLiteral("hicolor"));
        }
    }

    void testOffscreenOverlayPixelOrientationAndAnchors()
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
        outSpec.width = 640;
        outSpec.height = 480;

        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        comp.setBackgroundColor({0.05f, 0.06f, 0.09f, 1.0f});
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });

        InProcessOverlayManager manager(&comp, &gpu, &renderer);
        manager.start();
        auto shutdownMgr = qScopeGuard([&]() {
            manager.shutdown();
        });

        auto transport = manager.createTransport();
        QVERIFY(transport->isSupported());
        QVERIFY(transport->providesWindows());

        QScreen* targetScreen = nullptr;
        for (QScreen* s : QGuiApplication::screens()) {
            if (s && s->name() == QLatin1String("HEADLESS-1")) {
                targetScreen = s;
                break;
            }
        }
        QVERIFY(targetScreen != nullptr);

        PhosphorLayer::WindowCreateArgs wArgs;
        wArgs.screen = targetScreen;
        wArgs.layer = PhosphorLayer::Layer::Overlay;
        wArgs.scope = QStringLiteral("test-pixel-overlay");

        std::unique_ptr<QQuickWindow> win(transport->createWindow(wArgs));
        QVERIFY(win != nullptr);
        win->setColor(Qt::transparent);

        // Populate Item root with red top half and blue bottom half to verify exact Y orientation.
        QQmlEngine qmlEngine;
        QQmlComponent component(&qmlEngine);
        component.setData(QByteArrayLiteral(R"(
            import QtQuick
            Item {
                width: 200
                height: 120
                Rectangle {
                    x: 0; y: 0; width: 200; height: 60
                    color: "#ff0000"
                }
                Rectangle {
                    x: 0; y: 60; width: 200; height: 60
                    color: "#0000ff"
                }
            }
        )"),
                          QUrl(QStringLiteral("qrc:/test_overlay.qml")));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QQuickItem> rootItem(qobject_cast<QQuickItem*>(component.create()));
        QVERIFY(rootItem != nullptr);
        rootItem->setParentItem(win->contentItem());

        PhosphorLayer::TransportAttachArgs aArgs;
        aArgs.screen = targetScreen;
        aArgs.layer = PhosphorLayer::Layer::Overlay;
        aArgs.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Left;
        aArgs.margins = QMargins(20, 30, 0, 0);
        aArgs.exclusiveZone = -1;
        aArgs.keyboard = PhosphorLayer::KeyboardInteractivity::None;
        aArgs.scope = wArgs.scope;

        auto handle = transport->attach(win.get(), aArgs);
        QVERIFY(handle != nullptr);
        QVERIFY(handle->isConfigured());
        handle->setDesiredSize(QSize(200, 120));
        QCOMPARE(handle->configuredSize(), QSize(200, 120));
        QCOMPARE(manager.globalGeometryForWindow(win.get()), (RectI{20, 30, 200, 120}));

        QSignalSpy frameSwappedSpy(win.get(), &QQuickWindow::frameSwapped);
        win->show();

        const OutputId outId = comp.outputByName("HEADLESS-1");
        QVERIFY(outId.isValid());
        QVERIFY(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true) >= 1);
        // Verify frameSwapped is emitted queued, never synchronously inside renderFrame().
        QCOMPARE(frameSwappedSpy.count(), 0);
        QCoreApplication::processEvents();
        QCOMPARE(frameSwappedSpy.count(), 1);

        // Regression test: continuous animations calling win->update() during beforeRendering
        // must keep dirty latched so the next frame renders too.
        bool requestOneMore = true;
        QObject::connect(win.get(), &QQuickWindow::beforeRendering, win.get(), [&]() {
            if (requestOneMore) {
                requestOneMore = false;
                win->update();
            }
        });
        win->update();
        QCoreApplication::processEvents();
        const std::uint64_t beforeAnimFrames = manager.presentedOverlayFrameCount();
        QVERIFY(renderNextFrame(gpu, renderer, comp, 32) >= 1);
        QVERIFY(manager.presentedOverlayFrameCount() == beforeAnimFrames + 1);
        QVERIFY(renderNextFrame(gpu, renderer, comp, 48) >= 1);
        QVERIFY(manager.presentedOverlayFrameCount() == beforeAnimFrames + 2);
        QCoreApplication::processEvents();

        QImage captured;
        QVERIFY(renderer.captureOutput(comp, outId, captured));
        QCOMPARE(captured.size(), QSize(640, 480));

        // Background pixel outside overlay must remain compositor background (dark).
        const QColor bgPx = captured.pixelColor(5, 5);
        QVERIFY2(bgPx.red() < 40 && bgPx.blue() < 50,
                 qPrintable(QStringLiteral("Unexpected background pixel: %1").arg(bgPx.name())));

        // Top half of overlay at (120, 60) must be bright red (verifies non-inverted Y).
        const QColor topPx = captured.pixelColor(120, 60);
        QVERIFY2(topPx.red() > 220 && topPx.green() < 20 && topPx.blue() < 20,
                 qPrintable(QStringLiteral("Expected red at (120,60), got %1").arg(topPx.name())));

        // Bottom half of overlay at (120, 120) must be bright blue.
        const QColor botPx = captured.pixelColor(120, 120);
        QVERIFY2(botPx.blue() > 220 && botPx.red() < 20 && botPx.green() < 20,
                 qPrintable(QStringLiteral("Expected blue at (120,120), got %1").arg(botPx.name())));

        // Regression test: HiDPI scale=2.0 sets QQuickRenderTarget::devicePixelRatio so
        // logical QML coordinates render full-resolution into the physical 2x target.
        QVERIFY(comp.setOutputScale(outId, 2.0));
        manager.onOutputChanged(outId);
        QVERIFY(renderer.renderFrame(comp, 64, /*forceRenderAll=*/true) >= 1);
        QCoreApplication::processEvents();
        QImage hidpiCap;
        QVERIFY(renderer.captureOutput(comp, outId, hidpiCap));
        QCOMPARE(hidpiCap.size(), QSize(640, 480));
        // At 2x scale, logical (20, 30, 200, 120) maps to physical (40, 60, 400, 240):
        // top red band y in [60, 180), bottom blue band y in [180, 300).
        const QColor hiTop = hidpiCap.pixelColor(240, 120);
        QVERIFY2(hiTop.red() > 220 && hiTop.green() < 20 && hiTop.blue() < 20,
                 qPrintable(QStringLiteral("Expected HiDPI red at (240,120), got %1").arg(hiTop.name())));
        const QColor hiBot = hidpiCap.pixelColor(240, 240);
        QVERIFY2(hiBot.blue() > 220 && hiBot.red() < 20 && hiBot.green() < 20,
                 qPrintable(QStringLiteral("Expected HiDPI blue at (240,240), got %1").arg(hiBot.name())));
        QVERIFY(comp.setOutputScale(outId, 1.0));
        manager.onOutputChanged(outId);
        QVERIFY(renderer.renderFrame(comp, 80, /*forceRenderAll=*/true) >= 1);
        QCoreApplication::processEvents();

        // Hiding the overlay must disable the scene node and restore background pixels.
        win->hide();
        QVERIFY(renderNextFrame(gpu, renderer, comp, 96) >= 1);
        QImage afterHide;
        QVERIFY(renderer.captureOutput(comp, outId, afterHide));
        const QColor clearedPx = afterHide.pixelColor(120, 60);
        QVERIFY2(clearedPx.red() < 40 && clearedPx.blue() < 50,
                 qPrintable(QStringLiteral("Overlay pixels not cleared on hide: %1").arg(clearedPx.name())));

        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});

        handle.reset();
        rootItem.reset();
        win.reset();
        // Verify onWindowDestroyed removed the entry cleanly (entryId match, not cleared QPointer).
        QCOMPARE(manager.overlayWindowCount(), std::size_t{0});
    }

    void testAnOverlayOnTheWholeOutputFollowsTheScale_data()
    {
        QTest::addColumn<bool>("isHidden");
        QTest::addColumn<bool>("isFrameFirst");
        QTest::addColumn<QList<double>>("scales");
        QTest::newRow("visible") << false << false << QList<double>{1.0, 1.25, 2.0, 1.0};
        QTest::newRow("hidden") << true << false << QList<double>{1.0, 1.25, 2.0, 1.0};
        QTest::newRow("never shown before") << true << false << QList<double>{1.25, 2.0, 1.0};
        QTest::newRow("frame before the events") << false << true << QList<double>{1.0, 1.25, 2.0, 1.0};
    }

    // The overlay has the same size in pixels at each scale, so its render target stays.
    void testAnOverlayOnTheWholeOutputFollowsTheScale()
    {
        QFETCH(const bool, isHidden);
        QFETCH(const bool, isFrameFirst);
        QFETCH(const QList<double>, scales);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        const auto shutdownGpu = qScopeGuard([&] {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        const auto shutdownRenderer = qScopeGuard([&] {
            renderer.shutdown();
        });

        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 800;
        outSpec.height = 600;
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{&obsCtx, &syncQpaOutputAdded, &syncQpaOutputUpdated, &syncQpaOutputRemoved,
                                            &syncQpaSurfaceDestroyed});
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        const auto shutdownComp = qScopeGuard([&] {
            comp.shutdown();
        });
        InProcessOverlayManager manager(&comp, &gpu, &renderer);
        manager.start();
        const auto shutdownManager = qScopeGuard([&] {
            manager.shutdown();
        });

        const QList<QScreen*> screens = QGuiApplication::screens();
        const auto screen = std::ranges::find(screens, QStringLiteral("HEADLESS-1"), &QScreen::name);
        QVERIFY(screen != screens.end());
        const auto transport = manager.createTransport();
        PhosphorLayer::WindowCreateArgs create;
        create.screen = *screen;
        create.layer = PhosphorLayer::Layer::Overlay;
        create.scope = QStringLiteral("test-whole-output");
        const std::unique_ptr<QQuickWindow> window(transport->createWindow(create));
        QVERIFY(window);
        window->setColor(Qt::transparent);

        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(
            "import QtQuick\nItem { property real scaleOfWindow: Window.window ? Window.window.devicePixelRatio : 0;"
            "Rectangle { x: 200; y: 100; width: 100; height: 100; color: '#f00' } }",
            QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        const std::unique_ptr<QQuickItem> root(qobject_cast<QQuickItem*>(component.create()));
        QVERIFY(root);
        root->setParentItem(window->contentItem());

        PhosphorLayer::TransportAttachArgs attach;
        attach.screen = *screen;
        attach.layer = PhosphorLayer::Layer::Overlay;
        attach.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Bottom | PhosphorLayer::Anchor::Left
            | PhosphorLayer::Anchor::Right;
        attach.exclusiveZone = -1;
        attach.scope = create.scope;
        const auto handle = transport->attach(window.get(), attach);
        QVERIFY(handle);
        if (!isHidden) {
            window->show();
        }

        const OutputId output = comp.outputByName("HEADLESS-1");
        std::uint32_t timeMs = 16;
        for (const double scale : scales) {
            if (isHidden) {
                window->hide();
            }
            QVERIFY(comp.setOutputScale(output, scale));
            manager.onOutputChanged(output);
            if (window->handle()) {
                // The next frame does not wait for the events.
                QCOMPARE(window->devicePixelRatio(), scale);
            }
            if (!isFrameFirst) {
                QCoreApplication::processEvents();
            }
            if (isHidden) {
                window->show();
            }
            timeMs += 16;
            QVERIFY(renderNextFrame(gpu, renderer, comp, timeMs) >= 1);
            QCoreApplication::processEvents();
            QImage image;
            QVERIFY(renderer.captureOutput(comp, output, image));
            const auto isRed = [&](double x, double y) {
                const QColor color = image.pixelColor(qRound(x * scale), qRound(y * scale));
                return color.red() > 220 && color.green() < 20 && color.blue() < 20;
            };
            const QByteArray at = "scale " + QByteArray::number(scale);
            QVERIFY2(isRed(204, 104) && isRed(296, 196), at.constData());
            QVERIFY2(!isRed(196, 150) && !isRed(304, 150) && !isRed(250, 96) && !isRed(250, 204), at.constData());
            // The shader items of the overlay use the scale of the window.
            QCOMPARE(window->devicePixelRatio(), scale);
            QCOMPARE(root->property("scaleOfWindow").toDouble(), scale);
        }
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// An overlay with a glass panel has the blur of the compositor behind the panel, and only there.
    void testBlurBehindOverlayPanels()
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

        std::vector<OutputSpec> specs(2);
        specs[0].name = "HEADLESS-1";
        specs[1].name = "HEADLESS-2";
        specs[1].x = 640;
        for (OutputSpec& spec : specs) {
            spec.width = 640;
            spec.height = 480;
        }
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        comp.setAnimationsForcedOff(true);
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(specs)));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        const OutputId out = comp.outputByName("HEADLESS-1");
        const OutputId other = comp.outputByName("HEADLESS-2");
        QVERIFY(out.isValid() && other.isValid());
        const RectI area = comp.outputs().hot(out)->logicalGeometry;
        const RectI otherArea = comp.outputs().hot(other)->logicalGeometry;

        // Each output is red at its left and green from x = 160, with a sharp edge.
        Scene& scene = comp.scene();
        for (const RectI& bounds : {area, otherArea}) {
            const NodeId red = scene.createNode(NodeKind::Rect, comp.layerRoot(1), "red");
            scene.setGeometry(red, RectI{bounds.x, bounds.y, 160, bounds.height});
            scene.setColor(red, {1.0f, 0.0f, 0.0f, 1.0f});
            const NodeId green = scene.createNode(NodeKind::Rect, comp.layerRoot(1), "green");
            scene.setGeometry(green, RectI{bounds.x + 160, bounds.y, bounds.width - 160, bounds.height});
            scene.setColor(green, {0.0f, 1.0f, 0.0f, 1.0f});
        }

        InProcessOverlayManager manager(&comp, &gpu, &renderer);
        manager.start();
        auto shutdownMgr = qScopeGuard([&]() {
            manager.shutdown();
        });
        auto transport = manager.createTransport();
        const auto screenNamed = [](const QString& name) -> QScreen* {
            for (QScreen* const screen : QGuiApplication::screens()) {
                if (screen->name() == name) {
                    return screen;
                }
            }
            return nullptr;
        };
        PhosphorLayer::WindowCreateArgs create;
        create.screen = screenNamed(QStringLiteral("HEADLESS-1"));
        create.layer = PhosphorLayer::Layer::Overlay;
        create.scope = QStringLiteral("test-glass");
        std::unique_ptr<QQuickWindow> win(transport->createWindow(create));
        QVERIFY(win != nullptr);
        win->setColor(Qt::transparent);

        // The window is larger than its panel. The panel is clear glass, or solid blue.
        QQmlEngine qmlEngine;
        QQmlComponent component(&qmlEngine);
        component.setData(QByteArrayLiteral(R"(
            import QtQuick
            Item {
                id: root
                width: 300
                height: 200
                property alias panel: panel
                Rectangle {
                    id: panel
                    property bool backdropBlurred: false
                    x: 10
                    y: 20
                    width: 240
                    height: 160
                    radius: 20
                    transformOrigin: Item.TopLeft
                    color: backdropBlurred ? "transparent" : "#0000ff"
                }
            }
        )"),
                          QUrl(QStringLiteral("qrc:/test_glass.qml")));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QQuickItem> root(qobject_cast<QQuickItem*>(component.create()));
        QVERIFY(root != nullptr);
        root->setParentItem(win->contentItem());
        auto* const panel = root->property("panel").value<QQuickItem*>();
        QVERIFY(panel != nullptr);

        PhosphorLayer::TransportAttachArgs attach;
        attach.screen = create.screen;
        attach.layer = create.layer;
        attach.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Left;
        attach.margins = QMargins(40, 40, 0, 0);
        attach.exclusiveZone = -1;
        attach.scope = create.scope;
        auto handle = transport->attach(win.get(), attach);
        QVERIFY(handle != nullptr);
        handle->setDesiredSize(QSize(300, 200));

        std::uint32_t now = 16;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderNextFrame(gpu, renderer, comp, now);
                QCoreApplication::processEvents();
                now += 16;
            }
        };
        // The one node that blurs, or null.
        const auto blurNode = [&]() -> const NodeHot* {
            const NodeHot* found = nullptr;
            for (const NodeId id : manager.backdropNodesForWindow(win.get())) {
                const NodeHot* const node = scene.hot(id);
                if (node && hasNodeFlag(node->flags, NodeFlags::Enabled)) {
                    if (found) {
                        return nullptr;
                    }
                    found = node;
                }
            }
            return found;
        };
        const auto captured = [&](OutputId output) {
            QImage image;
            return renderer.captureOutput(comp, output, image) ? image : QImage();
        };
        const auto isMixed = [](const QColor& color) {
            return color.red() > 50 && color.green() > 50 && color.blue() < 20;
        };
        const auto isRed = [](const QColor& color) {
            return color.red() > 240 && color.green() < 15;
        };

        // No panel shows, so nothing blurs.
        frames(3);
        std::uint64_t blurs = renderer.stats().liveBlurDraws;
        QCOMPARE(blurs, std::uint64_t{0});
        QVERIFY(manager.backdropNodesForWindow(win.get()).empty());

        win->show();
        frames(3);
        const NodeHot* node = blurNode();
        QVERIFY(node != nullptr);
        QCOMPARE(node->kind, NodeKind::Blur);
        QCOMPARE(node->localGeometry, (RectI{area.x + 50, area.y + 60, 240, 160}));
        QCOMPARE(node->cornerRadii, (std::array<std::uint16_t, 4>{20, 20, 20, 20}));
        QCOMPARE(node->nextSibling, manager.sceneNodeForWindow(win.get()));
        QCOMPARE(node->blur.radiusPx, comp.effectsConfig().blurRadiusPx);
        QVERIFY(panel->property("backdropBlurred").toBool());
        QVERIFY(renderer.stats().liveBlurDraws > blurs);
        {
            const QImage image = captured(out);
            QVERIFY2(isMixed(image.pixelColor(157, 140)), qPrintable(image.pixelColor(157, 140).name()));
            QVERIFY2(isRed(image.pixelColor(157, 230)), "the window outside the panel does not blur");
            QVERIFY2(isRed(image.pixelColor(157, 56)), "the row above the panel does not blur");
        }

        // An open panel that does not change costs no frame and no blur.
        frames(5);
        blurs = renderer.stats().liveBlurDraws;
        const std::uint64_t presented = manager.presentedOverlayFrameCount();
        const std::uint64_t skipped = renderer.stats().outputsSkippedNoDamage;
        frames(10);
        QCOMPARE(renderer.stats().liveBlurDraws, blurs);
        QCOMPARE(manager.presentedOverlayFrameCount(), presented);
        QCOMPARE(renderer.stats().outputsSkippedNoDamage, skipped + 20);
        // A change behind the panel blurs again, with no new frame of the overlay.
        comp.damageGlobalRect(RectI{area.x + 150, area.y + 100, 20, 20});
        frames(1);
        QVERIFY(renderer.stats().liveBlurDraws > blurs);
        QCOMPARE(manager.presentedOverlayFrameCount(), presented);

        // The blur follows the fade, the scale and the place of the panel, and the fade of its parent.
        panel->setOpacity(0.5);
        root->setOpacity(0.5);
        panel->setScale(0.5);
        panel->setX(20.4);
        frames(2);
        node = blurNode();
        QVERIFY(node != nullptr);
        QVERIFY(std::abs(node->opacity - 0.25f) < 0.001f);
        // Only full pixels of the panel: 20.4 to 140.4.
        QCOMPARE(node->localGeometry, (RectI{area.x + 61, area.y + 60, 119, 80}));
        QCOMPARE(node->cornerRadii[0], std::uint16_t{10});
        root->setOpacity(0);
        frames(2);
        QVERIFY(blurNode() == nullptr);
        root->setOpacity(1);
        panel->setOpacity(1);
        panel->setScale(1);
        panel->setX(10);

        // Two panels of one window share one blur pass.
        QQmlComponent secondCard(&qmlEngine);
        secondCard.setData(QByteArrayLiteral("import QtQuick\nItem { property bool backdropBlurred: false\n"
                                             "property real backdropRadius: 7\nx: 255; y: 20; width: 40; height: 30 }"),
                           QUrl(QStringLiteral("qrc:/test_card.qml")));
        std::unique_ptr<QQuickItem> second(qobject_cast<QQuickItem*>(secondCard.create()));
        QVERIFY(second != nullptr);
        second->setParentItem(root.get());
        frames(3);
        const std::vector<NodeId> two = manager.backdropNodesForWindow(win.get());
        QCOMPARE(two.size(), std::size_t{2});
        QCOMPARE(scene.hot(two[1])->localGeometry, (RectI{area.x + 295, area.y + 60, 40, 30}));
        QCOMPARE(scene.hot(two[1])->cornerRadii[0], std::uint16_t{7});
        blurs = renderer.stats().liveBlurDraws;
        comp.damageGlobalRect(area);
        frames(1);
        QCOMPARE(renderer.stats().liveBlurDraws, blurs + 1);
        QVERIFY(isMixed(captured(out).pixelColor(157, 140)));

        // A shader that draws the transition of one card takes the blur of that card only.
        const auto shownBlurs = [&] {
            std::vector<RectI> rects;
            for (const NodeId id : manager.backdropNodesForWindow(win.get())) {
                if (hasNodeFlag(scene.hot(id)->flags, NodeFlags::Enabled)) {
                    rects.push_back(scene.hot(id)->localGeometry);
                }
            }
            return rects;
        };
        const std::vector<RectI> both = shownBlurs();
        QCOMPARE(both.size(), std::size_t{2});
        {
            PhosphorRendering::ShaderEffect transition(second.get());
            win->update();
            frames(2);
            QCOMPARE(shownBlurs(), std::vector<RectI>{both[0]});
        }
        win->update();
        frames(2);
        QCOMPARE(shownBlurs(), both);
        // A decoration draws its card at a different place in the tree, and the effect is in the decoration.
        {
            QQmlComponent decorationType(&qmlEngine);
            decorationType.setData(
                QByteArrayLiteral("import QtQuick\nItem { property Item contentItem: null; Item { } }"),
                QUrl(QStringLiteral("qrc:/test_decoration.qml")));
            std::unique_ptr<QQuickItem> decoration(qobject_cast<QQuickItem*>(decorationType.create()));
            QVERIFY(decoration != nullptr);
            decoration->setParentItem(root.get());
            decoration->setProperty("contentItem", QVariant::fromValue(second.get()));
            PhosphorRendering::ShaderEffect transition(decoration->childItems().constFirst());
            win->update();
            frames(2);
            QCOMPARE(shownBlurs(), std::vector<RectI>{both[0]});
            // A card without glass takes no blur from the others.
            decoration->setProperty("contentItem", QVariant::fromValue(decoration->childItems().constFirst()));
            win->update();
            frames(2);
            QCOMPARE(shownBlurs(), both);
        }
        second.reset();

        // The effect can be beside the card.
        {
            PhosphorRendering::ShaderEffect transition(root.get());
            win->update();
            frames(2);
            QVERIFY(blurNode() == nullptr);
            QVERIFY(panel->property("backdropBlurred").toBool());
            transition.setVisible(false);
            frames(2);
            QVERIFY(blurNode() != nullptr);
        }

        // It follows the window to a different place, layer and output.
        handle->setMargins(QMargins(60, 40, 0, 0));
        handle->setLayer(PhosphorLayer::Layer::Top);
        frames(2);
        node = blurNode();
        QVERIFY(node != nullptr);
        QCOMPARE(node->localGeometry, (RectI{area.x + 70, area.y + 60, 240, 160}));
        QCOMPARE(node->parent, comp.layerRoot(2));
        // Both nodes follow, also the one that no panel uses now.
        QCOMPARE(node->nextSibling, two[1]);
        QCOMPARE(scene.hot(two[1])->nextSibling, manager.sceneNodeForWindow(win.get()));
        QVERIFY(isMixed(captured(out).pixelColor(157, 140)));

        // At a different output scale, the blur covers the same part of the panel.
        QVERIFY(comp.setOutputScale(out, 1.25));
        manager.onOutputChanged(out);
        frames(2);
        {
            const QImage image = captured(out);
            QVERIFY(isMixed(image.pixelColor(197, 175)));
            QVERIFY(isRed(image.pixelColor(197, 70)));
        }
        QVERIFY(comp.setOutputScale(out, 1.0));
        manager.onOutputChanged(out);

        // The overview draws the panel above its picture, with the blur.
        comp.setWorkspaceOverview(true);
        frames(2);
        blurs = renderer.stats().liveBlurDraws;
        comp.damageAllOutputs();
        frames(1);
        QVERIFY(renderer.stats().liveBlurDraws > blurs);
        comp.setWorkspaceOverview(false);
        frames(2);

        // With no blur in the settings, the panel is solid. It becomes glass again with the blur.
        EffectsConfig effects = comp.effectsConfig();
        const EffectsConfig before = effects;
        effects.blurEnabled = false;
        comp.setEffectsConfig(effects);
        frames(2);
        QVERIFY(blurNode() == nullptr);
        QVERIFY(!panel->property("backdropBlurred").toBool());
        blurs = renderer.stats().liveBlurDraws;
        QCOMPARE(captured(out).pixelColor(157, 140), QColor(0, 0, 255));
        QCOMPARE(renderer.stats().liveBlurDraws, blurs);
        effects = before;
        effects.blurRadiusPx = 20;
        effects.blurStrength = 0.8f;
        comp.setEffectsConfig(effects);
        frames(2);
        node = blurNode();
        QVERIFY(node != nullptr);
        QCOMPARE(node->blur.radiusPx, std::uint16_t{20});
        QCOMPARE(node->blur.strength, 0.8f);
        QVERIFY(isMixed(captured(out).pixelColor(157, 140)));

        // A hidden window blurs nothing, and a deleted window has no nodes.
        win->hide();
        frames(2);
        QVERIFY(blurNode() == nullptr);
        QVERIFY(isRed(captured(out).pixelColor(157, 140)));
        const std::vector<NodeId> nodes = manager.backdropNodesForWindow(win.get());
        QVERIFY(!nodes.empty());
        handle.reset();
        attach.screen = screenNamed(QStringLiteral("HEADLESS-2"));
        handle = transport->attach(win.get(), attach);
        handle->setDesiredSize(QSize(300, 200));
        win->show();
        frames(2);
        node = blurNode();
        QVERIFY(node != nullptr);
        QCOMPARE(node->localGeometry, (RectI{otherArea.x + 50, otherArea.y + 60, 240, 160}));
        QVERIFY(isMixed(captured(other).pixelColor(157, 140)));
        QVERIFY(isRed(captured(out).pixelColor(157, 140)));

        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
        handle.reset();
        QVERIFY2(blurNode() == nullptr, "a detached window blurs nothing");
        root.reset();
        win.reset();
        for (const NodeId id : nodes) {
            QVERIFY(!scene.isAlive(id));
        }

        // A panel that hides its window when it becomes glass leaves no blur.
        win.reset(transport->createWindow(create));
        QQmlComponent shy(&qmlEngine);
        shy.setData(QByteArrayLiteral("import QtQuick\nRectangle { property bool backdropBlurred: false\n"
                                      "property bool shy: true\nwidth: 200; height: 100; color: \"blue\"\n"
                                      "onBackdropBlurredChanged: if (shy) Window.window.hide() }"),
                    QUrl(QStringLiteral("qrc:/test_shy.qml")));
        root.reset(qobject_cast<QQuickItem*>(shy.create()));
        QVERIFY2(root != nullptr, qPrintable(shy.errorString()));
        root->setParentItem(win->contentItem());
        attach.screen = create.screen;
        handle = transport->attach(win.get(), attach);
        handle->setDesiredSize(QSize(300, 200));
        win->show();
        frames(3);
        QVERIFY(!win->isVisible());
        QVERIFY(blurNode() == nullptr);

        // The end of the host takes the blur of an open window away.
        root->setProperty("shy", false);
        win->show();
        frames(3);
        QVERIFY(blurNode() != nullptr);
        const std::vector<NodeId> open = manager.backdropNodesForWindow(win.get());
        manager.shutdown();
        for (const NodeId id : open) {
            QVERIFY(!scene.isAlive(id));
        }
        root.reset();
        handle.reset();
        win.reset();
    }

    void testOverlayPointerClickThroughAndModalRouting()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        GpuDevice gpu;
        QVERIFY(gpu.initNull());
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
        outSpec.width = 640;
        outSpec.height = 480;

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

        InProcessOverlayManager manager(&comp, &gpu, &renderer);
        manager.start();
        auto shutdownMgr = qScopeGuard([&]() {
            manager.shutdown();
        });

        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF224466u, "under-app"));

        auto transport = manager.createTransport();
        PhosphorLayer::WindowCreateArgs wArgs;
        wArgs.layer = PhosphorLayer::Layer::Overlay;
        wArgs.scope = QStringLiteral("test-input-overlay");

        std::unique_ptr<QQuickWindow> win(transport->createWindow(wArgs));
        QVERIFY(win != nullptr);
        OverlayEventRecorder recorder;
        win->installEventFilter(&recorder);

        PhosphorLayer::TransportAttachArgs aArgs;
        aArgs.layer = PhosphorLayer::Layer::Overlay;
        aArgs.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Left;
        aArgs.margins = QMargins(100, 80, 0, 0);
        aArgs.keyboard = PhosphorLayer::KeyboardInteractivity::None;
        aArgs.scope = wArgs.scope;

        auto handle = transport->attach(win.get(), aArgs);
        QVERIFY(handle != nullptr);
        handle->setDesiredSize(QSize(200, 150));

        // Case A: Click-through overlay (WindowTransparentForInput set) lets events reach Wayland client.
        win->setFlag(Qt::WindowTransparentForInput, true);
        win->show();
        comp.injectPointerMotionAbsolute(10, 150.0, 120.0);
        comp.injectPointerButton(11, BTN_LEFT, true);
        comp.injectPointerButton(12, BTN_LEFT, false);
        comp.injectPointerFrame();
        pump(comp, {&client});

        QCOMPARE(recorder.pressCount, 0);
        QVERIFY(client.pointerEnterCount >= 1);
        QCOMPARE(client.pointerButtonCount, 2);

        // Case B: Pointer-modal overlay (WindowTransparentForInput cleared) intercepts pointer and wheel.
        const int prevClientButtons = client.pointerButtonCount;
        const int prevClientAxis = client.pointerAxisCount;
        win->setFlag(Qt::WindowTransparentForInput, false);

        comp.injectPointerMotionAbsolute(20, 145.0, 110.0);
        comp.injectPointerButton(21, BTN_LEFT, true);
        comp.injectPointerButton(22, BTN_LEFT, false);
        comp.injectPointerAxis(23, WL_POINTER_AXIS_VERTICAL_SCROLL, 10.0);
        comp.injectPointerFrame();
        pump(comp, {&client});

        QCOMPARE(recorder.pressCount, 1);
        QCOMPARE(recorder.releaseCount, 1);
        QCOMPARE(recorder.lastPressLocal, QPointF(45.0, 30.0));
        QCOMPARE(recorder.wheelCount, 1);
        QCOMPARE(recorder.lastWheelAngleDelta, QPoint(0, -120));
        QVERIFY(client.pointerLeaveCount >= 1);
        QCOMPARE(client.pointerButtonCount, prevClientButtons);
        QCOMPARE(client.pointerAxisCount, prevClientAxis);

        handle.reset();
        win.reset();
    }

    void testEngineRuntimeCheatsheetExclusiveKeyboardAndSessionLock()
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

        const QPalette before = QGuiApplication::palette();
        const auto restorePalette = qScopeGuard([&before]() {
            QGuiApplication::setPalette(before);
        });
        QPalette light = before;
        light.setColor(QPalette::Window, QColor(250, 250, 250));
        QGuiApplication::setPalette(light);

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c");
        opts.gpuDevice = &gpu;
        opts.renderer = &renderer;

        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        auto stopController = qScopeGuard([&]() {
            controller.stop();
        });

        InProcessOverlayManager* mgr = controller.overlayManager();
        QVERIFY(mgr != nullptr);
        QVERIFY(controller.runtime() != nullptr);
        auto* overlaySvc = controller.runtime()->overlayService();
        QVERIFY(overlaySvc != nullptr);

        // Map a Wayland client behind the overlay so we verify keyboard isolation and restoration.
        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFF334455u, "bg-app"));
        QVERIFY(client.hasKeyboardFocus);

        // Warm up overlays and pump one frame so primeSurfaceRenderPipeline receives frameSwapped.
        overlaySvc->warmUpNotifications();
        QCoreApplication::processEvents();
        (void)renderer.renderFrame(comp, 16, /*forceRenderAll=*/true);
        QCoreApplication::processEvents();

        // No shell publishes its appearance here. The engine of the overlays
        // then has the dark scheme, and the palette of the application has it too.
        QTRY_VERIFY(QGuiApplication::palette().color(QPalette::Window).lightness() < 128);

        // Open the real shortcut cheatsheet on HEADLESS-1.
        QVariantMap row;
        row.insert(QStringLiteral("id"), QStringLiteral("cycle_layout"));
        row.insert(QStringLiteral("label"), QStringLiteral("Cycle Zone Layout"));
        row.insert(QStringLiteral("category"), QStringLiteral("Layouts"));
        row.insert(QStringLiteral("categoryOrder"), 1);
        row.insert(QStringLiteral("rowOrder"), 1);
        row.insert(QStringLiteral("triggers"), QStringList{QStringLiteral("Meta+Tab")});
        row.insert(QStringLiteral("assigned"), true);
        row.insert(QStringLiteral("mode"), QStringLiteral("all"));
        row.insert(QStringLiteral("description"), QStringLiteral("Cycle through zone layouts"));

        overlaySvc->showCheatsheet(QStringLiteral("HEADLESS-1"), QVariantList{row}, QStringLiteral("snapping"), true,
                                   true, true, true, false);
        QCoreApplication::processEvents();
        QVERIFY(overlaySvc->isCheatsheetVisible());

        // Render one compositor frame -> emits queued frameSwapped -> ShellHost promotes
        // the cheatsheet to KeyboardInteractivity::Exclusive.
        (void)renderer.renderFrame(comp, 32, /*forceRenderAll=*/true);
        QCoreApplication::processEvents();
        (void)renderNextFrame(gpu, renderer, comp, 48);
        QCoreApplication::processEvents();

        QVERIFY(mgr->hasExclusiveKeyboardOverlay());
        QQuickWindow* cheatsheetWin = mgr->exclusiveKeyboardWindow();
        QVERIFY(cheatsheetWin != nullptr);
        QVERIFY(!cheatsheetWin->flags().testFlag(Qt::WindowTransparentForInput));
        pump(comp, {&client});
        QVERIFY(!client.hasKeyboardFocus);

        // Regression test: focusing a background view while an exclusive overlay holds keyboard
        // must not grant wl_keyboard focus to the Wayland client.
        ViewId bgView;
        for (const ViewId vid : comp.views().ids()) {
            if (const ViewCold* vc = comp.views().cold(vid); vc && vc->appId == "bg-app") {
                bgView = vid;
                break;
            }
        }
        QVERIFY(bgView.isValid());
        comp.focusView(bgView);
        pump(comp, {&client});
        QVERIFY(!client.hasKeyboardFocus);

        QQuickItem* cheatsheetContent = findCheatsheetContent(cheatsheetWin->contentItem());
        QVERIFY2(cheatsheetContent != nullptr, "CheatsheetContent did not load in offscreen overlay window");

        // Type "zone" through real compositor evdev key injection.
        const int keysBefore = client.keyPressCount;
        auto sendEvdev = [&](std::uint32_t code, std::uint32_t t) {
            comp.injectKey(t, code, true);
            comp.injectKey(t + 1, code, false);
        };
        sendEvdev(KEY_Z, 100);
        sendEvdev(KEY_O, 110);
        sendEvdev(KEY_N, 120);
        sendEvdev(KEY_E, 130);
        pump(comp, {&client});

        QCOMPARE(cheatsheetContent->property("query").toString(), QStringLiteral("zone"));
        QCOMPARE(client.keyPressCount, keysBefore);

        // Session lock must suppress overlay key delivery.
        comp.setSessionLocked(true);
        sendEvdev(KEY_X, 140);
        QCoreApplication::processEvents();
        QCOMPARE(cheatsheetContent->property("query").toString(), QStringLiteral("zone"));
        comp.setSessionLocked(false);

        // Hiding the cheatsheet releases exclusive keyboard grab and restores client focus.
        overlaySvc->hideCheatsheet();
        QCoreApplication::processEvents();
        QVERIFY(!mgr->hasExclusiveKeyboardOverlay());
        pump(comp, {&client});
        QVERIFY(client.hasKeyboardFocus);

        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The placement engine reads the default zone colors and the color scheme
    /// from the application palette, so that palette follows the overlay theme.
    void testThePaletteFollowsTheOverlayTheme()
    {
        const QPalette before = QGuiApplication::palette();
        const auto restore = qScopeGuard([&before]() {
            QGuiApplication::setPalette(before);
        });
        QQmlEngine engine;
        auto* const theme = engine.singletonInstance<QObject*>("Phosphor.Design", "Theme");
        QVERIFY(theme != nullptr);
        theme->setProperty("followDesktop", false);
        theme->setProperty("scheme", QStringLiteral("dark"));
        new OverlayPalette(theme);
        const auto shown = [theme](const char* role) {
            return theme->property(role).value<QColor>().rgb();
        };
        QVERIFY(QGuiApplication::palette().color(QPalette::Window).lightness() < 128);

        theme->setProperty("scheme", QStringLiteral("light"));
        QTRY_VERIFY(QGuiApplication::palette().color(QPalette::Window).lightness() > 128);
        QCOMPARE(QGuiApplication::palette().color(QPalette::Highlight).rgb(), shown("accent"));

        theme->setProperty("palette", QVariantMap{{QStringLiteral("primary"), QStringLiteral("#ff8800")}});
        QTRY_COMPARE(QGuiApplication::palette().color(QPalette::Highlight).rgb(), QColor(255, 136, 0).rgb());
    }

    /// The two fonts of the compositor reach the text of the overlays, at the
    /// start and after each change.
    void testTheOverlaysUseTheFontsOfTheCompositor()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 320;
        outSpec.height = 240;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        // The bundled fonts, one for the other: no other font is sure to be there.
        AppearanceConfig appearance = comp.appearanceConfig();
        comp.setInterfaceFont("JetBrains Mono");

        InProcessOverlayManager manager(&comp, nullptr, nullptr);
        manager.start();
        auto shutdownManager = qScopeGuard([&]() {
            manager.shutdown();
        });
        const auto fonts = [](QQmlEngine& engine) {
            const auto* const metrics = engine.singletonInstance<QObject*>("Phosphor.Design", "Metrics");
            return QStringList{metrics->property("fontUi").toString(), metrics->property("fontMono").toString()};
        };
        const QString manrope = QStringLiteral("Manrope");
        const QString jetBrainsMono = QStringLiteral("JetBrains Mono");
        QQmlEngine first;
        manager.configureOverlayQmlEngine(first);
        QCOMPARE(fonts(first), (QStringList{jetBrainsMono, jetBrainsMono}));

        const auto textScale = [](QQmlEngine& engine) {
            return engine.singletonInstance<QObject*>("Phosphor.Design", "Metrics")->property("textScale").toReal();
        };
        QCOMPARE(textScale(first), 1.0);

        // An engine that starts later has the same fonts and the same text size.
        comp.setInterfaceTextScale(1.15f);
        comp.setInterfaceFont({});
        appearance.fixedWidthFont = "Manrope";
        comp.setAppearanceConfig(appearance);
        QQmlEngine second;
        manager.configureOverlayQmlEngine(second);
        manager.renderPendingOverlays(1000);
        QCOMPARE(textScale(first), 1.15);
        QCOMPARE(textScale(second), 1.15);
        // The text size alone also reaches them.
        comp.setInterfaceTextScale(0.9f);
        manager.renderPendingOverlays(1008);
        QCOMPARE(textScale(first), 0.9);
        QCOMPARE(textScale(second), 0.9);
        // 13.5 pixels round up, as in the shell.
        const QObject* const metrics = first.singletonInstance<QObject*>("Phosphor.Design", "Metrics");
        QCOMPARE(metrics->property("textHeading").toInt(), 14);
        QCOMPARE(fonts(first), (QStringList{manrope, manrope}));
        QCOMPARE(fonts(second), (QStringList{manrope, manrope}));

        // A family that is not installed is the bundled one.
        comp.setInterfaceFont("Phosphor No Such Font");
        appearance.fixedWidthFont = "Phosphor No Such Font";
        comp.setAppearanceConfig(appearance);
        manager.renderPendingOverlays(1016);
        QCOMPARE(fonts(first), (QStringList{manrope, jetBrainsMono}));
        QCOMPARE(fonts(second), (QStringList{manrope, jetBrainsMono}));
    }

    /// The font that the shell publishes, and its text size for the title bars, apply at the start and after each
    /// change. A font that is not
    /// usable, or none, gives way to the bundled font.
    void testTheOverlaysFollowTheFontOfTheShell()
    {
        // The bundled fonts have the letters of this language.
        const QLocale locale;
        const auto restoreLocale = qScopeGuard([&locale]() {
            QLocale::setDefault(locale);
        });
        QLocale::setDefault(QLocale(QLocale::English));
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 320;
        outSpec.height = 240;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        InProcessOverlayManager manager(&comp, nullptr, nullptr);
        manager.start();
        auto shutdownManager = qScopeGuard([&]() {
            manager.shutdown();
        });
        QQmlEngine engine;
        manager.configureOverlayQmlEngine(engine);
        std::uint32_t now = 1000;
        const auto overlayFont = [&]() {
            manager.renderPendingOverlays(now += 16);
            return engine.singletonInstance<QObject*>("Phosphor.Design", "Metrics")->property("fontUi").toString();
        };
        const QString manrope = QStringLiteral("Manrope");
        const QString jetBrainsMono = QStringLiteral("JetBrains Mono");

        // The stand-in for a Theme that follows a shell.
        QQmlComponent component(&engine);
        component.setData(
            "import QtQml\nQtObject { property string desktopFont: \"JetBrains Mono\"; property int "
            "desktopTextScale: 115 }",
            QUrl());
        const std::unique_ptr<QObject> theme(component.create());
        QVERIFY2(theme, qPrintable(component.errorString()));
        QCOMPARE(overlayFont(), manrope);
        new ThemeDecorations(theme.get(), &comp);
        QCOMPARE(comp.interfaceFont(), std::string("JetBrains Mono"));
        QCOMPARE(overlayFont(), jetBrainsMono);
        QCOMPARE(comp.decorationStyle().textScale, 1.15f);
        const std::uint64_t sizeRevision = comp.decorationStyle().themeRevision;
        theme->setProperty("desktopTextScale", 90);
        QCOMPARE(comp.decorationStyle().textScale, 0.9f);
        QVERIFY(comp.decorationStyle().themeRevision > sizeRevision);

        // A change of the shell draws the title bars again.
        const std::uint64_t revision = comp.decorationStyle().themeRevision;
        theme->setProperty("desktopFont", QStringLiteral("Phosphor No Such Font"));
        QCOMPARE(comp.interfaceFont(), std::string());
        QVERIFY(comp.decorationStyle().themeRevision > revision);
        QCOMPARE(overlayFont(), manrope);

        theme->setProperty("desktopFont", jetBrainsMono);
        QCOMPARE(overlayFont(), jetBrainsMono);
        // The shell ends.
        theme->setProperty("desktopFont", QString());
        QCOMPARE(overlayFont(), manrope);
        theme->setProperty("desktopTextScale", 0);
        QCOMPARE(comp.decorationStyle().textScale, 1.0f);
    }

    /// A QML Timer is a pause animation. It keeps its time when another
    /// animation starts, also after many frames in which none ran.
    void testAnAnimationThatStartsDoesNotEndARunningPause()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        OutputSpec outSpec;
        outSpec.name = "HEADLESS-1";
        outSpec.width = 320;
        outSpec.height = 240;
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{outSpec})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        InProcessOverlayManager manager(&comp, nullptr, nullptr);
        manager.start();
        auto shutdownManager = qScopeGuard([&]() {
            manager.shutdown();
        });
        std::uint32_t now = 1000;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                manager.renderPendingOverlays(now += 16);
                QCoreApplication::processEvents();
            }
        };
        frames(1000);

        QPauseAnimation pause(5000);
        pause.start();
        frames(2);
        QVariantAnimation fade;
        fade.setStartValue(0.0);
        fade.setEndValue(1.0);
        fade.setDuration(160);
        fade.start();
        frames(5);
        QCOMPARE(pause.state(), QAbstractAnimation::Running);
        QVERIFY(pause.currentTime() < 2000);
        QCOMPARE(fade.state(), QAbstractAnimation::Running);
        frames(10);
        QCOMPARE(fade.state(), QAbstractAnimation::Stopped);
        QCOMPARE(pause.state(), QAbstractAnimation::Running);
    }

    /// A window without an icon of its own shows the icon that its app installs.
    void testIconsOfTheSystem()
    {
        QTemporaryDir data;
        QVERIFY(data.isValid());
        const QDir root(data.path());
        QVERIFY(root.mkpath(QStringLiteral("icons/hicolor/32x32/apps")));
        const QByteArray previous = qgetenv("XDG_DATA_DIRS");
        const QByteArray home = qgetenv("HOME");
        qputenv("XDG_DATA_DIRS", data.path().toUtf8());
        const auto restore = qScopeGuard([&] {
            previous.isNull() ? qunsetenv("XDG_DATA_DIRS") : qputenv("XDG_DATA_DIRS", previous);
            home.isNull() ? qunsetenv("HOME") : qputenv("HOME", home);
        });
        QVERIFY(root.mkpath(QStringLiteral(".icons")));
        qputenv("HOME", data.path().toUtf8());
        auto* const integration = PhosphorPlatformIntegration::instance();
        QVERIFY(integration);
        const std::unique_ptr<QPlatformTheme> theme(integration->createPlatformTheme(QString()));
        const QStringList folders = theme->themeHint(QPlatformTheme::IconThemeSearchPaths).toStringList();
        QVERIFY(folders.contains(root.filePath(QStringLiteral("icons"))));
        QCOMPARE(folders.first(), root.filePath(QStringLiteral(".icons")));
        // The application of this test runs on the platform of the compositor.
        QCOMPARE(QGuiApplication::platformName(), QStringLiteral("phosphor"));
        QCOMPARE(QIcon::fallbackThemeName(), QStringLiteral("hicolor"));

        // A window has the icon of its app when its client gives none.
        QImage icon(32, 32, QImage::Format_ARGB32_Premultiplied);
        icon.fill(Qt::red);
        const QString iconFile = root.filePath(QStringLiteral("app.png"));
        QVERIFY(icon.save(iconFile));
        QVERIFY(root.mkpath(QStringLiteral("applications")));
        QFile desktop(root.filePath(QStringLiteral("applications/org.example.icon.desktop")));
        QVERIFY(desktop.open(QIODevice::WriteOnly));
        desktop.write("[Desktop Entry]\nType=Application\nName=Icon\nIcon=" + iconFile.toUtf8() + "\n");
        desktop.close();
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{OutputSpec{.name = "OUT-1", .width = 800, .height = 600, .scale = 1.0}})));
        const ViewId known =
            comp.createXwaylandView(SurfaceId{}, RectI{0, 0, 300, 200}, "Known", "org.example.icon", ViewSizeHints{});
        const ViewId unknown =
            comp.createXwaylandView(SurfaceId{}, RectI{0, 0, 300, 200}, "Unknown", "org.example.none", ViewSizeHints{});
        const QImage found = SsdChromeCache::windowIcon(comp, known, 2.0);
        QCOMPARE(found.size(), QSize(32, 32));
        QCOMPARE(found.pixelColor(16, 16), QColor(Qt::red));
        QVERIFY(SsdChromeCache::windowIcon(comp, unknown, 2.0).isNull());
        // An app id that is a path does not make the compositor open the file.
        const ViewId path = comp.createXwaylandView(SurfaceId{}, RectI{0, 0, 300, 200}, "Path", iconFile.toStdString(),
                                                    ViewSizeHints{});
        QVERIFY(SsdChromeCache::windowIcon(comp, path, 2.0).isNull());

        // For the name "dashed-tool" the icon theme also gives the icon "dashed". The desktop file comes first.
        QFile index(root.filePath(QStringLiteral("icons/hicolor/index.theme")));
        QVERIFY(index.open(QIODevice::WriteOnly));
        index.write("[Icon Theme]\nName=Hicolor\nDirectories=32x32/apps\n[32x32/apps]\nSize=32\nType=Fixed\n");
        index.close();
        QImage other(32, 32, QImage::Format_ARGB32_Premultiplied);
        other.fill(Qt::blue);
        QVERIFY(other.save(root.filePath(QStringLiteral("icons/hicolor/32x32/apps/dashed.png"))));
        QVERIFY(QFile::copy(desktop.fileName(), root.filePath(QStringLiteral("applications/dashed-tool.desktop"))));
        const QStringList searchPaths = QIcon::themeSearchPaths();
        const auto restorePaths = qScopeGuard([&] {
            QIcon::setThemeSearchPaths(searchPaths);
        });
        QIcon::setThemeSearchPaths({root.filePath(QStringLiteral("icons"))});
        QVERIFY(!QIcon::fromTheme(QStringLiteral("dashed-tool")).isNull());
        const ViewId dashed =
            comp.createXwaylandView(SurfaceId{}, RectI{0, 0, 300, 200}, "Dashed", "dashed-tool", ViewSizeHints{});
        QCOMPARE(SsdChromeCache::windowIcon(comp, dashed, 2.0).pixelColor(16, 16), QColor(Qt::red));

        // The window switcher and the overview take the icons from here. An app without an icon gets the one for a
        // program.
        other.fill(Qt::green);
        QVERIFY(other.save(root.filePath(QStringLiteral("icons/hicolor/32x32/apps/application-x-executable.png"))));
        QIcon::setThemeSearchPaths({root.filePath(QStringLiteral("icons"))});
        WindowIconProvider provider(&comp);
        const QString unknownId = QUrl(WindowIconProvider::urlOf(comp, unknown)).path().mid(1);
        QCOMPARE(provider.requestImage(unknownId, nullptr, QSize(32, 32)).pixelColor(16, 16), QColor(Qt::green));

        // QML keeps the image of a source, so a window that names its app late gets a new source.
        const QString source = WindowIconProvider::urlOf(comp, dashed);
        QCOMPARE(WindowIconProvider::urlOf(comp, dashed), source);
        comp.views().cold(dashed)->appId = "a/b c";
        QVERIFY(WindowIconProvider::urlOf(comp, dashed) != source);
        QCOMPARE(QUrl(WindowIconProvider::urlOf(comp, dashed)).path().section(QLatin1Char('/'), 1, 1),
                 QString::number(dashed.raw));

        // A lookup without a result does not run again for each frame, and finds the icon that the user installs.
        QVERIFY(
            QFile::copy(desktop.fileName(), root.filePath(QStringLiteral("applications/org.example.none.desktop"))));
        SsdChromeCache::setMissingIconAge(std::chrono::hours(1));
        const auto restoreAge = qScopeGuard([] {
            SsdChromeCache::setMissingIconAge(SsdChromeCache::kMissingIconAge);
        });
        QVERIFY(SsdChromeCache::windowIcon(comp, unknown, 2.0).isNull());
        SsdChromeCache::setMissingIconAge(std::chrono::milliseconds(0));
        QVERIFY(!SsdChromeCache::windowIcon(comp, unknown, 2.0).isNull());
    }

    /// The switcher shows after a time, with the windows of the compositor, and a press on one gives it the focus.
    void testWindowSwitcher()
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
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{OutputSpec{.name = "HEADLESS-1", .width = 1280, .height = 720}})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c-switcher");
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
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFFFF0000u, "first"));
        SimpleClient other;
        QVERIFY(other.connect(comp.display().socketName()));
        pump(comp, {&other});
        QVERIFY(mapToplevel(comp, other, 640, 480, 0xFF0000FFu, "second"));
        QCOMPARE(comp.views().size(), std::size_t{2});
        const ViewId first = comp.views().ids()[0];
        const ViewId second = comp.views().ids()[1];
        comp.focusView(first);
        comp.focusView(second);

        std::uint32_t now = 16;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderer.renderFrame(comp, now, /*forceRenderAll=*/true);
                QCoreApplication::processEvents();
                now += 16;
            }
        };
        constexpr std::uint32_t kAlt = 56;
        SwitcherView* const view = controller.switcherView();
        QVERIFY(view != nullptr);
        const auto hold = [&] {
            comp.injectKey(now, kAlt, true);
            (void)comp.executeBindAction("switch-windows");
        };
        const auto release = [&] {
            comp.injectKey(now, kAlt, false);
        };
        frames(2);

        // A press that ends before the delay shows nothing, also not when the delay is over. A slow machine can need
        // longer than the real delay for the two frames.
        view->setShowDelay(std::numeric_limits<int>::max());
        hold();
        frames(2);
        QVERIFY(!view->model());
        release();
        QCOMPARE(comp.activeView(), first);
        view->setShowDelay(0);
        frames(2);
        QVERIFY(!view->model());
        view->setShowDelay(SwitcherView::kShowDelayMs);

        // A held key shows the switcher over a fullscreen window.
        QVERIFY(comp.setViewFullscreen(first, true));
        hold();
        QTRY_VERIFY(view->model());
        frames(2);
        const SwitcherModel* const model = view->model();
        QCOMPARE(model->rowCount(), 2);
        QCOMPARE(model->current(), 1);
        QCOMPARE(model->windows()[0].view, first);
        QVERIFY2(!model->windows()[0].picture.isEmpty(), "each window has a picture");
        QVERIFY(!model->windows()[1].picture.isEmpty());
        const RectI place = view->geometry();
        QVERIFY(std::abs(place.x + place.width / 2 - 640) <= 1);
        QVERIFY(std::abs(place.y + place.height / 2 - 360) <= 1);
        // The panel is glass: a blur is directly behind it, with its place and its corners.
        const auto glass = [&comp]() {
            std::pmr::vector<DrawListEntry> entries;
            comp.scene().flatten(comp.scene().root(), RectI{0, 0, 1280, 720}, entries);
            std::erase_if(entries, [](const DrawListEntry& entry) {
                return entry.kind != NodeKind::Blur || entry.surface.isValid();
            });
            return entries;
        };
        const auto blurs = glass();
        QCOMPARE(blurs.size(), std::size_t{1});
        QVERIFY(blurs[0].blur.isActive() && blurs[0].cornerRadii[0] > 0);
        QVERIFY(std::abs(blurs[0].globalGeometry.x - place.x) <= 1);
        QVERIFY(std::abs(blurs[0].globalGeometry.y - place.y) <= 1);
        QVERIFY(std::abs(blurs[0].globalGeometry.width - place.width) <= 1);
        QVERIFY(std::abs(blurs[0].globalGeometry.height - place.height) <= 1);

        // A window that closes leaves the row.
        QVERIFY(comp.setViewMinimized(second, true));
        frames(1);
        QVERIFY2(model->windows()[1].minimized, "a minimized window stays, dim");

        // A press on the first window: it is in the left half of the switcher.
        comp.injectPointerMotionAbsolute(now, place.x + place.width / 4.0, place.y + 60.0);
        frames(1);
        const auto click = [&] {
            comp.injectPointerButton(now, BTN_LEFT, true);
            comp.injectPointerButton(now + 1, BTN_LEFT, false);
            QCoreApplication::processEvents();
        };
        click();
        QCOMPARE(comp.activeView(), first);
        QVERIFY(!view->model());
        QVERIFY2(comp.input().pointerFocus().isValid(), "the window under the switcher has the pointer again");
        QVERIFY2(glass().empty(), "the blur goes away with the switcher");
        release();
        QVERIFY(comp.views().hot(second)->minimized);

        // The switcher opens under a pointer that does not move, and the press is on it.
        hold();
        QTRY_VERIFY(view->model());
        frames(2);
        (void)comp.executeBindAction("switch-windows");
        (void)comp.executeBindAction("switch-windows");
        QCOMPARE(view->model()->current(), 1);
        click();
        QVERIFY(!view->model());
        release();
        QVERIFY2(comp.views().hot(second)->minimized, "the press picked the first window");
        QCOMPARE(comp.activeView(), first);

        // The switcher gets smaller when a window closes. A press beside it ends the switch. A screen reader hears each
        // window that becomes the selected one, also when it takes the place of a window that closed. The windows have
        // no title, so it hears their application ids, and the switcher shows them.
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
        hold();
        QTRY_VERIFY(view->model());
        frames(2);
        QCOMPARE(spoken.size(), 1);
        QCOMPARE(spoken.back(), QStringLiteral("second, minimized"));
        QCOMPARE(view->model()->currentTitle(), QStringLiteral("second"));
        const int width = view->geometry().width;
        const double edge = view->geometry().x + 4.0;
        comp.injectPointerMotionAbsolute(now, edge, view->geometry().y + 60.0);
        comp.views().hot(second)->mapped = false;
        frames(1);
        QCOMPARE(view->model()->rowCount(), 1);
        QCOMPARE(spoken.size(), 2);
        QCOMPARE(spoken.back(), QStringLiteral("first"));
        QTRY_VERIFY(view->geometry().width < width);
        QVERIFY(edge < view->geometry().x);
        click();
        QVERIFY2(!view->model(), "the pointer did not move, but the press is beside the switcher now");
        comp.views().hot(second)->mapped = true;
        comp.endWindowSwitch(false);
        release();

        // The lock of the session takes the switcher away.
        hold();
        QTRY_VERIFY(view->model());
        comp.setSessionLocked(true);
        QVERIFY(!view->model());
        release();
        comp.setSessionLocked(false);

        // A text with line breaks takes one line, also when the picture stays the same.
        comp.focusView(first);
        hold();
        QTRY_VERIFY(view->model());
        frames(2);
        const ViewId selected = view->model()->windows()[static_cast<std::size_t>(view->model()->current())].view;
        const int height = view->geometry().height;
        comp.views().cold(selected)->appId = "an\napp";
        frames(3);
        QCOMPARE(view->model()->currentTitle(), QStringLiteral("an app"));
        QCOMPARE(view->geometry().height, height);
        comp.views().cold(selected)->title = "one\ntwo\nthree";
        frames(3);
        QCOMPARE(view->model()->currentTitle(), QStringLiteral("one two three"));
        QCOMPARE(view->geometry().height, height);

        // A screen reader hears the title of a window that has one.
        comp.endWindowSwitch(false);
        release();
        hold();
        QTRY_VERIFY(view->model());
        frames(2);
        const SwitcherModel::Window& titled =
            view->model()->windows()[static_cast<std::size_t>(view->model()->current())];
        QCOMPARE(titled.view, selected);
        QCOMPARE(spoken.back(),
                 QStringLiteral("one two three") + (titled.minimized ? QStringLiteral(", minimized") : QString()));

        // The springs of the switcher follow the reduced motion of the compositor.
        comp.endWindowSwitch(false);
        release();
        QCOMPARE(controller.overviewView()->motion()->property("reduced").toBool(), false);
        comp.setReducedMotion(true);
        hold();
        QTRY_VERIFY(view->model());
        QCOMPARE(controller.overviewView()->motion()->property("reduced").toBool(), true);

        // The pictures belong to the GPU device, so a reset of the device takes the switcher away.
        frames(2);
        QVERIFY(renderer.recoverFromDeviceLoss(comp));
        QVERIFY(!view->model());
        QVERIFY(!comp.windowSwitch().active);
        release();
        frames(2);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }

    /// The destructor of QWindow hides a visible window. An overlay that is only a QWindow by then gives up the pointer
    /// and the keyboard. The address sanitizer build checks that nothing uses it as a QQuickWindow.
    void testAVisibleOverlayIsDestroyed()
    {
        Compositor comp;
        QpaSyncObserverCtx obsCtx{nullptr};
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{OutputSpec{.name = "HEADLESS-1", .width = 640, .height = 480}})));
        const auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        InProcessOverlayManager manager(&comp, nullptr, nullptr);
        manager.start();
        const auto shutdownManager = qScopeGuard([&]() {
            manager.shutdown();
        });
        const auto transport = manager.createTransport();
        PhosphorLayer::WindowCreateArgs create;
        for (QScreen* const screen : QGuiApplication::screens()) {
            if (screen->name() == QLatin1String("HEADLESS-1")) {
                create.screen = screen;
            }
        }
        QVERIFY(create.screen != nullptr);
        create.layer = PhosphorLayer::Layer::Overlay;
        create.scope = QStringLiteral("test-destroyed-overlay");
        PhosphorLayer::TransportAttachArgs attach;
        attach.screen = create.screen;
        attach.layer = create.layer;
        attach.scope = create.scope;
        attach.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Left;
        attach.keyboard = PhosphorLayer::KeyboardInteractivity::Exclusive;

        std::unique_ptr<QQuickWindow> win(transport->createWindow(create));
        QVERIFY(win != nullptr);
        const auto handle = transport->attach(win.get(), attach);
        QVERIFY(handle != nullptr);
        handle->setDesiredSize(QSize(200, 120));
        QVERIFY(!manager.hasExclusiveKeyboardOverlay());
        win->show();
        QVERIFY(manager.hasExclusiveKeyboardOverlay());
        QCOMPARE(manager.exclusiveKeyboardWindow(), win.get());
        // The enter and leave events of the pointer.
        struct Crossings : QObject
        {
            int enters = 0;
            int leaves = 0;
            bool eventFilter(QObject*, QEvent* event) override
            {
                enters += event->type() == QEvent::Enter ? 1 : 0;
                leaves += event->type() == QEvent::Leave ? 1 : 0;
                return false;
            }
        } crossings;
        win->installEventFilter(&crossings);
        comp.injectPointerMotionAbsolute(16, 50, 50);
        QCOMPARE(crossings.enters, 1);

        win.reset();
        QCOMPARE(crossings.leaves, 1);
        QCOMPARE(manager.overlayWindowCount(), std::size_t{0});
        QVERIFY(!manager.hasExclusiveKeyboardOverlay());
        comp.injectPointerMotionAbsolute(32, 60, 60);
    }

    void testPicturesEndWithTheirDevice_data()
    {
        QTest::addColumn<bool>("reset");
        QTest::newRow("the device resets") << true;
        QTest::newRow("the program ends") << false;
    }

    /// A closed switcher keeps its pictures until the event loop deletes its window. Their GPU memory goes before the
    /// device does.
    void testPicturesEndWithTheirDevice()
    {
        QFETCH(const bool, reset);
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());
        // The error count of the device starts again after a reset, so the messages count here.
        static int errors;
        static QtMessageHandler previous;
        errors = 0;
        previous = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& context, const QString& text) {
            errors += text.contains(QLatin1String("Vulkan validation ERROR")) ? 1 : 0;
            previous(type, context, text);
        });
        const auto endHandler = qScopeGuard([] {
            qInstallMessageHandler(previous);
        });

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true)) {
            QSKIP("Vulkan unavailable in test environment");
        }
        if (!gpu.capabilities().validationEnabled) {
            QSKIP("No Vulkan validation layers");
        }
        auto shutdownGpu = qScopeGuard([&]() {
            gpu.shutdown();
        });
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        auto shutdownRenderer = qScopeGuard([&]() {
            renderer.shutdown();
        });
        QpaSyncObserverCtx obsCtx{&renderer};
        Compositor comp;
        comp.setObserver(CompositorObserver{
            &obsCtx,
            &syncQpaOutputAdded,
            &syncQpaOutputUpdated,
            &syncQpaOutputRemoved,
            &syncQpaSurfaceDestroyed,
        });
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{OutputSpec{.name = "HEADLESS-1", .width = 1280, .height = 720}})));
        auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c-pictures");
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
        QVERIFY(mapToplevel(comp, client, 640, 480, 0xFFFF0000u, "first"));
        SimpleClient other;
        QVERIFY(other.connect(comp.display().socketName()));
        pump(comp, {&other});
        QVERIFY(mapToplevel(comp, other, 640, 480, 0xFF0000FFu, "second"));

        std::uint32_t now = 16;
        const auto frames = [&](int count) {
            for (int i = 0; i < count; ++i) {
                (void)renderer.renderFrame(comp, now, /*forceRenderAll=*/true);
                QCoreApplication::processEvents();
                now += 16;
            }
        };
        const auto showSwitcher = [&] {
            comp.injectKey(now, 56 /* Alt */, true);
            (void)comp.executeBindAction("switch-windows");
            QTRY_VERIFY(controller.switcherView()->model());
            frames(2);
            QVERIFY(!controller.switcherView()->model()->windows()[0].picture.isEmpty());
        };
        frames(2);
        showSwitcher();
        if (reset) {
            QVERIFY(renderer.recoverFromDeviceLoss(comp));
            comp.injectKey(now, 56, false);
            QCOMPARE(errors, 0);
            // The new device has pictures of its own.
            showSwitcher();
        }
        stopController.dismiss();
        controller.stop();
        shutdownComp.dismiss();
        comp.shutdown();
        shutdownRenderer.dismiss();
        renderer.shutdown();
        shutdownGpu.dismiss();
        gpu.shutdown();
        QCOMPARE(errors, 0);
    }

    /// The list keeps its rows when a window closes, and a new title does not move the selection.
    void testSwitcherModel()
    {
        const auto window = [](std::uint64_t id, const char* title) {
            SwitcherModel::Window made;
            made.view = ViewId{id};
            made.title = QString::fromLatin1(title);
            return made;
        };
        SwitcherModel model;
        model.setWindows({window(1, "a"), window(2, "b"), window(3, "c")}, 2);
        const QSignalSpy current(&model, &SwitcherModel::currentChanged);
        const QSignalSpy title(&model, &SwitcherModel::currentTitleChanged);
        const QSignalSpy selected(&model, &SwitcherModel::currentWindowChanged);
        const QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
        const QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);

        model.setWindows({window(1, "a"), window(2, "b"), window(3, "new")}, 2);
        QCOMPARE(title.count(), 1);
        QCOMPARE(current.count(), 0);

        model.setWindows({window(1, "a"), window(3, "new")}, 1);
        QCOMPARE(removed.count(), 1);
        QCOMPARE(reset.count(), 0);
        QCOMPARE(current.count(), 1);
        QCOMPARE(title.count(), 1);
        QCOMPARE(model.currentTitle(), QStringLiteral("new"));
        QCOMPARE(selected.count(), 0);

        // The next window takes the place of the selected one, with the same title.
        model.setWindows({window(1, "a"), window(3, "new"), window(4, "new")}, 1);
        model.setWindows({window(1, "a"), window(4, "new")}, 1);
        QCOMPARE(current.count(), 1);
        QCOMPARE(title.count(), 1);
        QCOMPARE(selected.count(), 1);

        model.setWindows({}, -1);
        QCOMPARE(model.rowCount(), 0);
        QCOMPARE(title.count(), 2);
    }

    /// With the default configuration, each key has one meaning: the engine and the compositor share one table.
    void testDefaultKeysHaveOneMeaning()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(
            std::vector<OutputSpec>{OutputSpec{.name = "HEADLESS-1", .width = 1280, .height = 720, .scale = 1.0}})));
        const auto shutdownComp = qScopeGuard([&]() {
            comp.shutdown();
        });
        PhosphorConfigManager config(env.dir.filePath(QStringLiteral("missing.json")));
        QVERIFY(config.reload());
        config.applyTo(comp);

        PlacementControllerOptions opts;
        opts.appDirectoryName = QStringLiteral("test-phosphor-p7c");
        PlacementController controller(&comp, opts);
        QVERIFY(controller.start());
        const auto stopController = qScopeGuard([&]() {
            controller.stop();
        });

        std::map<std::pair<std::uint32_t, std::uint32_t>, std::string> owners;
        int engineKeys = 0;
        for (const Keybind& bind : comp.input().binds()) {
            if (bind.trigger != BindTriggerKind::Key) {
                continue;
            }
            engineKeys += bind.isShortcut ? 1 : 0;
            const auto [it, inserted] = owners.try_emplace({bind.mods, bind.keysym}, bind.id);
            QVERIFY2(inserted,
                     qPrintable(QStringLiteral("%1 and %2 have the same key")
                                    .arg(QString::fromStdString(it->second), QString::fromStdString(bind.id))));
        }
        QVERIFY(engineKeys > 0);

        std::uint32_t powerMods = 0;
        std::uint32_t powerKeysym = 0;
        QVERIFY(parseKeyCombo("Super+Escape", powerMods, powerKeysym));
        const auto powerIt = owners.find({powerMods, powerKeysym});
        QVERIFY(powerIt != owners.end());
        QCOMPARE(powerIt->second, std::string("default-power"));

        std::uint32_t editorMods = 0;
        std::uint32_t editorKeysym = 0;
        QVERIFY(parseKeyCombo("Meta+Shift+E", editorMods, editorKeysym));
        const auto editorIt = owners.find({editorMods, editorKeysym});
        QVERIFY(editorIt != owners.end());
        QCOMPARE(editorIt->second, std::string("open_editor"));

        // A key that the user gives to the engine goes before a default bind, also after a reload of the
        // configuration. A key in the configuration of the user goes before both.
        const auto owner = [&comp](std::string_view id) {
            const auto& binds = comp.input().binds();
            const auto it = std::find_if(binds.begin(), binds.end(), [&binds, id](const Keybind& bind) {
                const auto wanted = std::find_if(binds.begin(), binds.end(), [id](const Keybind& other) {
                    return other.id == id;
                });
                return wanted != binds.end() && bind.trigger == BindTriggerKind::Key && bind.mods == wanted->mods
                    && bind.keysym == wanted->keysym;
            });
            return it == binds.end() ? std::string() : it->id;
        };
        const auto def = std::find_if(comp.input().binds().begin(), comp.input().binds().end(), [](const Keybind& b) {
            return b.id == "default-workspace-1";
        });
        QVERIFY(def != comp.input().binds().end());
        const std::uint32_t mods = def->mods;
        const std::uint32_t keysym = def->keysym;
        comp.input().registerShortcutBind("engine-choice", mods, keysym);
        QCOMPARE(owner("default-workspace-1"), std::string("engine-choice"));
        config.applyTo(comp);
        QCOMPARE(owner("default-workspace-1"), std::string("engine-choice"));
        Keybind own;
        own.id = "user-choice";
        own.mods = mods;
        own.keysym = keysym;
        own.action = "overview";
        comp.input().addUserBind(own);
        QCOMPARE(owner("default-workspace-1"), std::string("user-choice"));
    }

    /// The shell shows the shortcuts when it can, and the engine shows them when it cannot.
    void testShellCheatsheetFallsBack()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("shell.sock"));
        QString result;
        const auto ask = [&](int wait = 5000) {
            ShellCheatsheet sheet(path);
            result.clear();
            sheet.setHandlers({
                .accepted =
                    [&result] {
                        result = QStringLiteral("shell");
                    },
                .fallback =
                    [&result](const QString& screenId) {
                        result = screenId;
                    },
            });
            sheet.toggle(QStringLiteral("screen-id"), QStringLiteral("DP-1"));
            (void)QTest::qWaitFor(
                [&result] {
                    return !result.isEmpty();
                },
                wait);
            return result;
        };
        QCOMPARE(ask(), QStringLiteral("screen-id"));

        PhosphorIpc::IpcRouter shell;
        ShellFixture target;
        QVERIFY(shell.registerTarget(QStringLiteral("cheatsheet"), &target));
        QVERIFY(shell.start(path));
        QCOMPARE(ask(), QStringLiteral("shell"));
        QCOMPARE(target.screens, QStringList{QStringLiteral("DP-1")});
        const auto refuse = [&](const char* code, int wait = 5000) {
            target.error = QString::fromLatin1(code);
            return ask(wait);
        };
        // The shell is there, and no sheet may cover its lock or its dialog.
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::SessionLocked), QStringLiteral("shell"));
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::DialogOpen), QStringLiteral("shell"));
        // The shell cannot show the sheet.
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::NoOutput), QStringLiteral("screen-id"));
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::Unavailable), QStringLiteral("screen-id"));
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::CallFailed), QStringLiteral("screen-id"));
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::NotSupported), QStringLiteral("screen-id"));
        // The call can have run.
        QCOMPARE(refuse(PhosphorIpc::ErrorCode::CallAbandoned, 500), QString());

        // A shell that does not know the function, and one that does not know the target.
        QObject other;
        shell.unregisterTarget(QStringLiteral("cheatsheet"));
        QVERIFY(shell.registerTarget(QStringLiteral("cheatsheet"), &other));
        QCOMPARE(ask(), QStringLiteral("screen-id"));
        shell.unregisterTarget(QStringLiteral("cheatsheet"));
        QCOMPARE(ask(), QStringLiteral("screen-id"));
        shell.stop();

        // The shell gets the request and goes away with no answer, so no sheet opens a second time.
        QLocalServer mute;
        QVERIFY(mute.listen(path));
        bool asked = false;
        QObject::connect(&mute, &QLocalServer::newConnection, &mute, [&] {
            QLocalSocket* const socket = mute.nextPendingConnection();
            QObject::connect(socket, &QLocalSocket::readyRead, socket, [&asked, socket] {
                asked = true;
                socket->abort();
            });
        });
        QCOMPARE(ask(500), QString());
        QVERIFY(asked);
    }

    /// A shell that does not answer blocks the key for 5 s only.
    void testShellCheatsheetWaitLimit()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("shell.sock"));
        QLocalServer mute;
        QVERIFY(mute.listen(path));
        int requests = 0;
        QLocalSocket* last = nullptr;
        QByteArray lastRequest;
        QObject::connect(&mute, &QLocalServer::newConnection, &mute, [&] {
            QLocalSocket* const socket = mute.nextPendingConnection();
            QObject::connect(socket, &QLocalSocket::readyRead, socket, [&, socket] {
                ++requests;
                last = socket;
                lastRequest = socket->readAll();
            });
        });

        std::chrono::steady_clock::time_point now{};
        int fallbacks = 0;
        ShellCheatsheet sheet(path, nullptr, [&now] {
            return now;
        });
        sheet.setHandlers({
            .accepted = [] { },
            .fallback =
                [&fallbacks](const QString&) {
                    ++fallbacks;
                },
        });
        const auto toggle = [&sheet] {
            sheet.toggle(QStringLiteral("screen-id"), QStringLiteral("DP-1"));
        };
        const auto refuse = [&] {
            const QJsonObject request = QJsonDocument::fromJson(lastRequest).object();
            const QJsonObject reply{{QStringLiteral("id"), request.value(QLatin1String("id"))},
                                    {QStringLiteral("type"), QStringLiteral("error")},
                                    {QStringLiteral("code"), QStringLiteral("UNAVAILABLE")},
                                    {QStringLiteral("message"), QStringLiteral("The shell shows no surfaces now.")}};
            last->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
            last->flush();
        };
        toggle();
        QTRY_COMPARE(requests, 1);

        // Just before the limit the first request still waits, so the key does nothing.
        now += std::chrono::milliseconds(4999);
        const auto clients = [&sheet] {
            return sheet.findChildren<PhosphorIpc::IpcClient*>().size();
        };
        toggle();
        QCOMPARE(clients(), 1);

        // At the limit the key makes a new request. The first one answers at the same time as the key comes, and its
        // refusal has no effect on the new one.
        now += std::chrono::milliseconds(1);
        refuse();
        toggle();
        QCOMPARE(clients(), 2);
        QTRY_COMPARE(requests, 2);
        QCOMPARE(fallbacks, 0);

        // The refusal that comes after the limit opens no second sheet.
        now += std::chrono::seconds(5);
        refuse();
        QTRY_COMPARE(last->state(), QLocalSocket::UnconnectedState);
        QCOMPARE(fallbacks, 0);
    }

    void testInProcessThumbnailTextureImport()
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
        outSpec.width = 320;
        outSpec.height = 240;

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

        InProcessOverlayManager manager(&comp, &gpu, &renderer);
        manager.start();
        auto shutdownMgr = qScopeGuard([&]() {
            manager.shutdown();
        });

        SimpleClient client;
        QVERIFY(client.connect(comp.display().socketName()));
        pump(comp, {&client});
        QVERIFY(mapToplevel(comp, client, 160, 120, 0xFF00CC44u, "thumb-app"));

        QVERIFY(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true) >= 1);

        ViewId targetView;
        for (const ViewId vid : comp.views().ids()) {
            if (const ViewCold* vc = comp.views().cold(vid); vc && vc->appId == "thumb-app") {
                targetView = vid;
                break;
            }
        }
        QVERIFY(targetView.isValid());

        QRhiTexture* srcTex = renderer.surfaceTextureForView(comp, targetView);
        QVERIFY(srcTex != nullptr);

        auto presentation = manager.createPresentationHost();
        QString revealedUrl;
        const QString handle = QStringLiteral("view-thumb-1");
        QVERIFY(presentation->importThumbnailTexture(handle, srcTex, [&](const QString& url) {
            revealedUrl = url;
        }));
        QVERIFY(revealedUrl.startsWith(QStringLiteral("image://phosphor-inproc-thumb/")));
        QCOMPARE(presentation->thumbnailUrlFor(handle), revealedUrl);

        // Render the imported thumbnail through a real QML Image inside an offscreen overlay
        // to exercise InProcessThumbnailProvider / BorrowedRhiSGTexture lifetime and pixels.
        auto transport = manager.createTransport();
        PhosphorLayer::WindowCreateArgs wArgs;
        wArgs.layer = PhosphorLayer::Layer::Overlay;
        wArgs.scope = QStringLiteral("test-thumb-overlay");
        std::unique_ptr<QQuickWindow> thumbWin(transport->createWindow(wArgs));
        QVERIFY(thumbWin != nullptr);
        thumbWin->setColor(Qt::transparent);

        QQmlEngine qmlEngine;
        presentation->configureQmlEngine(qmlEngine);
        QQmlComponent imgComp(&qmlEngine);
        const QByteArray qmlSrc =
            QByteArrayLiteral("import QtQuick\nImage { width: 120; height: 90; asynchronous: false; source: \"")
            + revealedUrl.toUtf8() + QByteArrayLiteral("\" }\n");
        imgComp.setData(qmlSrc, QUrl(QStringLiteral("qrc:/test_thumb_image.qml")));
        QVERIFY2(imgComp.isReady(), qPrintable(imgComp.errorString()));
        std::unique_ptr<QQuickItem> imgItem(qobject_cast<QQuickItem*>(imgComp.create()));
        QVERIFY(imgItem != nullptr);
        imgItem->setParentItem(thumbWin->contentItem());

        PhosphorLayer::TransportAttachArgs aArgs;
        aArgs.layer = PhosphorLayer::Layer::Overlay;
        aArgs.anchors = PhosphorLayer::Anchor::Top | PhosphorLayer::Anchor::Left;
        aArgs.margins = QMargins(180, 10, 0, 0);
        aArgs.scope = wArgs.scope;
        auto thumbHandle = transport->attach(thumbWin.get(), aArgs);
        QVERIFY(thumbHandle != nullptr);
        thumbHandle->setDesiredSize(QSize(120, 90));
        thumbWin->show();

        const OutputId outId = comp.outputByName("HEADLESS-1");
        QVERIFY(renderer.renderFrame(comp, 32, /*forceRenderAll=*/true) >= 1);
        QCoreApplication::processEvents();

        QImage thumbCap;
        QVERIFY(renderer.captureOutput(comp, outId, thumbCap));
        // Pixel inside the thumbnail overlay at (220, 50) must match the green SHM surface (0x00CC44).
        const QColor thumbPx = thumbCap.pixelColor(220, 50);
        QVERIFY2(thumbPx.green() > 180 && thumbPx.red() < 40 && thumbPx.blue() > 40 && thumbPx.blue() < 110,
                 qPrintable(QStringLiteral("Expected green thumbnail pixel at (220,50), got %1").arg(thumbPx.name())));

        // Overwrite and clear while the Image is still live, then tear down cleanly (no double-free).
        QVERIFY(presentation->importThumbnailTexture(handle, srcTex, [&](const QString& url) {
            revealedUrl = url;
        }));
        presentation->clearThumbnails();
        QVERIFY(presentation->thumbnailUrlFor(handle).isEmpty());

        thumbHandle.reset();
        imgItem.reset();
        thumbWin.reset();
        QVERIFY(renderer.renderFrame(comp, 48, /*forceRenderAll=*/true) >= 1);
        QVERIFY(renderer.renderFrame(comp, 64, /*forceRenderAll=*/true) >= 1);
        QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
    }
};

int main(int argc, char* argv[])
{
    ScopedTestEnv bootEnv;
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase7cOverlays tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase7c_overlays.moc"
