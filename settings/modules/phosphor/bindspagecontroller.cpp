// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bindspagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QVariantMap>
#include <Qt>

namespace Phosphor::ControlModule {

namespace {

bool isModifierToken(const QString& lower)
{
    return lower == QLatin1String("shift") || lower == QLatin1String("ctrl") || lower == QLatin1String("control")
        || lower == QLatin1String("alt") || lower == QLatin1String("mod1") || lower == QLatin1String("super")
        || lower == QLatin1String("meta") || lower == QLatin1String("logo") || lower == QLatin1String("mod4");
}

bool isModifierKeysymToken(const QString& lower)
{
    return lower == QLatin1String("super_l") || lower == QLatin1String("super_r") || lower == QLatin1String("meta_l")
        || lower == QLatin1String("meta_r") || lower == QLatin1String("alt_l") || lower == QLatin1String("alt_r")
        || lower == QLatin1String("control_l") || lower == QLatin1String("control_r")
        || lower == QLatin1String("shift_l") || lower == QLatin1String("shift_r");
}

bool isSwitchTriggerToken(const QString& lower)
{
    return lower == QLatin1String("lid-close") || lower == QLatin1String("lid_close")
        || lower == QLatin1String("lid:on") || lower == QLatin1String("switch:lid-close")
        || lower == QLatin1String("lid-open") || lower == QLatin1String("lid_open") || lower == QLatin1String("lid:off")
        || lower == QLatin1String("switch:lid-open") || lower == QLatin1String("tablet-mode-on")
        || lower == QLatin1String("tablet_mode_on") || lower == QLatin1String("tablet-mode:on")
        || lower == QLatin1String("switch:tablet-mode-on") || lower == QLatin1String("tablet-mode-off")
        || lower == QLatin1String("tablet_mode_off") || lower == QLatin1String("tablet-mode:off")
        || lower == QLatin1String("switch:tablet-mode-off");
}

QStringList nonEmptyCommandTokens(const QString& command)
{
    QStringList result;
    const QStringList split = QProcess::splitCommand(command);
    for (const QString& tok : split) {
        if (!tok.isEmpty()) {
            result.append(tok);
        }
    }
    return result;
}

bool readBoolFlag(const QJsonObject& obj, QLatin1String canonical, QLatin1String alias, bool defaultValue)
{
    if (obj.contains(canonical)) {
        const QJsonValue v = obj.value(canonical);
        if (v.isBool()) {
            return v.toBool();
        }
    }
    if (!alias.isEmpty() && obj.contains(alias)) {
        const QJsonValue v = obj.value(alias);
        if (v.isBool()) {
            return v.toBool();
        }
    }
    return defaultValue;
}

bool parseStrictAsciiUint(const QString& text, int minDigits, int maxDigits, int minValue, int maxValue)
{
    if (text.size() < minDigits || text.size() > maxDigits) {
        return false;
    }
    int val = 0;
    for (const QChar ch : text) {
        const ushort uc = ch.unicode();
        if (uc < '0' || uc > '9') {
            return false;
        }
        val = val * 10 + static_cast<int>(uc - '0');
    }
    return val >= minValue && val <= maxValue;
}

QVariantMap makeActionOption(const QString& text, const QString& value)
{
    QVariantMap m;
    m.insert(QStringLiteral("text"), text);
    m.insert(QStringLiteral("value"), value);
    return m;
}

QString qtKeyToXkbName(int qtKey)
{
    if (qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z) {
        return QString(QChar::fromLatin1(static_cast<char>('A' + (qtKey - Qt::Key_A))));
    }
    if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9) {
        return QString(QChar::fromLatin1(static_cast<char>('0' + (qtKey - Qt::Key_0))));
    }
    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F24) {
        return QStringLiteral("F%1").arg(1 + (qtKey - Qt::Key_F1));
    }
    switch (qtKey) {
    case Qt::Key_Return:
    case Qt::Key_Enter:
        return QStringLiteral("Return");
    case Qt::Key_Escape:
        return QStringLiteral("Escape");
    case Qt::Key_Tab:
    case Qt::Key_Backtab:
        return QStringLiteral("Tab");
    case Qt::Key_Backspace:
        return QStringLiteral("BackSpace");
    case Qt::Key_Space:
        return QStringLiteral("space");
    case Qt::Key_Delete:
        return QStringLiteral("Delete");
    case Qt::Key_Insert:
        return QStringLiteral("Insert");
    case Qt::Key_Home:
        return QStringLiteral("Home");
    case Qt::Key_End:
        return QStringLiteral("End");
    case Qt::Key_PageUp:
        return QStringLiteral("Prior");
    case Qt::Key_PageDown:
        return QStringLiteral("Next");
    case Qt::Key_Left:
        return QStringLiteral("Left");
    case Qt::Key_Right:
        return QStringLiteral("Right");
    case Qt::Key_Up:
        return QStringLiteral("Up");
    case Qt::Key_Down:
        return QStringLiteral("Down");
    case Qt::Key_Print:
        return QStringLiteral("Print");
    case Qt::Key_Pause:
        return QStringLiteral("Pause");
    case Qt::Key_Menu:
        return QStringLiteral("Menu");
    case Qt::Key_Minus:
        return QStringLiteral("minus");
    case Qt::Key_Equal:
        return QStringLiteral("equal");
    case Qt::Key_Plus:
        return QStringLiteral("plus");
    case Qt::Key_BracketLeft:
        return QStringLiteral("bracketleft");
    case Qt::Key_BracketRight:
        return QStringLiteral("bracketright");
    case Qt::Key_Backslash:
        return QStringLiteral("backslash");
    case Qt::Key_Semicolon:
        return QStringLiteral("semicolon");
    case Qt::Key_Apostrophe:
        return QStringLiteral("apostrophe");
    case Qt::Key_Comma:
        return QStringLiteral("comma");
    case Qt::Key_Period:
        return QStringLiteral("period");
    case Qt::Key_Slash:
        return QStringLiteral("slash");
    case Qt::Key_QuoteLeft:
        return QStringLiteral("grave");
    case Qt::Key_Exclam:
        return QStringLiteral("exclam");
    case Qt::Key_At:
        return QStringLiteral("at");
    case Qt::Key_NumberSign:
        return QStringLiteral("numbersign");
    case Qt::Key_Dollar:
        return QStringLiteral("dollar");
    case Qt::Key_Percent:
        return QStringLiteral("percent");
    case Qt::Key_AsciiCircum:
        return QStringLiteral("asciicircum");
    case Qt::Key_Ampersand:
        return QStringLiteral("ampersand");
    case Qt::Key_Asterisk:
        return QStringLiteral("asterisk");
    case Qt::Key_ParenLeft:
        return QStringLiteral("parenleft");
    case Qt::Key_ParenRight:
        return QStringLiteral("parenright");
    case Qt::Key_Underscore:
        return QStringLiteral("underscore");
    case Qt::Key_BraceLeft:
        return QStringLiteral("braceleft");
    case Qt::Key_BraceRight:
        return QStringLiteral("braceright");
    case Qt::Key_Bar:
        return QStringLiteral("bar");
    case Qt::Key_Colon:
        return QStringLiteral("colon");
    case Qt::Key_QuoteDbl:
        return QStringLiteral("quotedbl");
    case Qt::Key_Less:
        return QStringLiteral("less");
    case Qt::Key_Greater:
        return QStringLiteral("greater");
    case Qt::Key_Question:
        return QStringLiteral("question");
    case Qt::Key_AsciiTilde:
        return QStringLiteral("asciitilde");
    case Qt::Key_VolumeUp:
        return QStringLiteral("XF86AudioRaiseVolume");
    case Qt::Key_VolumeDown:
        return QStringLiteral("XF86AudioLowerVolume");
    case Qt::Key_VolumeMute:
        return QStringLiteral("XF86AudioMute");
    case Qt::Key_MediaPlay:
    case Qt::Key_MediaTogglePlayPause:
        return QStringLiteral("XF86AudioPlay");
    case Qt::Key_MediaNext:
        return QStringLiteral("XF86AudioNext");
    case Qt::Key_MediaPrevious:
        return QStringLiteral("XF86AudioPrev");
    case Qt::Key_MonBrightnessUp:
        return QStringLiteral("XF86MonBrightnessUp");
    case Qt::Key_MonBrightnessDown:
        return QStringLiteral("XF86MonBrightnessDown");
    default:
        return QString();
    }
}

} // namespace

BindsPageController::BindsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                         QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    QList<BindEntry> initial;
    QList<QJsonObject> initialDisabled;
    bool initialUseDefaults = true;
    if (loadFromStore(initial, initialDisabled, initialUseDefaults, err)) {
        m_saved = initial;
        m_savedDisabledEntries = initialDisabled;
        m_savedUseDefaultBinds = initialUseDefaults;
    }
    m_staged = m_saved;
    m_stagedDisabledEntries = m_savedDisabledEntries;
    m_stagedUseDefaultBinds = m_savedUseDefaultBinds;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            if (!m_ipc.isNull() && m_ipc->isConnected()) {
                refreshLiveBinds();
                refreshActiveSubmap();
            } else {
                ++m_liveBindsGen;
                ++m_activeSubmapGen;
                if (!m_liveBinds.isEmpty()) {
                    m_liveBinds.clear();
                    Q_EMIT liveBindsChanged();
                }
                if (!m_activeSubmap.isEmpty()) {
                    m_activeSubmap.clear();
                    Q_EMIT activeSubmapChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString& eventName, const QJsonArray& args) {
                    if (target == QLatin1String("binds") && eventName == QLatin1String("submapChanged")) {
                        if (!args.isEmpty() && args.at(0).isString()) {
                            ++m_activeSubmapGen;
                            const QString nextSubmap = args.at(0).toString();
                            if (m_activeSubmap != nextSubmap) {
                                m_activeSubmap = nextSubmap;
                                Q_EMIT activeSubmapChanged();
                            }
                        } else {
                            refreshActiveSubmap();
                        }
                        return;
                    }
                    if (target == QLatin1String("binds") || target == QLatin1String("config")) {
                        refreshLiveBinds();
                        refreshActiveSubmap();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshLiveBinds();
            refreshActiveSubmap();
        }
    }
}

QVariantList BindsPageController::binds() const
{
    return toVariantList(m_staged);
}

bool BindsPageController::useDefaultBinds() const noexcept
{
    return m_stagedUseDefaultBinds;
}

void BindsPageController::setUseDefaultBinds(bool enabled)
{
    if (m_stagedUseDefaultBinds == enabled) {
        return;
    }
    m_stagedUseDefaultBinds = enabled;
    updateDirty();
    Q_EMIT useDefaultBindsChanged();
}

QVariantList BindsPageController::liveBinds() const
{
    return m_liveBinds;
}

QString BindsPageController::activeSubmap() const
{
    return m_activeSubmap;
}

QVariantList BindsPageController::availableActions() const
{
    return actionOptions();
}

QVariantList BindsPageController::actionOptions()
{
    return {
        makeActionOption(QCoreApplication::translate("phosphor", "Close focused window"), QStringLiteral("close")),
        makeActionOption(QCoreApplication::translate("phosphor", "Toggle maximize"), QStringLiteral("maximize")),
        makeActionOption(QCoreApplication::translate("phosphor", "Toggle fullscreen"), QStringLiteral("fullscreen")),
        makeActionOption(QCoreApplication::translate("phosphor", "Minimize window"), QStringLiteral("minimize")),
        makeActionOption(QCoreApplication::translate("phosphor", "Toggle floating"), QStringLiteral("toggle-floating")),
        makeActionOption(QCoreApplication::translate("phosphor", "Next workspace"), QStringLiteral("workspace-next")),
        makeActionOption(QCoreApplication::translate("phosphor", "Previous workspace"),
                         QStringLiteral("workspace-prev")),
        makeActionOption(QCoreApplication::translate("phosphor", "Workspace 1"), QStringLiteral("workspace 1")),
        makeActionOption(QCoreApplication::translate("phosphor", "Workspace 2"), QStringLiteral("workspace 2")),
        makeActionOption(QCoreApplication::translate("phosphor", "Workspace 3"), QStringLiteral("workspace 3")),
        makeActionOption(QCoreApplication::translate("phosphor", "Workspace 4"), QStringLiteral("workspace 4")),
        makeActionOption(QCoreApplication::translate("phosphor", "Move window to workspace 1"),
                         QStringLiteral("move-to-workspace 1")),
        makeActionOption(QCoreApplication::translate("phosphor", "Move window to workspace 2"),
                         QStringLiteral("move-to-workspace 2")),
        makeActionOption(QCoreApplication::translate("phosphor", "Move window to workspace 3"),
                         QStringLiteral("move-to-workspace 3")),
        makeActionOption(QCoreApplication::translate("phosphor", "Move window to workspace 4"),
                         QStringLiteral("move-to-workspace 4")),
        makeActionOption(QCoreApplication::translate("phosphor", "Move window to next workspace"),
                         QStringLiteral("move-to-workspace-next")),
        makeActionOption(QCoreApplication::translate("phosphor", "Move window to previous workspace"),
                         QStringLiteral("move-to-workspace-prev")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus last used window"),
                         QStringLiteral("focus-last")),
        makeActionOption(QCoreApplication::translate("phosphor", "Switch windows"), QStringLiteral("switch-windows")),
        makeActionOption(QCoreApplication::translate("phosphor", "Switch windows backward"),
                         QStringLiteral("switch-windows-prev")),
        makeActionOption(QCoreApplication::translate("phosphor", "Switch windows of the app"),
                         QStringLiteral("switch-app-windows")),
        makeActionOption(QCoreApplication::translate("phosphor", "Switch windows of the app backward"),
                         QStringLiteral("switch-app-windows-prev")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus next window"), QStringLiteral("focus-next")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus previous window"),
                         QStringLiteral("focus-prev")),
        makeActionOption(QCoreApplication::translate("phosphor", "Toggle overview"), QStringLiteral("overview")),
        makeActionOption(QCoreApplication::translate("phosphor", "Cycle workspace layout mode"),
                         QStringLiteral("layout-mode-next")),
        makeActionOption(QCoreApplication::translate("phosphor", "Create window tab group"),
                         QStringLiteral("tab-group-create")),
        makeActionOption(QCoreApplication::translate("phosphor", "Next tab in group"),
                         QStringLiteral("tab-group-next")),
        makeActionOption(QCoreApplication::translate("phosphor", "Previous tab in group"),
                         QStringLiteral("tab-group-prev")),
        makeActionOption(QCoreApplication::translate("phosphor", "Ungroup active window"),
                         QStringLiteral("tab-group-ungroup")),
        makeActionOption(QCoreApplication::translate("phosphor", "Clear active tag view"), QStringLiteral("tag-clear")),
        makeActionOption(QCoreApplication::translate("phosphor", "Toggle live PiP portal"),
                         QStringLiteral("toggle-pip")),
        makeActionOption(QCoreApplication::translate("phosphor", "Toggle capture privacy"),
                         QStringLiteral("toggle-private")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus window left"), QStringLiteral("focus-left")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus window right"), QStringLiteral("focus-right")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus window up"), QStringLiteral("focus-up")),
        makeActionOption(QCoreApplication::translate("phosphor", "Focus window down"), QStringLiteral("focus-down")),
        makeActionOption(QCoreApplication::translate("phosphor", "Zoom in"), QStringLiteral("zoom-in")),
        makeActionOption(QCoreApplication::translate("phosphor", "Zoom out"), QStringLiteral("zoom-out")),
        makeActionOption(QCoreApplication::translate("phosphor", "Reset zoom"), QStringLiteral("zoom-reset")),
        makeActionOption(QCoreApplication::translate("phosphor", "Next keyboard layout"),
                         QStringLiteral("layout-next")),
        makeActionOption(QCoreApplication::translate("phosphor", "Lock session"), QStringLiteral("lock")),
        makeActionOption(QCoreApplication::translate("phosphor", "Reload configuration"),
                         QStringLiteral("reload-config")),
        makeActionOption(QCoreApplication::translate("phosphor", "Reset active submap"),
                         QStringLiteral("submap-reset")),
        makeActionOption(QCoreApplication::translate("phosphor", "Quit compositor"), QStringLiteral("quit")),
    };
}

bool BindsPageController::addBind(const QString& combo, const QString& command)
{
    QVariantMap spec;
    spec.insert(QStringLiteral("combo"), combo);
    spec.insert(QStringLiteral("command"), command);
    return addBindEx(spec);
}

bool BindsPageController::updateBind(int index, const QString& combo, const QString& command)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    const QString trimmedCombo = combo.trimmed();
    const QStringList cmdTokens = nonEmptyCommandTokens(command.trimmed());
    if (!isValidKeyCombo(trimmedCombo) || cmdTokens.isEmpty()) {
        return false;
    }
    QList<BindEntry> next = m_staged;
    next[index].combo = trimmedCombo;
    next[index].action.clear();
    next[index].command = formatCommandTokens(cmdTokens);
    setStaged(next);
    return true;
}

bool BindsPageController::addBindEx(const QVariantMap& spec)
{
    const QString combo = spec.value(QStringLiteral("combo")).toString().trimmed();
    const QString action = spec.value(QStringLiteral("action")).toString().trimmed();
    const QStringList cmdTokens = nonEmptyCommandTokens(spec.value(QStringLiteral("command")).toString().trimmed());
    const QString command = cmdTokens.isEmpty() ? QString() : formatCommandTokens(cmdTokens);
    const QString submap = spec.value(QStringLiteral("submap")).toString().trimmed();

    if (!isValidKeyCombo(combo) || !isValidSubmapName(submap)) {
        return false;
    }
    if (!action.isEmpty() && !isValidCompositorAction(action)) {
        return false;
    }
    if (action.isEmpty() && command.isEmpty()) {
        return false;
    }

    QList<BindEntry> next = m_staged;
    BindEntry entry;
    entry.id = generateUniqueId(next);
    entry.combo = combo;
    entry.action = action;
    entry.command = command;
    entry.submap = submap;
    entry.allowWhenLocked = spec.value(QStringLiteral("allowWhenLocked")).toBool();
    entry.repeat = spec.value(QStringLiteral("repeat")).toBool();
    entry.onRelease = spec.value(QStringLiteral("onRelease")).toBool();
    entry.inhibitBypass = spec.value(QStringLiteral("inhibitBypass")).toBool();
    next.append(entry);
    setStaged(next);
    return true;
}

bool BindsPageController::updateBindEx(int index, const QVariantMap& spec)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    const QString combo = spec.value(QStringLiteral("combo")).toString().trimmed();
    const QString action = spec.value(QStringLiteral("action")).toString().trimmed();
    const QStringList cmdTokens = nonEmptyCommandTokens(spec.value(QStringLiteral("command")).toString().trimmed());
    const QString command = cmdTokens.isEmpty() ? QString() : formatCommandTokens(cmdTokens);
    const QString submap = spec.value(QStringLiteral("submap")).toString().trimmed();

    if (!isValidKeyCombo(combo) || !isValidSubmapName(submap)) {
        return false;
    }
    if (!action.isEmpty() && !isValidCompositorAction(action)) {
        return false;
    }
    if (action.isEmpty() && command.isEmpty()) {
        return false;
    }

    QList<BindEntry> next = m_staged;
    next[index].combo = combo;
    next[index].action = action;
    next[index].command = command;
    next[index].submap = submap;
    next[index].allowWhenLocked = spec.value(QStringLiteral("allowWhenLocked")).toBool();
    next[index].repeat = spec.value(QStringLiteral("repeat")).toBool();
    next[index].onRelease = spec.value(QStringLiteral("onRelease")).toBool();
    next[index].inhibitBypass = spec.value(QStringLiteral("inhibitBypass")).toBool();
    setStaged(next);
    return true;
}

bool BindsPageController::removeBind(int index)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    QList<BindEntry> next = m_staged;
    next.removeAt(index);
    setStaged(next);
    return true;
}

void BindsPageController::refreshLiveBinds()
{
    if (m_ipc.isNull() || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_liveBindsGen;
    const QPointer<BindsPageController> guard(this);
    m_ipc->call(QStringLiteral("binds"), QStringLiteral("list"), {}, [guard, gen](const PhosphorIpc::IpcReply& reply) {
        if (!guard || guard->m_ipc.isNull() || !guard->m_ipc->isConnected() || gen != guard->m_liveBindsGen
            || reply.isError() || !reply.result.isArray()) {
            return;
        }
        const QVariantList nextList = reply.result.toArray().toVariantList();
        if (guard->m_liveBinds != nextList) {
            guard->m_liveBinds = nextList;
            Q_EMIT guard->liveBindsChanged();
        }
    });
}

void BindsPageController::refreshActiveSubmap()
{
    if (m_ipc.isNull() || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_activeSubmapGen;
    const QPointer<BindsPageController> guard(this);
    m_ipc->call(QStringLiteral("binds"), QStringLiteral("submap"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || guard->m_ipc.isNull() || !guard->m_ipc->isConnected()
                        || gen != guard->m_activeSubmapGen || reply.isError() || !reply.result.isString()) {
                        return;
                    }
                    const QString nextSubmap = reply.result.toString();
                    if (guard->m_activeSubmap != nextSubmap) {
                        guard->m_activeSubmap = nextSubmap;
                        Q_EMIT guard->activeSubmapChanged();
                    }
                });
}

void BindsPageController::resetActiveSubmap()
{
    if (m_ipc.isNull() || !m_ipc->isConnected()) {
        return;
    }
    const QPointer<BindsPageController> guard(this);
    m_ipc->call(QStringLiteral("binds"), QStringLiteral("setSubmap"), QJsonArray{QString()},
                [guard](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || reply.isError()) {
                        return;
                    }
                    guard->refreshActiveSubmap();
                });
}

QString BindsPageController::formatRecordedKey(int qtKey, int qtModifiers) const
{
    switch (qtKey) {
    case 0:
    case Qt::Key_unknown:
    case Qt::Key_Shift:
    case Qt::Key_Control:
    case Qt::Key_Alt:
    case Qt::Key_AltGr:
    case Qt::Key_Meta:
    case Qt::Key_Super_L:
    case Qt::Key_Super_R:
    case Qt::Key_Hyper_L:
    case Qt::Key_Hyper_R:
    case Qt::Key_CapsLock:
    case Qt::Key_NumLock:
    case Qt::Key_ScrollLock:
        return QString();
    default:
        break;
    }
    const QString keyName = qtKeyToXkbName(qtKey);
    if (keyName.isEmpty()) {
        return QString();
    }
    QStringList parts;
    if ((qtModifiers & Qt::MetaModifier) != 0) {
        parts.append(QStringLiteral("Super"));
    }
    if ((qtModifiers & Qt::ControlModifier) != 0) {
        parts.append(QStringLiteral("Ctrl"));
    }
    if ((qtModifiers & Qt::AltModifier) != 0) {
        parts.append(QStringLiteral("Alt"));
    }
    if ((qtModifiers & Qt::ShiftModifier) != 0) {
        parts.append(QStringLiteral("Shift"));
    }
    parts.append(keyName);
    return parts.join(QLatin1Char('+'));
}

bool BindsPageController::isDirty() const
{
    return m_dirty;
}

bool BindsPageController::supportsReset() const
{
    return true;
}

void BindsPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QJsonArray arr;
    // Emit disabled tombstones before staged binds so tombstones only strip built-in defaults
    // and never erase a newly staged bind on the same combo.
    for (const QJsonObject& disabledObj : m_stagedDisabledEntries) {
        arr.append(disabledObj);
    }
    QList<QJsonObject> serializedObjects;
    serializedObjects.reserve(m_staged.size());
    for (int i = 0; i < m_staged.size(); ++i) {
        const BindEntry& entry = m_staged.at(i);
        QJsonObject obj = entry.rawObject;
        obj.insert(QLatin1String("id"), entry.id.isEmpty() ? QStringLiteral("config-bind-%1").arg(i) : entry.id);
        obj.insert(QLatin1String("combo"), entry.combo);

        if (!entry.action.isEmpty()) {
            obj.insert(QLatin1String("action"), entry.action);
        } else {
            obj.remove(QLatin1String("action"));
        }

        const QStringList argv = nonEmptyCommandTokens(entry.command);
        if (!argv.isEmpty()) {
            QJsonArray cmdArr;
            for (const QString& tok : argv) {
                cmdArr.append(tok);
            }
            obj.insert(QLatin1String("command"), cmdArr);
        } else {
            obj.remove(QLatin1String("command"));
        }

        if (!entry.submap.isEmpty()) {
            obj.insert(QLatin1String("submap"), entry.submap);
        } else {
            obj.remove(QLatin1String("submap"));
        }

        obj.remove(QLatin1String("allow_when_locked"));
        if (entry.allowWhenLocked) {
            obj.insert(QLatin1String("allowWhenLocked"), true);
        } else {
            obj.remove(QLatin1String("allowWhenLocked"));
        }

        if (entry.repeat) {
            obj.insert(QLatin1String("repeat"), true);
        } else {
            obj.remove(QLatin1String("repeat"));
        }

        obj.remove(QLatin1String("on_release"));
        if (entry.onRelease) {
            obj.insert(QLatin1String("onRelease"), true);
        } else {
            obj.remove(QLatin1String("onRelease"));
        }

        obj.remove(QLatin1String("inhibit_bypass"));
        if (entry.inhibitBypass) {
            obj.insert(QLatin1String("inhibitBypass"), true);
        } else {
            obj.remove(QLatin1String("inhibitBypass"));
        }

        serializedObjects.append(obj);
        arr.append(obj);
    }

    const bool useDefaults = m_stagedUseDefaultBinds;
    const bool emptyArr = arr.isEmpty();
    QString err;
    const bool ok = m_store->mutateRoot(
        [&arr, useDefaults, emptyArr](QJsonObject& root) {
            if (emptyArr && useDefaults) {
                root.remove(QLatin1String("binds"));
                root.remove(QLatin1String("useDefaultBinds"));
            } else if (useDefaults) {
                root.insert(QLatin1String("useDefaultBinds"), true);
                root.insert(QLatin1String("binds"), arr);
            } else {
                root.insert(QLatin1String("binds"), arr);
                root.insert(QLatin1String("useDefaultBinds"), false);
            }
        },
        QStringLiteral("binds"), err);
    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    for (int i = 0; i < m_staged.size(); ++i) {
        m_staged[i].rawObject = serializedObjects.at(i);
    }
    m_saved = m_staged;
    m_savedDisabledEntries = m_stagedDisabledEntries;
    m_savedUseDefaultBinds = m_stagedUseDefaultBinds;
    updateDirty();
    m_store->scheduleReload(true);
    Q_EMIT applyResult(true, QString());
}

void BindsPageController::discard()
{
    QList<BindEntry> reloaded;
    QList<QJsonObject> reloadedDisabled;
    bool reloadedUseDefaults = true;
    QString err;
    if (!loadFromStore(reloaded, reloadedDisabled, reloadedUseDefaults, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool visibleChanged = !(m_staged == reloaded);
    const bool useDefaultsChanged = (m_stagedUseDefaultBinds != reloadedUseDefaults);
    m_saved = reloaded;
    m_savedDisabledEntries = reloadedDisabled;
    m_savedUseDefaultBinds = reloadedUseDefaults;
    m_staged = m_saved;
    m_stagedDisabledEntries = m_savedDisabledEntries;
    m_stagedUseDefaultBinds = m_savedUseDefaultBinds;
    updateDirty();
    if (visibleChanged) {
        Q_EMIT bindsChanged();
    }
    if (useDefaultsChanged) {
        Q_EMIT useDefaultBindsChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void BindsPageController::resetToDefaults()
{
    const bool bindsChangedFlag = !m_staged.isEmpty();
    const bool useDefaultsChangedFlag = !m_stagedUseDefaultBinds;
    m_staged.clear();
    m_stagedDisabledEntries.clear();
    m_stagedUseDefaultBinds = true;
    updateDirty();
    if (bindsChangedFlag) {
        Q_EMIT bindsChanged();
    }
    if (useDefaultsChangedFlag) {
        Q_EMIT useDefaultBindsChanged();
    }
}

bool BindsPageController::loadFromStore(QList<BindEntry>& outEntries, QList<QJsonObject>& outDisabledEntries,
                                        bool& outUseDefaultBinds, QString& errorOut) const
{
    outEntries.clear();
    outDisabledEntries.clear();
    outUseDefaultBinds = true;
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const bool hasBindsArray = root.value(QLatin1String("binds")).isArray();
    const bool explicitUseDefaults =
        root.contains(QLatin1String("useDefaultBinds")) && root.value(QLatin1String("useDefaultBinds")).isBool();
    outUseDefaultBinds = explicitUseDefaults ? root.value(QLatin1String("useDefaultBinds")).toBool() : !hasBindsArray;
    const QJsonArray arr = hasBindsArray ? root.value(QLatin1String("binds")).toArray() : QJsonArray{};
    for (int i = 0; i < arr.size(); ++i) {
        if (!arr.at(i).isObject()) {
            continue;
        }
        const QJsonObject obj = arr.at(i).toObject();
        if (obj.value(QLatin1String("disabled")).toBool(false)) {
            const QString rawId = obj.value(QLatin1String("id")).toString().trimmed();
            const QString combo = obj.value(QLatin1String("combo")).toString().trimmed();
            const bool comboOk = combo.isEmpty() ? !rawId.isEmpty() : isValidKeyCombo(combo);
            bool submapOk = true;
            if (obj.contains(QLatin1String("submap"))) {
                const QJsonValue smVal = obj.value(QLatin1String("submap"));
                submapOk = smVal.isString() && isValidSubmapName(smVal.toString().trimmed());
            }
            if (comboOk && submapOk) {
                outDisabledEntries.append(obj);
            }
            continue;
        }
        const QString combo = obj.value(QLatin1String("combo")).toString().trimmed();
        if (!isValidKeyCombo(combo)) {
            continue;
        }
        QString submap;
        if (obj.contains(QLatin1String("submap"))) {
            const QJsonValue smVal = obj.value(QLatin1String("submap"));
            if (!smVal.isString()) {
                continue;
            }
            const QString sm = smVal.toString().trimmed();
            if (!isValidSubmapName(sm)) {
                continue;
            }
            submap = sm;
        }
        QString action;
        if (obj.value(QLatin1String("action")).isString()) {
            const QString candidate = obj.value(QLatin1String("action")).toString().trimmed();
            if (isValidCompositorAction(candidate)) {
                action = candidate;
            }
        }
        QString command;
        const QJsonValue cmdVal = obj.value(QLatin1String("command"));
        if (cmdVal.isArray()) {
            QStringList parts;
            for (const QJsonValue& tok : cmdVal.toArray()) {
                const QString s = tok.toString();
                if (!s.isEmpty()) {
                    parts.append(s);
                }
            }
            command = formatCommandTokens(parts);
        } else if (cmdVal.isString()) {
            const QStringList parts = nonEmptyCommandTokens(cmdVal.toString().trimmed());
            if (!parts.isEmpty()) {
                command = formatCommandTokens(parts);
            }
        }
        if (action.isEmpty() && command.isEmpty()) {
            continue;
        }
        BindEntry entry;
        entry.id = obj.value(QLatin1String("id")).toString().trimmed();
        if (entry.id.isEmpty()) {
            entry.id = QStringLiteral("config-bind-%1").arg(outEntries.size());
        }
        entry.combo = combo;
        entry.action = action;
        entry.command = command;
        entry.submap = submap;
        entry.allowWhenLocked =
            readBoolFlag(obj, QLatin1String("allowWhenLocked"), QLatin1String("allow_when_locked"), false);
        entry.repeat = readBoolFlag(obj, QLatin1String("repeat"), QLatin1String(""), false);
        entry.onRelease = readBoolFlag(obj, QLatin1String("onRelease"), QLatin1String("on_release"), false);
        entry.inhibitBypass = readBoolFlag(obj, QLatin1String("inhibitBypass"), QLatin1String("inhibit_bypass"), false);
        entry.rawObject = obj;
        outEntries.append(entry);
    }
    return true;
}

QVariantList BindsPageController::toVariantList(const QList<BindEntry>& entries) const
{
    QVariantList out;
    out.reserve(entries.size());
    for (const BindEntry& e : entries) {
        QVariantMap map;
        map.insert(QStringLiteral("id"), e.id);
        map.insert(QStringLiteral("combo"), e.combo);
        map.insert(QStringLiteral("action"), e.action);
        map.insert(QStringLiteral("command"), e.command);
        map.insert(QStringLiteral("submap"), e.submap);
        map.insert(QStringLiteral("allowWhenLocked"), e.allowWhenLocked);
        map.insert(QStringLiteral("repeat"), e.repeat);
        map.insert(QStringLiteral("onRelease"), e.onRelease);
        map.insert(QStringLiteral("inhibitBypass"), e.inhibitBypass);
        out.append(map);
    }
    return out;
}

QString BindsPageController::generateUniqueId(const QList<BindEntry>& entries)
{
    QSet<QString> used;
    used.reserve(entries.size());
    for (const BindEntry& entry : entries) {
        used.insert(entry.id);
    }
    for (int n = 1;; ++n) {
        const QString candidate = QStringLiteral("bind-%1").arg(n);
        if (!used.contains(candidate)) {
            return candidate;
        }
    }
}

bool BindsPageController::isValidKeyCombo(const QString& combo)
{
    const QString trimmed = combo.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    if (isSwitchTriggerToken(trimmed.toLower())) {
        return true;
    }
    const QStringList rawParts = trimmed.split(QLatin1Char('+'));
    if (rawParts.isEmpty()) {
        return false;
    }
    for (qsizetype i = 0; i < rawParts.size(); ++i) {
        const QString part = rawParts.at(i).trimmed();
        if (part.isEmpty()) {
            return false;
        }
        const QString lower = part.toLower();
        if (i + 1 < rawParts.size()) {
            if (!isModifierToken(lower)) {
                return false;
            }
        } else {
            if (((isModifierToken(lower) || isModifierKeysymToken(lower)) && rawParts.size() > 1)
                || isSwitchTriggerToken(lower)) {
                return false;
            }
            if (lower.startsWith(QLatin1String("mouse:"))) {
                return parseStrictAsciiUint(lower.mid(6), 1, 4, 272, 287);
            }
            if (part.size() >= 64) {
                return false;
            }
            for (const QChar ch : part) {
                if (ch.isSpace() || !ch.isPrint()) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool BindsPageController::isValidCompositorAction(const QString& action)
{
    const QString s = action.trimmed();
    if (s.isEmpty() || s.size() > 128) {
        return false;
    }
    const qsizetype sp = s.indexOf(QLatin1Char(' '));
    const QString rawVerb = (sp < 0 ? s : s.left(sp));
    const QString verb = rawVerb.toLower();
    const QString arg = (sp < 0 ? QString() : s.mid(sp + 1).trimmed());

    if (rawVerb.size() > 7 && rawVerb.left(7).compare(QLatin1String("plugin:"), Qt::CaseInsensitive) == 0) {
        const QString rest = rawVerb.mid(7);
        const qsizetype sep = rest.indexOf(QLatin1Char(':'));
        if (sep <= 0 || sep + 1 >= rest.size()) {
            return false;
        }
        auto validToken = [](const QString& tok) -> bool {
            if (tok.isEmpty() || tok.size() > 64) {
                return false;
            }
            for (const QChar ch : tok) {
                const ushort uc = ch.unicode();
                const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9')
                    || uc == '-' || uc == '_' || uc == '.';
                if (!ok) {
                    return false;
                }
            }
            return true;
        };
        if (!validToken(rest.left(sep)) || !validToken(rest.mid(sep + 1))) {
            return false;
        }
        for (const QChar ch : arg) {
            const ushort uc = ch.unicode();
            if (uc < 0x20u || uc >= 0x7Fu) {
                return false;
            }
        }
        return true;
    }

    if (arg.isEmpty()) {
        return verb == QLatin1String("close") || verb == QLatin1String("maximize")
            || verb == QLatin1String("fullscreen") || verb == QLatin1String("minimize")
            || verb == QLatin1String("toggle-floating") || verb == QLatin1String("workspace-next")
            || verb == QLatin1String("workspace-prev") || verb == QLatin1String("overview")
            || verb == QLatin1String("lock") || verb == QLatin1String("reload-config")
            || verb == QLatin1String("zoom-in") || verb == QLatin1String("zoom-out")
            || verb == QLatin1String("zoom-reset") || verb == QLatin1String("layout-next")
            || verb == QLatin1String("layout-mode-next") || verb == QLatin1String("tab-group-create")
            || verb == QLatin1String("tab-group-next") || verb == QLatin1String("tab-group-prev")
            || verb == QLatin1String("tab-group-ungroup") || verb == QLatin1String("tag-clear")
            || verb == QLatin1String("toggle-pip") || verb == QLatin1String("toggle-private")
            || verb == QLatin1String("focus-left") || verb == QLatin1String("focus-right")
            || verb == QLatin1String("focus-up") || verb == QLatin1String("focus-down") || verb == QLatin1String("quit")
            || verb == QLatin1String("submap-reset") || verb == QLatin1String("focus-last")
            || verb == QLatin1String("switch-windows") || verb == QLatin1String("switch-windows-prev")
            || verb == QLatin1String("switch-app-windows") || verb == QLatin1String("switch-app-windows-prev")
            || verb == QLatin1String("focus-next") || verb == QLatin1String("focus-prev")
            || verb == QLatin1String("move-to-workspace-next") || verb == QLatin1String("move-to-workspace-prev");
    }

    if (verb == QLatin1String("workspace") || verb == QLatin1String("move-to-workspace")) {
        return parseStrictAsciiUint(arg, 1, 2, 1, 64);
    }

    if (verb == QLatin1String("layout-mode")) {
        const qsizetype sp2 = arg.indexOf(QLatin1Char(' '));
        const QString modeTok = (sp2 < 0 ? arg : arg.left(sp2)).toLower();
        const QString scriptTok = (sp2 < 0 ? QString() : arg.mid(sp2 + 1).trimmed());
        const bool allowsScript = modeTok == QLatin1String("autotile") || modeTok == QLatin1String("tiling")
            || modeTok == QLatin1String("tile") || modeTok == QLatin1String("luau")
            || modeTok == QLatin1String("script");
        const bool modeOk = allowsScript || modeTok == QLatin1String("default") || modeTok == QLatin1String("inherit")
            || modeTok == QLatin1String("scroll") || modeTok == QLatin1String("scrolling")
            || modeTok == QLatin1String("snap") || modeTok == QLatin1String("snapping")
            || modeTok == QLatin1String("zones") || modeTok == QLatin1String("off")
            || modeTok == QLatin1String("floating");
        if (!modeOk) {
            return false;
        }
        if (scriptTok.isEmpty()) {
            return true;
        }
        if (!allowsScript || scriptTok.size() > 128 || scriptTok.startsWith(QLatin1Char('/'))
            || scriptTok.endsWith(QLatin1Char('/'))) {
            return false;
        }
        qsizetype segStart = 0;
        for (qsizetype i = 0; i <= scriptTok.size(); ++i) {
            const bool atSep = (i == scriptTok.size() || scriptTok.at(i) == QLatin1Char('/'));
            if (atSep) {
                const QStringView seg = QStringView(scriptTok).sliced(segStart, i - segStart);
                if (seg.isEmpty() || seg == QLatin1String(".") || seg == QLatin1String("..")) {
                    return false;
                }
                segStart = i + 1;
                continue;
            }
            const ushort uc = scriptTok.at(i).unicode();
            const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9')
                || uc == '-' || uc == '_' || uc == '.' || uc == ':';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    if (verb == QLatin1String("tag-view") || verb == QLatin1String("tag-toggle")) {
        if (arg.isEmpty() || arg.size() > 48) {
            return false;
        }
        for (const QChar ch : arg) {
            const ushort uc = ch.unicode();
            const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9')
                || uc == '-' || uc == '_' || uc == '.';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    if (verb == QLatin1String("scratchpad")) {
        if (arg.isEmpty() || arg.size() > 64 || arg == QLatin1String(".") || arg == QLatin1String("..")) {
            return false;
        }
        for (const QChar ch : arg) {
            const ushort uc = ch.unicode();
            const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9')
                || uc == '-' || uc == '_' || uc == '.';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    if (verb == QLatin1String("submap")) {
        if (arg.isEmpty() || arg.size() > 64) {
            return false;
        }
        for (const QChar ch : arg) {
            const ushort uc = ch.unicode();
            if (uc <= 0x20u || uc >= 0x7Fu) {
                return false;
            }
        }
        return true;
    }

    return false;
}

bool BindsPageController::isValidSubmapName(const QString& submap)
{
    const QString s = submap.trimmed();
    if (s.isEmpty()) {
        return true;
    }
    if (s.size() > 64) {
        return false;
    }
    const QString lower = s.toLower();
    if (lower == QLatin1String("reset") || lower == QLatin1String("default")) {
        return false;
    }
    for (const QChar ch : s) {
        const ushort uc = ch.unicode();
        if (uc <= 0x20u || uc >= 0x7Fu) {
            return false;
        }
    }
    return true;
}

QString BindsPageController::formatCommandTokens(const QStringList& tokens)
{
    QStringList formatted;
    formatted.reserve(tokens.size());
    for (const QString& tok : tokens) {
        // Match QProcess::splitCommand() quoting rules: backslashes are
        // literal characters, literal double-quotes are encoded as `"""`, and
        // tokens containing whitespace are wrapped in double quotes.
        bool hasSpace = false;
        bool hasQuote = false;
        for (const QChar ch : tok) {
            if (ch.isSpace()) {
                hasSpace = true;
            } else if (ch == QLatin1Char('"')) {
                hasQuote = true;
            }
        }
        if (!hasSpace && !hasQuote) {
            formatted.append(tok);
            continue;
        }
        QString escaped = tok;
        if (hasQuote) {
            escaped.replace(QLatin1String("\""), QLatin1String("\"\"\""));
        }
        if (hasSpace) {
            QString quoted;
            quoted.reserve(escaped.size() + 2);
            quoted.append(QLatin1Char('"'));
            quoted.append(escaped);
            quoted.append(QLatin1Char('"'));
            formatted.append(quoted);
        } else {
            formatted.append(escaped);
        }
    }
    return formatted.join(QLatin1Char(' '));
}

void BindsPageController::setStaged(const QList<BindEntry>& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT bindsChanged();
}

void BindsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved) || (m_stagedDisabledEntries != m_savedDisabledEntries)
        || (m_stagedUseDefaultBinds != m_savedUseDefaultBinds);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
