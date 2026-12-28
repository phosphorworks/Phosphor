// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <placement/ThemeDecorations.h>

#include <PhosphorDesign/Fonts.h>

#include <QColor>
#include <QGuiApplication>
#include <QLocale>
#include <QMetaMethod>
#include <QMetaProperty>

#include <array>

namespace Phosphor {

namespace {

struct ColorSource
{
    std::array<float, 4> DecorationPalette::* color;
    const char* property;
};

constexpr std::array kColors{
    ColorSource{&DecorationPalette::card, "card"},       ColorSource{&DecorationPalette::surface, "surface"},
    ColorSource{&DecorationPalette::accent, "accent"},   ColorSource{&DecorationPalette::line, "line"},
    ColorSource{&DecorationPalette::text, "text"},       ColorSource{&DecorationPalette::muted, "muted"},
    ColorSource{&DecorationPalette::hover, "hover"},     ColorSource{&DecorationPalette::danger, "danger"},
    ColorSource{&DecorationPalette::ink, "ink"},         ColorSource{&DecorationPalette::shade, "shade"},
    ColorSource{&DecorationPalette::desktop, "desktop"}, ColorSource{&DecorationPalette::shellSurface, "shellSurface"},
};

} // namespace

ThemeDecorations::ThemeDecorations(QObject* theme, Compositor* compositor)
    : QObject(theme)
    , m_compositor(compositor)
{
    m_apply.setSingleShot(true);
    m_apply.setInterval(0);
    m_apply.callOnTimeout(this, &ThemeDecorations::apply);

    const QMetaObject* const meta = theme->metaObject();
    const QMetaMethod start = m_apply.metaObject()->method(m_apply.metaObject()->indexOfSlot("start()"));
    for (const ColorSource& source : kColors) {
        const QMetaProperty property = meta->property(meta->indexOfProperty(source.property));
        if (property.hasNotifySignal()) {
            connect(theme, property.notifySignal(), &m_apply, start, Qt::UniqueConnection);
        }
    }
    apply();

    const QMetaProperty font = meta->property(meta->indexOfProperty("desktopFont"));
    if (font.hasNotifySignal()) {
        connect(theme, font.notifySignal(), this, metaObject()->method(metaObject()->indexOfSlot("applyFont()")));
        // A font that this program adds or removes can change the answer.
        connect(qGuiApp, &QGuiApplication::fontDatabaseChanged, this, &ThemeDecorations::applyFont);
        applyFont();
    }

    const QMetaProperty textScale = meta->property(meta->indexOfProperty("desktopTextScale"));
    if (textScale.hasNotifySignal()) {
        connect(theme, textScale.notifySignal(), this,
                metaObject()->method(metaObject()->indexOfSlot("applyTextScale()")));
        applyTextScale();
    }
}

void ThemeDecorations::applyFont()
{
    const QString family = parent()->property("desktopFont").toString();
    const bool usable = !family.isEmpty() && PhosphorDesign::isInterfaceFont(family, QLocale());
    m_compositor->setInterfaceFont(usable ? family.toStdString() : std::string());
}

void ThemeDecorations::applyTextScale()
{
    // In percent. It is 0 when no shell tells a text size.
    const int percent = parent()->property("desktopTextScale").toInt();
    m_compositor->setInterfaceTextScale(percent > 0 ? static_cast<float>(percent) / 100.0f : 1.0f);
}

void ThemeDecorations::apply()
{
    DecorationPalette palette;
    for (const ColorSource& source : kColors) {
        const QColor color = parent()->property(source.property).value<QColor>();
        if (color.isValid()) {
            palette.*source.color = {color.redF(), color.greenF(), color.blueF(), color.alphaF()};
        }
    }
    m_compositor->setDecorationPalette(palette);
}

} // namespace Phosphor
