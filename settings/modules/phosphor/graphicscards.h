// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>
#include <QVariantList>

namespace Phosphor::ControlModule {

/// The graphics cards below @p drmFolder (/sys/class/drm), each with `value` (its device file, as `render.primaryGpu`
/// has it) and `text`. The names come from the first of @p nameFiles (pci.ids) that exists. A card without a name there
/// has the name of its device file.
[[nodiscard]] QVariantList graphicsCards(const QString& drmFolder, const QStringList& nameFiles);

/// The graphics cards of this computer
[[nodiscard]] QVariantList systemGraphicsCards();

} // namespace Phosphor::ControlModule
