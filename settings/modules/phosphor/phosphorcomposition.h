// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QPointer>
#include <QString>

namespace PhosphorControl {
class ApplicationController;
class ModuleContext;
class Notice;
} // namespace PhosphorControl

namespace Phosphor::ControlModule {

class AboutPageController;
class AccessibilityPageController;
class AppearancePageController;
class BindsPageController;
class ConfigurationDomain;
class DecorationsPageController;
class EffectsPageController;
class FocusPageController;
class GesturesDomain;
class GraphicsDomain;
class WorkspacesPageController;
class KeyboardPageController;
class NightLightScreensDomain;
class PhosphorConfigStore;
class PhosphorIpcBridge;
class PluginsDomain;
class PointerPageController;
class PrivacyPageController;
class ScreensDomain;
class SessionPageController;
class SharedDomain;
class ShellSurfacesDomain;

/**
 * Owns one loaded instance of the `phosphor` control module for a host
 * ApplicationController: the IPC bridge, the config store, the connection
 * notice, the domains of the tabs and sections on pages of other modules, and
 * the controllers of the pages of this module.
 */
class PhosphorComposition final : public QObject
{
    Q_OBJECT

public:
    explicit PhosphorComposition(PhosphorControl::ModuleContext& context, QObject* parent = nullptr);
    ~PhosphorComposition() override;

    [[nodiscard]] bool isBound() const;
    void detachFrom(QObject* application);

    [[nodiscard]] static QString keyboardPageId();
    [[nodiscard]] static QString pointerPageId();
    [[nodiscard]] static QString focusPageId();
    [[nodiscard]] static QString bindsPageId();
    [[nodiscard]] static QString workspacesPageId();
    [[nodiscard]] static QString decorationsPageId();
    [[nodiscard]] static QString appearancePageId();
    [[nodiscard]] static QString effectsPageId();
    [[nodiscard]] static QString accessibilityPageId();
    [[nodiscard]] static QString sessionPageId();
    [[nodiscard]] static QString privacyPageId();
    [[nodiscard]] static QString aboutPageId();
    [[nodiscard]] static QString nightLightScreensExtensionId();
    [[nodiscard]] static QString screensArrangeExtensionId();
    [[nodiscard]] static QString screensColorExtensionId();
    [[nodiscard]] static QString gesturesEdgesExtensionId();
    [[nodiscard]] static QString gesturesTouchpadExtensionId();
    [[nodiscard]] static QString compatibilityGraphicsExtensionId();
    [[nodiscard]] static QString compatibilityPluginsExtensionId();
    [[nodiscard]] static QString compatibilityConfigurationExtensionId();
    [[nodiscard]] static QString shellSurfacesExtensionId();

private:
    void refreshConnectionNotice();
    /// Opens the page with the question whether to keep a change of the screens, when it does not show.
    void showScreensQuestion();

    QPointer<PhosphorControl::ApplicationController> m_app;
    QString m_aboutScopedId;
    PhosphorIpcBridge* m_ipc = nullptr;
    PhosphorConfigStore* m_store = nullptr;
    PhosphorControl::Notice* m_connectionNotice = nullptr;
    ScreensDomain* m_screens = nullptr;
    SharedDomain* m_screenColors = nullptr;
    KeyboardPageController* m_keyboard = nullptr;
    PointerPageController* m_pointer = nullptr;
    FocusPageController* m_focus = nullptr;
    BindsPageController* m_binds = nullptr;
    GesturesDomain* m_gestures = nullptr;
    SharedDomain* m_touchpadGestures = nullptr;
    WorkspacesPageController* m_workspaces = nullptr;
    DecorationsPageController* m_decorations = nullptr;
    AppearancePageController* m_appearance = nullptr;
    EffectsPageController* m_effects = nullptr;
    AccessibilityPageController* m_accessibility = nullptr;
    SessionPageController* m_session = nullptr;
    PrivacyPageController* m_privacy = nullptr;
    GraphicsDomain* m_graphics = nullptr;
    PluginsDomain* m_plugins = nullptr;
    ConfigurationDomain* m_configuration = nullptr;
    ShellSurfacesDomain* m_shellSurfaces = nullptr;
    AboutPageController* m_about = nullptr;
    NightLightScreensDomain* m_nightLightScreens = nullptr;
};

} // namespace Phosphor::ControlModule
