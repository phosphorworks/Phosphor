// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/ControlModule.h>

#include <QObject>

#include <memory>
#include <vector>

namespace Phosphor::ControlModule {

class PhosphorComposition;

/**
 * The `phosphor` control module plugin loaded by a PhosphorControl ModuleHost
 * from the `control` seam. Exposes Phosphor compositor settings pages for
 * Outputs, Input, Binds, Decorations, Compositor Effects, and About.
 */
class PhosphorModule final : public QObject,
                             public PhosphorControl::IControlModule,
                             public PhosphorControl::IControlModulePrepare
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID PhosphorControlModule_iid FILE "module_metadata.json")
    Q_INTERFACES(PhosphorControl::IControlModule PhosphorControl::IControlModulePrepare)

public:
    explicit PhosphorModule(QObject* parent = nullptr);
    ~PhosphorModule() override;

    void prepare(PhosphorControl::ModulePrepareContext& context) override;
    void registerInto(PhosphorControl::ModuleContext& context) override;

private:
    struct Entry
    {
        std::unique_ptr<PhosphorComposition> composition;
        QMetaObject::Connection applicationGone;
    };

    void dropRefused();
    void dropApplication(const PhosphorComposition* composition, QObject* application);

    bool m_placementHostInstalled = false;
    std::vector<Entry> m_compositions;
};

} // namespace Phosphor::ControlModule
