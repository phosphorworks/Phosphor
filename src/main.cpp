// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSocketNotifier>
#include <QTextStream>
#include <QTimer>

#include <csignal>
#include <memory>
#include <string>
#include <vector>

namespace {

int onTerminationSignal(int /*signalNumber*/, void* /*data*/)
{
    QCoreApplication::quit();
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("phosphor"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Phosphor Wayland compositor"));
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption outputOption(QStringList{QStringLiteral("o"), QStringLiteral("output")},
                                    QStringLiteral("Headless output spec WxH[@scale][+x,y] (repeatable)."),
                                    QStringLiteral("spec"));
    QCommandLineOption socketOption(QStringList{QStringLiteral("s"), QStringLiteral("socket")},
                                    QStringLiteral("Wayland socket name (auto-selected when omitted)."),
                                    QStringLiteral("name"));
    QCommandLineOption printSocketOption(QStringLiteral("print-socket"),
                                         QStringLiteral("Print the bound Wayland socket name to stdout once ready."));

    parser.addOption(outputOption);
    parser.addOption(socketOption);
    parser.addOption(printSocketOption);
    parser.process(app);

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

    const QByteArray socketUtf8 = parser.value(socketOption).toUtf8();
    const std::string preferredSocket(socketUtf8.constData(), static_cast<std::size_t>(socketUtf8.size()));

    Phosphor::Compositor compositor;
    if (!compositor.init(std::make_unique<Phosphor::HeadlessBackend>(std::move(specs)), preferredSocket)) {
        QTextStream(stderr) << "Failed to initialize Phosphor compositor\n";
        return 1;
    }

    if (parser.isSet(printSocketOption)) {
        QTextStream out(stdout);
        out << QString::fromUtf8(compositor.display().socketName().c_str()) << "\n";
        out.flush();
    }

    // Handle SIGINT and SIGTERM through libwayland's signalfd event source on
    // the main thread (completely async-signal-safe).
    wl_event_source* sigIntSource =
        wl_event_loop_add_signal(compositor.display().eventLoop(), SIGINT, &onTerminationSignal, nullptr);
    wl_event_source* sigTermSource =
        wl_event_loop_add_signal(compositor.display().eventLoop(), SIGTERM, &onTerminationSignal, nullptr);

    QElapsedTimer clock;
    clock.start();

    // Integrate libwayland-server's wl_event_loop into Qt's main event loop.
    // Protocol dispatch flushes replies immediately; frame callbacks pace at 60 Hz below.
    QSocketNotifier wlNotifier(compositor.display().eventLoopFd(), QSocketNotifier::Read);
    QObject::connect(&wlNotifier, &QSocketNotifier::activated, &app, [&compositor]() {
        compositor.display().dispatchPending(0);
    });

    // Periodic 60 Hz frame tick so pending frame callbacks fire even without damage.
    QTimer frameTimer;
    frameTimer.setInterval(16);
    QObject::connect(&frameTimer, &QTimer::timeout, &app, [&compositor, &clock]() {
        compositor.display().dispatchPending(0);
        compositor.tickFrame(static_cast<std::uint32_t>(clock.elapsed()));
    });
    frameTimer.start();

    compositor.display().flushClients();

    const int exitCode = app.exec();
    if (sigIntSource) {
        wl_event_source_remove(sigIntSource);
    }
    if (sigTermSource) {
        wl_event_source_remove(sigTermSource);
    }
    compositor.shutdown();
    return exitCode;
}
