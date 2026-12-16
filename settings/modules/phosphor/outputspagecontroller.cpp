// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "outputspagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {
constexpr double kMinSdrNits = 80.0;
constexpr double kMaxSdrNits = 600.0;
constexpr double kDefaultSdrNits = 200.0;
} // namespace

bool OutputsPageController::DisplayState::operator==(const DisplayState& other) const noexcept
{
    return vrrMode == other.vrrMode && allowTearing == other.allowTearing && hdr == other.hdr
        && std::abs(sdrBrightnessNits - other.sdrBrightnessNits) < 1e-3;
}

OutputsPageController::OutputsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                             QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    DisplayState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            Q_EMIT ipcConnectedChanged();
            if (isIpcConnected()) {
                refreshOutputs();
            } else {
                ++m_outputsRefreshGen;
                if (!m_outputs.isEmpty()) {
                    m_outputs.clear();
                    Q_EMIT outputsChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("outputs") || target == QLatin1String("config")) {
                        refreshOutputs();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshOutputs();
        }
    }
}

bool OutputsPageController::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

QVariantList OutputsPageController::outputs() const
{
    return m_outputs;
}

QString OutputsPageController::vrrMode() const
{
    return m_staged.vrrMode;
}

void OutputsPageController::setVrrMode(const QString& mode)
{
    DisplayState next = m_staged;
    next.vrrMode = normalizeVrrMode(mode);
    setStaged(next);
}

bool OutputsPageController::allowTearing() const noexcept
{
    return m_staged.allowTearing;
}

void OutputsPageController::setAllowTearing(bool allow)
{
    DisplayState next = m_staged;
    next.allowTearing = allow;
    setStaged(next);
}

bool OutputsPageController::hdr() const noexcept
{
    return m_staged.hdr;
}

void OutputsPageController::setHdr(bool enabled)
{
    DisplayState next = m_staged;
    next.hdr = enabled;
    setStaged(next);
}

double OutputsPageController::sdrBrightnessNits() const noexcept
{
    return m_staged.sdrBrightnessNits;
}

void OutputsPageController::setSdrBrightnessNits(double nits)
{
    DisplayState next = m_staged;
    next.sdrBrightnessNits = normalizeSdrBrightness(nits);
    setStaged(next);
}

int OutputsPageController::minSdrBrightnessNits() const noexcept
{
    return static_cast<int>(kMinSdrNits);
}

int OutputsPageController::maxSdrBrightnessNits() const noexcept
{
    return static_cast<int>(kMaxSdrNits);
}

bool OutputsPageController::isDirty() const
{
    return m_dirty;
}

bool OutputsPageController::supportsReset() const
{
    return true;
}

void OutputsPageController::refreshOutputs()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_outputsRefreshGen;
    const QPointer<OutputsPageController> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("list"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->isIpcConnected() || gen != guard->m_outputsRefreshGen || reply.isError()
                        || !reply.result.isArray()) {
                        return;
                    }
                    const QVariantList nextList = reply.result.toArray().toVariantList();
                    if (guard->m_outputs != nextList) {
                        guard->m_outputs = nextList;
                        Q_EMIT guard->outputsChanged();
                    }
                });
}

void OutputsPageController::applyOutputMode(const QString& name, int width, int height, int refreshMilliHz)
{
    sendLiveOutputCall(QStringLiteral("setMode"), {name, width, height, refreshMilliHz});
}

void OutputsPageController::applyOutputScale(const QString& name, double scale)
{
    sendLiveOutputCall(QStringLiteral("setScale"), {name, scale});
}

void OutputsPageController::applyOutputTransform(const QString& name, const QString& transform)
{
    sendLiveOutputCall(QStringLiteral("setTransform"), {name, transform});
}

void OutputsPageController::applyOutputPosition(const QString& name, int x, int y)
{
    sendLiveOutputCall(QStringLiteral("setPosition"), {name, x, y});
}

void OutputsPageController::applyOutputEnabled(const QString& name, bool enabled)
{
    sendLiveOutputCall(QStringLiteral("setEnabled"), {name, enabled});
}

void OutputsPageController::applyOutputHdr(const QString& name, bool enabled)
{
    sendLiveOutputCall(QStringLiteral("setHdr"), {name, enabled});
}

void OutputsPageController::applyOutputSdrBrightness(const QString& name, double nits)
{
    sendLiveOutputCall(QStringLiteral("setSdrBrightness"), {name, normalizeSdrBrightness(nits)});
}

void OutputsPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QJsonObject obj;
    QString err;
    if (!m_store->readSectionObject(QStringLiteral("display"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("vrr"), m_staged.vrrMode);
    obj.insert(QLatin1String("allowTearing"), m_staged.allowTearing);
    obj.insert(QLatin1String("hdr"), m_staged.hdr);
    obj.insert(QLatin1String("sdrBrightnessNits"), m_staged.sdrBrightnessNits);

    if (!m_store->writeSectionObject(QStringLiteral("display"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();

    if (isIpcConnected()) {
        const QPointer<OutputsPageController> guard(this);
        m_ipc->call(QStringLiteral("outputs"), QStringLiteral("setVrrMode"), {m_saved.vrrMode},
                    [guard](const PhosphorIpc::IpcReply&) {
                        if (guard) {
                            guard->refreshOutputs();
                        }
                    });
        m_ipc->call(QStringLiteral("outputs"), QStringLiteral("setAllowTearing"), {m_saved.allowTearing}, {});
        m_store->scheduleReload(false);
    }

    Q_EMIT applyResult(true, QString());
}

void OutputsPageController::discard()
{
    DisplayState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void OutputsPageController::resetToDefaults()
{
    setStaged(DisplayState{});
}

bool OutputsPageController::loadFromStore(DisplayState& outState, QString& errorOut) const
{
    outState = DisplayState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("display"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("vrr"))) {
        outState.vrrMode = normalizeVrrMode(obj.value(QLatin1String("vrr")).toString());
    }
    if (obj.contains(QLatin1String("allowTearing"))) {
        outState.allowTearing = obj.value(QLatin1String("allowTearing")).toBool(false);
    }
    if (obj.contains(QLatin1String("hdr"))) {
        outState.hdr = obj.value(QLatin1String("hdr")).toBool(false);
    }
    if (obj.contains(QLatin1String("sdrBrightnessNits"))) {
        outState.sdrBrightnessNits =
            normalizeSdrBrightness(obj.value(QLatin1String("sdrBrightnessNits")).toDouble(kDefaultSdrNits));
    }
    return true;
}

QString OutputsPageController::normalizeVrrMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("on") || lower == QLatin1String("fullscreen") || lower == QLatin1String("off")) {
        return lower;
    }
    return QStringLiteral("off");
}

double OutputsPageController::normalizeSdrBrightness(double nits)
{
    if (!std::isfinite(nits)) {
        return kDefaultSdrNits;
    }
    return std::clamp(nits, kMinSdrNits, kMaxSdrNits);
}

void OutputsPageController::setStaged(const DisplayState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void OutputsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

void OutputsPageController::sendLiveOutputCall(const QString& method, const QJsonArray& args)
{
    if (!isIpcConnected()) {
        Q_EMIT liveActionFinished(false, QCoreApplication::translate("phosphor", "Phosphor is not connected."));
        return;
    }
    const QPointer<OutputsPageController> guard(this);
    m_ipc->call(QStringLiteral("outputs"), method, args, [guard](const PhosphorIpc::IpcReply& reply) {
        if (!guard) {
            return;
        }
        if (reply.isError()) {
            Q_EMIT guard->liveActionFinished(false, reply.errorMessage);
            return;
        }
        const bool ok = reply.result.isBool() ? reply.result.toBool() : true;
        guard->refreshOutputs();
        Q_EMIT guard->liveActionFinished(
            ok, ok ? QString() : QCoreApplication::translate("phosphor", "Compositor rejected the output change."));
    });
}

} // namespace Phosphor::ControlModule
