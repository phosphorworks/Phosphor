// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QTimer>

namespace Phosphor {

/// Copies the colors of a Phosphor.Design `Theme` to the application palette,
/// at once and after each change of the theme.
///
/// The theme follows the appearance that the shell publishes. The placement
/// engine takes the zone colors that the user did not set, and the color
/// scheme that a rule can match, from the application palette. A compositor
/// has no platform theme that writes that palette, so this object does it.
///
/// The object belongs to the theme. The theme must not read the palette
/// (scheme "system"), because it would then follow itself.
class OverlayPalette final : public QObject
{
    Q_OBJECT

public:
    explicit OverlayPalette(QObject* theme);

private Q_SLOTS:
    void apply();

private:
    /// One change of the scheme changes many roles in one turn.
    QTimer m_apply;
};

} // namespace Phosphor
