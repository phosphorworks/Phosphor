// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <PhosphorControl/ControlModule.h>
#include <PhosphorControl/ModuleContext.h>

#include <QObject>
#include <QString>

namespace {

/// Has the ID of the settings module of Lambent, and one page with no content.
class ShellModule final : public QObject, public PhosphorControl::IControlModule
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID PhosphorControlModule_iid FILE "module_metadata.json")
    Q_INTERFACES(PhosphorControl::IControlModule)

public:
    void registerInto(PhosphorControl::ModuleContext& context) override
    {
        context.omitPage(QStringLiteral("empty"));
    }
};

} // namespace

#include "shellmodule.moc"
