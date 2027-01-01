// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QString>
#include <QVariant>
#include <qqmlintegration.h>

namespace Phosphor::ControlModule {

/**
 * QML translation singleton `PhosphorI18n` for the `phosphor` control module.
 * Routes UI strings through QCoreApplication::translate() under the
 * `"phosphor"` context so the module stays independent of the host app context.
 */
class PhosphorQmlI18n final : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(PhosphorI18n)
    QML_SINGLETON

public:
    explicit PhosphorQmlI18n(QObject* parent = nullptr);

    static const char* context();

    Q_INVOKABLE QString i18n(const QString& text, const QVariant& a1 = QVariant(), const QVariant& a2 = QVariant(),
                             const QVariant& a3 = QVariant(), const QVariant& a4 = QVariant(),
                             const QVariant& a5 = QVariant()) const;
    Q_INVOKABLE QString i18nc(const QString& disambiguation, const QString& text, const QVariant& a1 = QVariant(),
                              const QVariant& a2 = QVariant(), const QVariant& a3 = QVariant(),
                              const QVariant& a4 = QVariant(), const QVariant& a5 = QVariant()) const;

    /// A text with `%n`, in the plural form of the language for @p count
    Q_INVOKABLE QString i18np(const QString& text, int count) const;

    static QString substituteArgs(const QString& text, const QVariantList& args);
};

} // namespace Phosphor::ControlModule
