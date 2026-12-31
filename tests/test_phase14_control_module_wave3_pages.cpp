// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bindspagecontroller.h>
#include <inputpagecontroller.h>
#include <outputspagecontroller.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/QQmlExtensionPlugin>

#include <cmath>
#include <memory>

Q_IMPORT_QML_PLUGIN(Phosphor_DesignPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_SettingsPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_StylePlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_controlPlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_compositor_controlmodulePlugin)

using namespace Phosphor::ControlModule;

namespace {

class MockOutputsTarget final : public QObject
{
    Q_OBJECT

public:
    QVariantList outputList;
    bool rejectNext = false;
    QString lastMethod;
    QVariantList lastArgs;

    Q_INVOKABLE QVariantList list() const
    {
        return outputList;
    }

    Q_INVOKABLE bool setMode(const QString& name, int width, int height, int refreshMilliHz)
    {
        lastMethod = QStringLiteral("setMode");
        lastArgs = {name, width, height, refreshMilliHz};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("pixelWidth"), width);
                m.insert(QStringLiteral("pixelHeight"), height);
                m.insert(QStringLiteral("refreshMilliHz"), refreshMilliHz);
                const double scale = std::max(0.1, m.value(QLatin1String("scale"), 1.0).toDouble());
                m.insert(QStringLiteral("width"), static_cast<int>(std::lround(width / scale)));
                m.insert(QStringLiteral("height"), static_cast<int>(std::lround(height / scale)));
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setScale(const QString& name, double scale)
    {
        lastMethod = QStringLiteral("setScale");
        lastArgs = {name, scale};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("scale"), scale);
                const int pw = m.value(QLatin1String("pixelWidth"), 1920).toInt();
                const int ph = m.value(QLatin1String("pixelHeight"), 1080).toInt();
                m.insert(QStringLiteral("width"), static_cast<int>(std::lround(pw / scale)));
                m.insert(QStringLiteral("height"), static_cast<int>(std::lround(ph / scale)));
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setTransform(const QString& name, const QString& transform)
    {
        lastMethod = QStringLiteral("setTransform");
        lastArgs = {name, transform};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("transform"), transform);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setPosition(const QString& name, int x, int y)
    {
        lastMethod = QStringLiteral("setPosition");
        lastArgs = {name, x, y};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("x"), x);
                m.insert(QStringLiteral("y"), y);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setEnabled(const QString& name, bool enabled)
    {
        lastMethod = QStringLiteral("setEnabled");
        lastArgs = {name, enabled};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("enabled"), enabled);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setHdr(const QString& name, bool enabled)
    {
        lastMethod = QStringLiteral("setHdr");
        lastArgs = {name, enabled};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("hdrEnabled"), enabled);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setSdrBrightness(const QString& name, double nits)
    {
        lastMethod = QStringLiteral("setSdrBrightness");
        lastArgs = {name, nits};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("sdrBrightnessNits"), nits);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setPrimary(const QString& name)
    {
        lastMethod = QStringLiteral("setPrimary");
        lastArgs = {name};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            m.insert(QStringLiteral("primary"), m.value(QLatin1String("name")).toString() == name);
            item = m;
        }
        return true;
    }

    Q_INVOKABLE bool setMirror(const QString& name, const QString& sourceName)
    {
        lastMethod = QStringLiteral("setMirror");
        lastArgs = {name, sourceName};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("mirrorOf"), sourceName);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setVrr(const QString& name, const QString& mode)
    {
        lastMethod = QStringLiteral("setVrr");
        lastArgs = {name, mode};
        if (rejectNext) {
            rejectNext = false;
            return false;
        }
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("vrrOverride"), mode);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool setDirectScanout(const QString& name, const QString& mode)
    {
        lastMethod = QStringLiteral("setDirectScanout");
        lastArgs = {name, mode};
        return !rejectNext;
    }

    Q_INVOKABLE bool setVfr(const QString& name, const QString& mode)
    {
        lastMethod = QStringLiteral("setVfr");
        lastArgs = {name, mode};
        return !rejectNext;
    }

    Q_INVOKABLE bool setColorManagement(const QString& name, double minLum, double maxLum, bool nightLight)
    {
        lastMethod = QStringLiteral("setColorManagement");
        lastArgs = {name, minLum, maxLum, nightLight};
        for (QVariant& item : outputList) {
            QVariantMap m = item.toMap();
            if (m.value(QLatin1String("name")).toString() == name) {
                m.insert(QStringLiteral("nightLight"), nightLight);
                item = m;
                return true;
            }
        }
        return false;
    }

    Q_INVOKABLE bool addCustomMode(const QString& name, int width, int height, int refreshMilliHz)
    {
        lastMethod = QStringLiteral("addCustomMode");
        lastArgs = {name, width, height, refreshMilliHz};
        return !rejectNext;
    }

Q_SIGNALS:
    void outputAdded();
    void outputChanged();
    void outputRemoved();
};

class MockBindsTarget final : public QObject
{
    Q_OBJECT

public:
    QString currentSubmap;

    Q_INVOKABLE QVariantList list() const
    {
        return {};
    }

    Q_INVOKABLE QVariantMap submap() const
    {
        return {{QStringLiteral("name"), currentSubmap}};
    }

    Q_INVOKABLE bool setSubmap(const QString& name)
    {
        currentSubmap = name;
        return true;
    }

Q_SIGNALS:
    void reloaded();
    void submapChanged();
};

class MockInputTarget final : public QObject
{
    Q_OBJECT

public:
    QVariantList deviceList;

    Q_INVOKABLE QVariantList devices() const
    {
        return deviceList;
    }
};

class MockDummyTarget final : public QObject
{
    Q_OBJECT

Q_SIGNALS:
    void reloaded();
    void changed();
    void lockedChanged();
    void idleClaimChanged();
};

struct MockIpcEnv
{
    QTemporaryDir dir;
    PhosphorIpc::IpcRouter router;
    MockOutputsTarget outputsTarget;
    MockBindsTarget bindsTarget;
    MockInputTarget inputTarget;
    MockDummyTarget configTarget;
    MockDummyTarget accessibilityTarget;
    MockDummyTarget pluginsTarget;
    MockDummyTarget sessionTarget;
    std::unique_ptr<PhosphorIpcBridge> bridge;

    bool start()
    {
        if (!dir.isValid()) {
            return false;
        }
        if (!router.registerTarget(QStringLiteral("outputs"), &outputsTarget)
            || !router.registerTarget(QStringLiteral("binds"), &bindsTarget)
            || !router.registerTarget(QStringLiteral("input"), &inputTarget)
            || !router.registerTarget(QStringLiteral("config"), &configTarget)
            || !router.registerTarget(QStringLiteral("accessibility"), &accessibilityTarget)
            || !router.registerTarget(QStringLiteral("plugins"), &pluginsTarget)
            || !router.registerTarget(QStringLiteral("session"), &sessionTarget)) {
            return false;
        }
        const QString sock = dir.filePath(QStringLiteral("p.sock"));
        if (!router.start(sock)) {
            return false;
        }
        bridge = std::make_unique<PhosphorIpcBridge>(sock);
        bridge->start();
        return true;
    }

    ~MockIpcEnv()
    {
        if (bridge) {
            bridge->stop();
        }
        router.stop();
    }
};

QVariantList realisticMockOutputs()
{
    const QVariantList dp1Modes = {
        QVariantMap{{QStringLiteral("width"), 2560},
                    {QStringLiteral("height"), 1440},
                    {QStringLiteral("refreshMilliHz"), 144000}},
        QVariantMap{{QStringLiteral("width"), 2560},
                    {QStringLiteral("height"), 1440},
                    {QStringLiteral("refreshMilliHz"), 60000}},
        QVariantMap{{QStringLiteral("width"), 1920},
                    {QStringLiteral("height"), 1080},
                    {QStringLiteral("refreshMilliHz"), 144000}},
    };
    const QVariantList hdmiModes = {
        QVariantMap{{QStringLiteral("width"), 1920},
                    {QStringLiteral("height"), 1080},
                    {QStringLiteral("refreshMilliHz"), 60000}},
        QVariantMap{{QStringLiteral("width"), 1920},
                    {QStringLiteral("height"), 1080},
                    {QStringLiteral("refreshMilliHz"), 75000}},
    };
    return {
        QVariantMap{
            {QStringLiteral("name"), QStringLiteral("DP-1")},
            {QStringLiteral("make"), QStringLiteral("Dell")},
            {QStringLiteral("model"), QStringLiteral("U2723QE")},
            {QStringLiteral("serial"), QStringLiteral("DL-90421")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("primary"), true},
            {QStringLiteral("x"), 0},
            {QStringLiteral("y"), 0},
            {QStringLiteral("width"), 2048},
            {QStringLiteral("height"), 1152},
            {QStringLiteral("pixelWidth"), 2560},
            {QStringLiteral("pixelHeight"), 1440},
            {QStringLiteral("refreshMilliHz"), 144000},
            {QStringLiteral("scale"), 1.25},
            {QStringLiteral("transform"), QStringLiteral("normal")},
            {QStringLiteral("mirrorOf"), QString()},
            {QStringLiteral("vrrOverride"), QStringLiteral("fullscreen")},
            {QStringLiteral("directScanoutOverride"), QStringLiteral("inherit")},
            {QStringLiteral("vfrOverride"), QStringLiteral("inherit")},
            {QStringLiteral("hdrCapable"), true},
            {QStringLiteral("hdrEnabled"), true},
            {QStringLiteral("sdrBrightnessNits"), 240.0},
            {QStringLiteral("nightLight"), true},
            {QStringLiteral("modes"), dp1Modes},
        },
        QVariantMap{
            {QStringLiteral("name"), QStringLiteral("HDMI-A-1")},
            {QStringLiteral("make"), QStringLiteral("LG")},
            {QStringLiteral("model"), QStringLiteral("27GN950")},
            {QStringLiteral("serial"), QStringLiteral("LG-44102")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("primary"), false},
            {QStringLiteral("x"), 2048},
            {QStringLiteral("y"), 72},
            {QStringLiteral("width"), 1920},
            {QStringLiteral("height"), 1080},
            {QStringLiteral("pixelWidth"), 1920},
            {QStringLiteral("pixelHeight"), 1080},
            {QStringLiteral("refreshMilliHz"), 60000},
            {QStringLiteral("scale"), 1.0},
            {QStringLiteral("transform"), QStringLiteral("normal")},
            {QStringLiteral("mirrorOf"), QString()},
            {QStringLiteral("vrrOverride"), QStringLiteral("inherit")},
            {QStringLiteral("directScanoutOverride"), QStringLiteral("inherit")},
            {QStringLiteral("vfrOverride"), QStringLiteral("inherit")},
            {QStringLiteral("hdrCapable"), false},
            {QStringLiteral("hdrEnabled"), false},
            {QStringLiteral("sdrBrightnessNits"), 200.0},
            {QStringLiteral("nightLight"), true},
            {QStringLiteral("modes"), hdmiModes},
        },
    };
}

struct PageHost
{
    QStringList warnings;
    QQmlEngine engine;
    std::unique_ptr<QQuickWindow> window;
    QQuickItem* page = nullptr;
    QObject* theme = nullptr;
    QObject* motion = nullptr;

    PageHost()
    {
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [this](const QList<QQmlError>& list) {
            for (const QQmlError& error : list) {
                warnings.append(error.toString());
            }
        });
    }

    ~PageHost()
    {
        if (window) {
            window->hide();
            window->close();
        }
    }

    void load(const QString& qmlFile, QObject* controller, PhosphorControl::ApplicationController* app, int width = 920,
              int height = 760)
    {
        const QString wrapper =
            QStringLiteral(
                "import QtQuick\n"
                "import Phosphor.Design\n"
                "import org.phosphor.compositor.controlmodule\n"
                "Window {\n"
                "    id: win\n"
                "    required property QtObject pageController\n"
                "    required property QtObject settingsApp\n"
                "    property alias page: pageLoader.item\n"
                "    readonly property QtObject themeObj: Theme\n"
                "    readonly property QtObject motionObj: Motion\n"
                "    width: %1\n"
                "    height: %2\n"
                "    color: Theme.surface\n"
                "    Component.onCompleted: {\n"
                "        Theme.followDesktop = false;\n"
                "        Theme.scheme = \"dark\";\n"
                "        Motion.reduced = true;\n"
                "        Motion.slow = 0;\n"
                "    }\n"
                "    Loader {\n"
                "        id: pageLoader\n"
                "        anchors.fill: parent\n"
                "        anchors.margins: Metrics.pageMargin\n"
                "        Component.onCompleted: {\n"
                "            setSource(\"qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/%3\", {\n"
                "                \"controller\": win.pageController,\n"
                "                \"settingsApp\": win.settingsApp\n"
                "            });\n"
                "        }\n"
                "    }\n"
                "}\n")
                .arg(width)
                .arg(height)
                .arg(qmlFile);

        QQmlComponent component(&engine);
        component.setData(wrapper.toUtf8(), QUrl(QStringLiteral("qrc:/test_wave3_host.qml")));
        QVERIFY2(component.status() == QQmlComponent::Ready, qPrintable(component.errorString()));

        QObject* created = component.createWithInitialProperties({
            {QStringLiteral("pageController"), QVariant::fromValue(controller)},
            {QStringLiteral("settingsApp"), QVariant::fromValue(app)},
        });
        QVERIFY2(created != nullptr, qPrintable(component.errorString()));
        window.reset(qobject_cast<QQuickWindow*>(created));
        QVERIFY(window != nullptr);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));

        QTRY_VERIFY(window->property("page").value<QQuickItem*>() != nullptr);
        page = window->property("page").value<QQuickItem*>();
        theme = window->property("themeObj").value<QObject*>();
        motion = window->property("motionObj").value<QObject*>();
        QVERIFY(page != nullptr);
        QVERIFY(theme != nullptr);
        QVERIFY(motion != nullptr);
        QTRY_VERIFY(page->width() > 0 && page->height() > 0);
        polishAll(page);
    }

    static void polishAll(QQuickItem* item)
    {
        if (!item) {
            return;
        }
        item->ensurePolished();
        for (QQuickItem* child : item->childItems()) {
            polishAll(child);
        }
    }

    static QQuickItem* findQuickItem(QQuickItem* root, const QString& objectName)
    {
        if (!root) {
            return nullptr;
        }
        if (root->objectName() == objectName) {
            return root;
        }
        for (QQuickItem* child : root->childItems()) {
            if (QQuickItem* found = findQuickItem(child, objectName)) {
                return found;
            }
        }
        return nullptr;
    }

    void verifyCentered(int windowWidth)
    {
        window->resize(windowWidth, window->height());
        QTRY_VERIFY(std::abs(page->width() - (windowWidth - 48)) < 2.0);
        polishAll(page);
        QQuickItem* col = page->findChild<QQuickItem*>(QStringLiteral("pageColumn"));
        QVERIFY(col != nullptr);
        QTRY_VERIFY(col->width() > 0);
        const qreal leftMargin = col->x();
        const qreal rightMargin = page->width() - (col->x() + col->width());
        QVERIFY2(
            std::abs(leftMargin - rightMargin) <= 1.5,
            qPrintable(QStringLiteral("Asymmetric centering at width %1: left=%2 right=%3 pageWidth=%4 colWidth=%5")
                           .arg(windowWidth)
                           .arg(leftMargin)
                           .arg(rightMargin)
                           .arg(page->width())
                           .arg(col->width())));
    }

    void verifyAnchors(const QStringList& expectedAnchors)
    {
        const QVariantMap registered = page->property("_searchAnchors").toMap();
        for (const QString& anchor : expectedAnchors) {
            QVERIFY2(registered.contains(anchor), qPrintable(QStringLiteral("Missing search anchor: %1").arg(anchor)));
            QVERIFY2(registered.value(anchor).value<QQuickItem*>() != nullptr,
                     qPrintable(QStringLiteral("Null search anchor target: %1").arg(anchor)));
            QVERIFY(QMetaObject::invokeMethod(page, "revealAnchor", Q_ARG(QVariant, QVariant(anchor))));
            QTRY_VERIFY(page->property("_pendingRevealAnchor").toString().isEmpty());
        }
    }

    void captureShots(const QString& pageKey, const QString& dirPath)
    {
        QDir dir(dirPath);
        QVERIFY(dir.mkpath(QStringLiteral(".")));

        window->resize(920, 760);
        QTRY_VERIFY(std::abs(page->width() - (920 - 48)) < 2.0);
        page->setProperty("contentY", 0.0);
        QVERIFY(QMetaObject::invokeMethod(page, "_cancelRevealHighlight"));
        window->contentItem()->forceActiveFocus();

        for (const QString& scheme : {QStringLiteral("dark"), QStringLiteral("light")}) {
            theme->setProperty("scheme", scheme);
            QTRY_COMPARE(theme->property("dark").toBool(), scheme == QLatin1String("dark"));
            QTRY_COMPARE(window->color(), theme->property("surface").value<QColor>());
            polishAll(window->contentItem());
            QSignalSpy frameSwapped(window.get(), &QQuickWindow::afterSynchronizing);
            window->requestUpdate();
            QTRY_VERIFY(frameSwapped.count() >= 1);
            const QImage img = window->grabWindow();
            QVERIFY(!img.isNull());
            const QString outPath = dir.filePath(QStringLiteral("%1-%2.png").arg(pageKey, scheme));
            QVERIFY2(img.save(outPath), qPrintable(QStringLiteral("Failed to save screenshot: %1").arg(outPath)));
        }
        theme->setProperty("scheme", QStringLiteral("dark"));
        QTRY_COMPARE(theme->property("dark").toBool(), true);
    }

    void verifyNoWarnings()
    {
        QVERIFY2(warnings.isEmpty(), qPrintable(QStringLiteral("QML warnings:\n") + warnings.join(QLatin1Char('\n'))));
    }
};

QStringList manifestAnchorsForPage(const QString& pageId)
{
    QFile file(QStringLiteral(PHOSPHOR_MODULE_JSON_PATH));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    QStringList out;
    for (const QJsonValue& pageVal : root.value(QLatin1String("Pages")).toArray()) {
        const QJsonObject pageObj = pageVal.toObject();
        if (pageObj.value(QLatin1String("Id")).toString() != pageId) {
            continue;
        }
        for (const QJsonValue& anchorVal : pageObj.value(QLatin1String("Anchors")).toArray()) {
            const QString a = anchorVal.toString();
            if (!a.isEmpty() && !out.contains(a)) {
                out.append(a);
            }
        }
    }
    for (const QJsonValue& searchVal : root.value(QLatin1String("Search")).toArray()) {
        const QJsonObject searchObj = searchVal.toObject();
        if (searchObj.value(QLatin1String("Page")).toString() != pageId) {
            continue;
        }
        const QString a = searchObj.value(QLatin1String("Anchor")).toString();
        if (!a.isEmpty() && !out.contains(a)) {
            out.append(a);
        }
    }
    return out;
}

void verifyRightAlignedWiderPopup(QQuickItem* combo)
{
    QVERIFY(combo != nullptr);
    QObject* popup = combo->property("popup").value<QObject*>();
    QVERIFY(popup != nullptr);
    QVERIFY(QMetaObject::invokeMethod(popup, "open"));
    QTRY_COMPARE(popup->property("visible").toBool(), true);
    const qreal comboWidth = combo->width();
    const qreal popupWidth = popup->property("width").toReal();
    const qreal popupX = popup->property("x").toReal();
    if (popupWidth > comboWidth) {
        QVERIFY2(
            std::abs(popupX - (comboWidth - popupWidth)) <= 1.0,
            qPrintable(
                QStringLiteral("Popup not right-aligned: x=%1 expected=%2").arg(popupX).arg(comboWidth - popupWidth)));
        QCOMPARE(popup->property("leftMargin").toReal(), 8.0);
        QCOMPARE(popup->property("rightMargin").toReal(), 8.0);
    }
    QVERIFY(QMetaObject::invokeMethod(popup, "close"));
    QTRY_COMPARE(popup->property("visible").toBool(), false);
}

} // namespace

class TestPhase14ControlModuleWave3Pages final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral(".")));
    }

    void sourcePurity()
    {
        const QStringList files = {
            QStringLiteral("BindsPage.qml"),
            QStringLiteral("InputPage.qml"),
            QStringLiteral("OutputsPage.qml"),
        };
        const QRegularExpression hexColorRe(QStringLiteral(R"("#[0-9A-Fa-f]{3,8}")"));
        const QRegularExpression typedFnNoReturnRe(
            QStringLiteral(R"(\bfunction\s+[A-Za-z_]\w*\s*\([^)]*:\s*[A-Za-z_][\w.]*[^)]*\)\s*\{)"));

        for (const QString& name : files) {
            const QString path = QDir(QStringLiteral(PHOSPHOR_CONTROL_MODULE_QML_DIR)).filePath(name);
            QFile file(path);
            QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(path));
            const QString src = QString::fromUtf8(file.readAll());

            QVERIFY2(src.contains(QLatin1String("SPDX-License-Identifier: GPL-3.0-or-later")), qPrintable(name));
            QVERIFY2(src.contains(QLatin1String("pragma ComponentBehavior: Bound")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("Kirigami")), qPrintable(name + QStringLiteral(" mentions Kirigami")));
            QVERIFY2(!src.contains(QLatin1String("org.kde.kirigami")),
                     qPrintable(name + QStringLiteral(" imports Kirigami")));
            QVERIFY2(!src.contains(QLatin1String("QtQuick.Controls")),
                     qPrintable(name + QStringLiteral(" imports QtQuick.Controls")));
            QVERIFY2(!src.contains(QLatin1String("PhosphorMotionAnimation")),
                     qPrintable(name + QStringLiteral(" uses PhosphorMotionAnimation")));
            QVERIFY2(!src.contains(QLatin1String("%n")), qPrintable(name + QStringLiteral(" uses %n plural")));
            QVERIFY2(!hexColorRe.match(src).hasMatch(), qPrintable(name + QStringLiteral(" has hardcoded hex color")));
            const QRegularExpressionMatch m = typedFnNoReturnRe.match(src);
            QVERIFY2(
                !m.hasMatch(),
                qPrintable(name + QStringLiteral(" has typed-arg function missing return type: ") + m.captured(0)));
        }
    }

    void bindsPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        BindsPageController ctrl(QStringLiteral("phosphor:binds"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("BindsPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("binds"));
        QCOMPARE(anchors.size(), 2);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* comboField = host.page->findChild<QQuickItem*>(QStringLiteral("bindComboField"));
        auto* recordBtn = host.page->findChild<QQuickItem*>(QStringLiteral("recordBindButton"));
        auto* scopeField = host.page->findChild<QQuickItem*>(QStringLiteral("scopeSubmapField"));
        auto* modeSeg = host.page->findChild<QQuickItem*>(QStringLiteral("bindModeSegmented"));
        auto* cmdField = host.page->findChild<QQuickItem*>(QStringLiteral("bindCommandField"));
        auto* actionCombo = host.page->findChild<QQuickItem*>(QStringLiteral("bindActionCombo"));
        auto* addBtn = host.page->findChild<QQuickItem*>(QStringLiteral("addBindButton"));
        auto* addError = host.page->findChild<QQuickItem*>(QStringLiteral("bindAddError"));
        auto* allowLockedCheck = host.page->findChild<QQuickItem*>(QStringLiteral("allowLockedCheck"));
        auto* repeatCheck = host.page->findChild<QQuickItem*>(QStringLiteral("repeatCheck"));
        auto* defaultSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("useDefaultBindsSwitch"));
        auto* emptyState = host.page->findChild<QQuickItem*>(QStringLiteral("bindsEmptyState"));
        QVERIFY(comboField && recordBtn && scopeField && modeSeg && cmdField && actionCombo && addBtn && addError
                && allowLockedCheck && repeatCheck && defaultSwitch && emptyState);

        QCOMPARE(emptyState->isVisible(), true);
        QCOMPARE(addBtn->isEnabled(), false);

        // Add a command binding through TextFields + flags + Add button.
        comboField->setProperty("text", QStringLiteral("Super+Return"));
        QVERIFY(QMetaObject::invokeMethod(comboField, "textEdited"));
        cmdField->setProperty("text", QStringLiteral("afterglow"));
        QVERIFY(QMetaObject::invokeMethod(cmdField, "textEdited"));
        allowLockedCheck->setProperty("checked", true);
        repeatCheck->setProperty("checked", true);
        QTRY_COMPARE(addBtn->isEnabled(), true);
        QVERIFY(QMetaObject::invokeMethod(addBtn, "clicked"));

        QTRY_COMPARE(ctrl.binds().size(), 1);
        QCOMPARE(emptyState->isVisible(), false);
        QCOMPARE(comboField->property("text").toString(), QString());
        QCOMPARE(cmdField->property("text").toString(), QString());
        QCOMPARE(allowLockedCheck->property("checked").toBool(), false);

        // Switch to action mode and test clamped popup margins on left-anchored actionCombo.
        QVERIFY(QMetaObject::invokeMethod(modeSeg, "_step", Q_ARG(int, 1)));
        QTRY_COMPARE(host.page->property("selectedMode").toString(), QStringLiteral("action"));
        QTRY_COMPARE(actionCombo->isVisible(), true);
        PageHost::polishAll(host.page);
        {
            QObject* popup = actionCombo->property("popup").value<QObject*>();
            QVERIFY(popup != nullptr);
            QVERIFY(QMetaObject::invokeMethod(popup, "open"));
            QTRY_COMPARE(popup->property("visible").toBool(), true);
            QCOMPARE(popup->property("leftMargin").toReal(), 8.0);
            QCOMPARE(popup->property("rightMargin").toReal(), 8.0);
            QVERIFY(popup->property("width").toReal() >= actionCombo->width() - 1.0);
            QVERIFY(QMetaObject::invokeMethod(popup, "close"));
            QTRY_COMPARE(popup->property("visible").toBool(), false);
        }

        // Key recording captures formatted key combinations and releases recording mode.
        QVERIFY(QMetaObject::invokeMethod(recordBtn, "clicked"));
        QTRY_COMPARE(host.page->property("recordingKey").toBool(), true);
        QTest::keyClick(host.window.get(), Qt::Key_K, Qt::MetaModifier);
        QTRY_COMPARE(host.page->property("recordingKey").toBool(), false);
        QTRY_COMPARE(comboField->property("text").toString(), QStringLiteral("Super+K"));

        // Invalid trigger surfaces dismissable inline error banner.
        comboField->setProperty("text", QStringLiteral("NotAValidCombo+++"));
        QVERIFY(QMetaObject::invokeMethod(comboField, "textEdited"));
        QVERIFY(QMetaObject::invokeMethod(addBtn, "clicked"));
        QTRY_COMPARE(addError->isVisible(), true);
        QVERIFY(QMetaObject::invokeMethod(addError, "dismissed"));
        QTRY_COMPARE(addError->isVisible(), false);

        // Toggle useDefaultBinds switch.
        defaultSwitch->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(defaultSwitch, "toggled"));
        QTRY_COMPARE(ctrl.useDefaultBinds(), false);

        // Focused draft text clears cleanly on discard() and reverts staged bindings.
        comboField->forceActiveFocus();
        comboField->setProperty("text", QStringLiteral("Super+Z"));
        QVERIFY(QMetaObject::invokeMethod(comboField, "textEdited"));
        ctrl.discard();
        QTRY_COMPARE(ctrl.binds().size(), 0);
        QTRY_COMPARE(ctrl.useDefaultBinds(), true);
        QTRY_COMPARE(defaultSwitch->property("checked").toBool(), true);
        QTRY_COMPARE(comboField->property("text").toString(), QString());

        host.verifyNoWarnings();
    }

    void inputPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        InputPageController ctrl(QStringLiteral("phosphor:input"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("InputPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("input"));
        QCOMPARE(anchors.size(), 22);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* focusSeg = host.page->findChild<QQuickItem*>(QStringLiteral("focusPolicySegmented"));
        auto* ffmSpin = host.page->findChild<QQuickItem*>(QStringLiteral("ffmDelaySpin"));
        auto* xkbLayoutField = host.page->findChild<QQuickItem*>(QStringLiteral("xkbLayoutField"));
        auto* layoutToggleCombo = host.page->findChild<QQuickItem*>(QStringLiteral("layoutToggleCombo"));
        auto* composeCombo = host.page->findChild<QQuickItem*>(QStringLiteral("composeKeyCombo"));
        auto* repeatRateSpin = host.page->findChild<QQuickItem*>(QStringLiteral("repeatRateSpin"));
        auto* repeatDelaySpin = host.page->findChild<QQuickItem*>(QStringLiteral("repeatDelaySpin"));
        auto* mouseSpeedSlider = host.page->findChild<QQuickItem*>(QStringLiteral("mouseAccelSpeedSlider"));
        auto* mouseProfileSeg = host.page->findChild<QQuickItem*>(QStringLiteral("mouseAccelProfileSegmented"));
        auto* touchpadEventsCombo = host.page->findChild<QQuickItem*>(QStringLiteral("touchpadSendEventsCombo"));
        auto* tabletRelSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("tabletRelativeModeSwitch"));
        auto* areaXRow = host.page->findChild<QQuickItem*>(QStringLiteral("rowTabletAreaX"));
        auto* areaWidthSpin = host.page->findChild<QQuickItem*>(QStringLiteral("tabletAreaWidthSpin"));
        auto* overrideField = host.page->findChild<QQuickItem*>(QStringLiteral("newOverrideNameField"));
        auto* addOverrideBtn = host.page->findChild<QQuickItem*>(QStringLiteral("addDeviceOverrideButton"));
        QVERIFY(focusSeg && ffmSpin && xkbLayoutField && layoutToggleCombo && composeCombo && repeatRateSpin
                && repeatDelaySpin && mouseSpeedSlider && mouseProfileSeg && touchpadEventsCombo && tabletRelSwitch
                && areaXRow && areaWidthSpin && overrideField && addOverrideBtn);

        verifyRightAlignedWiderPopup(layoutToggleCombo);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyRightAlignedWiderPopup(composeCombo);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyRightAlignedWiderPopup(touchpadEventsCombo);
        if (QTest::currentTestFailed()) {
            return;
        }

        // Interactive segmented + slider + combo updates.
        QVERIFY(QMetaObject::invokeMethod(focusSeg, "_step", Q_ARG(int, 1)));
        QTRY_COMPARE(ctrl.focusPolicy(), QStringLiteral("follow-mouse"));

        mouseSpeedSlider->setProperty("value", 35.0);
        QVERIFY(QMetaObject::invokeMethod(mouseSpeedSlider, "moved"));
        QTRY_VERIFY(std::abs(ctrl.mouseAccelSpeed() - 0.35) < 0.01);

        QVERIFY(QMetaObject::invokeMethod(mouseProfileSeg, "_step", Q_ARG(int, 1)));
        QTRY_COMPARE(ctrl.mouseAccelProfile(), QStringLiteral("flat"));

        // Dynamic custom layout toggle option resyncs combo.
        ctrl.setLayoutToggleShortcut(QStringLiteral("grp:lalt_lshift_toggle"));
        QTRY_COMPARE(layoutToggleCombo->property("displayText").toString(), QStringLiteral("grp:lalt_lshift_toggle"));

        // Tablet relative mode hides tablet area rows; toggling off shows them again.
        QCOMPARE(areaXRow->isVisible(), true);
        tabletRelSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(tabletRelSwitch, "toggled"));
        QTRY_COMPARE(areaXRow->isVisible(), false);
        tabletRelSwitch->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(tabletRelSwitch, "toggled"));
        QTRY_COMPARE(areaXRow->isVisible(), true);

        // Coupled tablet area clamping keeps areaWidthSpin synced.
        ctrl.setTabletAreaX(40);
        QTRY_COMPARE(ctrl.tabletAreaWidth(), 60);
        QTRY_COMPARE(areaWidthSpin->property("value").toInt(), 60);

        // Add per-device override via TextField + Button.
        overrideField->setProperty("text", QStringLiteral("Logitech MX Master 3S"));
        QVERIFY(QMetaObject::invokeMethod(overrideField, "textEdited"));
        QTRY_COMPARE(addOverrideBtn->isEnabled(), true);
        QVERIFY(QMetaObject::invokeMethod(addOverrideBtn, "clicked"));
        QTRY_COMPARE(ctrl.deviceOverrides().size(), 1);
        QCOMPARE(overrideField->property("text").toString(), QString());

        // Focused SpinBox uncommitted text + focused TextField reset cleanly on discard() and keep reactive bindings.
        QQuickItem* rateEditor = repeatRateSpin->property("contentItem").value<QQuickItem*>();
        QVERIFY(rateEditor != nullptr);
        repeatRateSpin->forceActiveFocus();
        rateEditor->setProperty("text", QStringLiteral("188"));

        xkbLayoutField->forceActiveFocus();
        xkbLayoutField->setProperty("text", QStringLiteral("de,fr"));
        QVERIFY(QMetaObject::invokeMethod(xkbLayoutField, "textEdited"));
        QTRY_COMPARE(ctrl.xkbLayout(), QStringLiteral("de,fr"));

        ctrl.discard();
        QTRY_COMPARE(ctrl.repeatRate(), 25);
        QTRY_COMPARE(repeatRateSpin->property("value").toInt(), 25);
        QTRY_COMPARE(rateEditor->property("text").toString(), QStringLiteral("25"));
        QTRY_COMPARE(ctrl.xkbLayout(), QStringLiteral("us"));
        QTRY_COMPARE(xkbLayoutField->property("text").toString(), QStringLiteral("us"));
        QTRY_COMPARE(ctrl.deviceOverrides().size(), 0);
        QTRY_COMPARE(focusSeg->property("value").toString(), QStringLiteral("click"));
        QTRY_COMPARE(qRound(mouseSpeedSlider->property("value").toReal()), 0);

        // Reactive SpinBox + TextField bindings remain alive after discard().
        ctrl.setRepeatRate(40);
        QTRY_COMPARE(repeatRateSpin->property("value").toInt(), 40);
        QTRY_COMPARE(rateEditor->property("text").toString(), QStringLiteral("40"));
        ctrl.setXkbLayout(QStringLiteral("gb"));
        QTRY_COMPARE(xkbLayoutField->property("text").toString(), QStringLiteral("gb"));

        host.verifyNoWarnings();
    }

    void outputsPage()
    {
        MockIpcEnv ipcEnv;
        ipcEnv.outputsTarget.outputList = realisticMockOutputs();
        QVERIFY(ipcEnv.start());
        QTRY_VERIFY(ipcEnv.bridge->isConnected());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        OutputsPageController ctrl(QStringLiteral("phosphor:outputs"), &store, ipcEnv.bridge.get());
        PhosphorControl::ApplicationController app;
        QTRY_COMPARE(ctrl.outputs().size(), 2);

        PageHost host;
        host.load(QStringLiteral("OutputsPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("outputs"));
        QCOMPARE(anchors.size(), 8);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* vrrCombo = PageHost::findQuickItem(host.page, QStringLiteral("vrrModeCombo"));
        auto* tearingSwitch = PageHost::findQuickItem(host.page, QStringLiteral("allowTearingSwitch"));
        auto* hdrSwitch = PageHost::findQuickItem(host.page, QStringLiteral("hdrSwitch"));
        auto* sdrSpin = PageHost::findQuickItem(host.page, QStringLiteral("sdrBrightnessSpin"));
        auto* canvas = PageHost::findQuickItem(host.page, QStringLiteral("arrangementCanvas"));
        auto* dp1Tile = PageHost::findQuickItem(host.page, QStringLiteral("monitorTile:DP-1"));
        auto* hdmiTile = PageHost::findQuickItem(host.page, QStringLiteral("monitorTile:HDMI-A-1"));
        auto* profileCombo = PageHost::findQuickItem(host.page, QStringLiteral("activeDisplayProfileCombo"));
        auto* profileField = PageHost::findQuickItem(host.page, QStringLiteral("profileNameField"));
        auto* saveProfileBtn = PageHost::findQuickItem(host.page, QStringLiteral("saveProfileButton"));
        auto* dp1ModeCombo = PageHost::findQuickItem(host.page, QStringLiteral("outputModeCombo:DP-1"));
        auto* dp1ScaleSlider = PageHost::findQuickItem(host.page, QStringLiteral("outputScaleSlider:DP-1"));
        auto* dp1MirrorCombo = PageHost::findQuickItem(host.page, QStringLiteral("outputMirrorCombo:DP-1"));
        auto* errorBanner = PageHost::findQuickItem(host.page, QStringLiteral("liveActionErrorBanner"));
        QVERIFY(vrrCombo && tearingSwitch && hdrSwitch && sdrSpin && canvas && dp1Tile && hdmiTile && profileCombo
                && profileField && saveProfileBtn && dp1ModeCombo && dp1ScaleSlider && dp1MirrorCombo && errorBanner);

        QCOMPARE(canvas->isVisible(), true);
        QVERIFY(dp1Tile->width() > 20 && dp1Tile->height() > 20);
        QVERIFY(hdmiTile->width() > 20 && hdmiTile->height() > 20);
        QVariant snapRes;
        QVERIFY(QMetaObject::invokeMethod(canvas, "snapLogicalPosition", Q_RETURN_ARG(QVariant, snapRes),
                                          Q_ARG(QString, QStringLiteral("HDMI-A-1")), Q_ARG(qreal, 2060.0),
                                          Q_ARG(qreal, 12.0), Q_ARG(qreal, 1920.0), Q_ARG(qreal, 1080.0)));
        const QVariantMap snapMap = snapRes.toMap();
        QCOMPARE(snapMap.value(QLatin1String("x")).toInt(), 2048);
        QCOMPARE(snapMap.value(QLatin1String("y")).toInt(), 0);
        verifyRightAlignedWiderPopup(profileCombo);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyRightAlignedWiderPopup(dp1ModeCombo);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyRightAlignedWiderPopup(dp1MirrorCombo);
        if (QTest::currentTestFailed()) {
            return;
        }

        // Global policy controls update controller.
        QVERIFY(QMetaObject::invokeMethod(vrrCombo, "activated", Q_ARG(int, 1)));
        QTRY_COMPARE(ctrl.vrrMode(), QStringLiteral("fullscreen"));
        tearingSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(tearingSwitch, "toggled"));
        QTRY_COMPARE(ctrl.allowTearing(), true);
        hdrSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(hdrSwitch, "toggled"));
        QTRY_COMPARE(ctrl.hdr(), true);

        // Save display profile via TextField + Button.
        profileField->setProperty("text", QStringLiteral("Desk Dock"));
        QVERIFY(QMetaObject::invokeMethod(profileField, "textEdited"));
        QTRY_COMPARE(saveProfileBtn->isEnabled(), true);
        QVERIFY(QMetaObject::invokeMethod(saveProfileBtn, "clicked"));
        QTRY_COMPARE(ctrl.displayProfiles().size(), 1);
        QCOMPARE(ctrl.activeDisplayProfile(), QStringLiteral("Desk Dock"));
        QCOMPARE(profileField->property("text").toString(), QString());

        // Live action rejection shows dismissable error banner and reverts combo and live switches.
        QCOMPARE(errorBanner->isVisible(), false);
        ipcEnv.outputsTarget.rejectNext = true;
        dp1ModeCombo->setProperty("currentIndex", 1);
        QVERIFY(QMetaObject::invokeMethod(dp1ModeCombo, "activated", Q_ARG(int, 1)));
        QTRY_COMPARE(errorBanner->isVisible(), true);
        QTRY_COMPARE(dp1ModeCombo->property("currentIndex").toInt(), 0);
        QVERIFY(QMetaObject::invokeMethod(errorBanner, "dismissed"));
        QTRY_COMPARE(errorBanner->isVisible(), false);

        QQuickItem* dp1EnabledSwitch = PageHost::findQuickItem(host.page, QStringLiteral("outputEnabledSwitch:DP-1"));
        QVERIFY(dp1EnabledSwitch != nullptr);
        QCOMPARE(dp1EnabledSwitch->property("checked").toBool(), true);
        ipcEnv.outputsTarget.rejectNext = true;
        dp1EnabledSwitch->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(dp1EnabledSwitch, "toggled"));
        QTRY_COMPARE(errorBanner->isVisible(), true);
        QTRY_COMPARE(dp1EnabledSwitch->property("checked").toBool(), true);
        QVERIFY(QMetaObject::invokeMethod(errorBanner, "dismissed"));
        QTRY_COMPARE(errorBanner->isVisible(), false);

        // Focused SpinBox uncommitted text + focused profile draft reset cleanly on discard().
        QQuickItem* sdrEditor = sdrSpin->property("contentItem").value<QQuickItem*>();
        QVERIFY(sdrEditor != nullptr);
        sdrSpin->forceActiveFocus();
        sdrEditor->setProperty("text", QStringLiteral("450"));

        profileField->forceActiveFocus();
        profileField->setProperty("text", QStringLiteral("Unsaved Profile"));
        QVERIFY(QMetaObject::invokeMethod(profileField, "textEdited"));

        ctrl.discard();
        QTRY_COMPARE(ctrl.vrrMode(), QStringLiteral("off"));
        QTRY_COMPARE(ctrl.allowTearing(), false);
        QTRY_COMPARE(ctrl.hdr(), false);
        QTRY_COMPARE(sdrSpin->property("value").toInt(), 200);
        QTRY_COMPARE(sdrEditor->property("text").toString(), QStringLiteral("200"));
        QTRY_COMPARE(profileField->property("text").toString(), QString());
        QTRY_COMPARE(ctrl.displayProfiles().size(), 0);

        // Reactive SpinBox binding still updates after discard().
        ctrl.setSdrBrightnessNits(320.0);
        QTRY_COMPARE(sdrSpin->property("value").toInt(), 320);
        QTRY_COMPARE(sdrEditor->property("text").toString(), QStringLiteral("320"));

        host.verifyNoWarnings();
    }

    void renderWave3Screenshots()
    {
        const QString dirPath = qEnvironmentVariable("PHOSPHOR_W3_SHOT_DIR");
        if (dirPath.isEmpty()) {
            return;
        }

        // 1. BindsPage with realistic staged bindings.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            BindsPageController ctrl(QStringLiteral("phosphor:binds"), &store, nullptr);
            QVERIFY(ctrl.addBindEx({
                {QStringLiteral("combo"), QStringLiteral("Super+Return")},
                {QStringLiteral("command"), QStringLiteral("afterglow")},
            }));
            QVERIFY(ctrl.addBindEx({
                {QStringLiteral("combo"), QStringLiteral("Super+Q")},
                {QStringLiteral("action"), QStringLiteral("close")},
            }));
            QVERIFY(ctrl.addBindEx({
                {QStringLiteral("combo"), QStringLiteral("Super+R")},
                {QStringLiteral("action"), QStringLiteral("submap resize")},
            }));
            QVERIFY(ctrl.addBindEx({
                {QStringLiteral("combo"), QStringLiteral("XF86AudioRaiseVolume")},
                {QStringLiteral("command"), QStringLiteral("wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%+")},
                {QStringLiteral("allowWhenLocked"), true},
                {QStringLiteral("repeat"), true},
            }));
            PhosphorControl::ApplicationController app;
            PageHost host;
            host.load(QStringLiteral("BindsPage.qml"), &ctrl, &app);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.captureShots(QStringLiteral("binds"), dirPath);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.verifyNoWarnings();
            if (QTest::currentTestFailed()) {
                return;
            }
        }

        // 2. InputPage with realistic staged settings and device overrides.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            InputPageController ctrl(QStringLiteral("phosphor:input"), &store);
            ctrl.setFocusPolicy(QStringLiteral("sloppy"));
            ctrl.setFocusFollowsMouseDelayMs(50);
            ctrl.setXkbLayout(QStringLiteral("us,de"));
            ctrl.setLayoutToggleShortcut(QStringLiteral("grp:win_space_toggle"));
            ctrl.setComposeKey(QStringLiteral("compose:ralt"));
            ctrl.setRepeatRate(35);
            ctrl.setRepeatDelayMs(400);
            ctrl.setMouseAccelSpeed(0.25);
            ctrl.setMouseAccelProfile(QStringLiteral("flat"));
            ctrl.setTouchpadNaturalScroll(true);
            ctrl.addDeviceOverride(QStringLiteral("Logitech MX Master 3S"));
            ctrl.addDeviceOverride(QStringLiteral("Apple Magic Trackpad"));
            ctrl.updateDeviceOverride(1, {{QStringLiteral("naturalScroll"), true}});
            PhosphorControl::ApplicationController app;
            PageHost host;
            host.load(QStringLiteral("InputPage.qml"), &ctrl, &app);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.captureShots(QStringLiteral("input"), dirPath);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.verifyNoWarnings();
            if (QTest::currentTestFailed()) {
                return;
            }
        }

        // 3. OutputsPage with live 2-monitor arrangement canvas, display profile, and saved output.
        {
            MockIpcEnv ipcEnv;
            ipcEnv.outputsTarget.outputList = realisticMockOutputs();
            QVERIFY(ipcEnv.start());
            QTRY_VERIFY(ipcEnv.bridge->isConnected());

            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            OutputsPageController ctrl(QStringLiteral("phosphor:outputs"), &store, ipcEnv.bridge.get());
            QTRY_COMPARE(ctrl.outputs().size(), 2);
            ctrl.setVrrMode(QStringLiteral("fullscreen"));
            ctrl.setHdr(true);
            ctrl.setSdrBrightnessNits(240.0);
            QVERIFY(ctrl.saveDisplayProfile(QStringLiteral("Desk Dock")));
            QVERIFY(ctrl.saveOutputConfig(QStringLiteral("DP-1")));

            PhosphorControl::ApplicationController app;
            PageHost host;
            host.load(QStringLiteral("OutputsPage.qml"), &ctrl, &app);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.captureShots(QStringLiteral("outputs"), dirPath);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.verifyNoWarnings();
        }
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QSG_RHI_BACKEND", "software");
    QQuickStyle::setStyle(QStringLiteral("Phosphor.Style"));
    QGuiApplication app(argc, argv);
    TestPhase14ControlModuleWave3Pages tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_control_module_wave3_pages.moc"
