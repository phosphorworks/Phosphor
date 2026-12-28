// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QTimer>

namespace Phosphor {

class Compositor;

/// Gives the colors of a Phosphor.Design `Theme` to the parts that the compositor draws: the title bars, the borders
/// and the overview. It also gives the font of the shell to the title bars and the overlays, and the text size of the
/// shell to the title bars. It does so at once and after each change of the theme, and the theme follows the appearance
/// that the shell publishes. The object belongs to the theme.
class ThemeDecorations final : public QObject
{
    Q_OBJECT

public:
    ThemeDecorations(QObject* theme, Compositor* compositor);

private Q_SLOTS:
    void applyFont();
    void applyTextScale();

private:
    void apply();

    Compositor* m_compositor;
    /// One change of the scheme changes many colors in one turn.
    QTimer m_apply;
};

} // namespace Phosphor
