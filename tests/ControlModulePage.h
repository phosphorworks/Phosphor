// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Shows a page of the settings module in a window of a test. The test defines PHOSPHOR_MODULE_JSON_PATH and imports the
// QML plugins.

#pragma once

#include <PhosphorControl/ApplicationController.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QUrl>
#include <QVariantMap>

#include <cmath>
#include <memory>

/// A window with one page or one section of the settings module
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

    /// A page of the module
    void load(const QString& qmlFile, QObject* controller, PhosphorControl::ApplicationController* app, int width = 920,
              int height = 760)
    {
        create(QStringLiteral("    Loader {\n"
                              "        id: pageLoader\n"
                              "        anchors.fill: parent\n"
                              "        anchors.margins: Metrics.pageMargin\n"
                              "        Component.onCompleted: {\n"
                              "            setSource(\"%1\", {\n"
                              "                \"controller\": win.pageController,\n"
                              "                \"settingsApp\": win.settingsApp\n"
                              "            });\n"
                              "        }\n"
                              "    }\n")
                   .arg(sourceOf(qmlFile)),
               controller, app, width, height);
    }

    /// A section of the module on a page of another module, as the host shows it there
    void loadExtension(const QString& qmlFile, const QString& extensionId, QObject* domain,
                       PhosphorControl::ApplicationController* app, int width = 920, int height = 760)
    {
        create(QStringLiteral("    Loader {\n"
                              "        id: pageLoader\n"
                              "        anchors.fill: parent\n"
                              "        anchors.margins: Metrics.pageMargin\n"
                              "        sourceComponent: SettingsFlickable {\n"
                              "            id: page\n"
                              "            pageMargin: 0\n"
                              "            contentWidth: width\n"
                              "            naturalContentHeight: frame.implicitHeight + Metrics.space16\n"
                              "            ExtensionFrame {\n"
                              "                id: frame\n"
                              "                x: page.centeredContentX\n"
                              "                width: page.centeredContentWidth\n"
                              "                extensionId: \"phosphor:%1\"\n"
                              "                moduleName: \"Phosphor\"\n"
                              "                modulePageId: \"\"\n"
                              "                qmlSource: \"%2\"\n"
                              "                domain: win.pageController\n"
                              "                failed: false\n"
                              "                moduleFailed: false\n"
                              "                disabledAfterCrash: false\n"
                              "                error: \"\"\n"
                              "                settingsApp: win.settingsApp\n"
                              "            }\n"
                              "        }\n"
                              "    }\n")
                   .arg(extensionId, sourceOf(qmlFile)),
               domain, app, width, height);
    }

    static QString sourceOf(const QString& qmlFile)
    {
        return QStringLiteral("qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/") + qmlFile;
    }

    void create(const QString& content, QObject* controller, PhosphorControl::ApplicationController* app, int width,
                int height)
    {
        const QString wrapper = QStringLiteral(
                                    "import QtQuick\n"
                                    "import Phosphor.Design\n"
                                    "import Phosphor.Settings\n"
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
                                    "    }\n")
                                    .arg(width)
                                    .arg(height)
            + content + QStringLiteral("}\n");

        QQmlComponent component(&engine);
        component.setData(wrapper.toUtf8(), QUrl(QStringLiteral("qrc:/test_control_module_page.qml")));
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
            // The software renderer of Qt leaves old pixels of a Shape in a clipped Flickable that scrolls after a
            // resize. The page can scroll until now. Another color of the window paints each pixel again.
            const QColor surface = window->color();
            window->setColor(QColor(255 - surface.red(), 255 - surface.green(), 255 - surface.blue()));
            window->grabWindow();
            window->setColor(surface);
            img = window->grabWindow();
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

inline QStringList manifestAnchorsForPage(const QString& pageId)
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

/// The anchors that an extension of the module gives to the page of another module, as that page knows them
inline QStringList manifestAnchorsForExtension(const QString& extensionId)
{
    QFile file(QStringLiteral(PHOSPHOR_MODULE_JSON_PATH));
    QStringList anchors;
    if (!file.open(QIODevice::ReadOnly)) {
        return anchors;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue& extension : root.value(QLatin1String("Extensions")).toArray()) {
        if (extension.toObject().value(QLatin1String("Id")).toString() != extensionId) {
            continue;
        }
        for (const QJsonValue& anchor : extension.toObject().value(QLatin1String("Anchors")).toArray()) {
            anchors.append(QStringLiteral("phosphor:") + anchor.toString());
        }
    }
    return anchors;
}
