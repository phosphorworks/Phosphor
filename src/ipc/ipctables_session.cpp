// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ConfigKeys.h>
#include <ipc/IpcTableRows.h>
#include <ipc/SessionIpcTarget.h>

namespace Phosphor::IpcTables {

namespace {

[[nodiscard]] QList<IpcResultField> bindFields()
{
    return {field("id", "string", "The name of the bind in the configuration."),
            field("kind", "string", "action, command, or shortcut for one of an app."),
            field("trigger", "string", "key, mouse, wheel, switch or modifier-tap."),
            field("mods", "array", "The modifiers: Super, Ctrl, Alt and Shift."),
            field("modsMask", "integer", "The modifiers as bits."),
            field("keysym", "integer", "The number of the key symbol."),
            field("key", "string", "The key, button, wheel direction or switch."),
            field("combo", "string", "The modifiers and the key, such as Super+Q."),
            field("action", "string", "The action of Phosphor."),
            field("command", "array", "The program and its arguments."),
            field("submap", "string", "The submap that the bind needs. Empty: the bind works without a submap."),
            field("allowWhenLocked", "boolean", "The bind also works while the session is locked."),
            field("repeat", "boolean", "The bind repeats while the key is down."),
            field("onRelease", "boolean", "The bind runs when the key goes up."),
            field("inhibitBypass", "boolean", "The bind works when an app takes all shortcuts.")};
}

[[nodiscard]] IpcErrorInfo invalidConfig()
{
    return error(IpcErrorCode::InvalidConfig, "The file has an error. The detail has the diagnostics.");
}

[[nodiscard]] Table bindsTable()
{
    return {
        QStringLiteral("binds"),
        {
            function("list", Refused, "Gives each bind.", {}, result("The binds.", bindFields())),
            function(
                "actions", Allowed,
                "Gives each action that a bind can have. The actions of plugins are not in it. No event tells another "
                "answer, because it belongs to the version of Phosphor.",
                {},
                result("The actions.",
                       {field("name", "string", "The first word of the action in a bind and in binds.run."),
                        field("arguments", "array",
                              "The words that follow the name. Each has name, description and optional."),
                        field("description", "string"),
                        field("allowedWhenLocked", "boolean", "The action also works while the session is locked.")})),
            function(
                "run", Reduced,
                "Runs an action, as a bind does. While the session is locked, only the actions with "
                "allowedWhenLocked of binds.actions work.",
                {argument("action", "The text of the action in a bind, such as workspace 3."),
                 argument("confirm", "True: do it. Only quit needs it.", false)},
                result("What happened.",
                       {field("changed", "boolean", "False: there was nothing to change, such as no next window.")}),
                {invalidArgument("No action has this name, or its argument is wrong."),
                 error(PhosphorIpc::ErrorCode::NoWindow, "The action needs an active window."),
                 error(PhosphorIpc::ErrorCode::NoWorkspace, "There is no such workspace."),
                 error(IpcErrorCode::NoTabGroup, "The active window is in no tab group."),
                 error(IpcErrorCode::NoScratchpad, "No window has this scratchpad."),
                 error(IpcErrorCode::NoSubmap, "No bind has this submap."),
                 error(PhosphorIpc::ErrorCode::NotSupported,
                       "The settings do not let the layout mode run here, or it is an action of a plugin. "
                       "plugins.invoke runs those."),
                 error(PhosphorIpc::ErrorCode::NotConfirmed, "The action is quit, and confirm is not true."),
                 error(IpcErrorCode::InvalidConfig,
                       "The action is reload-config, and the file has an error. config.diagnostics gives it."),
                 error(PhosphorIpc::ErrorCode::CallFailed,
                       "The action did not work, such as a layout mode that was not saved.")}),
            function("submap", Allowed, "Gives the active submap.", {},
                     result("The submap.",
                            {field("name", "string", "The name of the submap. Empty: no submap is active.")})),
            // Only back to no submap.
            function("setSubmap", Reduced,
                     "Changes to a submap of the binds. While the session is locked, only the empty name works.",
                     {argument("name", "The submap. An empty name, reset and default go back to no submap.")},
                     result("True."),
                     {error(IpcErrorCode::NoSubmap, "No bind has this submap."),
                      invalidArgument("The name is not 1 to 64 printable ASCII characters without a space.")},
                     Temporary),
        },
        {
            event("reloaded", "The binds changed with the configuration. binds.list gives them.", {}, "list"),
            event("submapChanged", "Another submap is active, or none.",
                  {argument("submap", "The name of the submap. Empty: no submap is active.")}, "submap"),
        },
    };
}

[[nodiscard]] QList<IpcResultField> configFields()
{
    return {field("configPath", "string", "The configuration file."),
            field("engineConfigPath", "string",
                  "The settings file of the placement engine. The field is absent when no engine runs."),
            field("usingDefaults", "boolean", "The default values apply."),
            field("lastError", "string", "The error of the file. Empty: the file has no error.")};
}

/// The path of a setting, with each one that is possible
[[nodiscard]] IpcArgumentInfo setting()
{
    IpcArgumentInfo info = argument("path", "The sections and the name of the setting.");
    for (const ConfigKey& key : configKeys()) {
        if (const QString path(key.path); firstSpelling(path) == path) {
            info.allowedValues.append(path);
        }
    }
    return info;
}

[[nodiscard]] QList<IpcErrorInfo> changeErrors()
{
    return {invalidArgument("There is no such setting, or the value is not possible."),
            error(IpcErrorCode::InvalidConfig, "The configuration file has a mistake that Phosphor cannot write over."),
            error(PhosphorIpc::ErrorCode::WriteFailed,
                  "The file was not written, for example because another program uses it now.")};
}

[[nodiscard]] Table configTable()
{
    const QList<IpcResultField> reloaded =
        configFields() + QList<IpcResultField>{field("ok", "boolean", "The file has no error.")};
    return {
        QStringLiteral("config"),
        {
            function("list", Refused, "Gives the configuration that applies now.", {},
                     result("Each section of the configuration, and these fields.", configFields())),
            function("get", Refused,
                     "Gives one setting of the configuration. The event changed names the settings with another "
                     "value. No event tells another default or saved alone.",
                     {setting()},
                     result("The setting. A setting with no value has null.",
                            {field("value", "",
                                   "The value that the configuration gives. A change by another function is not in it, "
                                   "such as accessibility.setZoom."),
                             field("default", "",
                                   "The value without this setting. It can depend on other settings: a border pack "
                                   "gives the default border."),
                             field("saved", "boolean",
                                   "The file has a good value for this setting, and no temporary value replaces it.")}),
                     {invalidArgument("There is no such setting.")}),
            function(
                "set", Refused,
                "Changes one setting and applies it. All else in the file stays, and no reload is necessary. Some "
                "settings apply at the next start of Phosphor or for the next new output.",
                {setting(), argument("value", "The value. A list is one value."),
                 argument("persist", "Save the value. False: it ends at the next reload that finds no syntax mistake.",
                          true)},
                result("True."), changeErrors(), Saved),
            function("unset", Refused, "Goes back to the default of one setting and applies it.",
                     {setting(),
                      argument("persist",
                               "Take the setting out of the file. False: the value of the file comes back at the next "
                               "reload that finds no syntax mistake.",
                               true)},
                     result("True."), changeErrors(), Saved),
            function("reload", Refused,
                     "Reads the configuration file and the changed files of the placement engine again, and runs the "
                     "reload commands.",
                     {}, result("The configuration, as config.list gives it, and ok.", reloaded), {invalidConfig()}),
            function("reloadEngine", Refused,
                     "Reads only the changed files of the placement engine: settings, rules, layouts and scripts.", {},
                     result("True."),
                     {error(PhosphorIpc::ErrorCode::Unavailable, "The placement engine does not run.")}),
            function("validate", Refused,
                     "Examines a configuration file. Nothing changes. The event reloaded tells that Phosphor read the "
                     "file of the session again, and the event changed tells most changes by config.set and "
                     "config.unset. No event tells a change of another file, because Phosphor reads it only for this "
                     "call.",
                     {argument("path", "The file. An empty path is the file of the session.", QString())},
                     result("The findings.",
                            {field("valid", "boolean", "The file has no error."),
                             field("path", "string", "The file that Phosphor examined."),
                             field("errors", "array", "The errors, each with path, severity and message."),
                             field("warnings", "array", "The warnings, in the same form.")})),
            function("schema", Refused,
                     "Gives the JSON Schema of the configuration file. No event tells another answer, because it "
                     "belongs to the version of Phosphor.",
                     {}, result("The JSON Schema.")),
            function("diagnostics", Refused,
                     "Gives the state of the configuration file and of the renderer. The event reloaded tells "
                     "that Phosphor read the file again, and changed names the settings with another value. No event "
                     "tells another change, such as the end of lastError after config.set.",
                     {},
                     result("The state.",
                            configFields()
                                + QList<IpcResultField>{field("configWatchReload", "boolean",
                                                              "A change of the file applies at once."),
                                                        field("primaryGpu", "string",
                                                              "The GPU of the configuration. Empty: Phosphor chooses."),
                                                        field("directScanout", "boolean",
                                                              "A fullscreen window can go to the output directly."),
                                                        field("explicitSync", "boolean",
                                                              "Phosphor offers explicit synchronization to apps."),
                                                        field("vfrIdle", "boolean",
                                                              "An output with no change gets no new frame.")})),
        },
        {
            event("changed", "Settings have another value, after a call or a reload of the configuration.",
                  {argument("paths", "The paths of the settings. config.get gives the value.")}, "list"),
            event(
                "reloaded", "Phosphor read the configuration file again.",
                {argument("state", "ok is true when the file has no error. usingDefaults is as config.list gives it.")},
                "list"),
        },
    };
}

[[nodiscard]] QList<IpcResultField> pluginFields()
{
    return {field("id", "string"),
            field("name", "string"),
            field("version", "string"),
            field("description", "string"),
            field("author", "string"),
            privateField("path", "string", "The file of the plugin."),
            field("hooks", "array", "The hooks that the plugin has."),
            field("enabled", "boolean", "The plugin runs."),
            field("autoDisabled", "boolean",
                  "Phosphor stopped the plugin after too many timeouts, or because it used too much memory."),
            field("callCount", "integer", "The number of calls."),
            field("errorCount", "integer", "The number of errors."),
            field("timeoutCount", "integer", "The number of timeouts."),
            field("rejectedActionCount", "integer", "The number of actions that Phosphor refused."),
            privateField("lastError", "string", "The last error of the script. It can name the file."),
            field("memoryUsedBytes", "integer", "The memory of the plugin.", "bytes"),
            field("peakMemoryBytes", "integer", "The most memory that the plugin used.", "bytes")};
}

[[nodiscard]] QList<IpcResultField> pluginStatusFields()
{
    return {field("enabled", "boolean", "The configuration lets plugins run."),
            field("timeoutMs", "integer", "The time that one call can take.", "ms"),
            field("memoryCapMiB", "integer", "The memory that one plugin can use.", "MiB"),
            field("pluginCount", "integer", "The number of plugins."),
            field("enabledCount", "integer", "The number of plugins that run."),
            privateField("paths", "array", "The folders of the plugins."),
            field("plugins", "array", "The plugins, as plugins.list gives them."),
            privateField("plugins.path", "string", "The file of the plugin."),
            privateField("plugins.lastError", "string", "The last error of the script. It can name the file.")};
}

[[nodiscard]] Table pluginsTable()
{
    const auto plugin = [] {
        return argument("pluginId", "The ID of a plugin.");
    };
    const auto noPlugin = [] {
        return error(IpcErrorCode::NoPlugin, "There is no such plugin.");
    };
    const auto pluginsOff = [] {
        return error(PhosphorIpc::ErrorCode::Unavailable, "The configuration turns all plugins off.");
    };
    return {
        QStringLiteral("plugins"),
        {
            function("status", Reduced, "Gives the state of all plugins and their limits.", {},
                     result("The state.", pluginStatusFields())),
            function(
                "list", Reduced,
                "Gives each plugin. The event changed tells that one came, went, started, stopped or was read "
                "again. No event tells another lastError or another number alone, because a call of the plugin can "
                "change them each time.",
                {}, result("The plugins.", pluginFields())),
            function("reload", Refused, "Reads all plugins again.", {},
                     result("The state after the change.", pluginStatusFields())),
            function("enable", Refused, "Starts a plugin.", {plugin()}, result("True."),
                     {noPlugin(), pluginsOff(),
                      error(PhosphorIpc::ErrorCode::CallFailed, "The plugin had an error at its start.")},
                     Temporary),
            function("disable", Refused, "Stops a plugin.", {plugin()}, result("True."), {noPlugin()}, Temporary),
            function(
                "invoke", Refused, "Runs an action of a plugin.",
                {plugin(), argument("actionName", "The name of the action."),
                 argument("args", "The values that the action gets.", QJsonObject())},
                result(
                    "What the action did.",
                    {field("ok", "boolean", "The action had no error."),
                     field("appliedActions", "integer", "The number of changes that Phosphor made for it."),
                     field("rejectedActions", "integer", "The number of changes that Phosphor refused."),
                     field("error", "string"),
                     {.name = QStringLiteral("result"),
                      .description = QStringLiteral(
                          "The value that the action returned. The field is absent when the action returned none.")}}),
                {noPlugin(), pluginsOff(), notSupported("The plugin is off, or it has no actions."),
                 invalidArgument("The name of the action is empty or too long."),
                 error(PhosphorIpc::ErrorCode::CallFailed, "The action had an error or took too long.")}),
        },
        {
            event("changed",
                  "A plugin came, went, started, stopped or was read again. It also comes when Phosphor stops a plugin "
                  "after an error, and after an unlock when an answer left something out.",
                  {argument("status",
                            "The state, as plugins.status gives it, but always without paths, path and lastError.")},
                  "status"),
        },
    };
}

[[nodiscard]] Table sessionTable()
{
    const auto project = [] {
        return argument("name", "The name of a project session.");
    };
    const auto badName = [] {
        return invalidArgument("The name is not possible.");
    };
    const auto noProject = [] {
        return error(IpcErrorCode::NoProjectSession, "There is no such project session.");
    };
    const QList<IpcResultField> saved{field("ok", "boolean"),
                                      field("name", "string"),
                                      field("path", "string", "The file."),
                                      field("workspaceCount", "integer", "The number of workspaces."),
                                      field("windowCount", "integer", "The number of windows."),
                                      field("groupCount", "integer", "The number of tab groups."),
                                      field("outputCount", "integer", "The number of outputs.")};
    const QList<IpcResultField> restored{
        field("ok", "boolean"),
        field("error", "string"),
        field("name", "string"),
        field("restoredWorkspaces", "integer", "The number of workspaces that came back."),
        field("matchedWindows", "integer", "The number of open windows that got their place back."),
        field("restoredGroups", "integer", "The number of tab groups that came back."),
        field("restoredActiveTags", "integer", "The number of active tags that came back."),
        field("transactionId", "integer", "The ID of the change of the layout.")};
    return {
        QStringLiteral("session"),
        {
            function("quit", Refused, "Ends Phosphor. All apps of the session close.",
                     {argument("confirm", "It must be true, because all apps close.", false)}, result("True."),
                     {error(PhosphorIpc::ErrorCode::NotConfirmed, "confirm is not true.")}),
            function("lock", Allowed, "Locks the session. When the lock screen ended with an error, it starts again.",
                     {}, result("True."),
                     {error(PhosphorIpc::ErrorCode::CallFailed, "The lock command did not start.")}),
            function(
                "status", Reduced, "Gives the state of the session.", {},
                result("The state.",
                       {field("running", "boolean"),
                        field("fullSession", "boolean",
                              "Phosphor runs the desktop of this computer. False: it is a window in another session, a "
                              "test or a kiosk, so a shell must not suspend the computer."),
                        field("locked", "boolean", "The session is locked."),
                        field("waylandDisplay", "string", "The name of the Wayland socket."),
                        privateField("ipcSocketPath", "string", "The path of the socket of phosphorctl."),
                        field("x11Display", "string", "The X11 display. Empty: XWayland does not run."),
                        field("currentDesktop", "string", "The value of XDG_CURRENT_DESKTOP."),
                        privateField("lockCommand", "array", "The lock screen and its arguments."),
                        field("lockBeforeSleep", "boolean", "The session locks before the computer sleeps."),
                        field("idleLockTimeoutSec", "integer", "The idle time before the lock. 0: never.", "s"),
                        field("idleDpmsTimeoutSec", "integer", "The idle time before the outputs turn off. 0: never.",
                              "s"),
                        field("idleClaimed", "boolean",
                              "A program runs the idle times (session.claimIdle), so the two idle times of Phosphor "
                              "have no effect."),
                        field("idleClaimedBy", "string", "The program that runs the idle times. Empty: Phosphor."),
                        field("sleepInhibitorHeld", "boolean", "Phosphor can delay sleep to lock the session first."),
                        field("waitingForSleepLock", "boolean", "The computer waits for the lock to sleep."),
                        field("screenSaverInhibitCount", "integer",
                              "The number of apps that stop the idle time through D-Bus."),
                        field("screenSaverThrottleCount", "integer",
                              "The number of requests to slow down the lock screen."),
                        field("idle", "boolean",
                              "The time before the lock or before the outputs turn off ended, with no input since. "
                              "It does not become true while another program runs the idle times."),
                        field("idleInhibited", "boolean", "Something stops the idle time."),
                        field("idleInhibitorCount", "integer", "The number of entries that session.inhibitors gives."),
                        field("version", "string", "The version of the running Phosphor.")})),
            function("inhibitIdle", Allowed,
                     "Stops the idle time, so the session does not lock and the outputs do not turn off by themselves. "
                     "The hold ends with session.releaseIdle, after its time, or with Phosphor.",
                     {argument("reason",
                               "Why the session must stay awake, for session.inhibitors. Phosphor keeps the first 256 "
                               "characters."),
                      number("minutes", "The hold ends after this time. 0: no limit.", 0,
                             SessionIpcTarget::MaxIdleHoldMinutes, "min", 0),
                      argument("untilDisconnect",
                               "The hold also ends when the connection that made it closes. A phosphorctl call closes "
                               "its connection at once.",
                               false)},
                     result("The hold.", {field("id", "string", "The ID for session.releaseIdle.")}),
                     {invalidArgument("The reason is empty, or the time is not possible."),
                      error(PhosphorIpc::ErrorCode::Unavailable, "There are 256 holds already.")}),
            function("releaseIdle", Allowed, "Ends a hold of session.inhibitIdle. Other apps end their own inhibitors.",
                     {argument("id", "The ID that session.inhibitIdle gave.")}, result("True."),
                     {error(IpcErrorCode::NoIdleHold, "There is no such hold, or it ended.")}),
            function("claimIdle", Allowed,
                     "Lets a shell run the idle times. Phosphor then does not lock the session or turn the outputs off "
                     "after a time. The claim ends when the connection that made it closes. The idle times of Phosphor "
                     "then start again from zero. A phosphorctl call closes its connection at once.",
                     {}, result("True."), {error(PhosphorIpc::ErrorCode::Unavailable, "The session does not run.")}),
            function(
                "inhibitors", Reduced,
                "Gives everything that stops the idle time now. The event idleChanged tells that the number changed.",
                {},
                result("The inhibitors.",
                       {field("id", "string"),
                        field("app", "string", "The app or the program. Empty: Phosphor does not know it."),
                        field("kind", "string",
                              "command for session.inhibitIdle, dbus for org.freedesktop.ScreenSaver, or wayland "
                              "for a visible window."),
                        privateField("reason", "string", "The reason. Empty: the app gave none.")})),
            function("captures", Reduced,
                     "Gives each open capture of an output or a window. The previews of the shell are captures too.",
                     {},
                     result("The captures.",
                            {field("id", "string"),
                             field("app", "string",
                                   "The program that copies the image. For a call through a portal, it is the program "
                                   "of the portal. Empty: Phosphor does not know it."),
                             field("source", "string", "output or window."),
                             field("output", "string",
                                   "The output, or the one that the window is on. Empty: there is none."),
                             field("windowId", "string", "The stableId of the window. Empty for an output.")})),
            function("saveProjectSession", Refused, "Saves the workspaces, windows and tab groups under a name.",
                     {project()}, result("What was saved.", saved),
                     {badName(), error(PhosphorIpc::ErrorCode::WriteFailed, "The file was not saved.")}),
            function("restoreProjectSession", Refused,
                     "Puts the open windows back into the places of a project session. It starts no app.", {project()},
                     result("What came back.", restored),
                     {badName(), noProject(),
                      error(IpcErrorCode::InvalidProjectSession,
                            "The file of the project session has an error, or Phosphor cannot read it.")}),
            function("listProjectSessions", Refused, "Gives the names of the project sessions.", {},
                     result("The names.")),
            function("deleteProjectSession", Refused, "Deletes a project session. The windows stay.", {project()},
                     result("True."),
                     {badName(), noProject(), error(PhosphorIpc::ErrorCode::WriteFailed, "The file was not deleted.")}),
            function("activeProject", Allowed, "Gives the project session that was saved or restored last.", {},
                     result("The project session.",
                            {field("name", "string",
                                   "The name. Empty: this session saved or restored none. It stays after "
                                   "session.deleteProjectSession.")})),
        },
        {
            event("lockedChanged",
                  "The session locked or unlocked. After a lock that ended before the outputs showed it, it comes only "
                  "when session.status left something out.",
                  {argument("locked", "True: the session is locked.")}, "status"),
            event("idleChanged",
                  "The session became idle or active, or the number of inhibitors changed. It also comes after an "
                  "unlock when session.inhibitors left out a reason.",
                  {argument("state",
                            "idle, inhibited and inhibitorCount. They are idle, idleInhibited and idleInhibitorCount "
                            "of session.status.")},
                  "status"),
            event(
                "idleClaimChanged",
                "A program started to run the idle times, or stopped. The next program with a claim can follow it.",
                {argument("claim", "claimed and claimedBy. They are idleClaimed and idleClaimedBy of session.status.")},
                "status"),
            event("capturesChanged", "A capture started or ended.",
                  {argument("state", "count, the number of entries of session.captures.")}, "captures"),
            event("projectSessionSaved", "A project session was saved.",
                  {argument("summary", "The result of session.saveProjectSession, without path.")}),
            event("projectSessionRestored", "The windows went into the places of a project session.",
                  {argument("result", "The result of session.restoreProjectSession.")}),
            event("projectSessionDeleted", "A project session was deleted.",
                  {argument("project", "name, the name that it had.")}, "listProjectSessions"),
            event("activeProjectChanged", "Another project session was saved or restored.",
                  {argument("project", "The project session, as session.activeProject gives it.")}, "activeProject"),
            event("systemBell", "An app rang the bell.",
                  {argument("event", "windowId (the stableId of the window), appId, output and timestampMs.")}),
        },
    };
}

[[nodiscard]] QList<IpcResultField> shortcutFields()
{
    return {field("id", "string"), field("description", "string"),
            field("triggerDescription", "string", "The keys that start the shortcut. Empty: it has none."),
            field("preferredTrigger", "string", "The keys that the app asked for."),
            field("bound", "boolean", "The shortcut has keys.")};
}

// The shortcuts portal of the shell keeps its sessions over a lock.
[[nodiscard]] Table shortcutsTable()
{
    const auto session = [] {
        return argument("sessionId", "The ID of the shortcut session.");
    };
    const IpcErrorInfo noSession = error(IpcErrorCode::NoShortcutSession, "There is no such shortcut session.");
    return {
        QStringLiteral("shortcuts"),
        {
            function("createSession", Allowed,
                     "Opens a shortcut session for an app. It closes with the connection that made it.",
                     {session(), argument("appId", "The ID of the app.", QString())}, result("True."),
                     {invalidArgument("An ID is not possible, or the session is there already."),
                      error(PhosphorIpc::ErrorCode::Unavailable, "There are 64 sessions already.")}),
            function("closeSession", Allowed, "Closes a shortcut session and removes its shortcuts.", {session()},
                     result("True."), {noSession, invalidArgument("The ID is not possible.")}),
            function("bind", Allowed, "Sets the shortcuts of a session.",
                     {session(),
                      argument("shortcuts",
                               "At most 128 objects, each with id, and also description and preferredTrigger.")},
                     result("The shortcuts.", shortcutFields()),
                     {noSession, invalidArgument("An entry is not possible, or two have the same ID.")}),
            function("list", Allowed,
                     "Gives the shortcuts of a session. The event shortcutsChanged tells that they changed.",
                     {session()}, result("The shortcuts.", shortcutFields()),
                     {noSession, invalidArgument("The ID is not possible.")}),
            function("sessions", Allowed,
                     "Gives each shortcut session. The event shortcutsChanged tells that the shortcuts of one changed. "
                     "No event tells that a session came or went, because Phosphor has no signal for it.",
                     {},
                     result("The sessions.",
                            {field("sessionId", "string"), field("appId", "string"),
                             field("shortcutCount", "integer", "The number of shortcuts."),
                             field("boundCount", "integer", "The number of shortcuts with keys.")})),
        },
        {
            event("activated", "The user pressed the keys of a shortcut.",
                  {argument("event", "sessionId, shortcutId and timestamp.")}),
            event("deactivated", "The user released the keys of a shortcut.",
                  {argument("event", "sessionId, shortcutId and timestamp.")}),
            event("shortcutsChanged", "The shortcuts of a session changed.",
                  {argument("event", "sessionId, and shortcuts as shortcuts.list gives them.")}),
        },
    };
}

} // namespace

QList<Table> sessionTables()
{
    return {bindsTable(), configTable(), pluginsTable(), sessionTable(), shortcutsTable()};
}

} // namespace Phosphor::IpcTables
