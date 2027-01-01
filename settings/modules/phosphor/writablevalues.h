// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QMetaObject>
#include <QMetaProperty>
#include <QObject>
#include <QString>
#include <QVariantMap>

namespace Phosphor::ControlModule {

/// The values of the properties of class @p meta that a page can set. A new object gives its defaults.
[[nodiscard]] inline QVariantMap writableValues(const QObject& object, const QMetaObject& meta)
{
    QVariantMap values;
    for (int i = meta.propertyOffset(); i < meta.propertyCount(); ++i) {
        const QMetaProperty property = meta.property(i);
        if (property.isWritable()) {
            values.insert(QString::fromLatin1(property.name()), property.read(&object));
        }
    }
    return values;
}

} // namespace Phosphor::ControlModule
