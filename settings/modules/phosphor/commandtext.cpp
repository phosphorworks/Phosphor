// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "commandtext.h"

#include <QProcess>

#include <algorithm>

namespace Phosphor::ControlModule {

QStringList commandTokens(const QString& text)
{
    QStringList tokens = QProcess::splitCommand(text);
    tokens.removeAll(QString());
    return tokens;
}

QString commandText(const QStringList& tokens)
{
    // The quotes of QProcess::splitCommand(): a backslash is a plain character, three quotes are one quote, and a
    // token with a space has quotes around it.
    QStringList formatted;
    formatted.reserve(tokens.size());
    for (const QString& token : tokens) {
        QString text = token;
        text.replace(QLatin1String("\""), QLatin1String("\"\"\""));
        const bool hasSpace = std::ranges::any_of(token, [](QChar character) {
            return character.isSpace();
        });
        formatted.append(hasSpace ? QLatin1Char('"') + text + QLatin1Char('"') : text);
    }
    return formatted.join(QLatin1Char(' '));
}

} // namespace Phosphor::ControlModule
