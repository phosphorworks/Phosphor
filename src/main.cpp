// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/WaylandBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <ipc/TestIpcTarget.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QSocketNotifier>
#include <QTextStream>
#include <QTimer>
#include <QtPlugin>

#include <csignal>
#include <memory>
#include <string>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

namespace {

int onTerminationSignal(int /*signalNumber*/, void* /*data*/)
{
    QCoreApplication::quit();
    return 0;
}

struct ObserverContext
{
    Phosphor::Renderer* renderer = nullptr;
};

void handleOutputAdded(void* userData, Phosphor::OutputId id, const Phosphor::OutputHot& hot,
                       const Phosphor::OutputCold& cold)
{
    if (auto* qpa = Phosphor::PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputAdded(id, hot, cold);
    }
    if (auto* ctx = static_cast<ObserverContext*>(userData); ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onOutputAdded(id, hot.pixelWidth, hot.pixelHeight);
    }
}

void handleOutputUpdated(void* userData, Phosphor::OutputId id, const Phosphor::OutputHot& hot,
                         const Phosphor::OutputCold& cold)
{
    if (auto* qpa = Phosphor::PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputUpdated(id, hot, cold);
    }
    if (auto* ctx = static_cast<ObserverContext*>(userData); ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onOutputUpdated(id, hot.pixelWidth, hot.pixelHeight);
    }
}

void handleOutputRemoved(void* userData, Phosphor::OutputId id)
{
    if (auto* qpa = Phosphor::PhosphorPlatformIntegration::instance()) {
        qpa->syncOutputRemoved(id);
    }
    if (auto* ctx = static_cast<ObserverContext*>(userData); ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onOutputRemoved(id);
    }
}

void handleSurfaceDestroyed(void* userData, Phosphor::SurfaceId id)
{
    if (auto* ctx = static_cast<ObserverContext*>(userData); ctx && ctx->renderer && ctx->renderer->isInitialized()) {
        ctx->renderer->onSurfaceDestroyed(id);
    }
}

void handleBackendQuit(void* /*userData*/)
{
    QCoreApplication::quit();
}

struct FrameWakeContext
{
    QTimer* wakeTimer = nullptr;
};

void handleHostFrameReady(void* userData, Phosphor::OutputId /*outputId*/)
{
    if (auto* ctx = static_cast<FrameWakeContext*>(userData); ctx && ctx->wakeTimer && !ctx->wakeTimer->isActive()) {
        ctx->wakeTimer->start(0);
    }
}

QString resolveIpcSocketPath(const QString& waylandDisplayName)
{
    const QString envSocket = qEnvironmentVariable("PHOSPHOR_SOCKET");
    if (!envSocket.isEmpty()) {
        return envSocket;
    }
    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty() || !QDir::isAbsolutePath(runtimeDir)) {
        return {};
    }
    const QString safeDisplay = PhosphorIpc::IpcRouter::displayName(waylandDisplayName, runtimeDir);
    return QDir::cleanPath(runtimeDir) + QStringLiteral("/phosphor-") + safeDisplay + QStringLiteral(".sock");
}

} // namespace

int main(int argc, char* argv[])
{
    // Default to Phosphor's static QPA platform plugin (workspace#32 section 9).
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    }

    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("phosphor"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Phosphor Wayland compositor"));
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption backendOption(
        QStringList{QStringLiteral("b"), QStringLiteral("backend")},
        QStringLiteral(
            "Output backend: headless, wayland, or drm (default: wayland when WAYLAND_DISPLAY is set, else headless)."),
        QStringLiteral("name"));
    QCommandLineOption outputOption(QStringList{QStringLiteral("o"), QStringLiteral("output")},
                                    QStringLiteral("Output spec WxH[@scale][+x,y] (repeatable)."),
                                    QStringLiteral("spec"));
    QCommandLineOption socketOption(QStringList{QStringLiteral("s"), QStringLiteral("socket")},
                                    QStringLiteral("Wayland socket name (auto-selected when omitted)."),
                                    QStringLiteral("name"));
    QCommandLineOption printSocketOption(QStringLiteral("print-socket"),
                                         QStringLiteral("Print the bound Wayland socket name to stdout once ready."));
    QCommandLineOption printIpcSocketOption(QStringLiteral("print-ipc-socket"),
                                            QStringLiteral("Print the bound IPC socket path to stdout once ready."));
    QCommandLineOption testModeOption(QStringLiteral("test-mode"),
                                      QStringLiteral("Register the test-only IPC target (test.capture, test.dump)."));
    QCommandLineOption debugModeOption(
        QStringLiteral("debug-mode"),
        QStringLiteral("Debug render modes: none, damage=rerender, damage=highlight, highlight-transparent."),
        QStringLiteral("modes"));
    QCommandLineOption nullRhiOption(QStringLiteral("null-rhi"),
                                     QStringLiteral("Use QRhi::Null instead of Vulkan (no pixel output)."));

    parser.addOption(backendOption);
    parser.addOption(outputOption);
    parser.addOption(socketOption);
    parser.addOption(printSocketOption);
    parser.addOption(printIpcSocketOption);
    parser.addOption(testModeOption);
    parser.addOption(debugModeOption);
    parser.addOption(nullRhiOption);
    parser.process(app);

    QString backendName = parser.value(backendOption).trimmed().toLower();
    if (backendName.isEmpty()) {
        backendName =
            qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") ? QStringLiteral("headless") : QStringLiteral("wayland");
    }
    if (backendName == QLatin1String("drm")) {
        QTextStream(stderr) << "The DRM backend is not implemented yet. Use --backend=wayland or --backend=headless.\n";
        return 2;
    }
    if (backendName != QLatin1String("headless") && backendName != QLatin1String("wayland")) {
        QTextStream(stderr) << "Unknown --backend value: " << backendName << "\n";
        return 2;
    }

    std::vector<Phosphor::OutputSpec> specs;
    const QStringList rawSpecs = parser.values(outputOption);
    for (const QString& raw : rawSpecs) {
        const QByteArray utf8 = raw.toUtf8();
        const auto parsed =
            Phosphor::parseOutputSpec(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (!parsed) {
            QTextStream(stderr) << "Invalid --output specification: " << raw << "\n";
            return 2;
        }
        specs.push_back(*parsed);
    }

    Phosphor::DebugRenderMode initialDebugMode = Phosphor::DebugRenderMode::None;
    if (parser.isSet(debugModeOption)) {
        if (!Phosphor::TestIpcTarget::parseDebugModeString(parser.value(debugModeOption), initialDebugMode)) {
            QTextStream(stderr) << "Invalid --debug-mode value: " << parser.value(debugModeOption) << "\n";
            return 2;
        }
    }

    const QByteArray socketUtf8 = parser.value(socketOption).toUtf8();
    const std::string preferredSocket(socketUtf8.constData(), static_cast<std::size_t>(socketUtf8.size()));

    Phosphor::GpuDevice gpuDevice;
    const bool useNullRhi = parser.isSet(nullRhiOption);
#ifdef NDEBUG
    const bool enableValidation = parser.isSet(testModeOption);
#else
    const bool enableValidation = true;
#endif
    const bool gpuReady = useNullRhi ? gpuDevice.initNull() : gpuDevice.initVulkan(enableValidation);
    if (!gpuReady) {
        QTextStream(stderr) << "Failed to initialize Phosphor GPU device: " << gpuDevice.lastError() << "\n";
        return 1;
    }

    Phosphor::Renderer renderer;
    if (!renderer.init(&gpuDevice)) {
        QTextStream(stderr) << "Failed to initialize Phosphor renderer\n";
        return 1;
    }

    std::unique_ptr<Phosphor::IBackend> backend;
    if (backendName == QLatin1String("wayland")) {
        backend = std::make_unique<Phosphor::WaylandBackend>(std::move(specs));
    } else {
        backend = std::make_unique<Phosphor::HeadlessBackend>(std::move(specs));
    }

    ObserverContext observerCtx{&renderer};
    Phosphor::Compositor compositor;
    compositor.setObserver(Phosphor::CompositorObserver{
        &observerCtx,
        &handleOutputAdded,
        &handleOutputUpdated,
        &handleOutputRemoved,
        &handleSurfaceDestroyed,
    });
    compositor.setDebugRenderMode(initialDebugMode);

    if (!compositor.init(std::move(backend), preferredSocket)) {
        QTextStream(stderr) << "Failed to initialize Phosphor compositor (backend=" << backendName << ")\n";
        renderer.shutdown();
        gpuDevice.shutdown();
        return 1;
    }

    const QString waylandDisplayName = QString::fromUtf8(compositor.display().socketName().c_str());
    const QString ipcSocketPath = resolveIpcSocketPath(waylandDisplayName);

    QElapsedTimer clock;
    clock.start();

    PhosphorIpc::IpcRouter ipcRouter;
    std::unique_ptr<Phosphor::TestIpcTarget> testIpcTarget;
    if (parser.isSet(testModeOption)) {
        testIpcTarget = std::make_unique<Phosphor::TestIpcTarget>(&compositor, &gpuDevice, &renderer, [&clock]() {
            return static_cast<std::uint32_t>(clock.elapsed());
        });
        (void)ipcRouter.registerTarget(QStringLiteral("test"), testIpcTarget.get());
    }
    if (!ipcSocketPath.isEmpty()) {
        if (!ipcRouter.start(ipcSocketPath)) {
            QTextStream(stderr) << "Warning: failed to bind IPC socket at " << ipcSocketPath << "\n";
        }
    }

    if (parser.isSet(printSocketOption)) {
        QTextStream out(stdout);
        out << waylandDisplayName << "\n";
        out.flush();
    }
    if (parser.isSet(printIpcSocketOption)) {
        QTextStream out(stdout);
        out << ipcRouter.socketPath() << "\n";
        out.flush();
    }

    // Handle SIGINT and SIGTERM through libwayland's signalfd event source on
    // the main thread (completely async-signal-safe).
    wl_event_source* sigIntSource =
        wl_event_loop_add_signal(compositor.display().eventLoop(), SIGINT, &onTerminationSignal, nullptr);
    wl_event_source* sigTermSource =
        wl_event_loop_add_signal(compositor.display().eventLoop(), SIGTERM, &onTerminationSignal, nullptr);

    // Integrate libwayland-server's wl_event_loop into Qt's main event loop.
    QSocketNotifier wlNotifier(compositor.display().eventLoopFd(), QSocketNotifier::Read);
    QObject::connect(&wlNotifier, &QSocketNotifier::activated, &app, [&compositor]() {
        compositor.display().dispatchPending(0);
    });

    // Zero-delay coalesced render trigger for host frame-ready wakeups.
    QTimer hostWakeTimer;
    hostWakeTimer.setSingleShot(true);
    QObject::connect(&hostWakeTimer, &QTimer::timeout, &app, [&compositor, &renderer, &clock]() {
        compositor.display().dispatchPending(0);
        if (Phosphor::IBackend* b = compositor.backend()) {
            if (!b->dispatchEvents()) {
                QCoreApplication::quit();
                return;
            }
        }
        (void)renderer.renderFrame(compositor, static_cast<std::uint32_t>(clock.elapsed()));
    });

    FrameWakeContext wakeCtx{&hostWakeTimer};
    std::unique_ptr<QSocketNotifier> backendNotifier;
    if (Phosphor::IBackend* b = compositor.backend()) {
        b->setQuitCallback(&handleBackendQuit, nullptr);
        b->setFrameReadyCallback(&handleHostFrameReady, &wakeCtx);
        if (b->eventFd() >= 0) {
            backendNotifier = std::make_unique<QSocketNotifier>(b->eventFd(), QSocketNotifier::Read);
            QSocketNotifier* notifierPtr = backendNotifier.get();
            QObject::connect(notifierPtr, &QSocketNotifier::activated, &app, [&compositor, notifierPtr]() {
                if (Phosphor::IBackend* bk = compositor.backend()) {
                    if (!bk->dispatchEvents()) {
                        notifierPtr->setEnabled(false);
                        QCoreApplication::quit();
                    }
                }
            });
        }
    }

    // Periodic 60 Hz frame tick executing the full render pipeline.
    QTimer frameTimer;
    frameTimer.setInterval(16);
    QObject::connect(&frameTimer, &QTimer::timeout, &app, [&compositor, &renderer, &clock]() {
        compositor.display().dispatchPending(0);
        if (Phosphor::IBackend* b = compositor.backend()) {
            if (!b->dispatchEvents()) {
                QCoreApplication::quit();
                return;
            }
        }
        (void)renderer.renderFrame(compositor, static_cast<std::uint32_t>(clock.elapsed()));
    });
    frameTimer.start();

    // Render initial background frame so captureOutput() and host windows show immediately.
    (void)renderer.renderFrame(compositor, static_cast<std::uint32_t>(clock.elapsed()), /*forceRenderAll=*/true);
    compositor.display().flushClients();

    const int exitCode = app.exec();
    frameTimer.stop();
    hostWakeTimer.stop();
    wlNotifier.setEnabled(false);
    if (backendNotifier) {
        backendNotifier->setEnabled(false);
    }
    ipcRouter.stop();
    if (testIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("test"), testIpcTarget.get());
        testIpcTarget.reset();
    }
    if (sigIntSource) {
        wl_event_source_remove(sigIntSource);
    }
    if (sigTermSource) {
        wl_event_source_remove(sigTermSource);
    }
    compositor.shutdown();
    renderer.shutdown();
    gpuDevice.shutdown();
    return exitCode;
}
