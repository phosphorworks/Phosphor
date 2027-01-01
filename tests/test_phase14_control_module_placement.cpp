// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Loads the real settings module beside the real module of the window placement, which has the pages for the tabs and
// the sections of Phosphor. A process can load a real module only once, so this test has a program of its own.

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleHost.h>
#include <PhosphorControl/PageRegistry.h>
#include <PhosphorControl/StagingDomain.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <memory>
#include <utility>

namespace {

const QString Placement = QStringLiteral("placement");
const QString Module = QStringLiteral("phosphor");

} // namespace

/// The screens of a compositor that asks whether to keep a change
class AskingOutputs final : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE QVariantList list() const
    {
        const QVariantMap mode{{QStringLiteral("width"), 1920},
                               {QStringLiteral("height"), 1080},
                               {QStringLiteral("refreshMilliHz"), 60000},
                               {QStringLiteral("preferred"), true}};
        return {QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")},
                            {QStringLiteral("enabled"), true},
                            {QStringLiteral("primary"), true},
                            {QStringLiteral("x"), 0},
                            {QStringLiteral("y"), 0},
                            {QStringLiteral("width"), 1920},
                            {QStringLiteral("height"), 1080},
                            {QStringLiteral("pixelWidth"), 1920},
                            {QStringLiteral("pixelHeight"), 1080},
                            {QStringLiteral("refreshMilliHz"), 60000},
                            {QStringLiteral("scale"), 1.0},
                            {QStringLiteral("transform"), QStringLiteral("normal")},
                            {QStringLiteral("modes"), QVariantList{mode}}}};
    }

    Q_INVOKABLE QVariantMap configure(const QVariantList& changes, bool test, bool persist, int revertAfter)
    {
        Q_UNUSED(changes)
        Q_UNUSED(test)
        Q_UNUSED(persist)
        return {{QStringLiteral("applied"), true}, {QStringLiteral("revertsInSeconds"), revertAfter}};
    }

    Q_INVOKABLE bool confirm()
    {
        return true;
    }

Q_SIGNALS:
    void outputAdded();
    void outputChanged();
    void outputRemoved();
    void configurationReverted();
    void profileChanged();
};

class TestPhase14ControlModulePlacement final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        const QString modules = m_dir.filePath(QStringLiteral("modules"));
        const QFileDevice::Permissions mode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QVERIFY(QDir().mkpath(modules));
        QVERIFY(QFile::setPermissions(modules, mode));
        const QList<std::pair<QString, QString>> files{
            {QStringLiteral(PHOSPHOR_CONTROL_MODULE_PATH), modules + QStringLiteral("/phosphor.so")},
            {QStringLiteral(PLACEMENT_MODULE_PATH), modules + QStringLiteral("/placement.so")}};
        for (const auto& [from, to] : files) {
            QVERIFY(QFile::copy(from, to));
            QVERIFY(QFile::setPermissions(to, mode));
        }

        // The settings belong to a session of Phosphor.
        const QString hosts = m_dir.filePath(QStringLiteral("data/phosphor-works/placement-hosts"));
        QVERIFY(QDir().mkpath(hosts));
        QVERIFY(QFile::copy(QStringLiteral(PHOSPHOR_PLACEMENT_HOST_FILE), hosts + QStringLiteral("/phosphor.json")));
        qputenv("XDG_DATA_HOME", m_dir.filePath(QStringLiteral("data")).toUtf8());
        qputenv("XDG_DATA_DIRS", m_dir.filePath(QStringLiteral("data")).toUtf8());
        qputenv("XDG_CURRENT_DESKTOP", "Phosphor");

        const QString socket = m_dir.filePath(QStringLiteral("phosphor.sock"));
        QVERIFY(m_router.registerTarget(QStringLiteral("outputs"), &m_outputs));
        QVERIFY(m_router.start(socket));
        qputenv("PHOSPHOR_CONTROL_SOCKET", socket.toUtf8());

        m_host = std::make_unique<PhosphorControl::ModuleHost>(&m_app);
        m_host->setSearchPaths({{modules, PhosphorRegistry::PluginOrigin::Development}});
        m_host->setSentinelPath(m_dir.filePath(QStringLiteral("loading")));
        m_host->setConfigRedirect(m_dir.filePath(QStringLiteral("config")));
        m_host->setLiveReload(false);
        // As the program of the settings does it
        m_host->setPrimaryModule(Placement);
        m_host->start();
        QCOMPARE(m_host->moduleIds(), (QStringList{Module, Placement}));
        for (const QString& id : {Placement, Module}) {
            QString error;
            QVERIFY2(m_host->loadModule(id, &error), qPrintable(id + QStringLiteral(": ") + error));
        }
    }

    void everySectionHasItsPage()
    {
        QStringList refused;
        for (const PhosphorControl::ModuleHost::RefusedExtension& extension : m_host->refusedExtensions()) {
            refused.append(extension.id + QStringLiteral(": ") + extension.reason);
        }
        QVERIFY2(refused.isEmpty(), qPrintable(refused.join(QLatin1Char('\n'))));

        const auto metadata = m_host->metadata(Module);
        QVERIFY(metadata);
        int sections = 0;
        for (const PhosphorControl::ModuleExtensionMetadata& extension : metadata->extensions) {
            if (!extension.target.startsWith(Placement + QLatin1Char(':'))) {
                continue;
            }
            ++sections;
            QVERIFY2(!m_app.registry()->entry(extension.target).isHidden, qPrintable(extension.target));
            const QString id = Module + QLatin1Char(':') + extension.id;
            QVERIFY2(m_host->extensionsOn(extension.target).contains(id), qPrintable(id));
            const QVariantList shown = m_app.extensionsFor(extension.target, extension.slot);
            QVERIFY2(!shown.isEmpty(), qPrintable(id));
        }
        QVERIFY(sections > 0);
    }

    // A setting that moves to a different page must not stay at its old place, such as "Hardware pointer".
    void eachSettingHasOnePlace()
    {
        const auto metadata = m_host->metadata(Module);
        QVERIFY(metadata);
        QStringList anchors;
        for (const PhosphorControl::ModulePageMetadata& page : metadata->pages) {
            anchors.append(page.anchors);
        }
        for (const PhosphorControl::ModuleExtensionMetadata& extension : metadata->extensions) {
            anchors.append(extension.anchors);
        }
        QStringList found;
        for (const PhosphorControl::ModuleSearchEntryMetadata& entry : metadata->search) {
            found.append(entry.anchor);
        }
        QVERIFY(anchors.contains(QStringLiteral("cursorHardwarePolicy")));
        for (const QString& anchor : std::as_const(anchors)) {
            QVERIFY2(anchors.count(anchor) == 1, qPrintable(anchor));
            QVERIFY2(found.count(anchor) <= 1, qPrintable(anchor));
        }
    }

    // The old pages had a reset for these settings. One section on a page is enough for the page, so each one counts.
    void eachSectionCanBeReset()
    {
        QVERIFY(m_app.canResetPage(QStringLiteral("placement:compatibility")));
        int sections = 0;
        for (const PhosphorControl::ModuleHost::ModuleExtension& extension : m_host->moduleExtensions(Module)) {
            // Its reset takes all rules away, and the page Rules has none.
            if (extension.id == QLatin1String("shellSurfaces")) {
                continue;
            }
            QVERIFY2(extension.domain, qPrintable(extension.id));
            // A second tab with the same settings has the domain of the first one as its source.
            if (extension.domain->metaObject()->indexOfProperty("source") >= 0) {
                continue;
            }
            ++sections;
            QVERIFY2(extension.domain->supportsReset(), qPrintable(extension.id));
        }
        QVERIFY(sections >= 6);
    }

    void onePageIsForWorkspaces()
    {
        QStringList pages;
        for (const PhosphorControl::PageRegistry::Entry& page : m_app.registry()->allPages()) {
            if (page.title == QLatin1String("Workspaces") && !page.isHidden) {
                pages.append(page.id);
            }
        }
        QCOMPARE(pages, QStringList{QStringLiteral("phosphor:workspaces")});
    }

    void theQuestionOpensThePageScreens()
    {
        const QList<PhosphorControl::ModuleHost::ModuleExtension> extensions = m_host->moduleExtensions(Module);
        const auto arrange = std::ranges::find(extensions, QStringLiteral("screensArrange"),
                                               &PhosphorControl::ModuleHost::ModuleExtension::id);
        QVERIFY(arrange != extensions.cend() && arrange->domain);
        PhosphorControl::StagingDomain* const screens = arrange->domain;
        QTRY_COMPARE(screens->property("screens").toList().size(), 1);

        m_app.setCurrentPageId(QStringLiteral("phosphor:privacy"));
        QVERIFY(QMetaObject::invokeMethod(screens, "setScreenScale", Q_ARG(QString, QStringLiteral("DP-1")),
                                          Q_ARG(double, 1.5)));
        QVERIFY(screens->isDirty());
        QCOMPARE(m_app.currentPageId(), QStringLiteral("phosphor:privacy"));
        screens->apply();
        QTRY_COMPARE(m_app.currentPageId(), QStringLiteral("placement:screens"));
        QVERIFY(screens->property("confirmSeconds").toInt() > 0);
    }

    void cleanupTestCase()
    {
        m_host.reset();
        m_router.stop();
    }

private:
    QTemporaryDir m_dir;
    PhosphorIpc::IpcRouter m_router;
    AskingOutputs m_outputs;
    PhosphorControl::ApplicationController m_app;
    std::unique_ptr<PhosphorControl::ModuleHost> m_host;
};

QTEST_MAIN(TestPhase14ControlModulePlacement)
#include "test_phase14_control_module_placement.moc"
