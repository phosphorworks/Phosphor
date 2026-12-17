// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QJsonObject>
#include <QList>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Outputs page (`phosphor:outputs`).
 *
 * Exposes live connected outputs via `outputs.list` with direct live actions
 * (`setMode`, `setScale`, `setTransform`, `setPosition`, `setEnabled`,
 * `setHdr`, `setSdrBrightness`), plus staged global display settings (`display`
 * section of config.json: `vrr`, `allowTearing`, `hdr`, `sdrBrightnessNits`)
 * and staged per-output persistence entries (`outputs` array in config.json
 * matched by EDID make/model/serial or connector name).
 */
class OutputsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool ipcConnected READ isIpcConnected NOTIFY ipcConnectedChanged)
    Q_PROPERTY(QVariantList outputs READ outputs NOTIFY outputsChanged)
    Q_PROPERTY(QVariantList savedOutputs READ savedOutputs NOTIFY valuesChanged)
    Q_PROPERTY(QString vrrMode READ vrrMode WRITE setVrrMode NOTIFY valuesChanged)
    Q_PROPERTY(bool allowTearing READ allowTearing WRITE setAllowTearing NOTIFY valuesChanged)
    Q_PROPERTY(bool hdr READ hdr WRITE setHdr NOTIFY valuesChanged)
    Q_PROPERTY(double sdrBrightnessNits READ sdrBrightnessNits WRITE setSdrBrightnessNits NOTIFY valuesChanged)
    Q_PROPERTY(int minSdrBrightnessNits READ minSdrBrightnessNits CONSTANT)
    Q_PROPERTY(int maxSdrBrightnessNits READ maxSdrBrightnessNits CONSTANT)
    Q_PROPERTY(int minOutputScalePercent READ minOutputScalePercent CONSTANT)
    Q_PROPERTY(int maxOutputScalePercent READ maxOutputScalePercent CONSTANT)
    Q_PROPERTY(int minOutputPos READ minOutputPos CONSTANT)
    Q_PROPERTY(int maxOutputPos READ maxOutputPos CONSTANT)

public:
    OutputsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                          QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;
    [[nodiscard]] QVariantList outputs() const;
    [[nodiscard]] QVariantList savedOutputs() const;

    [[nodiscard]] QString vrrMode() const;
    void setVrrMode(const QString& mode);

    [[nodiscard]] bool allowTearing() const noexcept;
    void setAllowTearing(bool allow);

    [[nodiscard]] bool hdr() const noexcept;
    void setHdr(bool enabled);

    [[nodiscard]] double sdrBrightnessNits() const noexcept;
    void setSdrBrightnessNits(double nits);

    [[nodiscard]] int minSdrBrightnessNits() const noexcept;
    [[nodiscard]] int maxSdrBrightnessNits() const noexcept;
    [[nodiscard]] int minOutputScalePercent() const noexcept;
    [[nodiscard]] int maxOutputScalePercent() const noexcept;
    [[nodiscard]] int minOutputPos() const noexcept;
    [[nodiscard]] int maxOutputPos() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

    Q_INVOKABLE void refreshOutputs();
    Q_INVOKABLE void applyOutputMode(const QString& name, int width, int height, int refreshMilliHz);
    Q_INVOKABLE void applyOutputScale(const QString& name, double scale);
    Q_INVOKABLE void applyOutputTransform(const QString& name, const QString& transform);
    Q_INVOKABLE void applyOutputPosition(const QString& name, int x, int y);
    Q_INVOKABLE void applyOutputEnabled(const QString& name, bool enabled);
    Q_INVOKABLE void applyOutputHdr(const QString& name, bool enabled);
    Q_INVOKABLE void applyOutputSdrBrightness(const QString& name, double nits);
    Q_INVOKABLE bool saveOutputConfig(const QString& name);
    Q_INVOKABLE bool upsertSavedOutput(const QVariantMap& entry);
    Q_INVOKABLE bool removeSavedOutput(int index);

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void ipcConnectedChanged();
    void outputsChanged();
    void valuesChanged();
    void liveActionFinished(bool ok, const QString& error);

private:
    struct SavedOutputEntry
    {
        QVariantMap normalized;
        QJsonObject rawObject;

        bool operator==(const SavedOutputEntry& other) const noexcept
        {
            return normalized == other.normalized && rawObject == other.rawObject;
        }
    };

    struct DisplayState
    {
        QString vrrMode = QStringLiteral("off");
        bool allowTearing = false;
        bool hdr = false;
        double sdrBrightnessNits = 200.0;
        QList<SavedOutputEntry> savedOutputs;

        bool operator==(const DisplayState& other) const noexcept;
    };

    [[nodiscard]] bool loadFromStore(DisplayState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeVrrMode(const QString& mode);
    [[nodiscard]] static QString normalizeTransform(const QVariant& transform);
    [[nodiscard]] static double normalizeSdrBrightness(double nits);
    [[nodiscard]] static QVariantMap normalizeSavedOutput(const QVariantMap& raw);
    [[nodiscard]] static QJsonObject mergeEntryJson(const QJsonObject& base, const QVariantMap& normalized);
    [[nodiscard]] static bool matchesSavedOutputKey(const QVariantMap& a, const QVariantMap& b);
    void setStaged(const DisplayState& next);
    void updateDirty();
    void sendLiveOutputCall(const QString& method, const QJsonArray& args);

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    QVariantList m_outputs;
    quint64 m_outputsRefreshGen = 0;
    DisplayState m_saved;
    DisplayState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
