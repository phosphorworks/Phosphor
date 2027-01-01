// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bindspagecontroller.h>
#include <focuspagecontroller.h>
#include <outputspagecontroller.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
#include <pointerlookdomain.h>
#include <pointerpagecontroller.h>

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
    QStringList themeList{QStringLiteral("Breeze"), QStringLiteral("Phosphor")};

    Q_INVOKABLE QVariantList devices() const
    {
        return deviceList;
    }

    Q_INVOKABLE QStringList cursorThemes() const
    {
        return themeList;
    }

Q_SIGNALS:
    void deviceAdded();
    void deviceRemoved();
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

QVariantList mockPointerDevices()
{
    const auto device = [](const char* name, const char* type) {
        return QVariantMap{{QStringLiteral("name"), QString::fromLatin1(name)},
                           {QStringLiteral("type"), QString::fromLatin1(type)}};
    };
    return {device("Sample Trackball", "mouse"), device("Sample Keyboard", "keyboard"), device("Sample Mouse", "mouse"),
            device("Sample Touchpad", "touchpad")};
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

    /// Pictures of the page in both color schemes. @p listName is a list that is open on them.
    void captureShots(const QString& pageKey, const QString& dirPath, int height = 760, const QString& listName = {})
    {
        QDir dir(dirPath);
        QVERIFY(dir.mkpath(QStringLiteral(".")));

        window->resize(920, height);
        QTRY_VERIFY(std::abs(page->width() - (920 - 48)) < 2.0);
        page->setProperty("contentY", 0.0);
        QVERIFY(QMetaObject::invokeMethod(page, "_cancelRevealHighlight"));
        window->contentItem()->forceActiveFocus();
        QObject* popup = nullptr;
        if (!listName.isEmpty()) {
            QQuickItem* const list = findQuickItem(window->contentItem(), listName);
            QVERIFY2(list, qPrintable(listName));
            popup = list->property("popup").value<QObject*>();
            QVERIFY(popup);
            QVERIFY(QMetaObject::invokeMethod(popup, "open"));
            QTRY_VERIFY(popup->property("opened").toBool());
        }

        // The scheme is dark here, so the light one first paints the whole window again. The software renderer of Qt
        // leaves old pixels of a Shape in a clipped Flickable that scrolls after a resize.
        for (const QString& scheme : {QStringLiteral("light"), QStringLiteral("dark")}) {
            theme->setProperty("scheme", scheme);
            QTRY_COMPARE(theme->property("dark").toBool(), scheme == QLatin1String("dark"));
            QTRY_COMPARE(window->color(), theme->property("surface").value<QColor>());
            polishAll(window->contentItem());
            QSignalSpy frameSwapped(window.get(), &QQuickWindow::afterSynchronizing);
            window->requestUpdate();
            QTRY_VERIFY(frameSwapped.count() >= 1);
            // Colors and the mark of the tab move for a short time. The picture is ready when it stays the same.
            QImage img = window->grabWindow();
            int same = 0;
            for (int step = 0; step < 50 && same < 3; ++step) {
                QTest::qWait(100);
                const QImage next = window->grabWindow();
                same = next == img ? same + 1 : 0;
                img = next;
            }
            QCOMPARE(same, 3);
            QVERIFY(!img.isNull());
            const QString outPath = dir.filePath(QStringLiteral("%1-%2.png").arg(pageKey, scheme));
            QVERIFY2(img.save(outPath), qPrintable(QStringLiteral("Failed to save screenshot: %1").arg(outPath)));
        }
        theme->setProperty("scheme", QStringLiteral("dark"));
        QTRY_COMPARE(theme->property("dark").toBool(), true);
        if (popup) {
            QVERIFY(QMetaObject::invokeMethod(popup, "close"));
            QTRY_VERIFY(!popup->property("visible").toBool());
        }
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
            QStringLiteral("BindsPage.qml"),        QStringLiteral("DeviceColumns.qml"),
            QStringLiteral("FocusPage.qml"),        QStringLiteral("NumberField.qml"),
            QStringLiteral("OutputsPage.qml"),      QStringLiteral("PointerDevicesTab.qml"),
            QStringLiteral("PointerLookTab.qml"),   QStringLiteral("PointerPage.qml"),
            QStringLiteral("PointerTabletTab.qml"),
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

    void focusPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        FocusPageController ctrl(QStringLiteral("phosphor:focus"), &store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("FocusPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("focus"));
        QCOMPARE(anchors.size(), 6);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };

        QQuickItem* const policy = item("focusPolicyControl");
        QVERIFY(policy);
        QVERIFY(QMetaObject::invokeMethod(policy, "_step", Q_ARG(int, 1)));
        QCOMPARE(ctrl.focusPolicy(), QStringLiteral("follow-mouse"));
        QQuickItem* const raise = item("raiseOnClickControl");
        QVERIFY(raise);
        raise->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(raise, "toggled"));
        QVERIFY(!ctrl.raiseOnClick());
        ctrl.setRaiseOnClick(true);
        QCOMPARE(raise->property("checked").toBool(), true);
        QQuickItem* const stealing = item("focusStealingPreventionControl");
        QVERIFY(stealing);
        QCOMPARE(stealing->property("displayText").toString(), QStringLiteral("Low"));
        QVERIFY(QMetaObject::invokeMethod(stealing, "activated", Q_ARG(int, 3)));
        QCOMPARE(ctrl.focusStealingPrevention(), QStringLiteral("high"));

        // The user types a delay. What is no delay goes when the user leaves the field, or discards the changes.
        QQuickItem* const delay = item("focusFollowsMouseDelayMsControl");
        QVERIFY(delay);
        auto* const editor = delay->property("contentItem").value<QQuickItem*>();
        QVERIFY(editor);
        const auto type = [&host, editor](const QByteArray& text) {
            editor->forceActiveFocus();
            QVERIFY(QMetaObject::invokeMethod(editor, "selectAll"));
            for (const char character : text) {
                QTest::keyClick(host.window.get(), character);
            }
        };
        type("150");
        QTest::keyClick(host.window.get(), Qt::Key_Return);
        QTRY_COMPARE(ctrl.focusFollowsMouseDelayMs(), 150);
        QCOMPARE(editor->property("text").toString(), QStringLiteral("150"));
        type("3");
        QTest::keyClick(host.window.get(), Qt::Key_Backspace);
        QCOMPARE(editor->property("text").toString(), QString());
        host.window->contentItem()->forceActiveFocus();
        QTRY_COMPARE(editor->property("text").toString(), delay->property("displayText").toString());
        ctrl.setFocusFollowsMouseDelayMs(40);
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("40"));
        type("188");
        ctrl.discard();
        QCOMPARE(ctrl.focusFollowsMouseDelayMs(), 0);
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("0"));
        QCOMPARE(ctrl.focusPolicy(), QStringLiteral("click"));
        QCOMPARE(policy->property("value").toString(), QStringLiteral("click"));
        host.verifyNoWarnings();
    }

    void pointerPageDevices()
    {
        MockIpcEnv ipcEnv;
        ipcEnv.inputTarget.deviceList = mockPointerDevices();
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QVERIFY(ipcEnv.start());
        QTRY_VERIFY(ipcEnv.bridge->isConnected());
        PointerPageController ctrl(QStringLiteral("phosphor:pointer"), &store, ipcEnv.bridge.get());
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("PointerPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("pointer"));
        QCOMPARE(anchors.size(), 32);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        // At the small width a row with its columns beside the text is a list of rows.
        for (const int width : {520, 920}) {
            host.verifyCentered(width);
            if (QTest::currentTestFailed()) {
                return;
            }
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        const auto reveal = [&host](const char* anchor) {
            return QMetaObject::invokeMethod(host.page, "revealAnchor",
                                             Q_ARG(QVariant, QVariant(QString::fromLatin1(anchor))));
        };
        QVERIFY(reveal("pointerSpeed"));
        // No control goes into the column beside it.
        for (const QString& setting :
             {QStringLiteral("AccelSpeed"), QStringLiteral("AccelProfile"), QStringLiteral("ScrollWith")}) {
            const QQuickItem* before = nullptr;
            for (const QString& device :
                 {QStringLiteral("mouse"), QStringLiteral("touchpad"), QStringLiteral("trackpoint")}) {
                const QQuickItem* const control = PageHost::findQuickItem(host.page, device + setting);
                if (!control) {
                    continue;
                }
                QVERIFY2(!before || before->mapToScene({before->width(), 0}).x() <= control->mapToScene({0, 0}).x(),
                         qPrintable(device + setting));
                before = control;
            }
            QVERIFY(before);
        }
        QCOMPARE(item("pointerTabSlot")->property("currentTabId").toString(), QStringLiteral("devices"));

        // Each column changes the setting of its device, and its reset button sets only this one back.
        QTRY_VERIFY(item("mouseAccelSpeed"));
        QQuickItem* const speed = item("trackpointAccelSpeed");
        QVERIFY(speed && item("touchpadAccelSpeed"));
        speed->setProperty("value", -35);
        QVERIFY(QMetaObject::invokeMethod(speed, "valueModified"));
        QCOMPARE(ctrl.trackpointAccelSpeed(), -0.35);
        QCOMPARE(ctrl.mouseAccelSpeed(), 0.0);
        QCOMPARE(item("trackpointAccelSpeed"), speed);
        QQuickItem* const speedRow = item("pointerSpeedRow");
        QVERIFY(speedRow);
        const QVariantMap modified = speedRow->property("modifiedColumns").toMap();
        QCOMPARE(modified.value(QStringLiteral("trackpoint")).toBool(), true);
        QCOMPARE(modified.value(QStringLiteral("mouse")).toBool(), false);
        QVERIFY(QMetaObject::invokeMethod(speedRow, "resetColumn", Q_ARG(QString, QStringLiteral("trackpoint"))));
        QCOMPARE(ctrl.trackpointAccelSpeed(), 0.0);
        QCOMPARE(speed->property("value").toInt(), 0);

        QQuickItem* const natural = item("touchpadNaturalScroll");
        QVERIFY(natural);
        natural->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(natural, "toggled"));
        QVERIFY(ctrl.touchpadNaturalScroll());
        QVERIFY(!ctrl.mouseNaturalScroll());
        ctrl.setTouchpadNaturalScroll(false);
        QCOMPARE(natural->property("checked").toBool(), false);

        QQuickItem* const button = item("mouseScrollWith");
        QVERIFY(button);
        QVERIFY(!item("touchpadScrollWith"));
        QCOMPARE(button->property("displayText").toString(), QStringLiteral("None"));
        QVERIFY(QMetaObject::invokeMethod(button, "activated", Q_ARG(int, 3)));
        QCOMPARE(ctrl.mouseScrollWith(), QStringLiteral("forward"));
        ctrl.setMouseScrollButton(0);
        QCOMPARE(button->property("displayText").toString(), QStringLiteral("Automatic"));
        ctrl.setMouseScrollButton(280);
        QCOMPARE(button->property("displayText").toString(), QStringLiteral("280"));
        ctrl.setMouseScrollMethod(QStringLiteral("edge"));
        QCOMPARE(button->property("displayText").toString(), QStringLiteral("Edge"));

        QQuickItem* const drag = item("touchpadTapDragControl");
        QVERIFY(drag);
        QVERIFY(QMetaObject::invokeMethod(drag, "_step", Q_ARG(int, 1)));
        QCOMPARE(ctrl.touchpadTapDrag(), QStringLiteral("lock"));

        // The list has the pointer devices. A device with settings of its own is not in it.
        QTRY_COMPARE(ctrl.otherDevices().size(), 3);
        QQuickItem* const name = item("deviceOverrideName");
        QQuickItem* const add = item("deviceOverrideAdd");
        QVERIFY(name && add);
        QCOMPARE(name->property("displayText").toString(), QStringLiteral("Sample Trackball"));
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        QCOMPARE(ctrl.otherDevices(), (QStringList{QStringLiteral("Sample Mouse"), QStringLiteral("Sample Touchpad")}));
        QVERIFY(QMetaObject::invokeMethod(name, "activated", Q_ARG(int, 1)));
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        QCOMPARE(name->property("displayText").toString(), QStringLiteral("Sample Mouse"));
        add->forceActiveFocus();
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        QVERIFY(!add->isEnabled());
        QVERIFY(!name->isEnabled());
        QCOMPARE(name->property("displayText").toString(), QStringLiteral("None"));
        QTRY_VERIFY(item("deviceOverrideRemove2"));
        QTRY_VERIFY(item("deviceOverrideRemove2")->hasActiveFocus());
        QCOMPARE(item("deviceOverride1")->property("text").toString(), QStringLiteral("Sample Touchpad"));

        QQuickItem* const own = item("deviceOverrideNaturalScroll1");
        QVERIFY(own);
        own->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(own, "toggled"));
        QCOMPARE(ctrl.deviceOverrides().at(1).toMap().value(QStringLiteral("naturalScroll")).toBool(), true);
        QVERIFY(QMetaObject::invokeMethod(item("deviceOverrideRemove2"), "clicked"));
        QTRY_VERIFY(add->hasActiveFocus());
        QCOMPARE(ctrl.deviceOverrides().size(), 2);

        // The rows after a removed one move up, and the keys stay on the button at the same place.
        QQuickItem* const firstRemove = item("deviceOverrideRemove0");
        QVERIFY(firstRemove);
        firstRemove->forceActiveFocus();
        QVERIFY(QMetaObject::invokeMethod(firstRemove, "clicked"));
        QCOMPARE(ctrl.deviceOverrides().size(), 1);
        QCOMPARE(item("deviceOverrideRemove0"), firstRemove);
        QVERIFY(firstRemove->hasActiveFocus());
        QCOMPARE(item("deviceOverride0")->property("text").toString(), QStringLiteral("Sample Touchpad"));
        // The keys do not stay on a row that goes.
        item("deviceOverrideNaturalScroll0")->forceActiveFocus();
        ctrl.removeDeviceOverride(0);
        QTRY_VERIFY(add->hasActiveFocus());

        // A device that goes or comes changes the page. Without one there is only the empty state.
        QQuickItem* const empty = item("pointerNoDevice");
        QVERIFY(empty);
        QVERIFY(!empty->isVisible());
        ipcEnv.inputTarget.deviceList = {mockPointerDevices().at(1)};
        ipcEnv.router.broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceRemoved"), {});
        QTRY_VERIFY(empty->isVisible());
        QVERIFY(!speedRow->isVisible());
        ipcEnv.inputTarget.deviceList = mockPointerDevices();
        ipcEnv.router.broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceAdded"), {});
        QTRY_VERIFY(!empty->isVisible());
        QVERIFY(speedRow->isVisible());

        // A device can have settings of its own beside the settings for a part of its name.
        while (!ctrl.deviceOverrides().isEmpty()) {
            ctrl.removeDeviceOverride(0);
        }
        QTRY_COMPARE(ctrl.otherDevices().size(), 3);
        ctrl.addDeviceOverride(QStringLiteral("sample t"));
        QCOMPARE(ctrl.otherDevices().size(), 3);
        ctrl.addDeviceOverride(QStringLiteral("Sample Touchpad"));
        QCOMPARE(ctrl.otherDevices(),
                 (QStringList{QStringLiteral("Sample Trackball"), QStringLiteral("Sample Mouse")}));

        // While Phosphor gives no devices or does not run, the page does not know them and shows all settings.
        ipcEnv.inputTarget.deviceList.clear();
        ipcEnv.router.broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceRemoved"), {});
        QTRY_VERIFY(ctrl.otherDevices().isEmpty());
        QVERIFY(!ctrl.hasNoDevice());
        ipcEnv.inputTarget.deviceList = {mockPointerDevices().at(1)};
        ipcEnv.router.broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceRemoved"), {});
        QTRY_VERIFY(ctrl.hasNoDevice());
        ipcEnv.bridge->stop();
        QTRY_VERIFY(!ctrl.hasNoDevice());
        QVERIFY(speedRow->isVisible());
        QVERIFY(ctrl.screens().isEmpty());
        host.verifyNoWarnings();
    }

    void pointerPageTabletAndLook()
    {
        MockIpcEnv ipcEnv;
        ipcEnv.outputsTarget.outputList = realisticMockOutputs();
        ipcEnv.inputTarget.deviceList = mockPointerDevices();
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QVERIFY(ipcEnv.start());
        QTRY_VERIFY(ipcEnv.bridge->isConnected());
        PointerPageController ctrl(QStringLiteral("phosphor:pointer"), &store, ipcEnv.bridge.get());
        PointerLookDomain& look = *ctrl.look();
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("PointerPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        const auto reveal = [&host](const char* anchor) {
            return QMetaObject::invokeMethod(host.page, "revealAnchor",
                                             Q_ARG(QVariant, QVariant(QString::fromLatin1(anchor))));
        };
        QVERIFY(reveal("tabletArea"));
        QCOMPARE(item("pointerTabSlot")->property("currentTabId").toString(), QStringLiteral("tablet"));

        // The list has the connected screens. A screen that is not connected shows with its name.
        QTRY_COMPARE(ctrl.screens(), (QStringList{QStringLiteral("DP-1"), QStringLiteral("HDMI-A-1")}));
        QQuickItem* const screen = item("tabletOutputNameControl");
        QQuickItem* const touchScreen = item("touchOutputNameControl");
        QVERIFY(screen && touchScreen);
        QCOMPARE(screen->property("displayText").toString(), QStringLiteral("All screens"));
        QCOMPARE(touchScreen->property("displayText").toString(), QStringLiteral("Automatic"));
        QVERIFY(QMetaObject::invokeMethod(screen, "activated", Q_ARG(int, 2)));
        QCOMPARE(ctrl.tabletOutputName(), QStringLiteral("HDMI-A-1"));
        ctrl.setTouchOutputName(QStringLiteral("DP-9"));
        QCOMPARE(touchScreen->property("displayText").toString(), QStringLiteral("DP-9"));
        QQuickItem* const turn = item("tabletRotationControl");
        QVERIFY(turn);
        QVERIFY(QMetaObject::invokeMethod(turn, "activated", Q_ARG(int, 3)));
        QCOMPARE(ctrl.tabletRotationDegrees(), 270);

        // The sides of the area depend on each other. In mouse mode there is no area.
        QQuickItem* const areaWidth = item("tabletAreaWidthControl");
        QQuickItem* const left = item("tabletAreaXControl");
        QVERIFY(areaWidth && left);
        left->setProperty("value", 40);
        QVERIFY(QMetaObject::invokeMethod(left, "valueModified"));
        QCOMPARE(ctrl.tabletAreaX(), 40);
        QCOMPARE(areaWidth->property("value").toInt(), 60);
        areaWidth->setProperty("value", 80);
        QVERIFY(QMetaObject::invokeMethod(areaWidth, "valueModified"));
        QCOMPARE(areaWidth->property("value").toInt(), 60);
        // The width without a change is all that the left edge leaves, and a reset gives it back.
        QQuickItem* const widthRow = item("tabletAreaWidthRow");
        QVERIFY(widthRow);
        QVERIFY(!widthRow->property("modified").toBool());
        ctrl.setTabletAreaWidth(30);
        QVERIFY(widthRow->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(widthRow, "reset"));
        QCOMPARE(ctrl.tabletAreaWidth(), 60);
        QVERIFY(!widthRow->property("modified").toBool());
        // The rows show each area that a file can have.
        ctrl.setTabletAreaX(97);
        QCOMPARE(left->property("value").toInt(), 97);
        QCOMPARE(areaWidth->property("value").toInt(), 3);
        ctrl.setTabletAreaX(40);
        ctrl.setTabletAreaWidth(60);
        QQuickItem* const area = item("tabletAreaRow");
        QVERIFY(area && area->isVisible());
        ctrl.setTabletRelativeMode(true);
        QVERIFY(!area->isVisible());
        ctrl.setTabletRelativeMode(false);
        QVERIFY(area->isVisible());

        QQuickItem* const lowest = item("tabletPressureMinControl");
        QQuickItem* const highest = item("tabletPressureMaxControl");
        QVERIFY(lowest && highest);
        highest->setProperty("value", 50.0);
        QVERIFY(QMetaObject::invokeMethod(highest, "moved"));
        QCOMPARE(ctrl.tabletPressureMax(), 0.5);
        ctrl.setTabletPressureMin(0.333);
        QVERIFY(std::abs(lowest->property("value").toReal() - 33.3) < 0.01);

        QVERIFY(reveal("cursorTheme"));
        QCOMPARE(item("pointerTabSlot")->property("currentTabId").toString(), QStringLiteral("look"));
        QTRY_COMPARE(look.availableThemes(), (QStringList{QStringLiteral("Breeze"), QStringLiteral("Phosphor")}));
        // A theme that the user installs is in the list when the tab shows again.
        QVERIFY(reveal("tabletArea"));
        ipcEnv.inputTarget.themeList.append(QStringLiteral("Sample"));
        QVERIFY(reveal("cursorTheme"));
        QTRY_COMPARE(look.availableThemes(),
                     (QStringList{QStringLiteral("Breeze"), QStringLiteral("Phosphor"), QStringLiteral("Sample")}));
        QQuickItem* const themes = item("cursorThemeControl");
        QQuickItem* const missing = item("cursorThemeMissing");
        QVERIFY(themes && missing);
        QCOMPARE(themes->property("displayText").toString(), QStringLiteral("System default"));
        QVERIFY(!missing->isVisible());
        QVERIFY(QMetaObject::invokeMethod(themes, "activated", Q_ARG(int, 1)));
        QCOMPARE(look.theme(), QStringLiteral("Breeze"));
        QVERIFY(!missing->isVisible());
        look.setTheme(QStringLiteral("Sunset"));
        QCOMPARE(themes->property("displayText").toString(), QStringLiteral("Sunset"));
        QVERIFY(missing->isVisible());
        look.setTheme(QStringLiteral("default"));
        QVERIFY(!missing->isVisible());

        QQuickItem* const hide = item("hideAfterInactiveMsControl");
        QVERIFY(hide);
        hide->setProperty("value", 15.0);
        QVERIFY(QMetaObject::invokeMethod(hide, "moved"));
        QCOMPARE(look.hideAfterInactiveMs(), 15000);
        QQuickItem* const paste = item("middleClickPasteControl");
        QVERIFY(paste);
        paste->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(paste, "toggled"));
        QVERIFY(!ctrl.middleClickPaste());
        QQuickItem* const policy = item("cursorHardwarePolicyControl");
        QVERIFY(policy);
        QVERIFY(QMetaObject::invokeMethod(policy, "activated", Q_ARG(int, 1)));
        QCOMPARE(look.hardwarePolicy(), QStringLiteral("software"));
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

        // 2. The pages Focus and Pointer: each tab, state and open list.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            FocusPageController focus(QStringLiteral("phosphor:focus"), &store);
            PhosphorControl::ApplicationController app;
            PageHost host;
            host.load(QStringLiteral("FocusPage.qml"), &focus, &app);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.captureShots(QStringLiteral("focus"), dirPath, 480);
            if (QTest::currentTestFailed()) {
                return;
            }
        }
        {
            MockIpcEnv ipcEnv;
            ipcEnv.outputsTarget.outputList = realisticMockOutputs();
            ipcEnv.inputTarget.deviceList = mockPointerDevices();
            QVERIFY(ipcEnv.start());
            QTRY_VERIFY(ipcEnv.bridge->isConnected());
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            PointerPageController ctrl(QStringLiteral("phosphor:pointer"), &store, ipcEnv.bridge.get());
            QTRY_COMPARE(ctrl.screens().size(), 2);
            QTRY_COMPARE(ctrl.look()->availableThemes().size(), 2);
            QTRY_COMPARE(ctrl.otherDevices().size(), 3);
            ctrl.addDeviceOverride(QStringLiteral("Sample Trackball"));
            PhosphorControl::ApplicationController app;
            PageHost host;
            host.load(QStringLiteral("PointerPage.qml"), &ctrl, &app);
            if (QTest::currentTestFailed()) {
                return;
            }
            const auto shoot = [&](const char* anchor, const char* slug, int height, const char* list = "") {
                QVERIFY(QMetaObject::invokeMethod(host.page, "revealAnchor",
                                                  Q_ARG(QVariant, QVariant(QString::fromLatin1(anchor)))));
                host.captureShots(QString::fromLatin1(slug), dirPath, height, QString::fromLatin1(list));
            };
            shoot("pointerSpeed", "pointer-devices", 1480);
            shoot("pointerSpeed", "pointer-devices-acceleration-list", 1480, "mouseAccelProfile");
            shoot("pointerSpeed", "pointer-devices-button-list", 1480, "trackpointScrollWith");
            shoot("pointerSpeed", "pointer-devices-add-list", 1480, "deviceOverrideName");
            shoot("tabletArea", "pointer-tablet", 980);
            shoot("tabletArea", "pointer-tablet-screen-list", 980, "tabletOutputNameControl");
            shoot("tabletArea", "pointer-tablet-rotation-list", 980, "tabletRotationControl");
            shoot("tabletArea", "pointer-touch-screen-list", 980, "touchOutputNameControl");
            shoot("cursorTheme", "pointer-look", 520);
            shoot("cursorTheme", "pointer-look-theme-list", 520, "cursorThemeControl");
            shoot("cursorTheme", "pointer-look-policy-list", 520, "cursorHardwarePolicyControl");
            ctrl.look()->setTheme(QStringLiteral("Sunset"));
            shoot("cursorTheme", "pointer-look-missing", 520);
            ctrl.setMouseAccelSpeed(0.25);
            ctrl.setMouseScrollWith(QStringLiteral("back"));
            ctrl.setTouchpadNaturalScroll(true);
            ctrl.setTouchpadTapDrag(QStringLiteral("lock"));
            shoot("pointerSpeed", "pointer-devices-changed", 1480);
            ipcEnv.inputTarget.deviceList = {mockPointerDevices().at(1)};
            ipcEnv.router.broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceRemoved"), {});
            QTRY_VERIFY(ctrl.hasNoDevice());
            shoot("pointerSpeed", "pointer-devices-none", 520);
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
