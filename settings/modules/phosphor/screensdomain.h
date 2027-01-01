// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

namespace PhosphorIpc {
struct IpcReply;
}

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * The screens of Phosphor, for the tabs "Size and position" and "Color" of the page Screens.
 *
 * It has the settings for all screens (`display` and `render` of config.json), the entries for single screens
 * (`outputs`, or those of the display profile in use) and the saved arrangements (`displayProfiles`).
 *
 * `screens` shows the connected screens with the changes of the user on top. A change stays here until apply(). When it
 * moves or changes a picture (mode, scale, position and the like), apply() first asks Phosphor to show it. Phosphor
 * goes back to the old state by itself after 15 seconds. Only keepSettings() writes the change into the file, so a
 * screen that shows nothing, a closed window or a lost connection brings the old state back.
 */
class ScreensDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(bool ipcConnected READ isIpcConnected NOTIFY ipcConnectedChanged)
    /// The entries of `outputs.list` with the changes of the user. `ownRefresh` and `ownColor` tell that a screen has
    /// values of its own, and `vrr`, `directScanout`, `vfrIdle`, `hdr` and `sdrBrightnessNits` are what counts for it.
    Q_PROPERTY(QVariantList screens READ screens NOTIFY screensChanged)
    /// The entries of `outputs` for screens that are not connected, each with its `index` for removeSavedScreen()
    Q_PROPERTY(QVariantList savedScreens READ savedScreens NOTIFY savedScreensChanged)
    /// The saved arrangements, each with `name` and `active`
    Q_PROPERTY(QVariantList arrangements READ arrangements NOTIFY arrangementsChanged)
    Q_PROPERTY(QString vrrMode READ vrrMode WRITE setVrrMode NOTIFY valuesChanged)
    Q_PROPERTY(bool allowTearing READ allowTearing WRITE setAllowTearing NOTIFY valuesChanged)
    Q_PROPERTY(bool directScanout READ directScanout WRITE setDirectScanout NOTIFY valuesChanged)
    Q_PROPERTY(bool vfrIdle READ vfrIdle WRITE setVfrIdle NOTIFY valuesChanged)
    Q_PROPERTY(bool hdr READ hdr WRITE setHdr NOTIFY valuesChanged)
    Q_PROPERTY(double sdrBrightnessNits READ sdrBrightnessNits WRITE setSdrBrightnessNits NOTIFY valuesChanged)
    Q_PROPERTY(QString fallbackPlacement READ fallbackPlacement WRITE setFallbackPlacement NOTIFY valuesChanged)
    /// The scale of new screens. 0 is automatic.
    Q_PROPERTY(double fallbackScale READ fallbackScale WRITE setFallbackScale NOTIFY valuesChanged)
    /// The time until Phosphor goes back to the old state. 0 while it waits for no answer.
    Q_PROPERTY(int confirmSeconds READ confirmSeconds NOTIFY confirmSecondsChanged)
    /// The dialog with the question shows. The composition opens the page that has it while it does not.
    Q_PROPERTY(bool questionShown READ isQuestionShown WRITE setQuestionShown NOTIFY questionShownChanged)
    /// Why the last action outside apply() failed
    Q_PROPERTY(QString actionError READ actionError NOTIFY actionErrorChanged)
    Q_PROPERTY(int minSdrBrightnessNits READ minSdrBrightnessNits CONSTANT)
    Q_PROPERTY(int maxSdrBrightnessNits READ maxSdrBrightnessNits CONSTANT)

public:
    ScreensDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc, QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;
    [[nodiscard]] QVariantList screens() const;
    [[nodiscard]] QVariantList savedScreens() const;
    [[nodiscard]] QVariantList arrangements() const;

    [[nodiscard]] QString vrrMode() const;
    void setVrrMode(const QString& mode);

    [[nodiscard]] bool allowTearing() const noexcept;
    void setAllowTearing(bool allow);

    [[nodiscard]] bool directScanout() const noexcept;
    void setDirectScanout(bool enabled);

    [[nodiscard]] bool vfrIdle() const noexcept;
    void setVfrIdle(bool enabled);

    [[nodiscard]] bool hdr() const noexcept;
    void setHdr(bool enabled);

    [[nodiscard]] double sdrBrightnessNits() const noexcept;
    void setSdrBrightnessNits(double nits);

    [[nodiscard]] QString fallbackPlacement() const;
    void setFallbackPlacement(const QString& placement);

    [[nodiscard]] double fallbackScale() const noexcept;
    void setFallbackScale(double scale);

    [[nodiscard]] int confirmSeconds() const noexcept;
    [[nodiscard]] bool isQuestionShown() const noexcept;
    void setQuestionShown(bool shown);
    [[nodiscard]] QString actionError() const;
    [[nodiscard]] int minSdrBrightnessNits() const noexcept;
    [[nodiscard]] int maxSdrBrightnessNits() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

    /// Silently reload saved and staged display state from the config store without emitting discardResult.
    void reloadFromStore();

    /// The entries of `outputs.list`. refreshScreens() reads them from Phosphor.
    void setConnectedScreens(const QVariantList& screens);

    Q_INVOKABLE void refreshScreens();
    Q_INVOKABLE void setPrimaryScreen(const QString& name);
    Q_INVOKABLE void setScreenEnabled(const QString& name, bool enabled);
    Q_INVOKABLE void setScreenMode(const QString& name, int width, int height, int refreshMilliHz);
    /// A scale of 0 is automatic.
    Q_INVOKABLE void setScreenScale(const QString& name, double scale);
    Q_INVOKABLE void setScreenTransform(const QString& name, const QString& transform);
    Q_INVOKABLE void setScreenPosition(const QString& name, int x, int y);
    /// An empty @p source ends the mirroring.
    Q_INVOKABLE void setScreenMirror(const QString& name, const QString& source);
    Q_INVOKABLE void setScreenVrr(const QString& name, const QString& mode);
    Q_INVOKABLE void setScreenDirectScanout(const QString& name, bool enabled);
    Q_INVOKABLE void setScreenVfrIdle(const QString& name, bool enabled);
    Q_INVOKABLE void setScreenHdr(const QString& name, bool enabled);
    Q_INVOKABLE void setScreenSdrBrightness(const QString& name, double nits);
    Q_INVOKABLE void setScreenLuminance(const QString& name, double minimum, double maximum);
    /// The screen has the values for all screens again.
    Q_INVOKABLE void resetScreenRefresh(const QString& name);
    Q_INVOKABLE void resetScreenColor(const QString& name);
    /// Phosphor checks the mode at once. The list of the screen has it then.
    Q_INVOKABLE void addScreenMode(const QString& name, int width, int height, int refreshMilliHz);
    Q_INVOKABLE bool removeSavedScreen(int index);

    Q_INVOKABLE bool saveArrangement(const QString& name);
    Q_INVOKABLE bool renameArrangement(const QString& name, const QString& newName);
    Q_INVOKABLE bool removeArrangement(const QString& name);
    /// Shows a saved arrangement at once, and the user keeps it with keepSettings(). Without a connection, or while the
    /// file does not have the arrangement yet, apply() writes the choice.
    Q_INVOKABLE void useArrangement(const QString& name);

    Q_INVOKABLE void keepSettings();
    Q_INVOKABLE void goBack();
    Q_INVOKABLE void clearActionError();

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void ipcConnectedChanged();
    void screensChanged();
    void savedScreensChanged();
    void arrangementsChanged();
    void valuesChanged();
    void confirmSecondsChanged();
    void questionShownChanged();
    void actionErrorChanged();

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
        bool directScanout = true;
        bool vfrIdle = false;
        bool hdr = false;
        double sdrBrightnessNits = 200.0;
        QString fallbackPlacement = QStringLiteral("right");
        double fallbackScale = 0.0; ///< 0.0 = automatic (unset)
        QVariantMap
            fallbackValues; ///< What else `display.newOutputFallback` has (`vrr`, `hdr`). Only the file sets it.
        /// The file has a placement for new monitors. The default one counts too: it is then a rule of the user.
        bool namesFallbackPlacement = false;
        QList<SavedOutputEntry> savedOutputs;
        QString activeDisplayProfile;
        QList<DisplayProfileEntry> displayProfiles;

        bool operator==(const DisplayState& other) const noexcept;
    };

    /// What apply() or useArrangement() does now
    enum class Step {
        Idle,
        Changing, ///< Phosphor did not answer to the change yet.
        Asking, ///< The user sees the change and did not answer yet.
        Keeping, ///< Phosphor did not answer to outputs.confirm yet.
        GoingBack, ///< The old state comes back.
        Reading, ///< The screens are read again before the file gets the change.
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

    /// The list that Phosphor uses: the one of the display profile in use, or `outputs`
    [[nodiscard]] static QList<SavedOutputEntry>& entriesInUse(DisplayState& state);
    [[nodiscard]] static const QList<SavedOutputEntry>& entriesInUse(const DisplayState& state);
    [[nodiscard]] QVariantMap connectedScreen(const QString& name) const;
    /// The staged entry that Phosphor uses for a connected screen, without the changes of the user
    [[nodiscard]] QVariantMap entryOf(const QVariantMap& live) const;
    /// The value that @p key of an entry has for the screen without the change of the user. It is invalid for a setting
    /// that the screen does not have itself.
    [[nodiscard]] QVariant uneditedValue(const QVariantMap& live, const QVariantMap& entry, const QString& key) const;
    /// @p live with the changes of the user and with the values that count for the screen
    [[nodiscard]] QVariantMap shownScreen(const QVariantMap& live) const;
    /// Stages values of an entry for one screen. An invalid value takes the setting out of the entry.
    void edit(const QString& name, const QVariantMap& values);
    /// Forgets the changes of the picture, which are not for the file.
    void dropArrangementEdits();
    void pruneEdits();
    /// The staged state with the changes of the screens in its entries
    [[nodiscard]] DisplayState stateWithEdits() const;
    /// The changes of the picture for outputs.configure
    [[nodiscard]] QJsonArray arrangementChanges() const;

    void startAsking(const PhosphorIpc::IpcReply& reply);
    void countDown();
    /// Phosphor has the old state again.
    void onWentBack();
    void writeFile();
    /// Ends apply() or useArrangement().
    void finish(bool ok, const QString& error);
    void readArrangementInUse();
    /// Reads the file again when the page has no staged value of its own. The changes of the screens stay.
    void followFile();
    /// Ends useArrangement() after the screens are read again.
    void endArrangement();
    /// Phosphor knows the arrangement as it is here, so it can show it and ask for it.
    [[nodiscard]] bool isUsable(const DisplayProfileEntry& profile) const;
    /// @p entries with what the connected screens show now, and with the other settings of @p arrangement
    [[nodiscard]] QList<SavedOutputEntry> withPictureOf(QList<SavedOutputEntry> entries,
                                                        const QList<SavedOutputEntry>& arrangement) const;
    /// Puts the picture that the user kept into the staged entries, after the file did not get it.
    void stageKeptPicture();

    void setStaged(const DisplayState& next);
    void setConfirmSeconds(int seconds);
    void setActionError(const QString& error);
    /// Emits what changed since the last call.
    void publish();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    QVariantList m_connected;
    quint64 m_refreshGen = 0;
    DisplayState m_saved;
    DisplayState m_staged;
    /// The changes of the user for connected screens, by name: the keys of an entry of `outputs` with their new values
    QMap<QString, QVariantMap> m_edits;
    QVariantList m_shownScreens;
    QVariantList m_shownSavedScreens;
    QVariantList m_shownArrangements;
    bool m_dirty = false;
    Step m_step = Step::Idle;
    /// The running step belongs to useArrangement() with this name, and not to apply().
    QString m_usedArrangement;
    /// apply() came while useArrangement() runs, and starts after it.
    bool m_isApplyDue = false;
    /// The user wants to keep the change that Phosphor shows.
    bool m_isKept = false;
    /// What outputs.confirm answered for an arrangement. It shows after the screens are read again.
    QString m_keepError;
    /// The entries of the screens when apply() began, by name. A value that is another one since then is newer than
    /// what the screen shows.
    QMap<QString, QVariantMap> m_entriesBefore;
    /// Answers of Phosphor to an earlier step do not count.
    quint64 m_stepGen = 0;
    QTimer m_confirmTimer;
    int m_confirmSeconds = 0;
    bool m_questionShown = false;
    QString m_actionError;
};

} // namespace Phosphor::ControlModule
