// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

namespace Phosphor::ControlModule {

class AboutPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString version READ version CONSTANT)

public:
    explicit AboutPageController(const QString& id, QObject* parent = nullptr);

    [[nodiscard]] QString version() const;
    [[nodiscard]] bool isDirty() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
};

} // namespace Phosphor::ControlModule
