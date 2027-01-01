// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphorcomposition.h"

#include "aboutpagecontroller.h"
#include "accessibilitypagecontroller.h"
#include "appearancepagecontroller.h"
#include "bindspagecontroller.h"
#include "configurationdomain.h"
#include "decorationspagecontroller.h"
#include "effectspagecontroller.h"
#include "focuspagecontroller.h"
#include "gesturesdomain.h"
#include "graphicscards.h"
#include "graphicsdomain.h"
#include "keyboardpagecontroller.h"
#include "nightlightscreensdomain.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"
#include "phosphormodulelogging.h"
#include "pluginsdomain.h"
#include "pointerlookdomain.h"
#include "pointerpagecontroller.h"
#include "privacypagecontroller.h"
#include "screensdomain.h"
#include "sessionpagecontroller.h"
#include "shareddomain.h"
#include "shellsurfacesdomain.h"
#include "startupdomain.h"
#include "workspacespagecontroller.h"

#include <PhosphorConfig/JsonBackend.h>
#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleContext.h>
#include <PhosphorControl/Notice.h>
#include <PhosphorControl/PageRegistry.h>

#include <QCoreApplication>
#include <QUrl>

#include <memory>

namespace Phosphor::ControlModule {

Q_LOGGING_CATEGORY(lcPhosphorControlModule, "phosphor.control.module")

namespace {

QUrl qmlSource(const char* file)
{
    return QUrl(QStringLiteral("qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/") + QLatin1String(file));
}

} // namespace

QString PhosphorComposition::keyboardPageId()
{
    return QStringLiteral("keyboard");
}

QString PhosphorComposition::pointerPageId()
{
    return QStringLiteral("pointer");
}

QString PhosphorComposition::focusPageId()
{
    return QStringLiteral("focus");
}

QString PhosphorComposition::bindsPageId()
{
    return QStringLiteral("binds");
}

QString PhosphorComposition::workspacesPageId()
{
    return QStringLiteral("workspaces");
}

QString PhosphorComposition::decorationsPageId()
{
    return QStringLiteral("decorations");
}

QString PhosphorComposition::appearancePageId()
{
    return QStringLiteral("appearance");
}

QString PhosphorComposition::effectsPageId()
{
    return QStringLiteral("effects");
}

QString PhosphorComposition::accessibilityPageId()
{
    return QStringLiteral("accessibility");
}

QString PhosphorComposition::sessionPageId()
{
    return QStringLiteral("session");
}

QString PhosphorComposition::privacyPageId()
{
    return QStringLiteral("privacy");
}

QString PhosphorComposition::aboutPageId()
{
    return QStringLiteral("about");
}

QString PhosphorComposition::nightLightScreensExtensionId()
{
    return QStringLiteral("nightLightScreens");
}

QString PhosphorComposition::screensArrangeExtensionId()
{
    return QStringLiteral("screensArrange");
}

QString PhosphorComposition::screensColorExtensionId()
{
    return QStringLiteral("screensColor");
}

QString PhosphorComposition::gesturesEdgesExtensionId()
{
    return QStringLiteral("gesturesEdges");
}

QString PhosphorComposition::gesturesTouchpadExtensionId()
{
    return QStringLiteral("gesturesTouchpad");
}

QString PhosphorComposition::compatibilityGraphicsExtensionId()
{
    return QStringLiteral("compatibilityGraphics");
}

QString PhosphorComposition::compatibilityPluginsExtensionId()
{
    return QStringLiteral("compatibilityPlugins");
}

QString PhosphorComposition::compatibilityConfigurationExtensionId()
{
    return QStringLiteral("compatibilityConfiguration");
}

QString PhosphorComposition::shellSurfacesExtensionId()
{
    return QStringLiteral("shellSurfaces");
}

PhosphorComposition::PhosphorComposition(PhosphorControl::ModuleContext& context, QObject* parent)
    : QObject(parent)
    , m_app(context.application())
    , m_aboutScopedId(context.pageId(aboutPageId()))
{
    // Open Phosphor's config.json through ModuleContext::configBackend so
    // ModuleHost / ModuleTestHost can redirect it to a staging file in tests.
    PhosphorConfig::IBackend* backend =
        context.configBackend(PhosphorConfigStore::defaultConfigPath(), [](const QString& path) {
            return std::make_unique<PhosphorConfig::JsonBackend>(path);
        });
    auto* json = dynamic_cast<PhosphorConfig::JsonBackend*>(backend);
    if (json == nullptr) {
        qCWarning(lcPhosphorControlModule)
            << "Host provided no JsonBackend for Phosphor config, skipping module registration";
        return;
    }

    m_ipc = new PhosphorIpcBridge(QString(), this);
    m_store = new PhosphorConfigStore(json, this);
    m_connectionNotice = new PhosphorControl::Notice(this);

    m_screens = new ScreensDomain(m_store, m_ipc, this);
    m_screenColors = new SharedDomain(m_screens, this);
    m_keyboard =
        new KeyboardPageController(context.pageId(keyboardPageId()), m_store, KeyboardCatalog::systemFolders(), this);
    m_pointer = new PointerPageController(context.pageId(pointerPageId()), m_store, m_ipc, this);
    m_focus = new FocusPageController(context.pageId(focusPageId()), m_store, this);
    m_binds = new BindsPageController(context.pageId(bindsPageId()), m_store, m_ipc, this);
    m_gestures = new GesturesDomain(m_store, this);
    m_touchpadGestures = new SharedDomain(m_gestures, this);
    m_workspaces = new WorkspacesPageController(context.pageId(workspacesPageId()), m_store, this);
    m_decorations = new DecorationsPageController(context.pageId(decorationsPageId()), m_store, this);
    m_appearance = new AppearancePageController(context.pageId(appearancePageId()), m_store, this);
    m_effects = new EffectsPageController(context.pageId(effectsPageId()), m_store, m_ipc, this);
    m_accessibility = new AccessibilityPageController(context.pageId(accessibilityPageId()), m_store, this);
    m_session = new SessionPageController(context.pageId(sessionPageId()), m_store, m_ipc, this);
    m_privacy = new PrivacyPageController(context.pageId(privacyPageId()), m_store, this);
    m_graphics = new GraphicsDomain(m_store, systemGraphicsCards(), this);
    m_plugins = new PluginsDomain(m_store, m_ipc, this);
    m_configuration = new ConfigurationDomain(m_store, this);
    m_shellSurfaces = new ShellSurfacesDomain(m_store, this);
    m_about = new AboutPageController(m_aboutScopedId, this);
    m_nightLightScreens = new NightLightScreensDomain(m_store, m_ipc, this);

    // The pages of Lambent show the color scheme of the portal.
    const bool hasShell = context.moduleIds().contains(QLatin1String("lambent"));
    m_appearance->setPortalColorSchemeInShell(hasShell);

    connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, &PhosphorComposition::refreshConnectionNotice);
    connect(m_store, &PhosphorConfigStore::fileWritten, this, [this](const QString& section) {
        if (section != QLatin1String("import")) {
            return;
        }
        // Refresh every sibling page controller after a full config import.
        PhosphorControl::StagingDomain* const siblings[] = {
            m_screens,  m_keyboard,           m_pointer,    m_pointer->look(), m_focus,         m_binds,
            m_gestures, m_decorations,        m_appearance, m_effects,         m_accessibility, m_graphics,
            m_session,  m_session->startup(), m_privacy,    m_plugins,         m_workspaces,    m_shellSurfaces,
        };
        for (PhosphorControl::StagingDomain* domain : siblings) {
            domain->discard();
        }
        if (m_nightLightScreens) {
            m_nightLightScreens->discard();
        }
    });
    // The dialog opens with the same signal, when its page is there.
    connect(m_screens, &ScreensDomain::confirmSecondsChanged, this, &PhosphorComposition::showScreensQuestion,
            Qt::QueuedConnection);
    m_ipc->start();
    refreshConnectionNotice();

    context.registerPage(keyboardPageId(), m_keyboard, qmlSource("KeyboardPage.qml"));
    context.registerPage(pointerPageId(), m_pointer, qmlSource("PointerPage.qml"));
    context.registerDomain(m_pointer->look());
    context.attachDomainToPage(m_pointer->look(), pointerPageId());
    context.registerPage(focusPageId(), m_focus, qmlSource("FocusPage.qml"));
    context.registerPage(bindsPageId(), m_binds, qmlSource("BindsPage.qml"));
    context.registerPage(workspacesPageId(), m_workspaces, qmlSource("WorkspacesPage.qml"));
    context.registerPage(decorationsPageId(), m_decorations, qmlSource("DecorationsPage.qml"));
    context.registerPage(appearancePageId(), m_appearance, qmlSource("AppearancePage.qml"));
    context.registerPage(effectsPageId(), m_effects, qmlSource("EffectsPage.qml"));
    context.registerPage(accessibilityPageId(), m_accessibility, qmlSource("AccessibilityPage.qml"));
    context.registerPage(sessionPageId(), m_session, qmlSource("SessionPage.qml"));
    context.registerDomain(m_session->startup());
    context.attachDomainToPage(m_session->startup(), sessionPageId());
    context.registerPage(privacyPageId(), m_privacy, qmlSource("PrivacyPage.qml"));
    context.registerPage(aboutPageId(), m_about, qmlSource("AboutPage.qml"));
    context.registerExtension(nightLightScreensExtensionId(), m_nightLightScreens,
                              qmlSource("NightLightScreensExtension.qml"));
    context.registerExtension(screensArrangeExtensionId(), m_screens, qmlSource("ScreensArrangeTab.qml"));
    context.registerExtension(screensColorExtensionId(), m_screenColors, qmlSource("ScreensColorTab.qml"));
    context.registerExtension(gesturesEdgesExtensionId(), m_gestures, qmlSource("GesturesEdgesTab.qml"));
    context.registerExtension(gesturesTouchpadExtensionId(), m_touchpadGestures,
                              qmlSource("GesturesTouchpadSection.qml"));
    context.registerExtension(compatibilityGraphicsExtensionId(), m_graphics, qmlSource("GraphicsTab.qml"));
    context.registerExtension(compatibilityPluginsExtensionId(), m_plugins, qmlSource("PluginsTab.qml"));
    context.registerExtension(compatibilityConfigurationExtensionId(), m_configuration,
                              qmlSource("ConfigurationRows.qml"));
    context.registerExtension(shellSurfacesExtensionId(), m_shellSurfaces, qmlSource("ShellSurfacesSection.qml"));
    context.registerNotice(m_connectionNotice);
}

PhosphorComposition::~PhosphorComposition()
{
    if (m_ipc) {
        m_ipc->disconnect(this);
    }
}

bool PhosphorComposition::isBound() const
{
    return m_app && m_about != nullptr && m_app->registry()->controller(m_aboutScopedId) == m_about;
}

void PhosphorComposition::detachFrom(QObject* application)
{
    QObject::disconnect(this, nullptr, application, nullptr);
    const QList<QObject*> children = findChildren<QObject*>();
    for (QObject* child : children) {
        QObject::disconnect(child, nullptr, application, nullptr);
    }
}

void PhosphorComposition::showScreensQuestion()
{
    const QString page = QStringLiteral("placement:screens");
    if (!m_app || m_screens->confirmSeconds() == 0 || m_screens->isQuestionShown() || m_app->currentPageId() == page) {
        return;
    }
    m_app->setPendingAnchor(page, QStringLiteral("phosphor:monitorArrangement"));
    m_app->setCurrentPageId(page);
}

void PhosphorComposition::refreshConnectionNotice()
{
    if (!m_connectionNotice) {
        return;
    }
    if (m_ipc && m_ipc->isConnected()) {
        m_connectionNotice->setText(QString());
        m_connectionNotice->setDetail(QString());
        return;
    }
    m_connectionNotice->setText(QCoreApplication::translate("phosphor", "Phosphor is not running."));
    m_connectionNotice->setDetail(QCoreApplication::translate("phosphor", "Saved settings apply when it starts."));
}

} // namespace Phosphor::ControlModule
