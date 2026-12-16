// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "aboutpagecontroller.h"

namespace Phosphor::ControlModule {

AboutPageController::AboutPageController(const QString& id, QObject* parent)
    : PageController(id, parent)
{
}

QString AboutPageController::version() const
{
#ifdef PHOSPHOR_VERSION_STRING
    return QStringLiteral(PHOSPHOR_VERSION_STRING);
#else
    return QStringLiteral("0.1.0");
#endif
}

bool AboutPageController::isDirty() const
{
    return false;
}

void AboutPageController::apply()
{
    Q_EMIT applyResult(true, QString());
}

void AboutPageController::discard()
{
    Q_EMIT discardResult(true, QString());
}

} // namespace Phosphor::ControlModule
