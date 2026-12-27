// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

#include <core/Handle.h>
#include <core/OutputChange.h>

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <expected>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;
class PlacementController;

/**
 * @brief IPC target registered under "outputs" (workspace#6 Phase 7).
 *
 * Exposes output inspection and live mode, scale, transform, position,
 * enablement, power, VRR mode, tearing, HDR, and SDR brightness control, and
 * changes of several outputs in one step. It broadcasts outputAdded /
 * outputRemoved / outputChanged / configurationReverted.
 */
class OutputsIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    OutputsIpcTarget(Compositor* compositor, PlacementController* placement, PhosphorIpc::IpcRouter* router,
                     QObject* parent = nullptr);
    ~OutputsIpcTarget() override;

    Q_INVOKABLE QVariantList list();
    Q_INVOKABLE bool setMode(const QString& output, int width, int height, int refreshMilliHz = 60000);
    Q_INVOKABLE bool setScale(const QString& output, double scale);
    Q_INVOKABLE bool setTransform(const QString& output, const QString& transform);
    Q_INVOKABLE bool setPosition(const QString& output, int x, int y);
    Q_INVOKABLE bool setEnabled(const QString& output, bool enabled);
    Q_INVOKABLE bool setVrrMode(const QString& mode);
    Q_INVOKABLE bool setAllowTearing(bool allow);
    Q_INVOKABLE bool setHdr(const QString& output, bool enabled);
    Q_INVOKABLE bool setSdrBrightness(const QString& output, double nits);
    Q_INVOKABLE bool setPrimary(const QString& output);
    Q_INVOKABLE bool setMirror(const QString& output, const QString& sourceName);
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

Q_SIGNALS:
    void outputAdded(const QVariantMap& output);
    void outputChanged(const QVariantMap& output);
    /// The `id` and the `name` that the output had.
    void outputRemoved(const QVariantMap& output);
    void configurationReverted(const QVariantMap& state);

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
    /// Tells that a change is in use and not in the file. Always false.
    bool failNotSaved();
    [[nodiscard]] bool requireCustomModeRange(int width, int height, int refreshMilliHz);
    /// Fails when @p id is the last output that is on.
    [[nodiscard]] bool requireAnotherOutput(OutputId id);

    PhosphorIpc::IpcRouter* m_router = nullptr;
    StateEvent m_fullscreen;
    QTimer m_revertTimer;
};

} // namespace Phosphor
