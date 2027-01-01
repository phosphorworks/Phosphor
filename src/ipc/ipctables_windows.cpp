// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/IpcTableRows.h>

namespace Phosphor::IpcTables {

namespace {

[[nodiscard]] IpcArgumentInfo window(const char* name = "windowId")
{
    return argument(name, "The ID of a window, or active for the window with the focus.");
}

[[nodiscard]] IpcArgumentInfo workspace()
{
    return argument("workspace", "The number, the name or the UUID of a workspace.");
}

[[nodiscard]] IpcArgumentInfo workspaceOrActive(bool isOptional)
{
    return argument("workspace",
                    "The number, the name or the UUID of a workspace. An empty text is the active workspace.",
                    isOptional ? QJsonValue(QString()) : QJsonValue(QJsonValue::Undefined));
}

[[nodiscard]] IpcArgumentInfo direction()
{
    return choice("direction", "The direction.", {"left", "right", "up", "down"});
}

[[nodiscard]] IpcErrorInfo noGroup()
{
    return error(IpcErrorCode::NoTabGroup, "There is no such tab group, or the window is not in one.");
}

[[nodiscard]] IpcErrorInfo badTag()
{
    return invalidArgument(
        "A tag is not possible, or there are too many. A tag has 1 to 48 letters from a to z, digits, -, _ and . "
        "characters. A window has at most 16 tags, and the session has at most 64.");
}

// The fields that windows.list and workspaces.liveSnapshot share.
[[nodiscard]] QList<IpcResultField> windowFields()
{
    return {field("id", "string", "The ID of the window until it closes."),
            field("stableId", "string", "The ID of the window in events and in other results."),
            field("foreignToplevelId", "string", "The ID in the Wayland protocol ext-foreign-toplevel-list."),
            field("appId", "string", "The ID of the app."),
            field("iconName", "string"),
            field("hasIconBuffer", "boolean", "The app gave a picture for the icon."),
            field("iconRevision", "integer", "The number changes with the icon."),
            field("output", "string", "The name of the output."),
            field("workspace", "integer", "The number of the workspace."),
            field("workspaceUuid", "string", "The UUID of the workspace."),
            field("workspaces", "array", "The numbers of all workspaces of the window."),
            field("tags", "array"),
            field("tabGroup", "string", "The ID of the tab group, or empty."),
            field("tabIndex", "integer", "The place in the tab group from 0, or -1."),
            field("tabCount", "integer", "The number of windows in the tab group."),
            field("x", "integer", "The place of the content.", "px"),
            field("y", "integer", "The place of the content.", "px"),
            field("width", "integer", "The size of the content.", "px"),
            field("height", "integer", "The size of the content.", "px"),
            field("frameX", "integer", "The place with the title bar and the border.", "px"),
            field("frameY", "integer", "The place with the title bar and the border.", "px"),
            field("frameWidth", "integer", "The size with the title bar and the border.", "px"),
            field("frameHeight", "integer", "The size with the title bar and the border.", "px"),
            field("mapped", "boolean", "The window has content."),
            field("focused", "boolean"),
            field("floating", "boolean", "The window is not in the layout."),
            field("maximized", "boolean"),
            field("fullscreen", "boolean"),
            field("minimized", "boolean"),
            field("shaded", "boolean", "The window is rolled up to its title bar."),
            field("keepAbove", "boolean", "The window stays above the others."),
            field("keepBelow", "boolean", "The window stays below the others."),
            field("noBorder", "boolean", "The window has no title bar and no border from Phosphor."),
            field("opacity", "number", "From 0 to 1."),
            field("scrollFactor", "number", "The scroll distance of the window is multiplied by this number."),
            field("minSize", "object", "The least width and height that the app allows. 0 is no limit.", "px"),
            field("maxSize", "object", "The largest width and height that the app allows. 0 is no limit.", "px"),
            field("focusOrder", "integer",
                  "0 for the window that had the focus last, 1 for the one before it, and so on. -1: it had no focus "
                  "yet. windows.windowFocused tells about a change."),
            field("pid", "integer", "The process of the app, or 0 when it is not known."),
            field("xwayland", "boolean", "The app uses X11."),
            field("sticky", "boolean", "The window shows on each workspace."),
            field("dialog", "boolean"),
            field("modal", "boolean", "The dialog blocks its parent window."),
            field("urgent", "boolean", "The window asks for attention."),
            field("private", "boolean", "windows.setPrivate hides the window from screen capture."),
            field("blockedFromCapture", "boolean", "Screen capture does not show the window, for any reason."),
            field("scratchpad", "string", "The name of the scratchpad, or empty."),
            privateField("title", "string", "The title."),
            privateField("windowTag", "string", "The tag that the app gave the window."),
            privateField("windowDescription", "string", "The description that the app gave the window.")};
}

[[nodiscard]] QList<IpcResultField> portalFields()
{
    return {field("id", "string", "The ID of the portal, such as portal:1."),
            field("windowId", "string", "The stableId of the window that the portal shows."),
            field("x", "integer", "", "px"),
            field("y", "integer", "", "px"),
            field("width", "integer", "", "px"),
            field("height", "integer", "", "px"),
            field("opacity", "number", "From 0 to 1.")};
}

[[nodiscard]] QList<IpcFunctionInfo> stateFunctions()
{
    return {
        function("list", Reduced, "Gives each window, from the lowest to the highest.", {},
                 result("The windows. While the session is locked, the private fields are absent.", windowFields())),
        function("get", Reduced,
                 "Gives one window. The event windowStateChanged and the other events of the windows have its ID.",
                 {window()},
                 result("The window. While the session is locked, the private fields are absent.", windowFields()),
                 {noWindow()}),
        function("active", Reduced,
                 "Gives the window with the focus. The event windowFocused tells that it is another one.", {},
                 result("The window, or an empty object when no window has the focus. While the session is locked, the "
                        "private fields are absent.",
                        windowFields())),
        function("focus", Refused, "Shows a window and gives it the focus. It changes the workspace when necessary.",
                 {window()}, result("True."), {noWindow(), notSupported("The window has no content yet.")}),
        function(
            "focusDirection", Refused, "Gives the focus to the next window in a direction.", {direction()},
            result("What happened.", {field("changed", "boolean", "False: there is no window in this direction.")}),
            {invalidArgument()}),
        function("createActivationToken", Refused,
                 "Makes a token for the Wayland protocol xdg-activation. With it, an app can give the focus to its own "
                 "window. Use it for a command of the user, because a command has no input event.",
                 {argument("appId", "The ID of the app that gets the token.", QString())},
                 result("The token.", {field("token", "string", "It counts one time, for 30 seconds.")})),
        function("close", Refused, "Asks a window to close. Its app can ask the user first.", {window()},
                 result("True."), {noWindow()}),
        function("moveToWorkspace", Refused, "Moves a window to a workspace.", {window(), workspace()}, result("True."),
                 {noWindow(), noWorkspace(), notSupported("The window cannot move there.")}),
        function("moveToOutput", Refused, "Moves a window to an output.",
                 {window(), argument("output", "The name of the output, such as DP-1, or its ID.")}, result("True."),
                 {noWindow(), noOutput(), notSupported("The window cannot move there.")}),
        function("pinToWorkspace", Refused, "Shows a window on one more workspace.", {window(), workspace()},
                 result("True."), {noWindow(), noWorkspace(), notSupported("The workspace is on a different output.")}),
        function("unpinFromWorkspace", Refused, "Takes a window away from one of its workspaces.",
                 {window(), workspace()}, result("True."),
                 {noWindow(), noWorkspace(), notSupported("The window needs at least one workspace.")}),
        function("setWorkspaces", Refused, "Sets all workspaces of a window.",
                 {window(), argument("workspaces", "The numbers, names or UUIDs of the workspaces.")}, result("True."),
                 {noWindow(), noWorkspace(), invalidArgument("The list is empty."),
                  notSupported("The workspaces are on different outputs.")}),
        function("setSticky", Refused, "Shows a window on each workspace, or ends that.",
                 {window(), argument("sticky", "True shows it on each workspace.")}, result("True."),
                 {noWindow(), notSupported("The window cannot change.")}),
        function("setFloating", Refused, "Takes a window out of the layout with its own size, or puts it back.",
                 {window(), argument("floating", "True takes it out.")}, result("True."),
                 {noWindow(), notSupported("The window cannot change.")}),
        function("setFullscreen", Refused, "Makes a window fill the output, or ends that.",
                 {window(), argument("fullscreen", "True: the window fills the output.")}, result("True."),
                 {noWindow(), notSupported("The window cannot change.")}),
        function("setMaximized", Refused, "Makes a window fill the area without the panels, or ends that.",
                 {window(), argument("maximized", "True: the window fills the area.")}, result("True."),
                 {noWindow(), notSupported("The window cannot change.")}),
        function("setShaded", Refused, "Rolls a window up to its title bar, or down again.",
                 {window(), argument("shaded", "True rolls it up.")}, result("True."),
                 {noWindow(), notSupported("The window cannot roll up now.")}),
        function("setMinimized", Refused,
                 "Hides a window, or shows it again. windows.focus also shows it. A tab group changes as one window.",
                 {window(), argument("minimized", "True hides it.")}, result("True."),
                 {noWindow(), notSupported("The window cannot change.")}),
        function("setGeometry", Refused,
                 "Moves a window and changes its size. The numbers are those of the content, without the title bar and "
                 "the border. The size stays in the limits of the app. A tab group changes as one window.",
                 {window(), number("x", "The left edge.", -32768, 32768, "px"),
                  number("y", "The top edge.", -32768, 32768, "px"), number("width", "The width.", 1, 16384, "px"),
                  number("height", "The height.", 1, 16384, "px")},
                 result("True."),
                 {noWindow(), invalidArgument("A number is out of range."),
                  notSupported("No output shows the place, or the window is tiled, maximized or fullscreen, or it has "
                               "no content yet. "
                               "windows.setFloating takes it out of the layout.")}),
        function("raise", Refused,
                 "Puts a window in front of the others that do not stay above it. Its dialogs come with it.",
                 {window()}, result("True."), {noWindow(), notSupported("The window has no content yet.")}),
        function("lower", Refused,
                 "Puts a window behind the others that do not stay below it. A dialog stays in front of its window.",
                 {window()}, result("True."), {noWindow(), notSupported("The window has no content yet.")}),
        function(
            "setProperties", Refused,
            "Changes properties of a window until it closes. A value wins over the window rules. A null gives the "
            "property back to the rules. When one part is wrong, nothing changes. A tab group has the layer of the tab "
            "that "
            "shows.",
            {window(),
             argument("properties",
                      "An object with one or more of keepAbove, keepBelow, noBorder and urgent (true or false), "
                      "opacity (0 to 1) and scrollFactor (0.05 to 10). urgent also ends when the window gets the "
                      "focus.")},
            result("True."),
            {noWindow(), invalidArgument("A property has a different name or a value that is not possible."),
             notSupported("The window has no content yet, window rules cannot change it, it decides about its border "
                          "itself, or it or its modal dialog has the focus, so it cannot be urgent.")},
            Temporary),
        function("setPrivate", Refused, "Hides a window from screen capture, or shows it again.",
                 {window(), argument("isPrivate", "True hides it.")}, result("True."),
                 {noWindow(), notSupported("The window cannot change.")}, Temporary),
    };
}

[[nodiscard]] QList<IpcFunctionInfo> groupFunctions()
{
    const auto group = [] {
        return argument("groupOrWindowId", "The ID of a tab group, such as group:1, or of a window in it.");
    };
    const auto tag = [] {
        return argument("tag", "The tag. Capital letters become small.");
    };
    return {
        function("listGroups", Reduced, "Gives each tab group.", {},
                 result("The groups.",
                        {field("id", "string", "The ID of the group, such as group:1."),
                         field("activeWindow", "string", "The stableId of the window that shows."),
                         field("workspace", "integer", "The number of the workspace."),
                         field("windowCount", "integer", "The number of windows."),
                         field("windows", "array", "The stableId of each window, in the order of the tabs."),
                         field("x", "integer", "", "px"), field("y", "integer", "", "px"),
                         field("width", "integer", "", "px"), field("height", "integer", "", "px")})),
        function("createGroup", Refused,
                 "Makes a tab group with one window. For a window in a group, it gives this group.", {window()},
                 result("The group.", {field("id", "string", "The ID of the group, such as group:1.")}),
                 {noWindow(), notSupported("The window cannot be in a group.")}),
        function("addToGroup", Refused, "Puts a window into a tab group.",
                 {argument("groupOrWindowId",
                           "The ID of a tab group, or of a window. A window with no group gets a new one."),
                  window()},
                 result("True."), {noWindow(), noGroup(), notSupported("The window cannot be in the group.")}),
        function("removeFromGroup", Refused, "Takes a window out of its tab group.", {window()}, result("True."),
                 {noWindow(), noGroup()}),
        function(
            "activateTab", Refused, "Shows a tab of a group.",
            {argument("groupOrWindowId",
                      "The ID of a tab group, or of a window in it. Without windowId, this is the window to show."),
             argument("windowId", "The ID of the window to show.", QString())},
            result("True."), {noWindow(), noGroup(), notSupported("The window is not in this group.")}),
        function("cycleTab", Refused, "Shows the next or the previous tab of a group.",
                 {group(), argument("delta", "The number of tabs to go on. A negative number goes back.", 1)},
                 result("True."), {noGroup(), notSupported("The group has only one window.")}),
        function("addTag", Refused, "Gives a tag to a window.", {window(), tag()}, result("True."),
                 {noWindow(), badTag()}),
        function("removeTag", Refused, "Takes a tag from a window.", {window(), tag()}, result("True."),
                 {noWindow(), invalidArgument("The tag is not possible.")}),
        function("setTags", Refused, "Sets all tags of a window.",
                 {window(), argument("tags", "The tags. An empty list takes all away.")}, result("True."),
                 {noWindow(), badTag()}),
    };
}

[[nodiscard]] QList<IpcFunctionInfo> overlayFunctions()
{
    const auto scratchpad = [] {
        return argument("name",
                        "The name of the scratchpad: 1 to 64 letters from a to z, digits, -, _ and . characters, but "
                        "not . or .. alone. Capital letters become small.");
    };
    const IpcErrorInfo noPortal = error(IpcErrorCode::NoPortal, "There is no such portal.");
    const IpcErrorInfo noScratchpad =
        error(IpcErrorCode::NoScratchpad, "There is no such scratchpad here, or it cannot show now.");
    return {
        function("createPortal", Refused,
                 "Makes a portal, a small live picture of a window. A window has only one: a second call moves it when "
                 "it has a size, and gives it.",
                 {window(), number("x", "The left edge.", {}, {}, "px", -1),
                  number("y", "The top edge.", {}, {}, "px", -1),
                  number("width", "The width from 160 to 960. With 0, Phosphor chooses the place and the size.", {}, {},
                         "px", 0),
                  number("height", "The height from 90 to 540. With 0, Phosphor chooses the place and the size.", {},
                         {}, "px", 0)},
                 result("The portal.", portalFields()),
                 {noWindow(), notSupported("There are 16 portals already, or the window cannot have one.")}),
        function("removePortal", Refused, "Removes a portal.",
                 {argument("portalOrWindowId", "The ID of a portal, such as portal:1, or of its window.")},
                 result("True."), {noPortal}),
        function("togglePortal", Refused, "Makes the portal of a window, or removes it.", {window()}, result("True."),
                 {noWindow(), notSupported("There are 16 portals already, or the window cannot have one.")}),
        function("listPortals", Reduced, "Gives each portal.", {}, result("The portals.", portalFields())),
        function("setPortalGeometry", Refused, "Moves a portal and changes its size.",
                 {argument("portalId", "The ID of a portal, such as portal:1."),
                  number("x", "The left edge.", {}, {}, "px"), number("y", "The top edge.", {}, {}, "px"),
                  number("width", "The width. Phosphor keeps it from 160 to 960.", 1, {}, "px"),
                  number("height", "The height. Phosphor keeps it from 90 to 540.", 1, {}, "px")},
                 result("True."), {noPortal, invalidArgument("The width or the height is not positive.")}),
        function(
            "bindScratchpad", Refused, "Makes a window a scratchpad, a window that a key shows and hides.",
            {scratchpad(), window(),
             choice("scope", "Where the name applies: everywhere, on the workspace of the window, or in a project.",
                    {"global", "workspace", "project"}, QStringLiteral("global")),
             argument("project", "The project for the scope project. An empty text is the active project.", QString())},
            result("True."),
            {noWindow(), invalidArgument(),
             notSupported("The name or the project is not possible, there are 32 scratchpads already, no project is "
                          "active, or the window cannot be one.")}),
        function("unbindScratchpad", Refused, "Ends a scratchpad. Its window stays.", {scratchpad()}, result("True."),
                 {error(IpcErrorCode::NoScratchpad, "There is no such scratchpad.")}),
        function("toggleScratchpad", Refused, "Shows a scratchpad, or hides it.", {scratchpad()}, result("True."),
                 {noScratchpad}),
        function("showScratchpad", Refused, "Shows a scratchpad.", {scratchpad()}, result("True."), {noScratchpad}),
        function("hideScratchpad", Refused, "Hides a scratchpad.", {scratchpad()}, result("True."), {noScratchpad}),
        function("listScratchpads", Reduced, "Gives each scratchpad.", {},
                 result("The scratchpads.",
                        {field("name", "string"), field("scope", "string", "global, workspace or project."),
                         field("project", "string", "The project of the scope project."),
                         field("workspace", "integer", "The number of the workspace of the scope workspace, or 0."),
                         field("windowId", "string", "The stableId of the window."),
                         field("visible", "boolean", "The window shows now.")})),
    };
}

[[nodiscard]] Table windowsTable()
{
    const auto changed = [] {
        return argument("window", "The window, as windows.get gives it.");
    };
    return {
        QStringLiteral("windows"),
        stateFunctions() + groupFunctions() + overlayFunctions(),
        {
            event("windowOpened", "A window opened.", {changed()}, "list"),
            event("windowClosed", "A window closed.", {argument("windowId", "The stableId that the window had.")},
                  "list"),
            event("windowFocused", "Another window has the focus, or none.",
                  {argument("windowId", "The stableId of the window. Empty: no window has the focus.")}, "list"),
            event("windowGeometryChanged", "A window moved or changed its size.", {changed()}, "list"),
            event("windowMetadataChanged",
                  "The title, the icon or other data of a window changed. The event also comes after an unlock.",
                  {changed()}, "list"),
            event("windowStateChanged", "A window changed its state, such as fullscreen or its workspace.", {changed()},
                  "list"),
            event("tabGroupsChanged", "A tab group changed.",
                  {argument("groups", "The groups, as windows.listGroups gives them.")}, "listGroups"),
            event("portalsChanged", "A portal changed.",
                  {argument("portals", "The portals, as windows.listPortals gives them.")}, "listPortals"),
            event("scratchpadsChanged", "A scratchpad changed.",
                  {argument("scratchpads", "The scratchpads, as windows.listScratchpads gives them.")},
                  "listScratchpads"),
            event("stackingChanged", "The windows have another order, or a window came or went.",
                  {argument("order", "windowIds, the stableId of each window from the lowest to the highest.")},
                  "list"),
        },
    };
}

[[nodiscard]] QList<IpcResultField> workspaceFields()
{
    return {
        field("id", "string", "The ID of the workspace until it goes away."),
        field("uuid", "string",
              "The ID of the workspace until it goes away or Phosphor ends. It stays when the number changes."),
        field("number", "integer"),
        field("name", "string", "The name, or empty."),
        field("output", "string", "The name of the output. Empty: the workspace is for all outputs."),
        field("index", "integer", "The place in the row."),
        field("pinned", "boolean", "The workspace stays when it is empty."),
        field("active", "boolean"),
        field("layoutMode", "string",
              "The layout mode that runs: autotile, scroll, snap, luau, default, off, or a loaded placement mode ID."),
        field("parts", "array", "Each part of the outputs with id and layoutMode."),
        field("layoutScriptId", "string", "The tiling algorithm for autotile, the layout script for luau, or empty."),
        field("windowCount", "integer", "The number of windows.")};
}

[[nodiscard]] QList<IpcFunctionInfo> workspaceFunctions()
{
    const auto workspaceName = [](bool isOptional) {
        return argument("name", "The name, at most 128 bytes.",
                        isOptional ? QJsonValue(QString()) : QJsonValue(QJsonValue::Undefined));
    };
    const auto output = [](const char* description) {
        return argument("output", description);
    };
    const IpcErrorInfo longName = invalidArgument("The name is longer than 128 bytes.");
    return {
        function("list", Reduced, "Gives each workspace, in the order of the row.", {},
                 result("The workspaces.", workspaceFields())),
        function("settings", Reduced, "Gives the settings of the workspaces that apply now.", {},
                 result("The settings. While the session is locked, the private fields are absent.",
                        {field("mode", "string", "global: all outputs change together. per-output: each has its own."),
                         field("dynamic", "boolean", "Workspaces come and go with their windows."),
                         field("count", "integer", "The number of workspaces that are always there."),
                         field("wrap", "boolean", "The first workspace comes after the last one."),
                         field("names", "array", "The names from the configuration."),
                         privateField("privateTags", "array", "The tags that workspaces.setTagPrivate hides."),
                         privateField("redactionMode", "string",
                                      "How screen capture hides a private window: omit, blur or blackout.")})),
        function("setMode", Refused, "Sets if all outputs change their workspace together.",
                 {choice("mode", "global: they change together. per-output: each output has its own workspaces.",
                         {"global", "per-output"})},
                 result("True."), {invalidArgument()}, Temporary),
        function("rename", Refused,
                 "Gives a name to a workspace until the session ends. A workspace with a name stays when it is empty.",
                 {workspace(), argument("name", "The name, at most 128 bytes. An empty name takes it away.")},
                 result("True."), {noWorkspace(), longName}, Temporary),
        function("setPinned", Refused, "Keeps a workspace when it is empty, or lets it go.",
                 {workspace(), argument("pinned", "True keeps it.")}, result("True."),
                 {noWorkspace(), notSupported("The workspace cannot change.")}, Temporary),
        function("activate", Refused, "Shows a workspace.", {workspace()}, result("True."),
                 {noWorkspace(), notSupported("The workspace cannot show.")}),
        function("activateOnOutput", Refused,
                 "Shows a workspace on an output. With the mode per-output, the workspace moves there.",
                 {workspace(), output("The name of the output, or its ID. With an empty text, Phosphor chooses.")},
                 result("True."),
                 {noWorkspace(), noOutput(),
                  notSupported("The workspace is the only one of its output, or it cannot show.")}),
        function("moveToOutput", Refused,
                 "Moves a workspace with its windows to an output. The output shows the same workspace as before.",
                 {workspace(), output("The name of the output, or its ID.")}, result("True."),
                 {noWorkspace(), noOutput(),
                  notSupported("The mode is not per-output, or the workspace is the only one of its output.")}),
        function(
            "activateDirection", Refused, "Shows the next workspace in a direction.",
            {choice("direction", "The direction in the row. up and down change nothing.", {"left", "right"}),
             argument("output", "The name of the output, or its ID. With an empty text, Phosphor chooses.", QString()),
             argument("wrap", "True goes from the last workspace to the first one.", false)},
            result("What happened.", {field("changed", "boolean", "False: the row ends here.")}),
            {noOutput(), invalidArgument()}),
        function(
            "create", Refused,
            "Makes a workspace. With dynamic workspaces and no name, it gives the empty one at the end of the row.",
            {workspaceName(true)}, result("The workspace.", workspaceFields()), {longName}),
        function(
            "createOnOutput", Refused, "Makes a workspace on an output, as workspaces.create.",
            {workspaceName(false), output("The name of the output, or its ID. With an empty text, Phosphor chooses.")},
            result("The workspace.", workspaceFields()), {noOutput(), longName}),
        function(
            "remove", Refused, "Removes a workspace. Its windows go to another one.", {workspace()}, result("True."),
            {noWorkspace(),
             notSupported("It is the last workspace, or the last one of its output, or the configuration names it.")}),
    };
}

[[nodiscard]] QList<IpcFunctionInfo> layoutAndTagFunctions()
{
    const auto output = [] {
        return argument("output", "The name of the output, or its ID. An empty text is all outputs.", QString());
    };
    const IpcErrorInfo notSaved =
        error(PhosphorIpc::ErrorCode::WriteFailed, "The placement engine did not save the mode in its rules.");
    const IpcErrorInfo badName = invalidArgument(
        "A tag is not possible, or there are 64 tags. A tag has 1 to 48 letters from a to z, digits, -, _ and . "
        "characters.");
    return {
        function(
            "setLayoutMode", Refused,
            "Sets how a workspace places its windows. The settings or a rule can stop the mode on a screen, and "
            "autotile needs an algorithm. workspaces.layoutMode gives the mode that runs on the main screen of the "
            "workspace and on each part.",
            {workspaceOrActive(false),
             argument("mode",
                      "One of autotile, scroll, snap, luau, off, default, or a loaded placement mode ID from "
                      "modes.list. default uses the mode from settings."),
             argument("scriptId",
                      "The tiling algorithm for autotile, or the layout script for luau. Leave it empty for the other "
                      "modes.",
                      QString())},
            result("True."),
            {noWorkspace(), invalidArgument("The mode is not possible, or scriptId does not fit the mode."),
             error(PhosphorIpc::ErrorCode::NotSupported, "The placement mode is disabled or stopped by a rule."),
             notSaved},
            Saved),
        function(
            "layoutMode", Refused,
            "Gives the layout mode of a workspace. The event workspacesUpdated also tells another mode.",
            {workspaceOrActive(false)},
            result("The mode.",
                   {field("workspace", "integer", "The number of the workspace."), field("uuid", "string"),
                    field("mode", "string", "The mode that runs."),
                    field("parts", "array", "Each part of the outputs with id and layoutMode."),
                    field("assignedMode", "string", "The mode that the workspace has. default: the settings tell."),
                    field("scriptId", "string",
                          "The tiling algorithm for autotile, the layout script for luau, or empty.")}),
            {noWorkspace()}),
        function("cycleLayoutMode", Refused, "Changes a workspace to the next layout mode.", {workspaceOrActive(true)},
                 result("True."), {noWorkspace(), notSaved}, Saved),
        function("listTags", Reduced, "Gives the tags and those that are active.", {output()},
                 result("The tags.",
                        {field("tags", "array", "Each tag of the session."),
                         field("activeTags", "array",
                               "The active tags of the output. With an empty output and the mode per-output, "
                               "perOutputActiveTags has the tags of each output."),
                         field("tagViewActive", "boolean", "The output shows the windows of its tags."),
                         field("perOutputActiveTags", "object", "The active tags for each name of an output.")}),
                 {noOutput()}),
        function("setActiveTags", Refused, "Shows the windows with one of these tags, from all workspaces.",
                 {argument("tags", "The tags. An empty list goes back to the workspace."), output()}, result("True."),
                 {noOutput(), badName}, Temporary),
        function("toggleActiveTag", Refused, "Adds a tag to the active ones, or takes it away.",
                 {argument("tag", "The tag. Capital letters become small."), output()}, result("True."),
                 {noOutput(), badName}, Temporary),
        function("clearActiveTags", Refused, "Goes back from the tags to the workspace.", {output()}, result("True."),
                 {noOutput()}),
        function("setTagPrivate", Refused, "Hides the windows with a tag from screen capture, or shows them again.",
                 {argument("tag", "The tag. Capital letters become small."), argument("isPrivate", "True hides them.")},
                 result("True."), {badName}, Temporary),
        function("privateTags", Refused,
                 "Gives the tags that workspaces.setTagPrivate hides. The event settingsChanged also tells other ones.",
                 {}, result("The tags.")),
        function("setPrivacyRedactionMode", Refused, "Sets how screen capture hides a private window.",
                 {choice("mode", "omit leaves the window out, blur blurs it, and blackout makes it black.",
                         {"omit", "blur", "blackout"})},
                 result("True."), {invalidArgument()}, Temporary),
        function("privacyRedactionMode", Refused,
                 "Gives how screen capture hides a private window. The event settingsChanged also tells another mode.",
                 {}, result("The mode.", {field("mode", "string", "omit, blur or blackout.")})),
        // A shell that starts again behind the lock needs its workspaces.
        function(
            "liveSnapshot", Reduced, "Gives in one answer all that a shell shows.", {},
            result(
                "The state. While the session is locked, no window has its title, tag or description.",
                {field("activeWorkspace", "integer", "The number of the active workspace."),
                 field("activeOutput", "string",
                       "The name of the output of the active window, or of the one below the pointer when no "
                       "window is active."),
                 field("activeProject", "string", "The name of the active project, or empty."),
                 field("workspaces", "array", "The workspaces, as workspaces.list gives them."),
                 field("tags", "object", "The tags, as workspaces.listTags gives them."),
                 field("windows", "array", "The windows, with a part of the fields of windows.list."),
                 privateField("windows.title", "string", "The title."),
                 privateField("windows.windowTag", "string", "The tag that the app gave the window."),
                 privateField("windows.windowDescription", "string", "The description that the app gave the window."),
                 field("tabGroups", "array", "The tab groups, as windows.listGroups without their places."),
                 field("portals", "array", "The portals, as windows.listPortals gives them."),
                 field("scratchpads", "array", "The scratchpads, as windows.listScratchpads gives them."),
                 field("fullscreenOutputs", "array", "The names of the outputs that show a fullscreen window now.")})),
    };
}

[[nodiscard]] Table workspacesTable()
{
    return {
        QStringLiteral("workspaces"),
        workspaceFunctions() + layoutAndTagFunctions(),
        {
            event("workspaceChanged", "Another workspace is active.",
                  {argument("workspace", "The workspace, as workspaces.list gives it.")}, "list"),
            event("activeOutputChanged",
                  "The pointer went to another output while no window is active. windows.windowFocused tells that "
                  "another window is active.",
                  {argument("output", "The name of the output.")}, "liveSnapshot"),
            event("workspacesUpdated",
                  "A workspace came, went or changed, also its layout mode. The event also comes when the active or "
                  "the private tags change. tagsChanged and settingsChanged have their data.",
                  {argument("workspaces", "The workspaces, as workspaces.list gives them.")}, "list"),
            event("tagsChanged", "A new tag came, or other tags are active.",
                  {argument("tags", "The tags, as workspaces.listTags gives them for no output.")}, "listTags"),
            event("settingsChanged",
                  "The settings of the workspaces, the private tags or the redaction mode changed. A change while the "
                  "session is locked gives the event again after the unlock, with the private fields.",
                  {argument("settings", "The settings, as workspaces.settings gives them.")}, "settings"),
        },
    };
}

} // namespace

QList<Table> windowTables()
{
    return {windowsTable(), workspacesTable()};
}

} // namespace Phosphor::IpcTables
