// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <PhosphorControl/ModuleTestHost.h>

#include <QDir>
#include <QScopeGuard>
#include <QString>
#include <QStringList>
#include <QTest>

class TestPhase14ControlModuleTestHost final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void moduleTestHost_passes()
    {
        // Prevent ModuleTestHost from connecting to any live desktop compositor.
        const QByteArray prevSocket = qgetenv("PHOSPHOR_CONTROL_SOCKET");
        const bool hadSocket = qEnvironmentVariableIsSet("PHOSPHOR_CONTROL_SOCKET");
        qputenv("PHOSPHOR_CONTROL_SOCKET", "");
        const auto socketGuard = qScopeGuard([&]() {
            if (hadSocket) {
                qputenv("PHOSPHOR_CONTROL_SOCKET", prevSocket);
            } else {
                qunsetenv("PHOSPHOR_CONTROL_SOCKET");
            }
        });

        const QString pluginPath = QStringLiteral(PHOSPHOR_CONTROL_MODULE_PATH);
        QVERIFY2(QFile::exists(pluginPath), qPrintable(QStringLiteral("Missing plugin: %1").arg(pluginPath)));

        const QString stagingDir = QStringLiteral(PHOSPHOR_CONTROL_MODULE_STAGING_DIR);
        QVERIFY(QDir().mkpath(stagingDir));

        PhosphorControl::ModuleTestHost host(pluginPath);
        host.setStagingDirectory(stagingDir);
        const QStringList problems = host.run();
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModuleTestHost)
#include "test_phase14_control_module_testhost.moc"
