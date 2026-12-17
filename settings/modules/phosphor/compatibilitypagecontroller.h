// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the System and compatibility page (`phosphor:compatibility`).
 *
 * Manages GPU selection, direct scanout, explicit sync, idle VFR, live config
 * file-watcher reload, structured config validation via `config.validate`, and
 * config import/export.
 */
class CompatibilityPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString primaryGpu READ primaryGpu WRITE setPrimaryGpu NOTIFY stateChanged)
    Q_PROPERTY(bool directScanout READ directScanout WRITE setDirectScanout NOTIFY stateChanged)
    Q_PROPERTY(bool explicitSync READ explicitSync WRITE setExplicitSync NOTIFY stateChanged)
    Q_PROPERTY(bool vfrIdle READ vfrIdle WRITE setVfrIdle NOTIFY stateChanged)
    Q_PROPERTY(bool configWatchReload READ configWatchReload WRITE setConfigWatchReload NOTIFY stateChanged)
    Q_PROPERTY(QString configPath READ configPath CONSTANT)
    Q_PROPERTY(QVariantList gpuOptions READ gpuOptions NOTIFY gpuOptionsChanged)
    Q_PROPERTY(bool validationValid READ validationValid NOTIFY validationChanged)
    Q_PROPERTY(QString validationSummary READ validationSummary NOTIFY validationChanged)
    Q_PROPERTY(QVariantList validationDiagnostics READ validationDiagnostics NOTIFY validationChanged)

public:
    CompatibilityPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                QObject* parent = nullptr);

    [[nodiscard]] QString primaryGpu() const;
    void setPrimaryGpu(const QString& value);

    [[nodiscard]] bool directScanout() const noexcept;
    void setDirectScanout(bool value);

    [[nodiscard]] bool explicitSync() const noexcept;
    void setExplicitSync(bool value);

    [[nodiscard]] bool vfrIdle() const noexcept;
    void setVfrIdle(bool value);

    [[nodiscard]] bool configWatchReload() const noexcept;
    void setConfigWatchReload(bool value);

    [[nodiscard]] QString configPath() const;
    [[nodiscard]] QVariantList gpuOptions() const;
    [[nodiscard]] bool validationValid() const noexcept;
    [[nodiscard]] QString validationSummary() const;
    [[nodiscard]] QVariantList validationDiagnostics() const;

    Q_INVOKABLE void validateConfig();
    Q_INVOKABLE bool exportConfigToFile(const QString& destinationPath);
    Q_INVOKABLE bool importConfigFromFile(const QString& sourcePath);

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void stateChanged();
    void gpuOptionsChanged();
    void validationChanged();
    void ioActionFinished(bool ok, const QString& message);

private:
    struct State
    {
        QString primaryGpu;
        bool directScanout = true;
        bool explicitSync = true;
        bool vfrIdle = false;
        bool configWatchReload = true;

        bool operator==(const State&) const noexcept = default;
    };

    [[nodiscard]] bool loadFromStore(State& outState, QString& errorOut) const;
    void applyValidationResult(bool valid, const QVariantList& errors, const QVariantList& warnings);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    State m_saved;
    State m_staged;
    bool m_dirty = false;
    bool m_validationValid = true;
    QString m_validationSummary;
    QVariantList m_validationDiagnostics;
    quint64 m_validateGen = 0;
};

} // namespace Phosphor::ControlModule
