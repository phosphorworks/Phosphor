// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <phosphorplacementhost.h>

#include <PhosphorConfig/HostDirectory.h>
#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleHost.h>
#include <PhosphorEngineRuntime/PlacementSettingsHost.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorPlacementControlCore/PlacementHostResolver.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

#include <cstdio>

using namespace Phosphor::ControlModule;

namespace {

constexpr const char* kChildCaseEnvVar = "PHOSPHOR_PREPARE_CHILD_CASE";

PhosphorConfig::HostDescriptor makeDescriptor(const QString& id, const QString& name, const QString& socketRole,
                                              const QStringList& desktops)
{
    PhosphorConfig::HostDescriptor desc;
    desc.id = id;
    desc.name = name;
    desc.socketRole = socketRole;
    desc.backend = QStringLiteral("json");
    desc.configPath = QStringLiteral("$XDG_CONFIG_HOME/phosphor-works/%1/config.json").arg(id);
    desc.desktops = desktops;
    desc.configVersion = 1;
    return desc;
}

bool writeHostDescriptorFile(const QString& dirPath, const QString& fileName, const QByteArray& json)
{
    if (!QDir().mkpath(dirPath)) {
        return false;
    }
    QFile file(QDir(dirPath).filePath(fileName));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return file.write(json) == json.size();
}

bool stageModuleAndDescriptors(const QTemporaryDir& dir, QString& modulesPathOut, QString& dataHomeOut,
                               QString& stateHomeOut, QString& runtimeDirOut)
{
    dataHomeOut = dir.filePath(QStringLiteral("data"));
    stateHomeOut = dir.filePath(QStringLiteral("state"));
    runtimeDirOut = dir.filePath(QStringLiteral("runtime"));
    if (!QDir().mkpath(stateHomeOut) || !QDir().mkpath(runtimeDirOut)) {
        return false;
    }

    const QString hostsDir = dataHomeOut + QStringLiteral("/phosphor-works/placement-hosts");
    if (!writeHostDescriptorFile(
            hostsDir, QStringLiteral("phosphor.json"),
            R"({"Id":"phosphor","Name":"Phosphor","SocketRole":"phosphor-placement","Backend":"json","ConfigPath":"$XDG_CONFIG_HOME/phosphor-works/phosphor/config.json","ConfigVersion":1,"Desktops":["Phosphor"],"Capabilities":["compositor-outputs","external-window-decorations","virtual-screens"]})")) {
        return false;
    }
    if (!writeHostDescriptorFile(
            hostsDir, QStringLiteral("plasmazones.json"),
            R"({"Id":"plasmazones","Name":"PlasmaZones","SocketRole":"phosphor-placement","Backend":"json","ConfigPath":"$XDG_CONFIG_HOME/phosphor-works/plasmazones/config.json","ConfigVersion":1,"Desktops":["KDE"]})")) {
        return false;
    }

    // Stage phosphor.so once in this child process. Loading a copied path twice triggers duplicate QML registration.
    modulesPathOut = dir.filePath(QStringLiteral("modules"));
    const QString module = modulesPathOut + QStringLiteral("/module.so");
    const QFileDevice::Permissions mode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    if (!QDir().mkpath(modulesPathOut) || !QFile::setPermissions(modulesPathOut, mode)) {
        return false;
    }
    if (!QFile::copy(QStringLiteral(PHOSPHOR_CONTROL_MODULE_PATH), module) || !QFile::setPermissions(module, mode)) {
        return false;
    }
    return true;
}

int runForeignHostChildCase()
{
    QTemporaryDir dir;
    if (!dir.isValid()) {
        std::fprintf(stderr, "Failed to create temporary directory.\n");
        return 1;
    }

    QString modulesPath;
    QString dataHome;
    QString stateHome;
    QString runtimeDir;
    if (!stageModuleAndDescriptors(dir, modulesPath, dataHome, stateHome, runtimeDir)) {
        std::fprintf(stderr, "Failed to stage module and host descriptors.\n");
        return 1;
    }

    const QList<std::pair<const char*, QByteArray>> envVars{
        {"XDG_DATA_HOME", dataHome.toUtf8()},
        {"XDG_DATA_DIRS", dataHome.toUtf8()},
        {"XDG_STATE_HOME", stateHome.toUtf8()},
        {"XDG_RUNTIME_DIR", runtimeDir.toUtf8()},
        {"XDG_CURRENT_DESKTOP", QByteArrayLiteral("KDE")},
        {"PHOSPHOR_CONTROL_SOCKET", QByteArray{}},
        {"PHOSPHOR_PLACEMENT_SOCKET", QByteArray{}},
    };
    QList<std::pair<bool, QByteArray>> savedEnv;
    for (const auto& [name, value] : envVars) {
        savedEnv.append({qEnvironmentVariableIsSet(name), qgetenv(name)});
        qputenv(name, value);
    }
    const auto envGuard = qScopeGuard([&]() {
        for (qsizetype i = 0; i < envVars.size(); ++i) {
            if (savedEnv.at(i).first) {
                qputenv(envVars.at(i).first, savedEnv.at(i).second);
            } else {
                qunsetenv(envVars.at(i).first);
            }
        }
    });

    // Install a foreign host first to simulate PlasmaZonesModule::prepare().
    PhosphorEngineRuntime::PlacementSettingsHost foreignHost;
    foreignHost.appliesWindowAppearance = true;
    foreignHost.supportsDynamicWorkspaces = true;
    PhosphorEngineRuntime::setPlacementSettingsHost(foreignHost);

    PhosphorControl::ApplicationController app;
    PhosphorControl::ModuleHost host(&app);
    host.setSearchPaths({{modulesPath, PhosphorRegistry::PluginOrigin::Development}});
    host.setSentinelPath(dir.filePath(QStringLiteral("loading")));
    host.setLiveReload(false);
    host.start();

    if (!host.isPrepared(QStringLiteral("phosphor"))) {
        std::fprintf(stderr, "Phosphor module did not prepare.\n");
        return 1;
    }
    // KDE resolves to "plasmazones", so Phosphor keeps the foreign host unchanged.
    const PhosphorEngineRuntime::PlacementSettingsHost& installed = PhosphorEngineRuntime::placementSettingsHost();
    if (!installed.appliesWindowAppearance || !installed.supportsDynamicWorkspaces) {
        std::fprintf(stderr, "Phosphor overwrote the foreign PlacementSettingsHost.\n");
        return 1;
    }
    return 0;
}

int runPhosphorHostChildCase()
{
    QTemporaryDir dir;
    if (!dir.isValid()) {
        std::fprintf(stderr, "Failed to create temporary directory.\n");
        return 1;
    }

    QString modulesPath;
    QString dataHome;
    QString stateHome;
    QString runtimeDir;
    if (!stageModuleAndDescriptors(dir, modulesPath, dataHome, stateHome, runtimeDir)) {
        std::fprintf(stderr, "Failed to stage module and host descriptors.\n");
        return 1;
    }

    const QList<std::pair<const char*, QByteArray>> envVars{
        {"XDG_DATA_HOME", dataHome.toUtf8()},
        {"XDG_DATA_DIRS", dataHome.toUtf8()},
        {"XDG_STATE_HOME", stateHome.toUtf8()},
        {"XDG_RUNTIME_DIR", runtimeDir.toUtf8()},
        {"XDG_CURRENT_DESKTOP", QByteArrayLiteral("Phosphor")},
        {"PHOSPHOR_CONTROL_SOCKET", QByteArray{}},
        {"PHOSPHOR_PLACEMENT_SOCKET", QByteArray{}},
    };
    QList<std::pair<bool, QByteArray>> savedEnv;
    for (const auto& [name, value] : envVars) {
        savedEnv.append({qEnvironmentVariableIsSet(name), qgetenv(name)});
        qputenv(name, value);
    }
    const auto envGuard = qScopeGuard([&]() {
        for (qsizetype i = 0; i < envVars.size(); ++i) {
            if (savedEnv.at(i).first) {
                qputenv(envVars.at(i).first, savedEnv.at(i).second);
            } else {
                qunsetenv(envVars.at(i).first);
            }
        }
    });

    if (PhosphorEngineRuntime::hasPlacementSettingsHost()) {
        std::fprintf(stderr, "PlacementSettingsHost already exists before prepare.\n");
        return 1;
    }

    PhosphorControl::ApplicationController app;
    PhosphorControl::ModuleHost host(&app);
    host.setSearchPaths({{modulesPath, PhosphorRegistry::PluginOrigin::Development}});
    host.setSentinelPath(dir.filePath(QStringLiteral("loading")));
    host.setLiveReload(false);
    host.start();

    if (!host.isPrepared(QStringLiteral("phosphor"))) {
        std::fprintf(stderr, "Phosphor module did not prepare.\n");
        return 1;
    }
    if (!PhosphorEngineRuntime::hasPlacementSettingsHost()) {
        std::fprintf(stderr, "Phosphor did not install PlacementSettingsHost.\n");
        return 1;
    }
    const PhosphorEngineRuntime::PlacementSettingsHost& installed = PhosphorEngineRuntime::placementSettingsHost();
    if (installed.appliesWindowAppearance || installed.supportsDynamicWorkspaces
        || installed.createMoveLattice != nullptr || !installed.layoutImportSources.isEmpty()) {
        std::fprintf(stderr, "Installed PlacementSettingsHost has unexpected fields.\n");
        return 1;
    }

    // A second prepare call skips re-installing so no post-read warning occurs.
    PhosphorControl::ApplicationController secondApp;
    PhosphorControl::ModuleHost secondHost(&secondApp);
    secondHost.setSearchPaths({{modulesPath, PhosphorRegistry::PluginOrigin::Development}});
    secondHost.setSentinelPath(dir.filePath(QStringLiteral("loading-second")));
    secondHost.setLiveReload(false);
    secondHost.start();

    if (!secondHost.isPrepared(QStringLiteral("phosphor"))) {
        std::fprintf(stderr, "Second ModuleHost did not prepare Phosphor module.\n");
        return 1;
    }
    return 0;
}

} // namespace

class TestPhase14ControlModulePrepare final : public QObject
{
    Q_OBJECT

private:
    void runChildCase(const QString& caseName)
    {
        QProcess process;
        process.setProgram(QCoreApplication::applicationFilePath());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QLatin1String(kChildCaseEnvVar), caseName);
        process.setProcessEnvironment(env);
        process.start();
        QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));
        QVERIFY2(process.waitForFinished(15000), qPrintable(process.errorString()));
        const QByteArray combined = process.readAllStandardOutput() + process.readAllStandardError();
        QVERIFY2(process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0, combined.constData());
    }

private Q_SLOTS:
    void testShippedHostDescriptorCapabilities()
    {
        QFile file(QStringLiteral(PHOSPHOR_PLACEMENT_HOST_FILE));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.errorString()));
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
        QCOMPARE(parseError.error, QJsonParseError::NoError);
        QVERIFY(doc.isObject());

        QString why;
        const std::optional<PhosphorConfig::HostDescriptor> descriptor =
            PhosphorConfig::HostDescriptor::parse(doc.object(), &why);
        QVERIFY2(descriptor.has_value(), qPrintable(why));
        QCOMPARE(descriptor->id, QStringLiteral("phosphor"));
        QCOMPARE(descriptor->desktops, QStringList{QStringLiteral("Phosphor")});
        QCOMPARE(descriptor->capabilities,
                 (QStringList{QStringLiteral("compositor-outputs"), QStringLiteral("external-window-decorations"),
                              QStringLiteral("virtual-screens")}));

        namespace HostCapability = PhosphorPlacementControlCore::HostCapability;
        const PhosphorPlacementControlCore::ResolvedPlacementHost resolved =
            PhosphorPlacementControlCore::resolvePlacementHost({*descriptor}, std::nullopt, 0,
                                                               {QStringLiteral("Phosphor")}, false);
        QVERIFY(resolved.isValid());
        QCOMPARE(resolved.hostId(), QStringLiteral("phosphor"));
        QVERIFY(resolved.hasCapability(HostCapability::CompositorOutputs));
        QVERIFY(resolved.hasCapability(HostCapability::ExternalWindowDecorations));
        QVERIFY(resolved.hasCapability(HostCapability::VirtualScreens));
        QVERIFY(!resolved.hasCapability(HostCapability::DynamicWorkspaces));
        QVERIFY(!resolved.hasCapability(HostCapability::KWinEffects));
    }

    void testPhosphorPlacementSettingsHostDefaults()
    {
        const PhosphorEngineRuntime::PlacementSettingsHost host = phosphorPlacementSettingsHost();
        QCOMPARE(host.appliesWindowAppearance, false);
        QCOMPARE(host.supportsDynamicWorkspaces, false);
        QVERIFY(host.createMoveLattice == nullptr);
        QVERIFY(host.workspacesPrerequisiteMet == nullptr);
        QVERIFY(host.watchWorkspacesPrerequisite == nullptr);
        QVERIFY(host.layoutImportSources.isEmpty());
        QVERIFY(!host.settingsCreated);
    }

    void testPreparePlacementHostSelection()
    {
        const QList<PhosphorConfig::HostDescriptor> descriptors{
            makeDescriptor(QStringLiteral("phosphor"), QStringLiteral("Phosphor"), QStringLiteral("phosphor-placement"),
                           {QStringLiteral("Phosphor")}),
            makeDescriptor(QStringLiteral("plasmazones"), QStringLiteral("PlasmaZones"),
                           QStringLiteral("phosphor-placement"), {QStringLiteral("KDE")}),
        };

        // Empty descriptors never install.
        int calls = 0;
        QVERIFY(!preparePlacementHost({}, std::nullopt, 0, {QStringLiteral("Phosphor")},
                                      [&](const PhosphorEngineRuntime::PlacementSettingsHost&) {
                                          ++calls;
                                      }));
        QCOMPARE(calls, 0);

        // Active desktop "Phosphor" installs Phosphor's PlacementSettingsHost.
        PhosphorEngineRuntime::PlacementSettingsHost installed;
        installed.appliesWindowAppearance = true;
        installed.supportsDynamicWorkspaces = true;
        QVERIFY(preparePlacementHost(descriptors, std::nullopt, 0, {QStringLiteral("Phosphor")},
                                     [&](const PhosphorEngineRuntime::PlacementSettingsHost& host) {
                                         ++calls;
                                         installed = host;
                                     }));
        QCOMPARE(calls, 1);
        QCOMPARE(installed.appliesWindowAppearance, false);
        QCOMPARE(installed.supportsDynamicWorkspaces, false);
        QVERIFY(installed.createMoveLattice == nullptr);
        QVERIFY(installed.layoutImportSources.isEmpty());

        // Active desktop "KDE" resolves to "plasmazones" and skips install.
        QVERIFY(!preparePlacementHost(descriptors, std::nullopt, 0, {QStringLiteral("KDE")},
                                      [&](const PhosphorEngineRuntime::PlacementSettingsHost&) {
                                          ++calls;
                                      }));
        QCOMPARE(calls, 1);

        // Ambiguous desktops with no record skip install.
        QVERIFY(!preparePlacementHost(descriptors, std::nullopt, 0, {QStringLiteral("KDE"), QStringLiteral("Phosphor")},
                                      [&](const PhosphorEngineRuntime::PlacementSettingsHost&) {
                                          ++calls;
                                      }));
        QCOMPARE(calls, 1);

        // An unexpandable configPath yields an empty resolved path and skips install.
        PhosphorConfig::HostDescriptor badPathDesc =
            makeDescriptor(QStringLiteral("phosphor"), QStringLiteral("Phosphor"), QStringLiteral("phosphor-placement"),
                           {QStringLiteral("Phosphor")});
        badPathDesc.configPath = QStringLiteral("$UNKNOWN_ROOT/phosphor/config.json");
        QVERIFY(!preparePlacementHost({badPathDesc}, std::nullopt, 0, {QStringLiteral("Phosphor")},
                                      [&](const PhosphorEngineRuntime::PlacementSettingsHost&) {
                                          ++calls;
                                      }));
        QCOMPARE(calls, 1);

        // Running Phosphor record wins over a foreign desktop.
        PhosphorConfig::HostRecord phosphorRecord;
        phosphorRecord.host = QStringLiteral("phosphor");
        phosphorRecord.configPath = QStringLiteral("/tmp/phosphor-config.json");
        phosphorRecord.pid = 4242;
        phosphorRecord.written = QDateTime::currentDateTimeUtc();
        QVERIFY(preparePlacementHost(descriptors, phosphorRecord, 4242, {QStringLiteral("KDE")},
                                     [&](const PhosphorEngineRuntime::PlacementSettingsHost&) {
                                         ++calls;
                                     }));
        QCOMPARE(calls, 2);

        // Running PlasmaZones record wins over Phosphor desktop and skips install.
        PhosphorConfig::HostRecord pzRecord;
        pzRecord.host = QStringLiteral("plasmazones");
        pzRecord.configPath = QStringLiteral("/tmp/plasmazones-config.json");
        pzRecord.pid = 7331;
        pzRecord.written = QDateTime::currentDateTimeUtc();
        QVERIFY(!preparePlacementHost(descriptors, pzRecord, 7331, {QStringLiteral("Phosphor")},
                                      [&](const PhosphorEngineRuntime::PlacementSettingsHost&) {
                                          ++calls;
                                      }));
        QCOMPARE(calls, 2);
    }

    void testProbePlacementHostPidViaSoPeercred()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // Non-absolute and missing paths return 0.
        QCOMPARE(probePlacementSocketPid(QStringLiteral("relative.sock")), qint64{0});
        QCOMPARE(probePlacementSocketPid(dir.filePath(QStringLiteral("missing.sock"))), qint64{0});

        // Start a real PhosphorIpc::IpcRouter socket and verify SO_PEERCRED returns our PID.
        const QString socketPath = dir.filePath(QStringLiteral("placement.sock"));
        PhosphorIpc::IpcRouter router;
        QVERIFY(router.start(socketPath));
        QCOMPARE(probePlacementSocketPid(socketPath), QCoreApplication::applicationPid());

        const QList<PhosphorConfig::HostDescriptor> descriptors{
            makeDescriptor(QStringLiteral("phosphor"), QStringLiteral("Phosphor"), QStringLiteral("role-a"),
                           {QStringLiteral("Phosphor")}),
            makeDescriptor(QStringLiteral("plasmazones"), QStringLiteral("PlasmaZones"), QStringLiteral("role-b"),
                           {QStringLiteral("KDE")}),
        };
        PhosphorConfig::HostRecord record;
        record.host = QStringLiteral("plasmazones");
        record.configPath = QStringLiteral("/tmp/pz.json");
        record.pid = QCoreApplication::applicationPid();
        record.written = QDateTime::currentDateTimeUtc();

        QStringList probedRoles;
        const qint64 pid = probePlacementHostPid(descriptors, record, [&](const QString& role) {
            probedRoles.append(role);
            return role == QLatin1String("role-a") ? socketPath : dir.filePath(QStringLiteral("absent.sock"));
        });
        // Probe checks the recorded host's role ("role-b") first, then "role-a" returns our PID.
        QCOMPARE(probedRoles, (QStringList{QStringLiteral("role-b"), QStringLiteral("role-a")}));
        QCOMPARE(pid, QCoreApplication::applicationPid());
        router.stop();
    }

    void testModulePrepareDoesNotOverwriteForeignHost()
    {
        runChildCase(QStringLiteral("foreign"));
    }

    void testModulePrepareInstallsPhosphorHostWhenActive()
    {
        runChildCase(QStringLiteral("phosphor"));
    }
};

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QString childCase = qEnvironmentVariable(kChildCaseEnvVar);
    if (childCase == QLatin1String("foreign")) {
        return runForeignHostChildCase();
    }
    if (childCase == QLatin1String("phosphor")) {
        return runPhosphorHostChildCase();
    }
    TestPhase14ControlModulePrepare tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_control_module_prepare.moc"
