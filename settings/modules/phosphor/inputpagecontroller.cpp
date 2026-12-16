// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "inputpagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QJsonObject>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinRepeatRate = 0;
constexpr int kMaxRepeatRate = 200;
constexpr int kMinRepeatDelayMs = 100;
constexpr int kMaxRepeatDelayMs = 5000;
} // namespace

InputPageController::InputPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    InputState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QString InputPageController::focusPolicy() const
{
    return m_staged.focusPolicy;
}

void InputPageController::setFocusPolicy(const QString& policy)
{
    InputState next = m_staged;
    next.focusPolicy = normalizeFocusPolicy(policy);
    setStaged(next);
}

bool InputPageController::raiseOnClick() const noexcept
{
    return m_staged.raiseOnClick;
}

void InputPageController::setRaiseOnClick(bool enabled)
{
    InputState next = m_staged;
    next.raiseOnClick = enabled;
    setStaged(next);
}

bool InputPageController::raiseOnFocus() const noexcept
{
    return m_staged.raiseOnFocus;
}

void InputPageController::setRaiseOnFocus(bool enabled)
{
    InputState next = m_staged;
    next.raiseOnFocus = enabled;
    setStaged(next);
}

QString InputPageController::xkbLayout() const
{
    return m_staged.xkbLayout;
}

void InputPageController::setXkbLayout(const QString& layout)
{
    InputState next = m_staged;
    next.xkbLayout = layout.trimmed();
    setStaged(next);
}

QString InputPageController::xkbVariant() const
{
    return m_staged.xkbVariant;
}

void InputPageController::setXkbVariant(const QString& variant)
{
    InputState next = m_staged;
    next.xkbVariant = variant.trimmed();
    setStaged(next);
}

QString InputPageController::xkbOptions() const
{
    return m_staged.xkbOptions;
}

void InputPageController::setXkbOptions(const QString& options)
{
    InputState next = m_staged;
    next.xkbOptions = options.trimmed();
    setStaged(next);
}

int InputPageController::repeatRate() const noexcept
{
    return m_staged.repeatRate;
}

void InputPageController::setRepeatRate(int rate)
{
    InputState next = m_staged;
    next.repeatRate = std::clamp(rate, kMinRepeatRate, kMaxRepeatRate);
    setStaged(next);
}

int InputPageController::repeatDelayMs() const noexcept
{
    return m_staged.repeatDelayMs;
}

void InputPageController::setRepeatDelayMs(int delayMs)
{
    InputState next = m_staged;
    next.repeatDelayMs = std::clamp(delayMs, kMinRepeatDelayMs, kMaxRepeatDelayMs);
    setStaged(next);
}

int InputPageController::minRepeatRate() const noexcept
{
    return kMinRepeatRate;
}

int InputPageController::maxRepeatRate() const noexcept
{
    return kMaxRepeatRate;
}

int InputPageController::minRepeatDelayMs() const noexcept
{
    return kMinRepeatDelayMs;
}

int InputPageController::maxRepeatDelayMs() const noexcept
{
    return kMaxRepeatDelayMs;
}

bool InputPageController::isDirty() const
{
    return m_dirty;
}

bool InputPageController::supportsReset() const
{
    return true;
}

void InputPageController::apply()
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
    if (!m_store->readSectionObject(QStringLiteral("input"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("focusPolicy"), m_staged.focusPolicy);
    obj.insert(QLatin1String("raiseOnClick"), m_staged.raiseOnClick);
    obj.insert(QLatin1String("raiseOnFocus"), m_staged.raiseOnFocus);
    obj.insert(QLatin1String("xkbLayout"), m_staged.xkbLayout);
    obj.insert(QLatin1String("xkbVariant"), m_staged.xkbVariant);
    obj.insert(QLatin1String("xkbOptions"), m_staged.xkbOptions);
    obj.insert(QLatin1String("repeatRate"), m_staged.repeatRate);
    obj.insert(QLatin1String("repeatDelayMs"), m_staged.repeatDelayMs);

    if (!m_store->writeSectionObject(QStringLiteral("input"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void InputPageController::discard()
{
    InputState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void InputPageController::resetToDefaults()
{
    setStaged(InputState{});
}

bool InputPageController::loadFromStore(InputState& outState, QString& errorOut) const
{
    outState = InputState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("input"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("focusPolicy"))) {
        outState.focusPolicy = normalizeFocusPolicy(obj.value(QLatin1String("focusPolicy")).toString());
    }
    if (obj.contains(QLatin1String("raiseOnClick"))) {
        outState.raiseOnClick = obj.value(QLatin1String("raiseOnClick")).toBool(true);
    }
    if (obj.contains(QLatin1String("raiseOnFocus"))) {
        outState.raiseOnFocus = obj.value(QLatin1String("raiseOnFocus")).toBool(false);
    }
    if (obj.contains(QLatin1String("xkbLayout"))) {
        outState.xkbLayout = obj.value(QLatin1String("xkbLayout")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("xkbVariant"))) {
        outState.xkbVariant = obj.value(QLatin1String("xkbVariant")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("xkbOptions"))) {
        outState.xkbOptions = obj.value(QLatin1String("xkbOptions")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("repeatRate"))) {
        outState.repeatRate =
            std::clamp(obj.value(QLatin1String("repeatRate")).toInt(25), kMinRepeatRate, kMaxRepeatRate);
    }
    if (obj.contains(QLatin1String("repeatDelayMs"))) {
        outState.repeatDelayMs =
            std::clamp(obj.value(QLatin1String("repeatDelayMs")).toInt(600), kMinRepeatDelayMs, kMaxRepeatDelayMs);
    }
    return true;
}

QString InputPageController::normalizeFocusPolicy(const QString& policy)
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

void InputPageController::setStaged(const InputState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void InputPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
