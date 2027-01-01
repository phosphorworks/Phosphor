// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "focuspagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinFfmDelayMs = 0;
constexpr int kMaxFfmDelayMs = 2000;
constexpr double kMaxFfmScrollAmount = 1000.0;

[[nodiscard]] double scrollAmountOf(double amount)
{
    return std::isfinite(amount) ? std::clamp(amount, 0.0, kMaxFfmScrollAmount) : 0.0;
}
} // namespace

FocusPageController::FocusPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    FocusState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QString FocusPageController::focusPolicy() const
{
    return m_staged.focusPolicy;
}

void FocusPageController::setFocusPolicy(const QString& policy)
{
    FocusState next = m_staged;
    next.focusPolicy = normalizeFocusPolicy(policy);
    setStaged(next);
}

bool FocusPageController::raiseOnClick() const noexcept
{
    return m_staged.raiseOnClick;
}

void FocusPageController::setRaiseOnClick(bool enabled)
{
    FocusState next = m_staged;
    next.raiseOnClick = enabled;
    setStaged(next);
}

bool FocusPageController::raiseOnFocus() const noexcept
{
    return m_staged.raiseOnFocus;
}

void FocusPageController::setRaiseOnFocus(bool enabled)
{
    FocusState next = m_staged;
    next.raiseOnFocus = enabled;
    setStaged(next);
}

bool FocusPageController::warpMouseToFocus() const noexcept
{
    return m_staged.warpMouseToFocus;
}

void FocusPageController::setWarpMouseToFocus(bool enabled)
{
    FocusState next = m_staged;
    next.warpMouseToFocus = enabled;
    setStaged(next);
}

int FocusPageController::focusFollowsMouseDelayMs() const noexcept
{
    return m_staged.focusFollowsMouseDelayMs;
}

void FocusPageController::setFocusFollowsMouseDelayMs(int delayMs)
{
    FocusState next = m_staged;
    next.focusFollowsMouseDelayMs = std::clamp(delayMs, kMinFfmDelayMs, kMaxFfmDelayMs);
    setStaged(next);
}

double FocusPageController::focusFollowsMouseMaxScrollAmount() const noexcept
{
    return m_staged.focusFollowsMouseMaxScrollAmount;
}

void FocusPageController::setFocusFollowsMouseMaxScrollAmount(double amount)
{
    FocusState next = m_staged;
    next.focusFollowsMouseMaxScrollAmount = scrollAmountOf(amount);
    setStaged(next);
}

QString FocusPageController::focusStealingPrevention() const
{
    return m_staged.focusStealingPrevention;
}

void FocusPageController::setFocusStealingPrevention(const QString& level)
{
    FocusState next = m_staged;
    next.focusStealingPrevention = normalizeFocusStealingPrevention(level);
    setStaged(next);
}

int FocusPageController::minFfmDelayMs() const noexcept
{
    return kMinFfmDelayMs;
}

int FocusPageController::maxFfmDelayMs() const noexcept
{
    return kMaxFfmDelayMs;
}

bool FocusPageController::isDirty() const
{
    return m_dirty;
}

bool FocusPageController::supportsReset() const
{
    return true;
}

void FocusPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }
    const auto write = [](const FocusState& state, QJsonObject& input) {
        input.insert(QLatin1StringView("focusPolicy"), state.focusPolicy);
        input.insert(QLatin1StringView("raiseOnClick"), state.raiseOnClick);
        input.insert(QLatin1StringView("raiseOnFocus"), state.raiseOnFocus);
        input.insert(QLatin1StringView("warpMouseToFocus"), state.warpMouseToFocus);
        input.insert(QLatin1StringView("focusFollowsMouseDelayMs"), state.focusFollowsMouseDelayMs);
        input.insert(QLatin1StringView("focusFollowsMouseMaxScrollAmount"), state.focusFollowsMouseMaxScrollAmount);
        input.insert(QLatin1StringView("focusStealingPrevention"), state.focusStealingPrevention);
    };
    QString err;
    if (!m_store->saveSection(QStringLiteral("input"), m_saved, m_staged, write, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    m_saved = m_staged;
    updateDirty();
    Q_EMIT applyResult(true, QString());
}

void FocusPageController::discard()
{
    FocusState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void FocusPageController::resetToDefaults()
{
    setStaged(FocusState{});
}

bool FocusPageController::loadFromStore(FocusState& outState, QString& errorOut) const
{
    outState = FocusState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject input;
    if (!m_store->readSectionObject(QStringLiteral("input"), input, errorOut)) {
        return false;
    }
    const auto flag = [&input](QLatin1StringView key, bool& value) {
        value = input.value(key).toBool(value);
    };
    outState.focusPolicy = normalizeFocusPolicy(input.value(QLatin1StringView("focusPolicy")).toString());
    flag(QLatin1StringView("raiseOnClick"), outState.raiseOnClick);
    flag(QLatin1StringView("raiseOnFocus"), outState.raiseOnFocus);
    flag(QLatin1StringView("warpMouseToFocus"), outState.warpMouseToFocus);
    outState.focusFollowsMouseDelayMs =
        wholeNumber(input.value(QLatin1StringView("focusFollowsMouseDelayMs")), kMinFfmDelayMs, kMaxFfmDelayMs, 0);
    outState.focusFollowsMouseMaxScrollAmount =
        scrollAmountOf(input.value(QLatin1StringView("focusFollowsMouseMaxScrollAmount")).toDouble(0.0));
    outState.focusStealingPrevention =
        normalizeFocusStealingPrevention(input.value(QLatin1StringView("focusStealingPrevention")).toString());
    return true;
}

QString FocusPageController::normalizeFocusPolicy(const QString& policy)
{
    const QString lower = policy.trimmed().toLower();
    if (lower == QLatin1String("follow-mouse") || lower == QLatin1String("follow_mouse")
        || lower == QLatin1String("focus-follows-mouse")) {
        return QStringLiteral("follow-mouse");
    }
    if (lower == QLatin1String("sloppy")) {
        return lower;
    }
    return QStringLiteral("click");
}

QString FocusPageController::normalizeFocusStealingPrevention(const QString& level)
{
    const QString lower = level.trimmed().toLower();
    if (lower == QLatin1String("none") || lower == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    if (lower == QLatin1String("low")) {
        return lower;
    }
    if (lower == QLatin1String("medium") || lower == QLatin1String("normal")) {
        return QStringLiteral("medium");
    }
    if (lower == QLatin1String("high") || lower == QLatin1String("extreme")) {
        return lower;
    }
    return QStringLiteral("low");
}

void FocusPageController::setStaged(const FocusState& next)
{
    const bool changed = m_staged != next;
    m_staged = next;
    updateDirty();
    if (changed) {
        Q_EMIT valuesChanged();
    }
}

void FocusPageController::updateDirty()
{
    const bool nextDirty = m_staged != m_saved;
    if (m_dirty != nextDirty) {
        m_dirty = nextDirty;
        Q_EMIT dirtyChanged();
    }
}

} // namespace Phosphor::ControlModule
