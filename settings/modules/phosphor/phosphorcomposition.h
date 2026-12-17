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
class BindsPageController;
class CursorPageController;
class DecorationsPageController;
class EffectsPageController;
class InputPageController;
class OutputsPageController;
class PhosphorConfigStore;
class PhosphorIpcBridge;
class PluginsPageController;
class SessionPageController;
class XwaylandPageController;

/**
 * Owns one loaded instance of the `phosphor` control module for a host
 * ApplicationController. Creates the IPC bridge, config store, connection
 * notice, and page controllers for Outputs, Input, Cursor, Binds, Decorations,
 * Effects, Accessibility, XWayland, Session, Plugins, and About.
 */
class PhosphorComposition final : public QObject
{
    Q_OBJECT

public:
    explicit PhosphorComposition(PhosphorControl::ModuleContext& context, QObject* parent = nullptr);
    ~PhosphorComposition() override;

    [[nodiscard]] bool isBound() const;
    void detachFrom(QObject* application);

    [[nodiscard]] static QString outputsPageId();
    [[nodiscard]] static QString inputPageId();
    [[nodiscard]] static QString cursorPageId();
    [[nodiscard]] static QString bindsPageId();
    [[nodiscard]] static QString decorationsPageId();
    [[nodiscard]] static QString effectsPageId();
    [[nodiscard]] static QString accessibilityPageId();
    [[nodiscard]] static QString xwaylandPageId();
    [[nodiscard]] static QString sessionPageId();
    [[nodiscard]] static QString pluginsPageId();
    [[nodiscard]] static QString aboutPageId();

private:
    void refreshConnectionNotice();

    QPointer<PhosphorControl::ApplicationController> m_app;
    QString m_aboutScopedId;
    PhosphorIpcBridge* m_ipc = nullptr;
    PhosphorConfigStore* m_store = nullptr;
    PhosphorControl::Notice* m_connectionNotice = nullptr;
    OutputsPageController* m_outputs = nullptr;
    InputPageController* m_input = nullptr;
    CursorPageController* m_cursor = nullptr;
    BindsPageController* m_binds = nullptr;
    DecorationsPageController* m_decorations = nullptr;
    EffectsPageController* m_effects = nullptr;
    AccessibilityPageController* m_accessibility = nullptr;
    XwaylandPageController* m_xwayland = nullptr;
    SessionPageController* m_session = nullptr;
    PluginsPageController* m_plugins = nullptr;
    AboutPageController* m_about = nullptr;
};

} // namespace Phosphor::ControlModule
