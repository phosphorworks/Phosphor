// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bindspagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <config/ConfigKeys.h>
#include <core/Input.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QVariantMap>
#include <Qt>

#include <algorithm>

namespace Phosphor::ControlModule {

namespace {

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

bool isShownEntry(const QJsonValue& entry)
{
    return !entry.toObject().value(QLatin1String("disabled")).toBool()
        && listEntryMistake(QLatin1StringView("binds"), entry).isEmpty();
}

QString keyOf(const QJsonObject& entry)
{
    return QString::fromUtf8(QJsonDocument(entry).toJson(QJsonDocument::Compact));
}

} // namespace

BindsPageController::BindsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                         QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    if (State initial; loadFromStore(initial, err)) {
        m_saved = initial.entries;
        m_savedUseDefaultBinds = initial.useDefaultBinds;
        m_hiddenIds = initial.hiddenIds;
        m_hasHidden = initial.hasHidden;
    }
    m_staged = m_saved;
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
    if (!isKeyCombination(trimmedCombo) || cmdTokens.isEmpty()) {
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

    if (!isKeyCombination(combo) || !isValidSubmapName(submap)) {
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
    entry.id = generateUniqueId(next, m_hiddenIds);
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

    if (!isKeyCombination(combo) || !isValidSubmapName(submap)) {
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

    QString err;
    const QString label = QStringLiteral("binds");
    const bool ok = m_isReset ? m_store->mutateRoot(
                                    [this](QJsonObject& root) {
                                        root.remove(QLatin1String("binds"));
                                        writeState(root, m_staged, m_stagedUseDefaultBinds);
                                    },
                                    label, err)
                              : m_store->saveChanges(
                                    [this](QJsonObject& root) {
                                        writeState(root, m_saved, m_savedUseDefaultBinds);
                                    },
                                    [this](QJsonObject& root) {
                                        writeState(root, m_staged, m_stagedUseDefaultBinds);
                                    },
                                    label, err);
    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    // The file can have entries that came after the page read it.
    if (!readAgain(err)) {
        m_saved = m_staged;
        m_savedUseDefaultBinds = m_stagedUseDefaultBinds;
        m_isReset = false;
        updateDirty();
    }
    m_store->scheduleReload(true);
    Q_EMIT applyResult(true, QString());
}

QJsonObject BindsPageController::toJson(const BindEntry& entry)
{
    QJsonObject obj = entry.rawObject;
    // The page makes an ID for an entry of the file that has none. It stays out of the file.
    if (entry.rawObject.isEmpty() || !entry.rawObject.value(QLatin1String("id")).toString().trimmed().isEmpty()) {
        obj.insert(QLatin1String("id"), entry.id);
    }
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
    return obj;
}

void BindsPageController::writeState(QJsonObject& root, const QList<BindEntry>& entries, bool useDefaultBinds) const
{
    QStringList shownKeys;
    for (const BindEntry& entry : m_saved) {
        shownKeys.append(keyOf(entry.rawObject));
    }
    // An entry that changed on the page and also in the file is one entry, with its ID. The one of the page counts.
    const QJsonArray before = root.value(QLatin1String("binds")).toArray();
    QStringList keysInFile;
    for (const QJsonValue& entry : before) {
        keysInFile.append(keyOf(entry.toObject()));
    }
    QStringList replacedIds;
    for (const BindEntry& entry : entries) {
        const QString id = entry.rawObject.value(QLatin1String("id")).toString().trimmed();
        if (!id.isEmpty() && !keysInFile.contains(keyOf(entry.rawObject)) && !m_saved.contains(entry)) {
            replacedIds.append(id);
        }
    }
    const auto isReplaced = [&](const QJsonValue& entry) {
        return isShownEntry(entry) && !shownKeys.contains(keyOf(entry.toObject()))
            && replacedIds.contains(entry.toObject().value(QLatin1String("id")).toString().trimmed());
    };
    // The IDs of the entries that the page does not show. Some of them can be newer than the page.
    QStringList otherIds;
    for (const QJsonValue& entry : before) {
        if (!isShownEntry(entry) || !shownKeys.contains(keyOf(entry.toObject()))) {
            otherIds.append(entry.toObject().value(QLatin1String("id")).toString().trimmed());
        }
    }
    QList<BindEntry> all = entries;
    QList<ListEntry> changes;
    for (BindEntry& entry : all) {
        const bool isInFile = !entry.rawObject.isEmpty();
        const bool isUnchanged = isInFile && std::ranges::any_of(m_saved, [&entry](const BindEntry& saved) {
                                     return saved == entry && saved.rawObject == entry.rawObject;
                                 });
        if (!isInFile && otherIds.contains(entry.id)) {
            entry.id = generateUniqueId(all, otherIds);
        }
        changes.append({.key = isInFile ? keyOf(entry.rawObject) : QString(),
                        .changed = isUnchanged ? QJsonValue(QJsonValue::Undefined) : toJson(entry)});
    }
    // An entry that is off comes before the others. It then turns off only a default, and never a binding of the user
    // for the same keys.
    QJsonArray disabled;
    QJsonArray others;
    for (const QJsonValue& entry : before) {
        if (!isReplaced(entry)) {
            (entry.toObject().value(QLatin1String("disabled")).toBool() ? disabled : others).append(entry);
        }
    }
    QJsonArray binds = disabled;
    const QJsonArray changed = withListChanges(
        others, shownKeys, changes,
        [](const QJsonValue& entry) {
            return isShownEntry(entry) ? keyOf(entry.toObject()) : QString();
        },
        [](const QJsonValue& entry) {
            return listEntryIdentity(QLatin1StringView("binds"), entry);
        });
    for (const QJsonValue& entry : changed) {
        binds.append(entry);
    }
    if (binds.isEmpty() && useDefaultBinds) {
        root.remove(QLatin1String("binds"));
        root.remove(QLatin1String("useDefaultBinds"));
        return;
    }
    root.insert(QLatin1String("binds"), binds);
    root.insert(QLatin1String("useDefaultBinds"), useDefaultBinds);
}

bool BindsPageController::readAgain(QString& errorOut)
{
    State reloaded;
    if (!loadFromStore(reloaded, errorOut)) {
        return false;
    }
    const bool entriesChanged = !(m_staged == reloaded.entries);
    const bool useDefaultsChanged = m_stagedUseDefaultBinds != reloaded.useDefaultBinds;
    m_saved = reloaded.entries;
    m_savedUseDefaultBinds = reloaded.useDefaultBinds;
    m_hiddenIds = reloaded.hiddenIds;
    m_hasHidden = reloaded.hasHidden;
    m_isReset = false;
    m_staged = m_saved;
    m_stagedUseDefaultBinds = m_savedUseDefaultBinds;
    updateDirty();
    if (entriesChanged) {
        Q_EMIT bindsChanged();
    }
    if (useDefaultsChanged) {
        Q_EMIT useDefaultBindsChanged();
    }
    return true;
}

void BindsPageController::discard()
{
    QString err;
    const bool ok = readAgain(err);
    Q_EMIT discardResult(ok, err);
}

void BindsPageController::resetToDefaults()
{
    const bool bindsChangedFlag = !m_staged.isEmpty();
    const bool useDefaultsChangedFlag = !m_stagedUseDefaultBinds;
    m_staged.clear();
    m_isReset = true;
    m_stagedUseDefaultBinds = true;
    updateDirty();
    if (bindsChangedFlag) {
        Q_EMIT bindsChanged();
    }
    if (useDefaultsChangedFlag) {
        Q_EMIT useDefaultBindsChanged();
    }
}

bool BindsPageController::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonValue binds = root.value(QLatin1String("binds"));
    outState.useDefaultBinds = root.value(QLatin1String("useDefaultBinds")).toBool(!binds.isArray());
    const QJsonValue useDefaultBinds = root.value(QLatin1String("useDefaultBinds"));
    outState.hasHidden =
        (!binds.isUndefined() && !binds.isArray()) || (!useDefaultBinds.isUndefined() && !useDefaultBinds.isBool());
    const QJsonArray arr = binds.toArray();
    QStringList ids;
    for (const QJsonValue& value : arr) {
        const QString id = value.toObject().value(QLatin1String("id")).toString().trimmed();
        ids.append(id);
        // The page shows no wrong entry, and it does not take it out of the file of the user.
        if (!isShownEntry(value)) {
            outState.hasHidden = true;
            outState.hiddenIds.append(id);
        }
    }
    for (const QJsonValue& value : arr) {
        if (!isShownEntry(value)) {
            continue;
        }
        const QJsonObject obj = value.toObject();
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
        BindEntry entry;
        entry.id = obj.value(QLatin1String("id")).toString().trimmed();
        for (qsizetype n = outState.entries.size(); entry.id.isEmpty(); ++n) {
            const QString id = QStringLiteral("config-bind-%1").arg(n);
            if (!ids.contains(id)) {
                entry.id = id;
                ids.append(id);
            }
        }
        entry.combo = obj.value(QLatin1String("combo")).toString().trimmed();
        entry.action = obj.value(QLatin1String("action")).toString().trimmed();
        entry.command = command;
        entry.submap = obj.value(QLatin1String("submap")).toString().trimmed();
        entry.allowWhenLocked =
            readBoolFlag(obj, QLatin1String("allowWhenLocked"), QLatin1String("allow_when_locked"), false);
        entry.repeat = readBoolFlag(obj, QLatin1String("repeat"), QLatin1String(""), false);
        entry.onRelease = readBoolFlag(obj, QLatin1String("onRelease"), QLatin1String("on_release"), false);
        entry.inhibitBypass = readBoolFlag(obj, QLatin1String("inhibitBypass"), QLatin1String("inhibit_bypass"), false);
        entry.rawObject = obj;
        outState.entries.append(entry);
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

QString BindsPageController::generateUniqueId(const QList<BindEntry>& entries, const QStringList& hiddenIds)
{
    QSet<QString> used(hiddenIds.cbegin(), hiddenIds.cend());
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

bool BindsPageController::isValidCompositorAction(const QString& action)
{
    return Phosphor::isValidCompositorAction(action.toStdString());
}

bool BindsPageController::isValidSubmapName(const QString& submap)
{
    return Phosphor::isValidSubmapName(submap.toStdString());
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
    const bool nextDirty =
        !(m_staged == m_saved) || (m_isReset && m_hasHidden) || (m_stagedUseDefaultBinds != m_savedUseDefaultBinds);
    // A reset that changes nothing is over.
    m_isReset = m_isReset && nextDirty;
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
