// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/OverlayPalette.h>

#include <QColor>
#include <QGuiApplication>
#include <QMetaMethod>
#include <QMetaProperty>
#include <QPalette>

#include <array>

namespace Phosphor {

namespace {

struct RoleSource
{
    QPalette::ColorRole role;
    const char* property;
};

constexpr std::array kRoles{
    RoleSource{QPalette::Window, "surface"},      RoleSource{QPalette::WindowText, "text"},
    RoleSource{QPalette::Base, "card"},           RoleSource{QPalette::AlternateBase, "track"},
    RoleSource{QPalette::Text, "text"},           RoleSource{QPalette::Button, "field"},
    RoleSource{QPalette::ButtonText, "text"},     RoleSource{QPalette::Mid, "muted"},
    RoleSource{QPalette::Highlight, "accent"},    RoleSource{QPalette::HighlightedText, "ink"},
    RoleSource{QPalette::Accent, "accent"},       RoleSource{QPalette::PlaceholderText, "muted"},
    RoleSource{QPalette::ToolTipBase, "surface"}, RoleSource{QPalette::ToolTipText, "text"},
};

} // namespace

OverlayPalette::OverlayPalette(QObject* theme)
    : QObject(theme)
{
    m_apply.setSingleShot(true);
    m_apply.setInterval(0);
    connect(&m_apply, &QTimer::timeout, this, &OverlayPalette::apply);

    const QMetaObject* const meta = theme->metaObject();
    const QMetaMethod start = m_apply.metaObject()->method(m_apply.metaObject()->indexOfSlot("start()"));
    for (const RoleSource& source : kRoles) {
        const QMetaProperty property = meta->property(meta->indexOfProperty(source.property));
        if (property.hasNotifySignal()) {
            connect(theme, property.notifySignal(), &m_apply, start, Qt::UniqueConnection);
        }
    }
    apply();
}

void OverlayPalette::apply()
{
    QPalette palette = QGuiApplication::palette();
    for (const RoleSource& source : kRoles) {
        const QColor color = parent()->property(source.property).value<QColor>();
        if (color.isValid()) {
            palette.setColor(source.role, color);
        }
    }
    if (palette != QGuiApplication::palette()) {
        QGuiApplication::setPalette(palette);
    }
}

} // namespace Phosphor
