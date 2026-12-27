// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/WaylandBackend.h>
#include <backend/drm/DrmBackend.h>
#include <config/ConfigFileNotice.h>
#include <config/ConfigFileWatcher.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <core/FrameTimer.h>
#include <core/VulkanValidationPolicy.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <ipc/AccessibilityIpcTarget.h>
#include <ipc/InputIpcTarget.h>
#include <ipc/IpcFunctionTables.h>
#include <ipc/BindsIpcTarget.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/EffectsIpcTarget.h>
#include <ipc/OutputsIpcTarget.h>
#include <ipc/PluginsIpcTarget.h>
#include <ipc/SessionIpcTarget.h>
#include <ipc/ShortcutsIpcTarget.h>
#include <ipc/TestIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <ipc/WorkspacesIpcTarget.h>
#include <placement/PlacementController.h>
#include <qpa/PhosphorPlatformIntegration.h>
#include <scripting/PluginHost.h>
#include <session/DesktopNotifier.h>
#include <session/KioskSession.h>
#include <session/SessionManager.h>
#include <session/TestSessionBus.h>
#include <xwayland/XwaylandManager.h>

#include <PhosphorFsLoader/SettingsFile.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorPlacementIpc/Names.h>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDBusConnection>
#include <QDebug>
#include <QDir>
#include <QGuiApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSocketNotifier>
#include <QTextStream>
#include <QTimer>
#include <QtPlugin>

#include <csignal>
#include <functional>
#include <memory>
#include <pthread.h>
#include <string>
#include <utility>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

namespace {

int onTerminationSignal(int /*signalNumber*/, void* data)
{
    if (auto* shuttingDown = static_cast<bool*>(data)) {
        *shuttingDown = true;
    }
    QCoreApplication::quit();
    return 0;
}

/// Applies the configuration file to the outputs. It lives longer than the compositor.
struct OutputConfigurationContext
{
    const Phosphor::PhosphorConfigManager* config = nullptr;
    Phosphor::Compositor* compositor = nullptr;
    /// Shows a message to the user, when there is something that can.
    std::function<void(const QString&)> tell = {};
    /// The last message from before that
    QString untold = {};

    void apply(Phosphor::OutputId id) const
    {
        (void)config->applyOutputConfig(*compositor, id);
    }

    [[nodiscard]] Phosphor::OutputConfigurationObserver observer()
    {
        return {
            .userData = this,
            .onConfigurationDue =
                [](void* data, Phosphor::OutputId id) {
                    static_cast<const OutputConfigurationContext*>(data)->apply(id);
                },
            .onStoredEntry =
                [](void* data, Phosphor::OutputId id, Phosphor::StoredOutputEntry& entry) {
                    const auto* const self = static_cast<const OutputConfigurationContext*>(data);
                    self->config->applyToStoredOutput(*self->compositor, id, entry);
                },
            .onStoredProblem =
                [](void* data, std::string_view name, Phosphor::StoredOutputProblem problem) {
                    if (problem == Phosphor::StoredOutputProblem::AllOff) {
                        static_cast<OutputConfigurationContext*>(data)->tellAllOff(name);
                    } else {
                        warnAboutStoredOutput(name, problem);
                    }
                },
        };
    }

private:
    void tellAllOff(std::string_view name)
    {
        const QString message =
            config->allOffMessage(QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())));
        qWarning().noquote() << message;
        if (tell) {
            tell(message);
        } else {
            untold = message;
        }
    }

    static void warnAboutStoredOutput(std::string_view name, Phosphor::StoredOutputProblem problem)
    {
        switch (problem) {
        case Phosphor::StoredOutputProblem::ModeMissing:
            qWarning() << "Output" << QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()))
                       << "does not have its stored mode. It uses its preferred mode";
            break;
        case Phosphor::StoredOutputProblem::Refused:
            qWarning() << "The hardware refused the stored configuration of the monitors";
            break;
        case Phosphor::StoredOutputProblem::NotSaved:
            qWarning() << "Cannot write the change of the monitors to a file. It ends at the next start, change of the "
                          "connected monitors or reload of the configuration";
            break;
        case Phosphor::StoredOutputProblem::AllOff:
            break; // tellAllOff() has it.
        }
    }
};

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

void handleBackendQuit(void* userData)
{
    if (auto* shuttingDown = static_cast<bool*>(userData)) {
        *shuttingDown = true;
    }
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

struct CommandRunnerContext
{
    QString waylandDisplay;
    QString ipcSocketPath;
    QString placementSocketPath;
    QString x11Display;
    QString xauthorityPath;
    Phosphor::XwaylandManager* xwaylandManager = nullptr;
    Phosphor::SessionManager* sessionManager = nullptr;
    bool printX11Display = false;
};

void handleXwaylandReady(void* userData, std::string_view displayName)
{
    if (auto* ctx = static_cast<CommandRunnerContext*>(userData)) {
        ctx->x11Display = QString::fromUtf8(displayName.data(), static_cast<qsizetype>(displayName.size()));
        if (ctx->xwaylandManager && !ctx->xwaylandManager->authFilePath().empty()) {
            const std::string& auth = ctx->xwaylandManager->authFilePath();
            ctx->xauthorityPath = QString::fromUtf8(auth.data(), static_cast<qsizetype>(auth.size()));
        } else {
            ctx->xauthorityPath.clear();
        }
        if (ctx->sessionManager) {
            ctx->sessionManager->updateX11Environment(ctx->x11Display, ctx->xauthorityPath);
        }
        if (ctx->printX11Display && !ctx->x11Display.isEmpty()) {
            QTextStream out(stdout);
            out << ctx->x11Display << "\n";
            out.flush();
        }
    }
}

void handleXwaylandStopped(void* userData)
{
    if (auto* ctx = static_cast<CommandRunnerContext*>(userData)) {
        ctx->x11Display.clear();
        ctx->xauthorityPath.clear();
        if (ctx->sessionManager) {
            ctx->sessionManager->updateX11Environment({}, {});
        }
    }
}

void handleUserCommandBind(void* userData, const std::vector<std::string>& command)
{
    if (command.empty() || command[0].empty()) {
        return;
    }
    const QString program = QString::fromUtf8(command[0].c_str(), static_cast<qsizetype>(command[0].size()));
    QStringList args;
    args.reserve(static_cast<qsizetype>(command.size() - 1));
    for (std::size_t i = 1; i < command.size(); ++i) {
        args.push_back(QString::fromUtf8(command[i].c_str(), static_cast<qsizetype>(command[i].size())));
    }
    QProcess proc;
    proc.setProgram(program);
    proc.setArguments(args);
    if (const auto* ctx = static_cast<const CommandRunnerContext*>(userData)) {
        if (ctx->sessionManager) {
            proc.setProcessEnvironment(ctx->sessionManager->childProcessEnvironment());
        } else {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            if (env.value(QStringLiteral("QT_QPA_PLATFORM")) == QLatin1String("phosphor")) {
                env.remove(QStringLiteral("QT_QPA_PLATFORM"));
            }
            if (env.value(QStringLiteral("QT_QPA_PLATFORMTHEME")).isEmpty()) {
                env.insert(QStringLiteral("QT_QPA_PLATFORMTHEME"), QStringLiteral("xdgdesktopportal"));
            }
            if (!ctx->waylandDisplay.isEmpty()) {
                env.insert(QStringLiteral("WAYLAND_DISPLAY"), ctx->waylandDisplay);
            }
            if (!ctx->x11Display.isEmpty()) {
                env.insert(QStringLiteral("DISPLAY"), ctx->x11Display);
                if (!ctx->xauthorityPath.isEmpty()) {
                    env.insert(QStringLiteral("XAUTHORITY"), ctx->xauthorityPath);
                }
            } else {
                // Remove any inherited host DISPLAY and XAUTHORITY until Phosphor's own XWayland is ready.
                env.remove(QStringLiteral("DISPLAY"));
                env.remove(QStringLiteral("XAUTHORITY"));
            }
            if (!ctx->ipcSocketPath.isEmpty()) {
                env.insert(QStringLiteral("PHOSPHOR_SOCKET"), ctx->ipcSocketPath);
            }
            if (!ctx->placementSocketPath.isEmpty()) {
                env.insert(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"), ctx->placementSocketPath);
            } else {
                env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
            }
            proc.setProcessEnvironment(env);
        }
    }
    proc.setChildProcessModifier([]() {
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        (void)::sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        std::signal(SIGPIPE, SIG_DFL);
    });
    (void)proc.startDetached();
}

/// The socket of @p name for the display of this compositor. WAYLAND_DISPLAY names the display that Phosphor itself
/// runs in, if any, so IpcRouter::displaySocketPathForApp() gives another path here.
QString resolveSocketPath(const QString& name, const QString& waylandDisplayName)
{
    const QString envSocket =
        qEnvironmentVariable(PhosphorIpc::IpcRouter::socketEnvironmentVariable(name).toLatin1().constData());
    if (!envSocket.isEmpty()) {
        return envSocket;
    }
    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty() || !QDir::isAbsolutePath(runtimeDir)) {
        return {};
    }
    const QString safeDisplay = PhosphorIpc::IpcRouter::displayName(waylandDisplayName, runtimeDir);
    return QDir::cleanPath(runtimeDir) + QLatin1Char('/') + name + QLatin1Char('-') + safeDisplay
        + QStringLiteral(".sock");
}

} // namespace

int main(int argc, char* argv[])
{
    // Block SIGINT, SIGTERM, and SIGUSR1 before QGuiApplication, Vulkan/llvmpipe,
    // or worker threads are created so every thread inherits the blocked mask and
    // libwayland's signalfd sources always receive them (including Xwayland's
    // SIGUSR1 readiness notification). Also ignore SIGPIPE for peer disconnects.
    {
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGINT);
        sigaddset(&blocked, SIGTERM);
        sigaddset(&blocked, SIGUSR1);
        (void)::pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
        std::signal(SIGPIPE, SIG_IGN);
    }

    // Default to Phosphor's static QPA platform plugin (workspace#32 section 9),
    // then unset it after QGuiApplication initializes so spawned child Qt apps
    // do not inherit the compositor-only static plugin name.
    const bool injectedPhosphorQpa = qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM");
    if (injectedPhosphorQpa) {
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    }

    // Refuse a bus before QGuiApplication exists, so that no Qt plugin connects to it first.
    if (Phosphor::argumentsRequestTestSessionBus(argc, argv)) {
        const QString busAddress = qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS");
        switch (Phosphor::classifyTestSessionBus(busAddress, Phosphor::userSessionBusPaths(),
                                                 qEnvironmentVariable(Phosphor::kPrivateSessionBusEnv))) {
        case Phosphor::TestSessionBusVerdict::Private:
            // It can name the accessibility bus of the user's session, and Qt goes there first.
            qunsetenv("AT_SPI_BUS_ADDRESS");
            break;
        case Phosphor::TestSessionBusVerdict::Unset:
            QTextStream(stderr) << "--test-mode --session-bus needs a private session bus, but "
                                   "DBUS_SESSION_BUS_ADDRESS is unset\n";
            return 1;
        case Phosphor::TestSessionBusVerdict::UserBus:
            QTextStream(stderr) << "--test-mode --session-bus refuses the user's own session bus (" << busAddress
                                << "). Start a private bus, for example with dbus-run-session, and set "
                                << Phosphor::kPrivateSessionBusEnv << " to its address\n";
            return 1;
        case Phosphor::TestSessionBusVerdict::Unconfirmed:
            QTextStream(stderr) << "--test-mode --session-bus cannot tell that " << busAddress
                                << " is a private bus. Set " << Phosphor::kPrivateSessionBusEnv
                                << " to the same address to confirm it\n";
            return 1;
        }
    }

    QStringList rawArguments;
    rawArguments.reserve(argc);
    for (int i = 0; i < argc && argv[i]; ++i) {
        rawArguments.append(QString::fromLocal8Bit(argv[i]));
    }
    // Pass only argv[0] to QGuiApplication so Qt does not consume Phosphor's --session flag
    // (which Qt treats as X11 session-management -session <id>) or kiosk client arguments after --.
    int qtArgc = argc > 0 ? 1 : 0;
    char* qtArgv[2] = {argc > 0 ? argv[0] : nullptr, nullptr};
    QGuiApplication app(qtArgc, qtArgv);
    if (injectedPhosphorQpa) {
        qunsetenv("QT_QPA_PLATFORM");
    }
    QCoreApplication::setApplicationName(QStringLiteral("phosphor"));
    QCoreApplication::setApplicationVersion(QStringLiteral(PHOSPHOR_VERSION_STRING));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Phosphor Wayland compositor"));
    parser.setOptionsAfterPositionalArgumentsMode(QCommandLineParser::ParseAsPositionalArguments);
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addPositionalArgument(QStringLiteral("command"),
                                 QStringLiteral("Client command and arguments for --kiosk mode (pass after --)."),
                                 QStringLiteral("[-- command [args...]]"));

    QCommandLineOption backendOption(
        QStringList{QStringLiteral("b"), QStringLiteral("backend")},
        QStringLiteral("Output backend: headless, wayland, or drm (default: wayland when WAYLAND_DISPLAY is set, "
                       "drm on a VT session without --output/--test-mode, else headless)."),
        QStringLiteral("name"));
    QCommandLineOption drmCardOption(QStringLiteral("drm-card"),
                                     QStringLiteral("DRM KMS card device path (for example /dev/dri/card0)."),
                                     QStringLiteral("path"));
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
    QCommandLineOption testModeOption(
        QStringLiteral("test-mode"),
        QStringLiteral("Register the test-only IPC target (test.capture, test.dump, test.recordStart, "
                       "test.recordStop). Without a config file, test mode also turns window animations off (see "
                       "--animations). Test mode turns the idle lock and idle DPMS timers off unless the config file "
                       "sets them. By default, a screen reader cannot read Phosphor in test mode, and "
                       "Phosphor shows no notifications (see --session-bus)."));
    QCommandLineOption sessionBusOption(
        QStringLiteral("session-bus"),
        QStringLiteral("With --test-mode, let a screen reader on the session bus read Phosphor, and show the "
                       "notifications of Phosphor there. Phosphor refuses the bus when DBUS_SESSION_BUS_ADDRESS is "
                       "unset or names the user's own bus "
                       "($XDG_RUNTIME_DIR/bus or /run/user/UID/bus). An abstract, tcp or /tmp/dbus-* address also "
                       "needs PHOSPHOR_PRIVATE_SESSION_BUS set to the same address. Normal sessions always do "
                       "both."));
    QCommandLineOption animationsOption(
        QStringLiteral("animations"),
        QStringLiteral("With --test-mode and no config file, keep window animations on."));
    QCommandLineOption vulkanValidationOption(
        QStringLiteral("vulkan-validation"),
        QStringLiteral("Load the Vulkan validation layers (default: off; PHOSPHOR_VULKAN_VALIDATION=1 also "
                       "turns them on)."));
    QCommandLineOption debugModeOption(
        QStringLiteral("debug-mode"),
        QStringLiteral("Debug render modes: none, damage=rerender, damage=highlight, highlight-transparent."),
        QStringLiteral("modes"));
    QCommandLineOption nullRhiOption(QStringLiteral("null-rhi"),
                                     QStringLiteral("Use QRhi::Null instead of Vulkan (no pixel output)."));
    QCommandLineOption focusPolicyOption(QStringLiteral("focus-policy"),
                                         QStringLiteral("Window focus policy: click, follow-mouse, or sloppy."),
                                         QStringLiteral("policy"));
    QCommandLineOption xkbLayoutOption(QStringLiteral("xkb-layout"),
                                       QStringLiteral("XKB keyboard layout (default: us)."), QStringLiteral("layout"));
    QCommandLineOption xkbVariantOption(QStringLiteral("xkb-variant"), QStringLiteral("XKB keyboard variant."),
                                        QStringLiteral("variant"));
    QCommandLineOption xkbOptionsOption(QStringLiteral("xkb-options"), QStringLiteral("XKB keyboard options."),
                                        QStringLiteral("options"));
    QCommandLineOption repeatRateOption(QStringLiteral("repeat-rate"),
                                        QStringLiteral("Keyboard repeat rate in keys/sec (default: 25)."),
                                        QStringLiteral("rate"));
    QCommandLineOption repeatDelayOption(QStringLiteral("repeat-delay"),
                                         QStringLiteral("Keyboard repeat delay in ms (default: 600)."),
                                         QStringLiteral("ms"));
    QCommandLineOption bindOption(QStringLiteral("bind"),
                                  QStringLiteral("User keybind COMBO=COMMAND (repeatable, e.g. Super+Return=foot)."),
                                  QStringLiteral("spec"));
    QCommandLineOption noXwaylandOption(QStringLiteral("no-xwayland"),
                                        QStringLiteral("Disable rootless XWayland startup."));
    QCommandLineOption xwaylandScaleModeOption(
        QStringLiteral("xwayland-scale-mode"),
        QStringLiteral("X11 scaling policy: app (default, Xft.dpi + scaled X11 space), compositor, or unscaled."),
        QStringLiteral("mode"));
    QCommandLineOption printX11DisplayOption(
        QStringLiteral("print-x11-display"),
        QStringLiteral("Print the bound XWayland DISPLAY name to stdout once ready."));
    QCommandLineOption configOption(
        QStringLiteral("config"),
        QStringLiteral("Path to Phosphor JSON config file (default: $XDG_CONFIG_HOME/phosphor/config.json)."),
        QStringLiteral("path"));
    QCommandLineOption sessionOption(
        QStringLiteral("session"),
        QStringLiteral("Enable full desktop session integration (systemd/D-Bus env export, XDG autostart, logind, "
                       "and org.freedesktop.ScreenSaver)."));
    QCommandLineOption kioskOption(
        QStringLiteral("kiosk"),
        QStringLiteral("Run a single client command in kiosk mode with session services, default keybinds, "
                       "XWayland, placement, plugins, and state persistence disabled."));
    QCommandLineOption decorationModeOption(
        QStringLiteral("decoration-mode"), QStringLiteral("Window decoration mode: server (default), client, or auto."),
        QStringLiteral("mode"));

    parser.addOption(backendOption);
    parser.addOption(drmCardOption);
    parser.addOption(outputOption);
    parser.addOption(socketOption);
    parser.addOption(printSocketOption);
    parser.addOption(printIpcSocketOption);
    parser.addOption(testModeOption);
    parser.addOption(sessionBusOption);
    parser.addOption(animationsOption);
    parser.addOption(vulkanValidationOption);
    parser.addOption(debugModeOption);
    parser.addOption(nullRhiOption);
    parser.addOption(focusPolicyOption);
    parser.addOption(xkbLayoutOption);
    parser.addOption(xkbVariantOption);
    parser.addOption(xkbOptionsOption);
    parser.addOption(repeatRateOption);
    parser.addOption(repeatDelayOption);
    parser.addOption(bindOption);
    parser.addOption(noXwaylandOption);
    parser.addOption(xwaylandScaleModeOption);
    parser.addOption(printX11DisplayOption);
    parser.addOption(configOption);
    parser.addOption(sessionOption);
    parser.addOption(kioskOption);
    parser.addOption(decorationModeOption);
    parser.process(rawArguments);

    auto kioskParsed = Phosphor::parseKioskCommand(parser.isSet(kioskOption), parser.isSet(sessionOption),
                                                   parser.positionalArguments());
    if (!kioskParsed) {
        QTextStream(stderr) << kioskParsed.error() << "\n";
        return 2;
    }
    const std::optional<Phosphor::KioskCommand> kioskCommand = std::move(*kioskParsed);
    const bool kioskMode = kioskCommand.has_value();

    const bool testMode = parser.isSet(testModeOption);
    if (!testMode && (parser.isSet(sessionBusOption) || parser.isSet(animationsOption))) {
        QTextStream(stderr) << "Warning: --session-bus and --animations work only with --test-mode, so Phosphor "
                               "ignores them\n";
    }

    QString backendName = parser.value(backendOption).trimmed().toLower();
    if (backendName.isEmpty()) {
        if (!qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")) {
            backendName = QStringLiteral("wayland");
        } else if (!testMode && parser.values(outputOption).isEmpty()
                   && (!qEnvironmentVariableIsEmpty("XDG_VTNR") || !qEnvironmentVariableIsEmpty("SEATD_SOCK"))) {
            backendName = QStringLiteral("drm");
        } else {
            backendName = QStringLiteral("headless");
        }
    }
    if (backendName != QLatin1String("headless") && backendName != QLatin1String("wayland")
        && backendName != QLatin1String("drm")) {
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

    Phosphor::FocusPolicy focusPolicy = Phosphor::FocusPolicy::Click;
    if (parser.isSet(focusPolicyOption)) {
        const QByteArray utf8 = parser.value(focusPolicyOption).toUtf8();
        if (!Phosphor::parseFocusPolicy(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                        focusPolicy)) {
            QTextStream(stderr) << "Invalid --focus-policy value: " << parser.value(focusPolicyOption) << "\n";
            return 2;
        }
    }

    Phosphor::XwaylandScaleMode xwaylandScaleMode = Phosphor::XwaylandScaleMode::AppScale;
    const bool hasXwaylandScaleOverride = parser.isSet(xwaylandScaleModeOption);
    if (hasXwaylandScaleOverride) {
        const QByteArray utf8 = parser.value(xwaylandScaleModeOption).trimmed().toLower().toUtf8();
        if (!Phosphor::parseXwaylandScaleMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                              xwaylandScaleMode)) {
            QTextStream(stderr) << "Invalid --xwayland-scale-mode value: " << parser.value(xwaylandScaleModeOption)
                                << "\n";
            return 2;
        }
    }

    Phosphor::DecorationMode cliDecorationMode = Phosphor::DecorationMode::ServerSide;
    const bool hasDecorationModeOverride = parser.isSet(decorationModeOption);
    if (hasDecorationModeOverride) {
        const QByteArray utf8 = parser.value(decorationModeOption).trimmed().toLower().toUtf8();
        if (!Phosphor::parseDecorationMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                           cliDecorationMode)) {
            QTextStream(stderr) << "Invalid --decoration-mode value: " << parser.value(decorationModeOption) << "\n";
            return 2;
        }
    }

    Phosphor::KeyboardConfig kbConfig;
    const bool hasXkbOverride =
        parser.isSet(xkbLayoutOption) || parser.isSet(xkbVariantOption) || parser.isSet(xkbOptionsOption);
    const bool hasRepeatRateOverride = parser.isSet(repeatRateOption);
    const bool hasRepeatDelayOverride = parser.isSet(repeatDelayOption);
    if (parser.isSet(xkbLayoutOption)) {
        kbConfig.layout = parser.value(xkbLayoutOption).toUtf8().toStdString();
    }
    if (parser.isSet(xkbVariantOption)) {
        kbConfig.variant = parser.value(xkbVariantOption).toUtf8().toStdString();
    }
    if (parser.isSet(xkbOptionsOption)) {
        kbConfig.options = parser.value(xkbOptionsOption).toUtf8().toStdString();
    }
    if (hasRepeatRateOverride) {
        bool ok = false;
        const int val = parser.value(repeatRateOption).toInt(&ok);
        if (!ok || val < 0) {
            QTextStream(stderr) << "Invalid --repeat-rate value: " << parser.value(repeatRateOption) << "\n";
            return 2;
        }
        kbConfig.repeatRate = val;
    }
    if (hasRepeatDelayOverride) {
        bool ok = false;
        const int val = parser.value(repeatDelayOption).toInt(&ok);
        if (!ok || val < 0) {
            QTextStream(stderr) << "Invalid --repeat-delay value: " << parser.value(repeatDelayOption) << "\n";
            return 2;
        }
        kbConfig.repeatDelayMs = val;
    }

    struct ParsedBind
    {
        Phosphor::BindTriggerKind trigger = Phosphor::BindTriggerKind::Key;
        std::uint32_t mods = Phosphor::ModNone;
        std::uint32_t keysym = 0;
        std::uint32_t mouseButton = 0;
        Phosphor::WheelDirection wheelDirection = Phosphor::WheelDirection::None;
        Phosphor::SwitchEventKind switchEvent = Phosphor::SwitchEventKind::None;
        std::vector<std::string> command;
    };
    std::vector<ParsedBind> userBinds;
    for (const QString& rawBind : parser.values(bindOption)) {
        const qsizetype eq = rawBind.indexOf(QLatin1Char('='));
        if (eq <= 0 || eq + 1 >= rawBind.size()) {
            QTextStream(stderr) << "Invalid --bind specification (expected COMBO=COMMAND): " << rawBind << "\n";
            return 2;
        }
        const QByteArray comboUtf8 = rawBind.left(eq).toUtf8();
        const QStringList parts = QProcess::splitCommand(rawBind.mid(eq + 1));
        ParsedBind pb;
        if (parts.isEmpty() || parts.first().isEmpty()
            || !Phosphor::parseBindTrigger(
                std::string_view(comboUtf8.constData(), static_cast<std::size_t>(comboUtf8.size())), pb.trigger,
                pb.mods, pb.keysym, pb.mouseButton, pb.wheelDirection, pb.switchEvent)) {
            QTextStream(stderr) << "Invalid --bind specification: " << rawBind << "\n";
            return 2;
        }
        for (const QString& p : parts) {
            pb.command.push_back(p.toUtf8().toStdString());
        }
        userBinds.push_back(std::move(pb));
    }

    const QByteArray socketUtf8 = parser.value(socketOption).toUtf8();
    const std::string preferredSocket(socketUtf8.constData(), static_cast<std::size_t>(socketUtf8.size()));

    // Load config.json before backend/compositor initialization so startup-only
    // settings such as render.primaryGpu and render.explicitSync take effect immediately.
    const bool hasExplicitConfig = parser.isSet(configOption) && !parser.value(configOption).isEmpty();
    Phosphor::PhosphorConfigManager configManager(hasExplicitConfig ? parser.value(configOption) : QString{});
    {
        std::vector<Phosphor::ConfigBindEntry> cliBinds;
        cliBinds.reserve(userBinds.size());
        for (std::size_t i = 0; i < userBinds.size(); ++i) {
            Phosphor::ConfigBindEntry entry;
            entry.id = "cli-bind-" + std::to_string(i);
            entry.trigger = userBinds[i].trigger;
            entry.mods = userBinds[i].mods;
            entry.keysym = userBinds[i].keysym;
            entry.mouseButton = userBinds[i].mouseButton;
            entry.wheelDirection = userBinds[i].wheelDirection;
            entry.switchEvent = userBinds[i].switchEvent;
            entry.command = userBinds[i].command;
            cliBinds.push_back(std::move(entry));
        }
        configManager.setCliBinds(std::move(cliBinds));
        if (kioskMode) {
            if (!hasExplicitConfig) {
                configManager.setSkipFileLoad(true);
            }
            configManager.setDefaultBindsDisabled(true);
            configManager.setDefaultGesturesDisabled(true);
            configManager.setIdleTimersOffByDefault(true);
        } else {
            configManager.setIdleTimersOffByDefault(testMode);
        }
        (void)configManager.reload();
    }

    Phosphor::GpuDevice gpuDevice;
    Phosphor::Renderer renderer;

    std::unique_ptr<Phosphor::IBackend> backend;
    if (backendName == QLatin1String("wayland")) {
        backend = std::make_unique<Phosphor::WaylandBackend>(std::move(specs));
    } else if (backendName == QLatin1String("drm")) {
        Phosphor::DrmBackendOptions drmOpts;
        if (parser.isSet(drmCardOption)) {
            drmOpts.preferredCardPath = parser.value(drmCardOption).toUtf8().toStdString();
        } else if (!configManager.data().render.primaryGpu.empty()) {
            drmOpts.preferredCardPath = configManager.data().render.primaryGpu;
        }
        backend = std::make_unique<Phosphor::DrmBackend>(std::move(drmOpts));
    } else {
        backend = std::make_unique<Phosphor::HeadlessBackend>(std::move(specs));
    }

    ObserverContext observerCtx{&renderer};
    OutputConfigurationContext outputConfiguration{&configManager};
    Phosphor::Compositor compositor;
    outputConfiguration.compositor = &compositor;
    compositor.setObserver(Phosphor::CompositorObserver{
        &observerCtx,
        &handleOutputAdded,
        &handleOutputUpdated,
        &handleOutputRemoved,
        &handleSurfaceDestroyed,
    });
    compositor.setTestMode(testMode);
    compositor.setDebugRenderMode(initialDebugMode);
    compositor.setFocusPolicy(focusPolicy);
    compositor.setRenderCompatibilityConfig(configManager.data().render);
    if (!kioskMode && (!testMode || !qEnvironmentVariableIsEmpty("XDG_STATE_HOME"))) {
        (void)compositor.setSessionStorePath(Phosphor::SessionStore::defaultStatePath());
        // A nested window takes its size from its host, and it must not change what the real session keeps.
        const std::filesystem::path path = backendName == QLatin1String("drm") || testMode
            ? Phosphor::OutputConfigStore::defaultStatePath()
            : std::filesystem::path{};
        if (!compositor.setOutputConfigPath(path)) {
            qWarning() << "Cannot read the stored configurations of the monitors in"
                       << QString::fromStdString(path.string()) << "- the next change of a monitor replaces the file";
        }
    }
    // Before init(), because the backend applies the stored configuration when it starts.
    compositor.setOutputConfigurationObserver(outputConfiguration.observer());

    if (!compositor.init(std::move(backend), preferredSocket)) {
        QTextStream(stderr) << "Failed to initialize Phosphor compositor (backend=" << backendName << ")\n";
        return 1;
    }

    const bool useNullRhi = parser.isSet(nullRhiOption);
    const QByteArray validationEnv = qgetenv(Phosphor::kVulkanValidationEnvVar.data());
    const bool enableValidation = Phosphor::resolveVulkanValidation(
        parser.isSet(vulkanValidationOption), std::string_view(validationEnv.constData(), validationEnv.size()));
    const dev_t requiredDrmDev = compositor.backend() ? compositor.backend()->drmDeviceId() : 0;
    const bool gpuReady = useNullRhi ? gpuDevice.initNull()
                                     : gpuDevice.initVulkan(enableValidation, /*preferSoftware=*/false, requiredDrmDev);
    if (!gpuReady) {
        QTextStream(stderr) << "Failed to initialize Phosphor GPU device: " << gpuDevice.lastError() << "\n";
        compositor.shutdown();
        return 1;
    }

    if (!renderer.init(&gpuDevice)) {
        QTextStream(stderr) << "Failed to initialize Phosphor renderer\n";
        compositor.shutdown();
        gpuDevice.shutdown();
        return 1;
    }

    Phosphor::FrameTimer frameTimer;
    if (!frameTimer.isValid()) {
        QTextStream(stderr) << "Failed to create the Phosphor frame timer\n";
        compositor.shutdown();
        renderer.shutdown();
        gpuDevice.shutdown();
        return 1;
    }
    compositor.outputs().forEach(
        [&](Phosphor::OutputId oid, const Phosphor::OutputHot& oh, const Phosphor::OutputCold&) {
            renderer.onOutputAdded(oid, oh.pixelWidth, oh.pixelHeight);
        });
    renderer.attachCompositor(compositor);

    const QString waylandDisplayName = QString::fromUtf8(compositor.display().socketName().c_str());
    const QString ipcSocketPath = resolveSocketPath(QStringLiteral("phosphor"), waylandDisplayName);

    bool shuttingDown = false;
    const bool fullSession =
        !kioskMode && (parser.isSet(sessionOption) || (backendName == QLatin1String("drm") && !testMode));
    Phosphor::SessionManagerOptions sessionOpts;
    sessionOpts.waylandDisplay = waylandDisplayName;
    sessionOpts.ipcSocketPath = ipcSocketPath;
    sessionOpts.enableLocking = !kioskMode;
    sessionOpts.lockCommand = kioskMode ? QStringList{} : configManager.data().lockCommand;
    sessionOpts.lockBeforeSleep = !kioskMode && configManager.data().lockBeforeSleep;
    sessionOpts.idleLockTimeoutSec = kioskMode ? 0 : configManager.data().idleLockTimeoutSec;
    sessionOpts.idleDpmsTimeoutSec = configManager.data().idleDpmsTimeoutSec;
    sessionOpts.exportEnvironment = fullSession;
    sessionOpts.enableAutostart = fullSession;
    sessionOpts.enableStartupCommands = fullSession;
    sessionOpts.connectLogind = fullSession;
    sessionOpts.enableScreenSaverBridge = fullSession;
    sessionOpts.quitCallback = [&shuttingDown]() {
        shuttingDown = true;
        QCoreApplication::quit();
    };
    Phosphor::SessionManager sessionManager(&compositor, std::move(sessionOpts));
    // The selected font can appear or go away while Phosphor runs. Queued: a title bar can register the fonts.
    QObject::connect(
        &app, &QGuiApplication::fontDatabaseChanged, &sessionManager,
        [&compositor]() {
            compositor.redrawTitlebars();
        },
        Qt::QueuedConnection);

    CommandRunnerContext cmdRunnerCtx{};
    cmdRunnerCtx.waylandDisplay = waylandDisplayName;
    cmdRunnerCtx.ipcSocketPath = ipcSocketPath;
    cmdRunnerCtx.sessionManager = &sessionManager;
    cmdRunnerCtx.printX11Display = parser.isSet(printX11DisplayOption);
    compositor.input().setCommandRunner(&handleUserCommandBind, &cmdRunnerCtx);

    std::unique_ptr<Phosphor::XwaylandManager> xwaylandManager;
    const bool startXwayland = !kioskMode && !parser.isSet(noXwaylandOption) && configManager.data().xwaylandEnabled;
    if (startXwayland) {
        xwaylandManager = std::make_unique<Phosphor::XwaylandManager>();
        cmdRunnerCtx.xwaylandManager = xwaylandManager.get();
        Phosphor::XwaylandOptions xwOpts;
        xwOpts.scaleMode = hasXwaylandScaleOverride ? xwaylandScaleMode : configManager.data().xwaylandScaleMode;
        Phosphor::XwaylandManagerCallbacks xwCbs{&cmdRunnerCtx, &handleXwaylandReady, &handleXwaylandStopped};
        if (!xwaylandManager->start(compositor, xwOpts, xwCbs)) {
            QTextStream(stderr) << "Warning: failed to start rootless XWayland\n";
        }
    }

    // Apply loaded JSON config, then re-apply explicit CLI flags so CLI wins at startup.
    configManager.applyTo(compositor, startXwayland ? xwaylandManager.get() : nullptr, &sessionManager);
    if (kioskMode) {
        sessionManager.setIdleLockTimeoutSec(0);
        sessionManager.setLockBeforeSleep(false);
    }
    // Test mode with no config file turns animations off, so that a test sees each window at its final geometry.
    // Every later effects config (config.reload, the placement engine's settings) keeps them off.
    compositor.setAnimationsForcedOff(testMode && configManager.usingDefaults() && !parser.isSet(animationsOption));
    if (hasDecorationModeOverride) {
        compositor.setDecorationMode(cliDecorationMode);
    }
    if (parser.isSet(focusPolicyOption)) {
        compositor.setFocusPolicy(focusPolicy);
    }
    if (hasXwaylandScaleOverride && startXwayland && xwaylandManager) {
        xwaylandManager->setScaleMode(xwaylandScaleMode);
    }
    if (hasXkbOverride) {
        Phosphor::KeyboardConfig mergedKb = compositor.input().keyboardConfig();
        if (parser.isSet(xkbLayoutOption)) {
            mergedKb.layout = kbConfig.layout;
        }
        if (parser.isSet(xkbVariantOption)) {
            mergedKb.variant = kbConfig.variant;
        }
        if (parser.isSet(xkbOptionsOption)) {
            mergedKb.options = kbConfig.options;
        }
        if (hasRepeatRateOverride) {
            mergedKb.repeatRate = kbConfig.repeatRate;
        }
        if (hasRepeatDelayOverride) {
            mergedKb.repeatDelayMs = kbConfig.repeatDelayMs;
        }
        if (!compositor.setKeyboardConfig(mergedKb)) {
            QTextStream(stderr) << "Warning: failed to apply XKB keyboard configuration\n";
        }
    } else if (hasRepeatRateOverride || hasRepeatDelayOverride) {
        const Phosphor::KeyboardConfig currentKb = compositor.input().keyboardConfig();
        const std::int32_t rate = hasRepeatRateOverride ? kbConfig.repeatRate : currentKb.repeatRate;
        const std::int32_t delay = hasRepeatDelayOverride ? kbConfig.repeatDelayMs : currentKb.repeatDelayMs;
        compositor.setKeyboardRepeat(rate, delay);
    }
    compositor.endKeyboardStartup();

    const auto monotonicNowMs = [&compositor]() -> std::uint32_t {
        return static_cast<std::uint32_t>(compositor.currentMonotonicNs() / 1'000'000ULL);
    };

    std::unique_ptr<Phosphor::PlacementController> placementController;
    std::unique_ptr<Phosphor::DesktopNotifier> notifier;
    auto* const platform = Phosphor::PhosphorPlatformIntegration::instance();
    std::unique_ptr<Phosphor::PluginHost> pluginHost;

    if (!kioskMode) {
        Phosphor::PlacementControllerOptions placementOpts;
        placementOpts.gpuDevice = &gpuDevice;
        placementOpts.renderer = &renderer;
        placementOpts.childProcessEnvironment = [&sessionManager]() {
            return sessionManager.childProcessEnvironment();
        };
        placementController = std::make_unique<Phosphor::PlacementController>(&compositor, placementOpts);
        if (!testMode || parser.isSet(sessionBusOption)) {
            notifier = std::make_unique<Phosphor::DesktopNotifier>(QDBusConnection::sessionBus());
            QObject::connect(placementController.get(), &Phosphor::PlacementController::engineFileMistake,
                             notifier.get(), [&notifier](const QString& message) {
                                 notifier->show(PhosphorFsLoader::settingsFileMessageTitle(), message);
                             });
            // The engine holds only what it did not tell yet. A message that waits for its server is here. A lock that
            // fails ends without a call of lockedChanged(), so both hold the messages when the lock is complete.
            QObject::connect(&sessionManager, &Phosphor::SessionManager::lockedChanged, notifier.get(),
                             &Phosphor::DesktopNotifier::setHeld);
            notifier->setHeld(compositor.isSessionLocked());
        }
        QObject::connect(&sessionManager, &Phosphor::SessionManager::lockedChanged, placementController.get(),
                         &Phosphor::PlacementController::setEngineFileMessagesHeld);
        placementController->setEngineFileMessagesHeld(compositor.isSessionLocked());
        if (!placementController->start()) {
            QTextStream(stderr) << "Warning: failed to start in-process placement runtime\n";
        }
        if (platform && (!testMode || parser.isSet(sessionBusOption))) {
            platform->startAccessibility(QDBusConnection::sessionBus());
        }

        pluginHost = std::make_unique<Phosphor::PluginHost>(&compositor);
        pluginHost->setPartsProvider([&placementController](Phosphor::WorkspaceId workspace) {
            return placementController->describeParts(workspace);
        });
        pluginHost->applyConfig(configManager.data().plugins);
        compositor.setPluginActionInvoker([&pluginHost](std::string_view pluginId, std::string_view actionName,
                                                        std::string_view arg) -> bool {
            QVariantMap args;
            if (!arg.empty()) {
                args.insert(QStringLiteral("arg"), QString::fromUtf8(arg.data(), static_cast<qsizetype>(arg.size())));
            }
            const Phosphor::PluginInvokeResult res = pluginHost->invokeAction(
                QString::fromUtf8(pluginId.data(), static_cast<qsizetype>(pluginId.size())),
                QString::fromUtf8(actionName.data(), static_cast<qsizetype>(actionName.size())), args);
            return res.ok;
        });
    }

    PhosphorIpc::IpcRouter ipcRouter;
    // Only the targets of the placement engine, for clients that do not know which program places the windows.
    std::unique_ptr<PhosphorIpc::IpcRouter> placementRouter;
    Phosphor::OutputsIpcTarget outputsIpcTarget(&compositor, placementController.get(), &ipcRouter);
    Phosphor::SessionIpcTarget sessionIpcTarget(&compositor, &sessionManager, &ipcRouter);
    Phosphor::AccessibilityIpcTarget accessibilityIpcTarget(&compositor, &ipcRouter);
    Phosphor::InputIpcTarget inputIpcTarget(&compositor, &ipcRouter);

    std::unique_ptr<Phosphor::WindowsIpcTarget> windowsIpcTarget;
    std::unique_ptr<Phosphor::WorkspacesIpcTarget> workspacesIpcTarget;
    std::unique_ptr<Phosphor::ConfigIpcTarget> configIpcTarget;
    std::unique_ptr<Phosphor::BindsIpcTarget> bindsIpcTarget;
    std::unique_ptr<Phosphor::EffectsIpcTarget> effectsIpcTarget;
    std::unique_ptr<Phosphor::ShortcutsIpcTarget> shortcutsIpcTarget;
    std::unique_ptr<Phosphor::PluginsIpcTarget> pluginsIpcTarget;
    std::unique_ptr<Phosphor::ConfigFileWatcher> configWatcher;
    std::unique_ptr<Phosphor::ConfigFileNotice> configNotice;

    const auto registerIpcTarget = [&ipcRouter, kioskMode, testMode](const QString& name, QObject* target) {
        if (!kioskMode || Phosphor::isKioskAllowedTarget(name, testMode)) {
            (void)ipcRouter.registerTarget(name, target);
        }
    };

    registerIpcTarget(QStringLiteral("outputs"), &outputsIpcTarget);
    registerIpcTarget(QStringLiteral("session"), &sessionIpcTarget);
    registerIpcTarget(QStringLiteral("accessibility"), &accessibilityIpcTarget);
    registerIpcTarget(QStringLiteral("input"), &inputIpcTarget);

    if (!kioskMode) {
        placementRouter = std::make_unique<PhosphorIpc::IpcRouter>();
        QObject::connect(placementController.get(), &Phosphor::PlacementController::outputAdded,
                         placementController.get(), [&outputConfiguration](Phosphor::OutputId oid) {
                             outputConfiguration.apply(oid);
                         });
        windowsIpcTarget =
            std::make_unique<Phosphor::WindowsIpcTarget>(&compositor, placementController.get(), &ipcRouter);
        workspacesIpcTarget =
            std::make_unique<Phosphor::WorkspacesIpcTarget>(&compositor, placementController.get(), &ipcRouter);
        configIpcTarget = std::make_unique<Phosphor::ConfigIpcTarget>(
            &configManager, &compositor, startXwayland ? xwaylandManager.get() : nullptr, &sessionManager, &ipcRouter);
        bindsIpcTarget = std::make_unique<Phosphor::BindsIpcTarget>(&compositor, &ipcRouter);
        effectsIpcTarget = std::make_unique<Phosphor::EffectsIpcTarget>(&compositor, &ipcRouter);
        effectsIpcTarget->setPlacementController(placementController.get());
        configIpcTarget->setPlacementController(placementController.get());
        shortcutsIpcTarget = std::make_unique<Phosphor::ShortcutsIpcTarget>(&compositor, &ipcRouter);
        pluginsIpcTarget = std::make_unique<Phosphor::PluginsIpcTarget>(pluginHost.get(), &ipcRouter);
        configIpcTarget->setPluginHost(pluginHost.get());
        outputsIpcTarget.setConfig(configIpcTarget.get());

        Phosphor::ConfigFileWatcherHooks configWatcherHooks;
        configWatcherHooks.enabled = [&configManager]() {
            return configManager.data().configWatchReload;
        };
        configWatcherHooks.turnsOn = [&configManager]() {
            return configManager.fileTurnsWatchOn();
        };
        const auto watchLock = [&compositor]() {
            if (!compositor.isSessionLocked()) {
                return Phosphor::ConfigWatchLock::Unlocked;
            }
            return compositor.sessionLock().hasPendingLockedOutputs() ? Phosphor::ConfigWatchLock::Locking
                                                                      : Phosphor::ConfigWatchLock::Locked;
        };
        configWatcherHooks.lock = watchLock;
        configWatcherHooks.loaded = [&configManager]() {
            return configManager.loadedFingerprint();
        };
        configWatcherHooks.reload = [&configIpcTarget]() {
            (void)configIpcTarget->reload();
        };
        configWatcher =
            std::make_unique<Phosphor::ConfigFileWatcher>(configManager.configPath(), std::move(configWatcherHooks));
        QObject::connect(&sessionManager, &Phosphor::SessionManager::lockedChanged, configWatcher.get(),
                         &Phosphor::ConfigFileWatcher::onSessionLockedChanged);

        configNotice = std::make_unique<Phosphor::ConfigFileNotice>(configManager.configPath(),
                                                                    [&configManager](const QJsonObject& content) {
                                                                        return configManager.check(content);
                                                                    });
        if (notifier) {
            QObject::connect(configNotice.get(), &Phosphor::ConfigFileNotice::mistakeFound, notifier.get(),
                             [&notifier](const QString& message) {
                                 notifier->show(PhosphorFsLoader::settingsFileMessageTitle(), message);
                             });
            QObject::connect(&sessionManager, &Phosphor::SessionManager::lockedChanged, configNotice.get(),
                             &Phosphor::ConfigFileNotice::setHeld);
            configNotice->setHeld(compositor.isSessionLocked());
            configNotice->setFollowing(configManager.data().configWatchReload);
            configNotice->start();
            outputConfiguration.tell = [&notifier](const QString& message) {
                notifier->show(PhosphorFsLoader::settingsFileMessageTitle(), message);
            };
            if (compositor.outputKeptOn().isValid() && !outputConfiguration.untold.isEmpty()) {
                outputConfiguration.tell(outputConfiguration.untold);
            }
        }

        // The files of the placement engine follow the same rules. A lock that fails ends without a call of
        // lockedChanged(), so the engine stops reading them when the lock is complete.
        const auto updateEngineFileReload = [&configManager, &placementController, watchLock]() {
            placementController->setEngineFileReloadEnabled(configManager.data().configWatchReload
                                                            && watchLock() != Phosphor::ConfigWatchLock::Locked);
        };
        QObject::connect(&sessionManager, &Phosphor::SessionManager::lockedChanged, placementController.get(),
                         updateEngineFileReload);
        updateEngineFileReload();

        // A reload that somebody asks for also tells a mistake when Phosphor does not follow the file.
        const auto updateConfigNotice = [&configManager, &configNotice]() {
            configNotice->setFollowing(configManager.data().configWatchReload);
            configNotice->checkOnce();
        };
        configIpcTarget->setOnReloadedCallback(
            [&bindsIpcTarget, &configWatcher, updateConfigNotice, updateEngineFileReload]() {
                configWatcher->onLoaded();
                updateConfigNotice();
                updateEngineFileReload();
                bindsIpcTarget->emitReloaded();
            });

        configIpcTarget->setOnSettingChangedCallback([&bindsIpcTarget, &configManager, &configNotice, &configWatcher,
                                                      updateEngineFileReload](const QString& path) {
            configWatcher->onLoaded();
            configNotice->setFollowing(configManager.data().configWatchReload);
            updateEngineFileReload();
            if (path == QLatin1StringView("binds") || path == QLatin1StringView("switches")
                || path == QLatin1StringView("useDefaultBinds")) {
                bindsIpcTarget->emitReloaded();
            }
        });

        registerIpcTarget(QStringLiteral("windows"), windowsIpcTarget.get());
        registerIpcTarget(QStringLiteral("workspaces"), workspacesIpcTarget.get());
        registerIpcTarget(QStringLiteral("plugins"), pluginsIpcTarget.get());
        registerIpcTarget(QStringLiteral("config"), configIpcTarget.get());
        registerIpcTarget(QStringLiteral("binds"), bindsIpcTarget.get());
        registerIpcTarget(QStringLiteral("effects"), effectsIpcTarget.get());
        registerIpcTarget(QStringLiteral("shortcuts"), shortcutsIpcTarget.get());
    }

    std::unique_ptr<Phosphor::TestIpcTarget> testIpcTarget;
    if (testMode) {
        testIpcTarget = std::make_unique<Phosphor::TestIpcTarget>(&compositor, &gpuDevice, &renderer, monotonicNowMs);
        registerIpcTarget(QStringLiteral("test"), testIpcTarget.get());
    }
    Phosphor::setIpcFunctionTables(ipcRouter);
    if (kioskMode) {
        ipcRouter.setAccessCheck(Phosphor::kioskSessionCheck(compositor, testMode));
    } else {
        for (PhosphorIpc::IpcRouter* const router : {&ipcRouter, placementRouter.get()}) {
            router->setAccessCheck(Phosphor::lockedSessionCheck(compositor, placementController.get()));
            if (auto* const host = placementController->ipcHost(); host && !host->registerOn(*router)) {
                QTextStream(stderr) << "Error: an IPC target of the placement engine has the name of another target\n";
            }
        }
    }
    if (!ipcSocketPath.isEmpty()) {
        if (!ipcRouter.start(ipcSocketPath)) {
            QTextStream(stderr) << "Warning: failed to bind IPC socket at " << ipcSocketPath << "\n";
        }
    }
    // A client that connects expects an engine, so without one there is no socket.
    if (!kioskMode && placementController && placementRouter) {
        if (const QString path = resolveSocketPath(QString(PhosphorPlacementIpc::SocketRole), waylandDisplayName);
            placementController->ipcHost() && !path.isEmpty()) {
            if (placementRouter->start(path)) {
                sessionManager.setPlacementSocketPath(path);
                cmdRunnerCtx.placementSocketPath = path;
            } else {
                QTextStream(stderr) << "Error: failed to bind the placement socket at " << path
                                    << ". Another process can have it\n";
            }
        }
    }

    struct BindActionContext
    {
        Phosphor::SessionManager* session = nullptr;
        Phosphor::ConfigIpcTarget* configIpc = nullptr;
    };
    BindActionContext bindActionCtx{&sessionManager, configIpcTarget.get()};
    Phosphor::BindActionHooks bindActionHooks;
    bindActionHooks.userData = &bindActionCtx;
    if (!kioskMode) {
        bindActionHooks.onLock = [](void* data) {
            auto* const ctx = static_cast<BindActionContext*>(data);
            return ctx && ctx->session && ctx->session->requestLock();
        };
        bindActionHooks.onReloadConfig = [](void* data) {
            auto* const ctx = static_cast<BindActionContext*>(data);
            return ctx && ctx->configIpc && ctx->configIpc->reload().value(QStringLiteral("ok")).toBool();
        };
    }
    bindActionHooks.onQuit = [](void* data) {
        auto* const ctx = static_cast<BindActionContext*>(data);
        return ctx && ctx->session && ctx->session->requestQuit();
    };
    compositor.setBindActionHooks(bindActionHooks);

    (void)sessionManager.start();
    if (fullSession) {
        sessionManager.runStartupCommands();
    }

    // Handle SIGINT and SIGTERM through libwayland's signalfd event source on
    // the main thread (completely async-signal-safe).
    wl_event_source* sigIntSource =
        wl_event_loop_add_signal(compositor.display().eventLoop(), SIGINT, &onTerminationSignal, &shuttingDown);
    wl_event_source* sigTermSource =
        wl_event_loop_add_signal(compositor.display().eventLoop(), SIGTERM, &onTerminationSignal, &shuttingDown);

    // The frame clock: one tick at each vblank of the output grid, at absolute CLOCK_MONOTONIC deadlines.
    // A tick runs the full render pipeline. When render.vfrIdle is on and the scene is idle, the clock
    // steps down to about 10 ticks per second until a client, a device or the backend has an event.
    bool frameClockIdle = false;
    const auto armFrameClock = [&frameTimer, &frameClockIdle, &compositor, &app, &shuttingDown](bool idle) {
        constexpr std::uint64_t kIdleTickNs = 100'000'000ULL;
        const std::uint64_t nowNs = compositor.currentMonotonicNs();
        if (!frameTimer.armAt(compositor.nextFrameTickNs(idle ? nowNs + kIdleTickNs : nowNs))) {
            // Without the timer no frame renders again. Stop with an error, not with a frozen screen.
            // The exit is queued, so that it also works for the first arm, before the event loop runs.
            shuttingDown = true;
            QTextStream(stderr) << "Failed to arm the Phosphor frame timer\n";
            QMetaObject::invokeMethod(
                &app,
                []() {
                    QCoreApplication::exit(1);
                },
                Qt::QueuedConnection);
            return;
        }
        frameClockIdle = idle;
    };
    const auto wakeFrameClock = [&frameClockIdle, &armFrameClock]() {
        if (frameClockIdle) {
            armFrameClock(false);
        }
    };

    // Integrate libwayland-server's wl_event_loop into Qt's main event loop.
    QSocketNotifier wlNotifier(compositor.display().eventLoopFd(), QSocketNotifier::Read);
    QObject::connect(&wlNotifier, &QSocketNotifier::activated, &app, [&compositor, &wakeFrameClock]() {
        wakeFrameClock();
        compositor.display().dispatchPending(0);
    });

    // Zero-delay coalesced render trigger for host frame-ready wakeups.
    QTimer hostWakeTimer;
    hostWakeTimer.setSingleShot(true);
    QObject::connect(&hostWakeTimer, &QTimer::timeout, &app,
                     [&compositor, &renderer, &monotonicNowMs, &wakeFrameClock, &shuttingDown]() {
                         wakeFrameClock();
                         compositor.display().dispatchPending(0);
                         if (Phosphor::IBackend* b = compositor.backend()) {
                             if (!b->dispatchEvents()) {
                                 shuttingDown = true;
                                 QCoreApplication::quit();
                                 return;
                             }
                         }
                         (void)renderer.renderFrame(compositor, monotonicNowMs());
                     });

    FrameWakeContext wakeCtx{&hostWakeTimer};
    std::unique_ptr<QSocketNotifier> backendNotifier;
    if (Phosphor::IBackend* b = compositor.backend()) {
        b->setQuitCallback(&handleBackendQuit, &shuttingDown);
        b->setFrameReadyCallback(&handleHostFrameReady, &wakeCtx);
        if (b->eventFd() >= 0) {
            backendNotifier = std::make_unique<QSocketNotifier>(b->eventFd(), QSocketNotifier::Read);
            QSocketNotifier* notifierPtr = backendNotifier.get();
            QObject::connect(notifierPtr, &QSocketNotifier::activated, &app,
                             [&compositor, notifierPtr, &wakeFrameClock, &shuttingDown]() {
                                 wakeFrameClock();
                                 if (Phosphor::IBackend* bk = compositor.backend()) {
                                     if (!bk->dispatchEvents()) {
                                         shuttingDown = true;
                                         notifierPtr->setEnabled(false);
                                         QCoreApplication::quit();
                                     }
                                 }
                             });
        }
    }

    QSocketNotifier frameNotifier(frameTimer.fd(), QSocketNotifier::Read);
    QObject::connect(&frameNotifier, &QSocketNotifier::activated, &app,
                     [&compositor, &renderer, &monotonicNowMs, &frameTimer, &armFrameClock, &shuttingDown]() {
                         if (frameTimer.drain() == 0) {
                             return;
                         }
                         // Start the tick before the client requests are read. A timed commit that is
                         // read now is then checked against the vblank that this tick presents at.
                         compositor.beginFrameTick(compositor.currentMonotonicNs());
                         compositor.display().dispatchPending(0);
                         if (Phosphor::IBackend* b = compositor.backend()) {
                             if (!b->dispatchEvents()) {
                                 shuttingDown = true;
                                 compositor.endFrameTick();
                                 QCoreApplication::quit();
                                 return;
                             }
                         }
                         const std::uint32_t rendered = renderer.renderFrame(compositor, monotonicNowMs());
                         compositor.endFrameTick();
                         armFrameClock(compositor.frameClockMayStepDown(rendered));
                     });
    armFrameClock(false);

    // Render initial background frame so captureOutput() and host windows show immediately.
    (void)renderer.renderFrame(compositor, monotonicNowMs(), /*forceRenderAll=*/true);
    compositor.display().flushClients();

    std::unique_ptr<Phosphor::KioskSession> kioskSession;
    if (kioskMode) {
        QProcessEnvironment kioskEnv = Phosphor::buildKioskChildEnvironment(QProcessEnvironment::systemEnvironment(),
                                                                            waylandDisplayName, ipcRouter.socketPath());
        kioskSession = std::make_unique<Phosphor::KioskSession>(*kioskCommand, std::move(kioskEnv));
        QObject::connect(kioskSession.get(), &Phosphor::KioskSession::exited, &app, [&shuttingDown](int code) {
            shuttingDown = true;
            QCoreApplication::exit(code);
        });
    }

    // Announce bound sockets and start the kiosk client once startup rendering completes and
    // the event loop is actively serving Wayland and IPC requests.
    if (parser.isSet(printSocketOption) || parser.isSet(printIpcSocketOption) || kioskSession) {
        QTimer::singleShot(0, &app, [&]() {
            if (parser.isSet(printSocketOption) || parser.isSet(printIpcSocketOption)) {
                QTextStream out(stdout);
                if (parser.isSet(printSocketOption)) {
                    out << waylandDisplayName << "\n";
                }
                if (parser.isSet(printIpcSocketOption)) {
                    out << ipcRouter.socketPath() << "\n";
                }
                out.flush();
            }
            if (kioskSession && !shuttingDown) {
                (void)kioskSession->start();
            }
        });
    }

    const int exitCode = app.exec();
    if (configWatcher) {
        configWatcher->stop();
    }
    if (configIpcTarget) {
        configIpcTarget->setOnReloadedCallback({});
    }
    frameNotifier.setEnabled(false);
    frameTimer.disarm();
    hostWakeTimer.stop();
    wlNotifier.setEnabled(false);
    if (backendNotifier) {
        backendNotifier->setEnabled(false);
    }
    if (placementRouter) {
        placementRouter->stop();
    }
    // session.quit ends the event loop before the loop writes its reply, so the router writes it here.
    ipcRouter.stop(PhosphorIpc::IpcRouter::StopMode::Flush);
    if (kioskSession) {
        kioskSession->stop();
    }
    if (placementController) {
        if (auto* const host = placementController->ipcHost()) {
            host->unregister();
        }
    }
    if (testIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("test"), testIpcTarget.get());
        testIpcTarget.reset();
    }
    if (shortcutsIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("shortcuts"), shortcutsIpcTarget.get());
    }
    ipcRouter.unregisterTarget(QStringLiteral("input"), &inputIpcTarget);
    ipcRouter.unregisterTarget(QStringLiteral("accessibility"), &accessibilityIpcTarget);
    if (effectsIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("effects"), effectsIpcTarget.get());
    }
    if (bindsIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("binds"), bindsIpcTarget.get());
    }
    if (configIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("config"), configIpcTarget.get());
    }
    ipcRouter.unregisterTarget(QStringLiteral("session"), &sessionIpcTarget);
    if (pluginsIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("plugins"), pluginsIpcTarget.get());
    }
    if (workspacesIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("workspaces"), workspacesIpcTarget.get());
    }
    if (windowsIpcTarget) {
        ipcRouter.unregisterTarget(QStringLiteral("windows"), windowsIpcTarget.get());
    }
    ipcRouter.unregisterTarget(QStringLiteral("outputs"), &outputsIpcTarget);
    compositor.setBindActionHooks(Phosphor::BindActionHooks{});
    compositor.setOutputConfigurationObserver(Phosphor::OutputConfigurationObserver{});
    compositor.setPluginActionInvoker({});
    if (pluginHost) {
        pluginHost->unloadAll();
    }
    sessionManager.stop();
    cmdRunnerCtx.sessionManager = nullptr;
    if (platform && !kioskMode) {
        platform->stopAccessibility();
    }
    if (placementController) {
        placementController->stop();
    }
    if (sigIntSource) {
        wl_event_source_remove(sigIntSource);
    }
    if (sigTermSource) {
        wl_event_source_remove(sigTermSource);
    }
    if (xwaylandManager) {
        xwaylandManager->stop();
    }
    compositor.input().setCommandRunner(nullptr, nullptr);
    renderer.detachCompositor(compositor);
    compositor.shutdown();
    renderer.shutdown();
    gpuDevice.shutdown();
    return exitCode;
}
