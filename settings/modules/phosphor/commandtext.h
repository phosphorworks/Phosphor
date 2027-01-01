// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>

namespace Phosphor::ControlModule {

/// The program and the options in @p text. An empty option does not count, so the list is empty for a text with no
/// program.
[[nodiscard]] QStringList commandTokens(const QString& text);

/// The text that commandTokens() splits into @p tokens again.
[[nodiscard]] QString commandText(const QStringList& tokens);

} // namespace Phosphor::ControlModule
