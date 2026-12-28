// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphormodule.h"

#include "phosphorcomposition.h"
#include "phosphorplacementhost.h"

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleContext.h>

#include <QTimer>

#include <utility>

namespace Phosphor::ControlModule {

PhosphorModule::PhosphorModule(QObject* parent)
    : QObject(parent)
{
}

PhosphorModule::~PhosphorModule() = default;

void PhosphorModule::prepare(PhosphorControl::ModulePrepareContext& context)
{
    Q_UNUSED(context);
    if (!m_placementHostInstalled && preparePlacementHost()) {
        m_placementHostInstalled = true;
    }
}

void PhosphorModule::registerInto(PhosphorControl::ModuleContext& context)
{
    dropRefused();
    Entry entry;
    entry.composition = std::make_unique<PhosphorComposition>(context, nullptr);
    if (PhosphorControl::ApplicationController* app = context.application()) {
        const PhosphorComposition* composition = entry.composition.get();
        entry.applicationGone = connect(app, &QObject::destroyed, this, [this, composition](QObject* application) {
            dropApplication(composition, application);
        });
    }
    m_compositions.push_back(std::move(entry));
    QTimer::singleShot(0, this, [this] {
        dropRefused();
    });
}

void PhosphorModule::dropRefused()
{
    for (std::size_t i = m_compositions.size(); i-- > 0;) {
        if (!m_compositions[i].composition->isBound()) {
            disconnect(m_compositions[i].applicationGone);
            m_compositions.erase(m_compositions.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
}

void PhosphorModule::dropApplication(const PhosphorComposition* composition, QObject* application)
{
    for (std::size_t i = 0; i < m_compositions.size(); ++i) {
        if (m_compositions[i].composition.get() == composition) {
            m_compositions[i].composition->detachFrom(application);
            disconnect(m_compositions[i].applicationGone);
            m_compositions.erase(m_compositions.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

} // namespace Phosphor::ControlModule
