// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "keyboardpagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <QCoreApplication>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinRepeatRate = 0;
constexpr int kMaxRepeatRate = 200;
constexpr int kMinRepeatDelayMs = 100;
constexpr int kMaxRepeatDelayMs = 5000;
/// A keymap of XKB has four groups.
constexpr qsizetype kMaxLayouts = 4;

QStringList trimmedParts(const QString& list)
{
    QStringList parts = list.split(QLatin1Char(','));
    for (QString& part : parts) {
        part = part.trimmed();
    }
    return parts;
}

/// The layouts of `xkbLayout` and `xkbVariant`, which have one part for each layout
QList<KeyboardLayout> layoutsFrom(const QString& layoutText, const QString& variantText)
{
    const QStringList layouts = trimmedParts(layoutText);
    const QStringList variants = trimmedParts(variantText);
    QList<KeyboardLayout> list;
    for (qsizetype i = 0; i < layouts.size(); ++i) {
        if (!layouts.at(i).isEmpty()) {
            list.append({.layout = layouts.at(i), .variant = variants.value(i)});
        }
    }
    return list;
}

QString layoutValue(const KeyboardLayout& layout)
{
    return layout.layout + QLatin1Char(',') + layout.variant;
}

QVariantMap entry(const QString& value, const QString& text)
{
    return {{QStringLiteral("value"), value}, {QStringLiteral("text"), text}};
}
} // namespace

KeyboardPageController::KeyboardPageController(const QString& id, PhosphorConfigStore* store,
                                               const QStringList& folders, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_folders(folders)
{
    QString err;
    KeyboardState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

const KeyboardCatalog& KeyboardPageController::catalog() const
{
    if (!m_catalog) {
        m_catalog = KeyboardCatalog::read(m_folders);
    }
    return *m_catalog;
}

QStringList KeyboardPageController::layouts() const
{
    QStringList texts;
    for (const KeyboardLayout& layout : m_staged.layouts) {
        texts.append(catalog().layoutText(layout));
    }
    return texts;
}

bool KeyboardPageController::canAddLayout() const noexcept
{
    return m_staged.layouts.size() < kMaxLayouts;
}

QVariantList KeyboardPageController::otherLayouts() const
{
    QVariantList list;
    for (const KeyboardCatalog::Layout& layout : catalog().layouts) {
        if (!m_staged.layouts.contains(layout.id)) {
            list.append(entry(layoutValue(layout.id), layout.text));
        }
    }
    return list;
}

bool KeyboardPageController::addLayout(const QString& value)
{
    const auto known = std::ranges::find_if(catalog().layouts, [&value](const KeyboardCatalog::Layout& layout) {
        return layoutValue(layout.id) == value;
    });
    if (known == catalog().layouts.end() || !canAddLayout() || m_staged.layouts.contains(known->id)) {
        return false;
    }
    KeyboardState next = m_staged;
    next.layouts.append(known->id);
    setStaged(next);
    return true;
}

bool KeyboardPageController::removeLayout(int index)
{
    if (index < 0 || index >= m_staged.layouts.size() || m_staged.layouts.size() == 1) {
        return false;
    }
    KeyboardState next = m_staged;
    next.layouts.removeAt(index);
    setStaged(next);
    return true;
}

bool KeyboardPageController::moveLayout(int from, int to)
{
    const qsizetype count = m_staged.layouts.size();
    if (from == to || from < 0 || from >= count || to < 0 || to >= count) {
        return false;
    }
    KeyboardState next = m_staged;
    next.layouts.move(from, to);
    setStaged(next);
    return true;
}

QString KeyboardPageController::layoutToggleShortcut() const
{
    return m_staged.layoutToggleShortcut;
}

void KeyboardPageController::setLayoutToggleShortcut(const QString& shortcut)
{
    KeyboardState next = m_staged;
    next.layoutToggleShortcut = shortcut.trimmed();
    setStaged(next);
}

bool KeyboardPageController::perWindowLayout() const noexcept
{
    return m_staged.perWindowLayout;
}

void KeyboardPageController::setPerWindowLayout(bool enabled)
{
    KeyboardState next = m_staged;
    next.perWindowLayout = enabled;
    setStaged(next);
}

QString KeyboardPageController::keyboardModel() const
{
    return m_staged.model;
}

void KeyboardPageController::setKeyboardModel(const QString& model)
{
    KeyboardState next = m_staged;
    next.model = model.trimmed();
    if (next.model.isEmpty()) {
        next.rules.clear();
    }
    setStaged(next);
}

QVariantList KeyboardPageController::keyboardModels() const
{
    QVariantList list;
    for (const KeyboardCatalog::Item& model : catalog().models) {
        list.append(entry(model.id, model.text));
    }
    return list;
}

QString KeyboardPageController::keyboardModelText() const
{
    return m_staged.model.isEmpty() ? m_staged.rules : catalog().modelText(m_staged.model);
}

bool KeyboardPageController::hasKeyboardModel() const
{
    return !m_staged.model.isEmpty() || !m_staged.rules.isEmpty();
}

QString KeyboardPageController::composeKey() const
{
    return m_staged.composeKey;
}

void KeyboardPageController::setComposeKey(const QString& key)
{
    KeyboardState next = m_staged;
    next.composeKey = key.trimmed();
    setStaged(next);
}

QStringList KeyboardPageController::keyboardOptions() const
{
    return m_staged.options;
}

void KeyboardPageController::setKeyboardOptions(const QStringList& options)
{
    KeyboardState next = m_staged;
    next.options = options;
    setStaged(next);
}

QVariantList KeyboardPageController::otherOptions() const
{
    QVariantList listed;
    QStringList unknown = m_staged.options;
    unknown.removeDuplicates();
    for (const KeyboardCatalog::OptionGroup& group : catalog().optionGroups) {
        for (const KeyboardCatalog::Item& option : group.options) {
            QVariantMap item = entry(option.id, option.text);
            item.insert(QStringLiteral("group"), group.text);
            item.insert(QStringLiteral("single"), !group.isMultiple);
            unknown.removeAll(option.id);
            listed.append(item);
        }
    }
    QVariantList list;
    for (const QString& option : std::as_const(unknown)) {
        list.append(entry(option, option));
    }
    return list + listed;
}

QString KeyboardPageController::optionText(const QString& option) const
{
    return catalog().optionText(option);
}

bool KeyboardPageController::numlockOnStartup() const noexcept
{
    return m_staged.numlockOnStartup;
}

void KeyboardPageController::setNumlockOnStartup(bool enabled)
{
    KeyboardState next = m_staged;
    next.numlockOnStartup = enabled;
    setStaged(next);
}

int KeyboardPageController::repeatRate() const noexcept
{
    return m_staged.repeatRate;
}

void KeyboardPageController::setRepeatRate(int rate)
{
    KeyboardState next = m_staged;
    next.repeatRate = std::clamp(rate, kMinRepeatRate, kMaxRepeatRate);
    setStaged(next);
}

int KeyboardPageController::repeatDelayMs() const noexcept
{
    return m_staged.repeatDelayMs;
}

void KeyboardPageController::setRepeatDelayMs(int delayMs)
{
    KeyboardState next = m_staged;
    next.repeatDelayMs = std::clamp(delayMs, kMinRepeatDelayMs, kMaxRepeatDelayMs);
    setStaged(next);
}

int KeyboardPageController::minRepeatRate() const noexcept
{
    return kMinRepeatRate;
}

int KeyboardPageController::maxRepeatRate() const noexcept
{
    return kMaxRepeatRate;
}

int KeyboardPageController::minRepeatDelayMs() const noexcept
{
    return kMinRepeatDelayMs;
}

int KeyboardPageController::maxRepeatDelayMs() const noexcept
{
    return kMaxRepeatDelayMs;
}

QVariantMap KeyboardPageController::defaults() const
{
    const KeyboardState state;
    return {{QStringLiteral("repeatRate"), state.repeatRate}, {QStringLiteral("repeatDelayMs"), state.repeatDelayMs}};
}

bool KeyboardPageController::isDirty() const
{
    return m_dirty;
}

bool KeyboardPageController::supportsReset() const
{
    return true;
}

void KeyboardPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    const bool hasNewLayouts = m_saved.layouts != m_staged.layouts;
    const auto write = [this, hasNewLayouts](const KeyboardState& state, QJsonObject& input) {
        // The parts of the two texts belong together. New layouts are thus compared with the texts of the file, which
        // can have an empty part that the page does not show.
        if (hasNewLayouts && &state == &m_staged) {
            QStringList layouts;
            QStringList variants;
            for (const KeyboardLayout& layout : state.layouts) {
                layouts.append(layout.layout);
                variants.append(layout.variant);
            }
            const bool hasVariant = std::ranges::any_of(variants, [](const QString& variant) {
                return !variant.isEmpty();
            });
            input.insert(QLatin1StringView("xkbLayout"), layouts.join(QLatin1Char(',')));
            writeOptionalText(input, QLatin1StringView("xkbVariant"),
                              hasVariant ? variants.join(QLatin1Char(',')) : QString());
        }
        writeOptionalText(input, QLatin1StringView("layoutToggleShortcut"), state.layoutToggleShortcut);
        input.insert(QLatin1StringView("perWindowLayout"), state.perWindowLayout);
        writeOptionalText(input, QLatin1StringView("xkbModel"), state.model);
        writeOptionalText(input, QLatin1StringView("xkbRules"), state.rules);
        writeOptionalText(input, QLatin1StringView("composeKey"), state.composeKey);
        writeOptionalText(input, QLatin1StringView("xkbOptions"), state.options.join(QLatin1Char(',')));
        input.insert(QLatin1StringView("numlockOnStartup"), state.numlockOnStartup);
        input.insert(QLatin1StringView("repeatRate"), state.repeatRate);
        input.insert(QLatin1StringView("repeatDelayMs"), state.repeatDelayMs);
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

void KeyboardPageController::discard()
{
    KeyboardState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void KeyboardPageController::resetToDefaults()
{
    setStaged(KeyboardState{});
}

bool KeyboardPageController::loadFromStore(KeyboardState& outState, QString& errorOut) const
{
    outState = KeyboardState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject input;
    if (!m_store->readSectionObject(QStringLiteral("input"), input, errorOut)) {
        return false;
    }
    const auto text = [&input](QLatin1StringView key) {
        return input.value(key).toString().trimmed();
    };
    const QJsonValue layout = input.value(QLatin1StringView("xkbLayout"));
    outState.layouts = layoutsFrom(layout.toString(QStringLiteral("us")), text(QLatin1StringView("xkbVariant")));
    // libxkbcommon takes its default for an empty text.
    if (outState.layouts.isEmpty()) {
        outState.layouts = KeyboardState{}.layouts;
    }
    outState.layoutToggleShortcut = text(QLatin1StringView("layoutToggleShortcut"));
    outState.perWindowLayout = input.value(QLatin1StringView("perWindowLayout")).toBool(outState.perWindowLayout);
    outState.model = text(QLatin1StringView("xkbModel"));
    outState.rules = text(QLatin1StringView("xkbRules"));
    outState.composeKey = text(QLatin1StringView("composeKey"));
    outState.options = trimmedParts(text(QLatin1StringView("xkbOptions")));
    outState.options.removeAll(QString());
    outState.numlockOnStartup = input.value(QLatin1StringView("numlockOnStartup")).toBool(outState.numlockOnStartup);
    outState.repeatRate =
        wholeNumber(input.value(QLatin1StringView("repeatRate")), kMinRepeatRate, kMaxRepeatRate, outState.repeatRate);
    outState.repeatDelayMs = wholeNumber(input.value(QLatin1StringView("repeatDelayMs")), kMinRepeatDelayMs,
                                         kMaxRepeatDelayMs, outState.repeatDelayMs);
    return true;
}

void KeyboardPageController::setStaged(const KeyboardState& next)
{
    const bool changed = m_staged != next;
    m_staged = next;
    updateDirty();
    if (changed) {
        Q_EMIT valuesChanged();
    }
}

void KeyboardPageController::updateDirty()
{
    const bool nextDirty = m_staged != m_saved;
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
