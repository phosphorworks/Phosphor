// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "effectspagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinBlurRadiusPx = 0;
constexpr int kMaxBlurRadiusPx = 64;
constexpr int kMinAnimationDurationMs = 0;
constexpr int kMaxAnimationDurationMs = 2000;
} // namespace

bool EffectsPageController::EffectsState::operator==(const EffectsState& other) const noexcept
{
    return animationsEnabled == other.animationsEnabled && blurEnabled == other.blurEnabled
        && blurRadiusPx == other.blurRadiusPx && std::abs(blurStrength - other.blurStrength) < 1e-3
        && std::abs(blurNoise - other.blurNoise) < 1e-3 && std::abs(blurBrightness - other.blurBrightness) < 1e-3
        && std::abs(blurContrast - other.blurContrast) < 1e-3 && std::abs(blurSaturation - other.blurSaturation) < 1e-3
        && analyticShadows == other.analyticShadows && wobblyEnabled == other.wobblyEnabled
        && std::abs(wobblyStiffness - other.wobblyStiffness) < 1e-3 && std::abs(wobblyDrag - other.wobblyDrag) < 1e-3
        && layoutTransitionMs == other.layoutTransitionMs && workspaceSwitchMs == other.workspaceSwitchMs
        && windowAnimMs == other.windowAnimMs;
}

EffectsPageController::EffectsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                             QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    EffectsState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            if (!m_ipc.isNull() && m_ipc->isConnected()) {
                refreshStatus();
            } else {
                ++m_statusGen;
                if (!m_liveStatus.isEmpty()) {
                    m_liveStatus.clear();
                    Q_EMIT liveStatusChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("effects") || target == QLatin1String("config")) {
                        refreshStatus();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshStatus();
        }
    }
}

bool EffectsPageController::animationsEnabled() const noexcept
{
    return m_staged.animationsEnabled;
}

void EffectsPageController::setAnimationsEnabled(bool enabled)
{
    EffectsState next = m_staged;
    next.animationsEnabled = enabled;
    setStaged(next);
}

bool EffectsPageController::blurEnabled() const noexcept
{
    return m_staged.blurEnabled;
}

void EffectsPageController::setBlurEnabled(bool enabled)
{
    EffectsState next = m_staged;
    next.blurEnabled = enabled;
    setStaged(next);
}

int EffectsPageController::blurRadiusPx() const noexcept
{
    return m_staged.blurRadiusPx;
}

void EffectsPageController::setBlurRadiusPx(int radiusPx)
{
    EffectsState next = m_staged;
    next.blurRadiusPx = std::clamp(radiusPx, kMinBlurRadiusPx, kMaxBlurRadiusPx);
    setStaged(next);
}

double EffectsPageController::blurStrength() const noexcept
{
    return m_staged.blurStrength;
}

void EffectsPageController::setBlurStrength(double strength)
{
    EffectsState next = m_staged;
    next.blurStrength = std::isfinite(strength) ? std::clamp(strength, 0.0, 1.0) : 1.0;
    setStaged(next);
}

double EffectsPageController::blurNoise() const noexcept
{
    return m_staged.blurNoise;
}

void EffectsPageController::setBlurNoise(double noise)
{
    EffectsState next = m_staged;
    next.blurNoise = std::isfinite(noise) ? std::clamp(noise, 0.0, 0.25) : 0.0;
    setStaged(next);
}

double EffectsPageController::blurBrightness() const noexcept
{
    return m_staged.blurBrightness;
}

void EffectsPageController::setBlurBrightness(double brightness)
{
    EffectsState next = m_staged;
    next.blurBrightness = std::isfinite(brightness) ? std::clamp(brightness, 0.2, 2.0) : 1.0;
    setStaged(next);
}

double EffectsPageController::blurContrast() const noexcept
{
    return m_staged.blurContrast;
}

void EffectsPageController::setBlurContrast(double contrast)
{
    EffectsState next = m_staged;
    next.blurContrast = std::isfinite(contrast) ? std::clamp(contrast, 0.2, 2.0) : 1.0;
    setStaged(next);
}

double EffectsPageController::blurSaturation() const noexcept
{
    return m_staged.blurSaturation;
}

void EffectsPageController::setBlurSaturation(double saturation)
{
    EffectsState next = m_staged;
    next.blurSaturation = std::isfinite(saturation) ? std::clamp(saturation, 0.0, 2.0) : 1.0;
    setStaged(next);
}

bool EffectsPageController::analyticShadows() const noexcept
{
    return m_staged.analyticShadows;
}

void EffectsPageController::setAnalyticShadows(bool enabled)
{
    EffectsState next = m_staged;
    next.analyticShadows = enabled;
    setStaged(next);
}

bool EffectsPageController::wobblyEnabled() const noexcept
{
    return m_staged.wobblyEnabled;
}

void EffectsPageController::setWobblyEnabled(bool enabled)
{
    EffectsState next = m_staged;
    next.wobblyEnabled = enabled;
    setStaged(next);
}

double EffectsPageController::wobblyStiffness() const noexcept
{
    return m_staged.wobblyStiffness;
}

void EffectsPageController::setWobblyStiffness(double stiffness)
{
    EffectsState next = m_staged;
    next.wobblyStiffness = std::isfinite(stiffness) ? std::clamp(stiffness, 0.02, 0.40) : 0.15;
    setStaged(next);
}

double EffectsPageController::wobblyDrag() const noexcept
{
    return m_staged.wobblyDrag;
}

void EffectsPageController::setWobblyDrag(double drag)
{
    EffectsState next = m_staged;
    next.wobblyDrag = std::isfinite(drag) ? std::clamp(drag, 0.50, 0.98) : 0.80;
    setStaged(next);
}

int EffectsPageController::layoutTransitionMs() const noexcept
{
    return m_staged.layoutTransitionMs;
}

void EffectsPageController::setLayoutTransitionMs(int ms)
{
    EffectsState next = m_staged;
    next.layoutTransitionMs = std::clamp(ms, kMinAnimationDurationMs, kMaxAnimationDurationMs);
    setStaged(next);
}

int EffectsPageController::workspaceSwitchMs() const noexcept
{
    return m_staged.workspaceSwitchMs;
}

void EffectsPageController::setWorkspaceSwitchMs(int ms)
{
    EffectsState next = m_staged;
    next.workspaceSwitchMs = std::clamp(ms, kMinAnimationDurationMs, kMaxAnimationDurationMs);
    setStaged(next);
}

int EffectsPageController::windowAnimMs() const noexcept
{
    return m_staged.windowAnimMs;
}

void EffectsPageController::setWindowAnimMs(int ms)
{
    EffectsState next = m_staged;
    next.windowAnimMs = std::clamp(ms, kMinAnimationDurationMs, kMaxAnimationDurationMs);
    setStaged(next);
}

QVariantMap EffectsPageController::liveStatus() const
{
    return m_liveStatus;
}

int EffectsPageController::minBlurRadiusPx() const noexcept
{
    return kMinBlurRadiusPx;
}

int EffectsPageController::maxBlurRadiusPx() const noexcept
{
    return kMaxBlurRadiusPx;
}

int EffectsPageController::minBlurStrengthPercent() const noexcept
{
    return 0;
}

int EffectsPageController::maxBlurStrengthPercent() const noexcept
{
    return 100;
}

int EffectsPageController::minBlurNoisePercent() const noexcept
{
    return 0;
}

int EffectsPageController::maxBlurNoisePercent() const noexcept
{
    return 25;
}

int EffectsPageController::minBlurBrightnessPercent() const noexcept
{
    return 20;
}

int EffectsPageController::maxBlurBrightnessPercent() const noexcept
{
    return 200;
}

int EffectsPageController::minBlurContrastPercent() const noexcept
{
    return 20;
}

int EffectsPageController::maxBlurContrastPercent() const noexcept
{
    return 200;
}

int EffectsPageController::minBlurSaturationPercent() const noexcept
{
    return 0;
}

int EffectsPageController::maxBlurSaturationPercent() const noexcept
{
    return 200;
}

int EffectsPageController::minWobblyStiffnessPercent() const noexcept
{
    return 2;
}

int EffectsPageController::maxWobblyStiffnessPercent() const noexcept
{
    return 40;
}

int EffectsPageController::minWobblyDragPercent() const noexcept
{
    return 50;
}

int EffectsPageController::maxWobblyDragPercent() const noexcept
{
    return 98;
}

int EffectsPageController::minAnimationDurationMs() const noexcept
{
    return kMinAnimationDurationMs;
}

int EffectsPageController::maxAnimationDurationMs() const noexcept
{
    return kMaxAnimationDurationMs;
}

void EffectsPageController::refreshStatus()
{
    if (m_ipc.isNull() || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_statusGen;
    const QPointer<EffectsPageController> guard(this);
    m_ipc->call(QStringLiteral("effects"), QStringLiteral("status"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || guard->m_ipc.isNull() || !guard->m_ipc->isConnected() || gen != guard->m_statusGen
                        || reply.isError() || !reply.result.isObject()) {
                        return;
                    }
                    const QVariantMap nextMap = reply.result.toObject().toVariantMap();
                    if (guard->m_liveStatus != nextMap) {
                        guard->m_liveStatus = nextMap;
                        Q_EMIT guard->liveStatusChanged();
                    }
                });
}

bool EffectsPageController::isDirty() const
{
    return m_dirty;
}

bool EffectsPageController::supportsReset() const
{
    return true;
}

void EffectsPageController::apply()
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
    if (!m_store->readSectionObject(QStringLiteral("effects"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("animationsEnabled"), m_staged.animationsEnabled);
    obj.insert(QLatin1String("blurEnabled"), m_staged.blurEnabled);
    obj.insert(QLatin1String("blurRadiusPx"), m_staged.blurRadiusPx);
    obj.insert(QLatin1String("blurStrength"), m_staged.blurStrength);
    obj.insert(QLatin1String("blurNoise"), m_staged.blurNoise);
    obj.insert(QLatin1String("blurBrightness"), m_staged.blurBrightness);
    obj.insert(QLatin1String("blurContrast"), m_staged.blurContrast);
    obj.insert(QLatin1String("blurSaturation"), m_staged.blurSaturation);
    obj.insert(QLatin1String("analyticShadows"), m_staged.analyticShadows);
    obj.insert(QLatin1String("wobblyEnabled"), m_staged.wobblyEnabled);
    obj.insert(QLatin1String("wobblyStiffness"), m_staged.wobblyStiffness);
    obj.insert(QLatin1String("wobblyDrag"), m_staged.wobblyDrag);
    obj.insert(QLatin1String("layoutTransitionMs"), m_staged.layoutTransitionMs);
    obj.insert(QLatin1String("workspaceSwitchMs"), m_staged.workspaceSwitchMs);
    obj.insert(QLatin1String("windowAnimMs"), m_staged.windowAnimMs);

    if (!m_store->writeSectionObject(QStringLiteral("effects"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();

    if (!m_ipc.isNull() && m_ipc->isConnected()) {
        m_ipc->call(QStringLiteral("effects"), QStringLiteral("setAnimations"), {m_saved.animationsEnabled}, {});
        m_ipc->call(QStringLiteral("effects"), QStringLiteral("setBlur"),
                    {m_saved.blurEnabled, m_saved.blurRadiusPx, m_saved.blurStrength}, {});
        m_ipc->call(QStringLiteral("effects"), QStringLiteral("setWobbly"), {m_saved.wobblyEnabled}, {});
        m_store->scheduleReload(false);
    }

    Q_EMIT applyResult(true, QString());
}

void EffectsPageController::discard()
{
    EffectsState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void EffectsPageController::resetToDefaults()
{
    setStaged(EffectsState{});
}

bool EffectsPageController::loadFromStore(EffectsState& outState, QString& errorOut) const
{
    outState = EffectsState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("effects"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("animationsEnabled"))) {
        outState.animationsEnabled = obj.value(QLatin1String("animationsEnabled")).toBool(true);
    }
    if (obj.contains(QLatin1String("blurEnabled"))) {
        outState.blurEnabled = obj.value(QLatin1String("blurEnabled")).toBool(true);
    }
    if (obj.contains(QLatin1String("blurRadiusPx"))) {
        outState.blurRadiusPx =
            std::clamp(obj.value(QLatin1String("blurRadiusPx")).toInt(12), kMinBlurRadiusPx, kMaxBlurRadiusPx);
    }
    if (obj.contains(QLatin1String("blurStrength"))) {
        const double v = obj.value(QLatin1String("blurStrength")).toDouble(1.0);
        outState.blurStrength = std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 1.0;
    }
    if (obj.contains(QLatin1String("blurNoise"))) {
        const double v = obj.value(QLatin1String("blurNoise")).toDouble(0.0);
        outState.blurNoise = std::isfinite(v) ? std::clamp(v, 0.0, 0.25) : 0.0;
    }
    if (obj.contains(QLatin1String("blurBrightness"))) {
        const double v = obj.value(QLatin1String("blurBrightness")).toDouble(1.0);
        outState.blurBrightness = std::isfinite(v) ? std::clamp(v, 0.2, 2.0) : 1.0;
    }
    if (obj.contains(QLatin1String("blurContrast"))) {
        const double v = obj.value(QLatin1String("blurContrast")).toDouble(1.0);
        outState.blurContrast = std::isfinite(v) ? std::clamp(v, 0.2, 2.0) : 1.0;
    }
    if (obj.contains(QLatin1String("blurSaturation"))) {
        const double v = obj.value(QLatin1String("blurSaturation")).toDouble(1.0);
        outState.blurSaturation = std::isfinite(v) ? std::clamp(v, 0.0, 2.0) : 1.0;
    }
    if (obj.contains(QLatin1String("analyticShadows"))) {
        outState.analyticShadows = obj.value(QLatin1String("analyticShadows")).toBool(true);
    }
    if (obj.contains(QLatin1String("wobblyEnabled"))) {
        outState.wobblyEnabled = obj.value(QLatin1String("wobblyEnabled")).toBool(false);
    }
    if (obj.contains(QLatin1String("wobblyStiffness"))) {
        const double v = obj.value(QLatin1String("wobblyStiffness")).toDouble(0.15);
        outState.wobblyStiffness = std::isfinite(v) ? std::clamp(v, 0.02, 0.40) : 0.15;
    }
    if (obj.contains(QLatin1String("wobblyDrag"))) {
        const double v = obj.value(QLatin1String("wobblyDrag")).toDouble(0.80);
        outState.wobblyDrag = std::isfinite(v) ? std::clamp(v, 0.50, 0.98) : 0.80;
    }
    if (obj.contains(QLatin1String("layoutTransitionMs"))) {
        outState.layoutTransitionMs = std::clamp(obj.value(QLatin1String("layoutTransitionMs")).toInt(200),
                                                 kMinAnimationDurationMs, kMaxAnimationDurationMs);
    }
    if (obj.contains(QLatin1String("workspaceSwitchMs"))) {
        outState.workspaceSwitchMs = std::clamp(obj.value(QLatin1String("workspaceSwitchMs")).toInt(250),
                                                kMinAnimationDurationMs, kMaxAnimationDurationMs);
    }
    if (obj.contains(QLatin1String("windowAnimMs"))) {
        outState.windowAnimMs = std::clamp(obj.value(QLatin1String("windowAnimMs")).toInt(180), kMinAnimationDurationMs,
                                           kMaxAnimationDurationMs);
    }
    return true;
}

void EffectsPageController::setStaged(const EffectsState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void EffectsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
