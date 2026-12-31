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
    Q_PROPERTY(QVariantList displayProfiles READ displayProfiles NOTIFY valuesChanged)
    Q_PROPERTY(
        QString activeDisplayProfile READ activeDisplayProfile WRITE setActiveDisplayProfile NOTIFY valuesChanged)
    Q_PROPERTY(QString vrrMode READ vrrMode WRITE setVrrMode NOTIFY valuesChanged)
    Q_PROPERTY(bool allowTearing READ allowTearing WRITE setAllowTearing NOTIFY valuesChanged)
    Q_PROPERTY(bool hdr READ hdr WRITE setHdr NOTIFY valuesChanged)
    Q_PROPERTY(double sdrBrightnessNits READ sdrBrightnessNits WRITE setSdrBrightnessNits NOTIFY valuesChanged)
    Q_PROPERTY(QString fallbackPlacement READ fallbackPlacement WRITE setFallbackPlacement NOTIFY valuesChanged)
    Q_PROPERTY(double fallbackScale READ fallbackScale WRITE setFallbackScale NOTIFY valuesChanged)
    Q_PROPERTY(QString fallbackVrr READ fallbackVrr WRITE setFallbackVrr NOTIFY valuesChanged)
    Q_PROPERTY(QString fallbackHdr READ fallbackHdr WRITE setFallbackHdr NOTIFY valuesChanged)
    Q_PROPERTY(int minSdrBrightnessNits READ minSdrBrightnessNits CONSTANT)
    Q_PROPERTY(int maxSdrBrightnessNits READ maxSdrBrightnessNits CONSTANT)
    Q_PROPERTY(int minOutputScalePercent READ minOutputScalePercent CONSTANT)
    Q_PROPERTY(int maxOutputScalePercent READ maxOutputScalePercent CONSTANT)
    Q_PROPERTY(int minOutputPos READ minOutputPos CONSTANT)
    Q_PROPERTY(int maxOutputPos READ maxOutputPos CONSTANT)
    Q_PROPERTY(int minCustomModeWidth READ minCustomModeWidth CONSTANT)
    Q_PROPERTY(int maxCustomModeWidth READ maxCustomModeWidth CONSTANT)
    Q_PROPERTY(int minCustomModeHeight READ minCustomModeHeight CONSTANT)
    Q_PROPERTY(int maxCustomModeHeight READ maxCustomModeHeight CONSTANT)
    Q_PROPERTY(int minCustomModeHz READ minCustomModeHz CONSTANT)
    Q_PROPERTY(int maxCustomModeHz READ maxCustomModeHz CONSTANT)

public:
    OutputsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                          QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;
    [[nodiscard]] QVariantList outputs() const;
    [[nodiscard]] QVariantList savedOutputs() const;
    [[nodiscard]] QVariantList displayProfiles() const;

    [[nodiscard]] QString activeDisplayProfile() const;
    void setActiveDisplayProfile(const QString& profileName);

    [[nodiscard]] QString vrrMode() const;
    void setVrrMode(const QString& mode);

    [[nodiscard]] bool allowTearing() const noexcept;
    void setAllowTearing(bool allow);

    [[nodiscard]] bool hdr() const noexcept;
    void setHdr(bool enabled);

    [[nodiscard]] double sdrBrightnessNits() const noexcept;
    void setSdrBrightnessNits(double nits);

    [[nodiscard]] QString fallbackPlacement() const;
    void setFallbackPlacement(const QString& placement);

    [[nodiscard]] double fallbackScale() const noexcept;
    void setFallbackScale(double scale);

    [[nodiscard]] QString fallbackVrr() const;
    void setFallbackVrr(const QString& vrr);

    [[nodiscard]] QString fallbackHdr() const;
    void setFallbackHdr(const QString& hdrMode);

    [[nodiscard]] int minSdrBrightnessNits() const noexcept;
    [[nodiscard]] int maxSdrBrightnessNits() const noexcept;
    [[nodiscard]] int minOutputScalePercent() const noexcept;
    [[nodiscard]] int maxOutputScalePercent() const noexcept;
    [[nodiscard]] int minOutputPos() const noexcept;
    [[nodiscard]] int maxOutputPos() const noexcept;
    [[nodiscard]] int minCustomModeWidth() const noexcept;
    [[nodiscard]] int maxCustomModeWidth() const noexcept;
    [[nodiscard]] int minCustomModeHeight() const noexcept;
    [[nodiscard]] int maxCustomModeHeight() const noexcept;
    [[nodiscard]] int minCustomModeHz() const noexcept;
    [[nodiscard]] int maxCustomModeHz() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

    /// Silently reload saved and staged display state from the config store without emitting discardResult.
    void reloadFromStore();

    Q_INVOKABLE void refreshOutputs();
    Q_INVOKABLE void applyOutputMode(const QString& name, int width, int height, int refreshMilliHz);
    Q_INVOKABLE void applyOutputScale(const QString& name, double scale);
    Q_INVOKABLE void applyOutputTransform(const QString& name, const QString& transform);
    Q_INVOKABLE void applyOutputPosition(const QString& name, int x, int y);
    Q_INVOKABLE void applyOutputEnabled(const QString& name, bool enabled);
    Q_INVOKABLE void applyOutputHdr(const QString& name, bool enabled);
    Q_INVOKABLE void applyOutputSdrBrightness(const QString& name, double nits);
    Q_INVOKABLE void applyOutputPrimary(const QString& name);
    Q_INVOKABLE void applyOutputMirror(const QString& name, const QString& sourceName);
    Q_INVOKABLE void applyOutputVrr(const QString& name, const QString& mode);
    Q_INVOKABLE void applyOutputDirectScanout(const QString& name, const QString& mode);
    Q_INVOKABLE void applyOutputVfr(const QString& name, const QString& mode);
    Q_INVOKABLE void applyOutputColorManagement(const QString& name, double hdrMinLuminance, double hdrMaxLuminance,
                                                bool nightLight);
    Q_INVOKABLE void addOutputCustomMode(const QString& name, int width, int height, int refreshMilliHz);
    Q_INVOKABLE void autoArrangeHorizontal();
    Q_INVOKABLE bool saveOutputConfig(const QString& name);
    Q_INVOKABLE bool upsertSavedOutput(const QVariantMap& entry);
    Q_INVOKABLE bool removeSavedOutput(int index);
    Q_INVOKABLE bool saveDisplayProfile(const QString& name);
    Q_INVOKABLE bool removeDisplayProfile(const QString& name);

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

    struct DisplayProfileEntry
    {
        QString name;
        QList<SavedOutputEntry> outputs;
        QJsonObject rawObject;

        bool operator==(const DisplayProfileEntry& other) const noexcept
        {
            return name == other.name && outputs == other.outputs && rawObject == other.rawObject;
        }
    };

    struct DisplayState
    {
        QString vrrMode = QStringLiteral("off");
        bool allowTearing = false;
        bool hdr = false;
        double sdrBrightnessNits = 200.0;
        QString fallbackPlacement = QStringLiteral("right");
        double fallbackScale = 0.0; ///< 0.0 = automatic (unset)
        QString fallbackVrr = QStringLiteral("inherit");
        QString fallbackHdr = QStringLiteral("inherit");
        /// The file has a placement for new monitors. The default one counts too: it is then a rule of the user.
        bool namesFallbackPlacement = false;
        QList<SavedOutputEntry> savedOutputs;
        QString activeDisplayProfile;
        QList<DisplayProfileEntry> displayProfiles;

        bool operator==(const DisplayState& other) const noexcept;
    };

    [[nodiscard]] bool loadFromStore(DisplayState& outState, QString& errorOut) const;
    void writeState(QJsonObject& root, const DisplayState& state) const;
    /// The entries of @p list that the page shows. The others are wrong.
    [[nodiscard]] static QList<SavedOutputEntry> shownOutputs(const QJsonArray& list);
    [[nodiscard]] static QJsonArray withOutputs(const QJsonArray& before, const QList<SavedOutputEntry>& shown,
                                                const QList<SavedOutputEntry>& edited);
    [[nodiscard]] static QString normalizeVrrMode(const QString& mode);
    [[nodiscard]] static QString normalizeOptionalVrrMode(const QString& mode);
    [[nodiscard]] static QString normalizeOptionalTriState(const QString& mode);
    [[nodiscard]] static QString normalizeFallbackPlacement(const QString& placement);
    [[nodiscard]] static QString normalizeTransform(const QVariant& transform);
    [[nodiscard]] static double normalizeSdrBrightness(double nits);
    [[nodiscard]] static QVariantMap snapshotLiveOutput(const QVariantMap& liveOutput);
    [[nodiscard]] static QVariantMap normalizeSavedOutput(const QVariantMap& raw);
    /// mergeEntryJson() for an entry that the user replaces as a whole. It leaves no wrong setting.
    [[nodiscard]] static QJsonObject replacedEntryJson(const QJsonObject& base, const QVariantMap& normalized);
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
