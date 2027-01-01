// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

#include <core/Handle.h>
#include <core/OutputChange.h>

#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class ConfigIpcTarget;
class PlacementController;

/**
 * @brief IPC target registered under "outputs" (workspace#6 Phase 7).
 *
 * Exposes output inspection and live mode, scale, transform, position,
 * enablement, power, VRR mode, tearing, HDR, and SDR brightness control,
 * changes of several outputs in one step, and the display profiles. It
 * broadcasts outputAdded / outputRemoved / outputChanged /
 * configurationReverted / profileChanged.
 */
class OutputsIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    OutputsIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                     QObject* parent = nullptr);
    ~OutputsIpcTarget() override;

    /// The display profiles are in the configuration. Without it, their functions fail.
    void setConfig(ConfigIpcTarget* config);

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE bool setMode(const QString& output, int width, int height, int refreshMilliHz = 60000);
    Q_INVOKABLE bool setScale(const QString& output, double scale);
    Q_INVOKABLE bool setTransform(const QString& output, const QString& transform);
    Q_INVOKABLE bool setPosition(const QString& output, int x, int y);
    Q_INVOKABLE bool setEnabled(const QString& output, bool enabled);
    Q_INVOKABLE bool setHdr(const QString& output, bool enabled);
    Q_INVOKABLE bool setSdrBrightness(const QString& output, double nits);
    Q_INVOKABLE bool setPrimary(const QString& output);
    Q_INVOKABLE bool setMirror(const QString& output, const QString& sourceOutput);
    Q_INVOKABLE bool setVrr(const QString& output, const QString& mode);
    Q_INVOKABLE bool setDirectScanout(const QString& output, const QString& mode);
    Q_INVOKABLE bool setVfr(const QString& output, const QString& mode);
    Q_INVOKABLE bool setColorManagement(const QString& output, double hdrMinLuminance, double hdrMaxLuminance,
                                        bool nightLight);
    Q_INVOKABLE bool addCustomMode(const QString& output, int width, int height, int refreshMilliHz);
    Q_INVOKABLE bool removeCustomMode(const QString& output, int width, int height, int refreshMilliHz);
    Q_INVOKABLE bool setPower(bool on, const QString& output = {}, bool wake = true);
    Q_INVOKABLE QVariantList layers(const QString& output = {});
    Q_INVOKABLE QVariantMap configure(const QVariantList& changes, bool test = false, bool persist = false,
                                      int revertAfter = 15);
    Q_INVOKABLE bool confirm();
    Q_INVOKABLE QVariantList profiles();
    Q_INVOKABLE QVariantMap applyProfile(const QString& name, int revertAfter = 15);
    Q_INVOKABLE bool saveProfile(const QString& name, bool replace = false);

Q_SIGNALS:
    void outputAdded(const QVariantMap& output);
    void outputChanged(const QVariantMap& output);
    /// The `id` and the `name` that the output had.
    void outputRemoved(const QVariantMap& output);
    void configurationReverted(const QVariantMap& state);
    void profileChanged(const QVariantMap& profile);

private:
    /// The caller chose something for @p id, so no configuration that the hardware refused before may replace it.
    /// Returns true.
    bool keepChoice(OutputId id);
    /// Fails while the hardware takes no configuration.
    [[nodiscard]] bool requireConfigurableOutputs();
    [[nodiscard]] QVariantMap describeOutput(OutputId id) const;
    void emitOutputChanged(OutputId id);
    void broadcastAllOutputsChanged();
    /// The ID of each output that shows a fullscreen window, with true.
    [[nodiscard]] QVariantMap fullscreenOutputs() const;
    static void handleDisplayPolicyChanged(void* userData);
    [[nodiscard]] static bool parseTransform(const QString& transform, std::int32_t& outTransform);

    struct ChangeError
    {
        const char* code = nullptr;
        QString field;
        QString reason;
    };
    /// One entry of the list of configure()
    [[nodiscard]] std::expected<OutputChange, ChangeError> readChange(const QVariant& value) const;
    /// Fails the call because of one change in the argument @p argument. It names the output and the member, so that a
    /// program can mark the wrong value.
    void failChange(QLatin1StringView argument, const char* code, const QString& output, const QString& field,
                    const QString& reason);
    void failChange(QLatin1StringView argument, const OutputChangeProblem& problem);
    [[nodiscard]] bool requireRevertTime(int seconds);
    /// Starts the time to confirm after @p changes applied. 0: there is none.
    void onChangesApplied(const std::vector<OutputChange>& changes, int revertAfter);
    [[nodiscard]] bool requireConfig();
    /// Makes the profile that waits the active one. After an error, it still waits.
    bool confirmProfile();
    /// Ends the wait when the configuration applies to the outputs, or no longer has the profile that waits. The
    /// configuration then applies over the state from before the wait. A change of configure() goes on waiting, and the
    /// outputs get the configuration when the old state is back.
    void leaveUnconfirmedProfile(bool appliesOutputs);
    /// Tells the active profile when it is another one.
    void checkActiveProfile();
    /// Tells that a change is in use and not in the file. Always false.
    bool failNotSaved();
    [[nodiscard]] bool requireCustomModeRange(int width, int height, int refreshMilliHz);
    /// Fails when @p id is the last output that is on.
    [[nodiscard]] bool requireAnotherOutput(OutputId id);

    PhosphorIpc::IpcRouter* m_router = nullptr;
    StateEvent m_fullscreen;
    QTimer m_revertTimer;
    QPointer<ConfigIpcTarget> m_config;
    QString m_activeProfile;
    /// The outputs have the display profile, and nobody confirmed it yet.
    struct UnconfirmedProfile
    {
        QString name;
        std::string monitorSetKey;
    };
    std::optional<UnconfirmedProfile> m_unconfirmedProfile;
    /// The wait for a profile ended while another virtual terminal is active. The outputs go back when Phosphor is
    /// active again, and get the configuration then.
    bool m_isReturnDue = false;
    /// The configuration applied while a change of configure() waits, so the outputs did not get it yet.
    bool m_isConfigDue = false;
};

} // namespace Phosphor
