// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * The file config.json itself, for the tab Configuration of the page Compatibility: whether Phosphor follows it, what
 * is wrong in it, and its import and export.
 */
class ConfigurationDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(bool configWatchReload READ configWatchReload WRITE setConfigWatchReload NOTIFY valuesChanged)
    /// What is wrong in the file. It is empty for a good file, and for a file that does not exist.
    Q_PROPERTY(QString fileMessage READ fileMessage NOTIFY fileChanged)
    Q_PROPERTY(bool hasFile READ hasFile NOTIFY fileChanged)

public:
    explicit ConfigurationDomain(PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] bool configWatchReload() const noexcept;
    void setConfigWatchReload(bool isOn);

    [[nodiscard]] QString fileMessage() const;
    [[nodiscard]] bool hasFile() const noexcept;

    /// Opens the file in the program of the user for it
    Q_INVOKABLE void openFile();
    Q_INVOKABLE bool exportConfigToFile(const QString& destinationPath);
    /// Replaces the file at once. It refuses a file with a wrong value.
    Q_INVOKABLE bool importConfigFromFile(const QString& sourcePath);

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();
    void fileChanged();
    void ioActionFinished(bool ok, const QString& message);

private:
    [[nodiscard]] bool loadFromStore(bool& outIsOn, QString& errorOut) const;
    void setState(bool saved, bool staged);
    void checkFile();

    QPointer<PhosphorConfigStore> m_store;
    bool m_saved = true;
    bool m_staged = true;
    bool m_hasFile = false;
    QString m_fileMessage;
};

} // namespace Phosphor::ControlModule
