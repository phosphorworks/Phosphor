// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the XWayland page (`phosphor:xwayland`), editing the
 * `xwayland` section of config.json (`enabled` and `scaleMode`).
 */
class XwaylandPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY valuesChanged)
    Q_PROPERTY(QString scaleMode READ scaleMode WRITE setScaleMode NOTIFY valuesChanged)
    Q_PROPERTY(bool restartRequired READ restartRequired NOTIFY valuesChanged)

public:
    XwaylandPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] bool enabled() const noexcept;
    void setEnabled(bool enabled);

    [[nodiscard]] QString scaleMode() const;
    void setScaleMode(const QString& mode);

    [[nodiscard]] bool restartRequired() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

private:
    struct XwaylandState
    {
        bool enabled = true;
        QString scaleMode = QStringLiteral("app");

        bool operator==(const XwaylandState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(XwaylandState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeScaleMode(const QString& mode);
    void setStaged(const XwaylandState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    bool m_initialEnabled = true;
    XwaylandState m_saved;
    XwaylandState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
