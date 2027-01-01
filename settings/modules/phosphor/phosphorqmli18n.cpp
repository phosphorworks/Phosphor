// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphorqmli18n.h"

#include <QCoreApplication>
#include <QStringList>

namespace Phosphor::ControlModule {

PhosphorQmlI18n::PhosphorQmlI18n(QObject* parent)
    : QObject(parent)
{
}

const char* PhosphorQmlI18n::context()
{
    return "phosphor";
}

QString PhosphorQmlI18n::substituteArgs(const QString& text, const QVariantList& args)
{
    QStringList values;
    for (const QVariant& arg : args) {
        if (!arg.isValid()) {
            break;
        }
        values.append(arg.toString());
    }
    QString out;
    out.reserve(text.size());
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('%') && i + 1 < text.size()) {
            const QChar next = text.at(i + 1);
            if (next >= u'1' && next <= u'5') {
                const int digit = next.unicode() - u'0';
                if (digit <= values.size()) {
                    out += values.at(digit - 1);
                    ++i;
                    continue;
                }
            }
        }
        out += c;
    }
    return out;
}

QString PhosphorQmlI18n::i18n(const QString& text, const QVariant& a1, const QVariant& a2, const QVariant& a3,
                              const QVariant& a4, const QVariant& a5) const
{
    const QString translated = QCoreApplication::translate(context(), text.toUtf8().constData());
    return substituteArgs(translated, {a1, a2, a3, a4, a5});
}

QString PhosphorQmlI18n::i18nc(const QString& disambiguation, const QString& text, const QVariant& a1,
                               const QVariant& a2, const QVariant& a3, const QVariant& a4, const QVariant& a5) const
{
    const QString translated =
        QCoreApplication::translate(context(), text.toUtf8().constData(), disambiguation.toUtf8().constData());
    return substituteArgs(translated, {a1, a2, a3, a4, a5});
}

QString PhosphorQmlI18n::i18np(const QString& text, int count) const
{
    return QCoreApplication::translate(context(), text.toUtf8().constData(), nullptr, count);
}

} // namespace Phosphor::ControlModule
