// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/IpcTableRows.h>

namespace Phosphor::IpcTables {

namespace {

[[nodiscard]] Table accessibilityTable()
{
    const auto setter = [](const char* name, const char* description, const QList<IpcArgumentInfo>& arguments = {},
                           const QList<IpcErrorInfo>& errors = {}) {
        return function(name, Allowed, description, arguments, result("True."), errors, Temporary);
    };
    return {
        QStringLiteral("accessibility"),
        {
            function("status", Allowed, "Gives the magnifier, the color filters and the input method.", {},
                     result("The state.",
                            {field("zoom", "number", "The factor of the magnifier. 1: it is off."),
                             field("zoomStep", "number", "The change of the factor for one step."),
                             field("zoomTracking", "string", "centered, proportional or push."),
                             field("followPointer", "boolean", "The magnifier follows the pointer."),
                             field("centerX", "number", "The center of the magnifier, from 0 (left) to 1 (right)."),
                             field("centerY", "number", "The center of the magnifier, from 0 (top) to 1 (bottom)."),
                             field("invertColors", "boolean"), field("grayscale", "boolean"),
                             field("reducedMotion", "boolean"),
                             field("activePostPass", "boolean", "The magnifier or a color filter changes the picture."),
                             field("inputMethodBound", "boolean", "An input method runs."),
                             field("inputMethodActive", "boolean", "The input method has a text field."),
                             field("inputPopupCount", "integer", "The number of windows of the input method.")})),
            setter("setZoom", "Sets the factor of the magnifier.",
                   {number("factor", "The factor. 1 turns the magnifier off.", 1, 16)}, {invalidArgument()}),
            setter("zoomIn", "Makes the picture larger by one step."),
            setter("zoomOut", "Makes the picture smaller by one step."),
            setter("resetZoom", "Turns the magnifier off."),
            setter("setZoomStep", "Sets the change of the factor for one step.",
                   {number("step", "The change.", 0.05, 4)}, {invalidArgument()}),
            setter("setZoomTracking", "Sets how the magnifier follows the pointer.",
                   {choice("mode",
                           "centered keeps the pointer in the center. proportional moves with the place of the pointer "
                           "on the output. push moves when the pointer reaches the edge.",
                           {"centered", "proportional", "push"})},
                   {invalidArgument()}),
            setter("setZoomCenter", "Sets the center of the magnifier.",
                   {number("centerX", "From left to right.", 0, 1), number("centerY", "From top to bottom.", 0, 1)},
                   {invalidArgument()}),
            setter("setFollowPointer", "Sets if the magnifier follows the pointer.",
                   {argument("follow", "True: it follows the pointer.")}),
            setter("setInvertColors", "Turns the inverted colors on or off.",
                   {argument("enabled", "True turns them on.")}),
            setter("setGrayscale", "Turns the picture with no colors on or off.",
                   {argument("enabled", "True turns it on.")}),
            setter("setReducedMotion", "Sets if the animations are short or absent.",
                   {argument("enabled", "True: Phosphor shows less motion.")}),
        },
        {
            event("changed",
                  "The magnifier, a color filter or the reduced motion changed. A center that follows the pointer and "
                  "the input method give no event.",
                  {argument("status", "The state, as accessibility.status gives it.")}, "status"),
        },
    };
}

[[nodiscard]] Table effectsTable()
{
    const auto window = [] {
        return argument("windowId", "The ID of a window, or active for the window with the focus.");
    };
    return {
        QStringLiteral("effects"),
        {
            function(
                "status", Allowed, "Gives the settings and the state of the effects.", {},
                result("The state. The fields with a number of packs, curves or rules need the placement engine.",
                       {field("animationsEnabled", "boolean"),
                        field("reducedMotion", "boolean", "Phosphor shows less motion."),
                        field("blurEnabled", "boolean", "The background of a transparent window is blurred."),
                        field("blurRadiusPx", "integer", "", "px"),
                        field("blurStrength", "number", "From 0 to 1."),
                        field("blurNoise", "number"),
                        field("blurBrightness", "number"),
                        field("blurContrast", "number"),
                        field("blurSaturation", "number"),
                        field("analyticShadows", "boolean", "Phosphor draws the shadows of the windows."),
                        field("wobblyEnabled", "boolean", "A window wobbles when it moves."),
                        field("wobblyStiffness", "number"),
                        field("wobblyDrag", "number"),
                        field("layoutTransitionMs", "integer", "The time of a change of the layout.", "ms"),
                        field("workspaceSwitchMs", "integer", "The time of a change of the workspace.", "ms"),
                        field("windowAnimMs", "integer", "The time in which a window opens or closes.", "ms"),
                        field("overviewActive", "boolean", "The overview is open."),
                        field("overviewProgress", "number", "From 0 (closed) to 1 (open)."),
                        field("overviewAnimating", "boolean", "The overview opens or closes now."),
                        field("selectedWorkspace", "string", "The UUID of the workspace that is selected or active."),
                        field("selectedWorkspaceNumber", "integer", "The number of this workspace."),
                        field("activeEffects", "boolean", "An effect draws now."),
                        field("tabGroupCount", "integer", "The number of tab groups."),
                        field("activePointerTrail", "boolean", "A trail of the pointer shows now."),
                        field("ruleCount", "integer", "The number of window rules."),
                        field("curveCount", "integer", "The number of motion curves."),
                        field("animationPackCount", "integer", "The number of packs for animations."),
                        field("surfacePackCount", "integer", "The number of packs for windows."),
                        field("pausedSurfaceViews", "integer", "The number of windows whose pack does not move now."),
                        field("pointerPackCount", "integer", "The number of packs for the pointer.")})),
            function("packs", Allowed,
                     "Gives the IDs of the shader packs and the motion curves. The event reloaded tells that the packs "
                     "changed.",
                     {},
                     result("The IDs.",
                            {field("animation", "array", "The packs for animations."),
                             field("surface", "array", "The packs for windows."),
                             field("pointer", "array", "The packs for the pointer."),
                             field("curves", "array", "The motion curves.")})),
            function("windowEffects", Refused,
                     "Gives what the rules and effects do with a window. The event windows.windowStateChanged tells "
                     "another opacity, scrollFactor, keepAbove, keepBelow or noBorder, and the event reloaded tells "
                     "that the rules were loaded again. No event tells another one of the other fields alone, because "
                     "Phosphor has no signal for them.",
                     {window()},
                     result("The state of the window. surfacePath and viewTimePaused need the placement engine.",
                            {field("opacity", "number", "From 0 to 1."),
                             field("scrollFactor", "number", "The factor of the scroll speed."),
                             field("keepPlacement", "boolean", "The placement engine leaves the window alone."),
                             field("animationsExcluded", "boolean", "The window has no animations."),
                             field("decorationsExcluded", "boolean", "The window has no decorations."),
                             field("keepAbove", "boolean"), field("keepBelow", "boolean"), field("noBorder", "boolean"),
                             field("ruleShielded", "boolean", "No rule can change the window, as for the lock screen."),
                             field("surfacePath", "string", "The place of the window in the tree of the packs."),
                             field("viewTimePaused", "boolean", "The pack of the window does not move now.")}),
                     {noWindow()}),
            function("reloadRules", Refused,
                     "Applies the window rules and the effect settings of the placement engine again. It reads no "
                     "file: config.reloadEngine does.",
                     {}, result("True."),
                     {error(PhosphorIpc::ErrorCode::Unavailable, "The placement engine is not available.")}),
            // Only to close it.
            function("setOverview", Reduced,
                     "Opens or closes the overview. While the session is locked, it can only close.",
                     {argument("active", "True opens it.")}, result("True.")),
            function("toggleOverview", Refused, "Opens the overview, or closes it.", {},
                     result("True: the overview is open now.")),
            function(
                "overviewState", Allowed, "Gives the state of the overview.", {},
                result(
                    "The state.",
                    {field("active", "boolean", "The overview is open."),
                     field("overviewActive", "boolean", "The same as active."),
                     field("progress", "number", "From 0 (closed) to 1 (open)."),
                     field("overviewProgress", "number", "The same as progress."),
                     field("animating", "boolean", "The overview opens or closes now."),
                     field("selectedWorkspace", "string", "The UUID of the workspace that is selected or active."),
                     field("selectedWorkspaceName", "string", "The name of this workspace."),
                     field("selectedWorkspaceNumber", "integer", "The number of this workspace."),
                     field("hoveredWorkspace", "string", "The UUID of the workspace below the pointer, or empty."),
                     field("hoveredWindowId", "string", "The stableId of the window below the pointer, or empty.")})),
            function("setWobbly", Refused, "Sets if a window wobbles when it moves.",
                     {argument("enabled", "True: it wobbles.")}, result("True."), {}, Temporary),
            function("setAnimations", Refused, "Turns the animations on or off.",
                     {argument("enabled", "True turns them on.")}, result("True."),
                     {notSupported("The test mode keeps the animations off.")}, Temporary),
            function("setBlur", Refused, "Sets the blur behind transparent windows.",
                     {argument("enabled", "True turns it on."),
                      number("radiusPx", "The radius from 0 to 64. -1 keeps the present one.", -1, 64, "px", -1),
                      number("strength", "The strength from 0 to 1. -1 keeps the present one.", -1, 1, "", -1)},
                     result("True."), {invalidArgument()}, Temporary),
        },
        {
            event("overviewChanged", "The overview opened or closed.",
                  {argument("active", "True: the overview is open.")}, "overviewState"),
            event("statusChanged",
                  "The settings of the animations, the blur, the shadows or the wobbly windows changed.",
                  {argument("status", "The state, as effects.status gives it.")}, "status"),
            event("reloaded", "The window rules were loaded again, or the effect packs changed.",
                  {argument("status", "The state, as effects.status gives it.")}, "status"),
        },
    };
}

[[nodiscard]] Table inputTable()
{
    return {
        QStringLiteral("input"),
        {
            function(
                "devices", Allowed, "Gives each input device.", {},
                result("The devices.",
                       {field("sysname", "string", "The name of the device in the kernel, such as event3."),
                        field("name", "string"), field("type", "string"), field("vendorId", "integer"),
                        field("productId", "integer"), field("hasPointer", "boolean"), field("hasKeyboard", "boolean"),
                        field("hasTouch", "boolean"), field("hasTablet", "boolean"), field("hasGesture", "boolean"),
                        field("settings", "object",
                              "The settings that count for the device, with their names in the configuration. An "
                              "entry of input.devices wins over the settings of the type.")})),
            function("cursorThemes", Allowed,
                     "Gives the names of the installed cursor themes. No event tells another answer, because Phosphor "
                     "reads the folders only for this call.",
                     {}, result("The names.")),
            function(
                "status", Allowed, "Gives the state of the keyboard, the pointer, the cursor and touch screens.", {},
                result("The state.",
                       {field("layoutIndex", "integer", "The active keyboard layout, from 0."),
                        field("layoutCount", "integer", "The number of keyboard layouts."),
                        field("layoutName", "string", "The name of the active keyboard layout."),
                        field("layouts", "array", "The names of all keyboard layouts, in index order."),
                        field("pointerX", "number", "The place of the pointer.", "px"),
                        field("pointerY", "number", "The place of the pointer.", "px"), field("cursorTheme", "string"),
                        field("cursorSize", "integer", "", "px"), field("cursorHiddenByTyping", "boolean"),
                        field("cursorHiddenByInactivity", "boolean"),
                        field("cursorHardwarePolicy", "string", "auto or software."),
                        field("middleClickPaste", "boolean", "The middle button pastes the selection."),
                        field("focusStealingPrevention", "string", "none, low, medium, high or extreme."),
                        field("hasTouch", "boolean", "True when a touch screen or virtual touch device is active."),
                        field("touchDeviceCount", "integer", "The number of connected touch devices."),
                        field("activeTouchPoints", "integer", "The number of active touch points."),
                        field("touch", "object",
                              "outputName, hasCalibrationMatrix and calibrationMatrix (when set) of input.touch.")})),
            function("setLayoutGroup", Allowed, "Changes to a keyboard layout.",
                     {number("group", "The layout, from 0 to layoutCount - 1 of input.status.", 0, {})},
                     result("True."), {invalidArgument("There is no such layout.")}, Temporary),
            function("nextLayout", Allowed, "Changes to the next keyboard layout. After the last one comes the first.",
                     {}, result("What happened.", {field("changed", "boolean", "False: there is only one layout.")}),
                     {}, Temporary),
            function("previousLayout", Allowed,
                     "Changes to the keyboard layout before. Before the first one comes the last.", {},
                     result("What happened.", {field("changed", "boolean", "False: there is only one layout.")}), {},
                     Temporary),
        },
        {
            event(
                "layoutChanged",
                "Another keyboard layout is active: after a call, a key binding, a key of the layout, or a change to a "
                "window with a layout of its own.",
                {argument("layout", "index and name of the layout.")}, "status"),
            event("statusChanged",
                  "A setting or touch state in input.status changed. This covers keyboard layouts, cursor theme, size, "
                  "hardware policy, middleClickPaste, focusStealingPrevention, touch, hasTouch and touchDeviceCount. "
                  "The other fields give no event.",
                  {argument("status", "The state, as input.status gives it.")}, "status"),
            event("deviceAdded", "An input device came.",
                  {argument("device", "The device, as input.devices gives it.")}, "devices"),
            event("deviceRemoved", "An input device went away.",
                  {argument("device", "id (the sysname that the device had) and name.")}, "devices"),
        },
    };
}

[[nodiscard]] QList<IpcResultField> outputFields()
{
    return {field("id", "string", "The ID of the output until it goes away."),
            field("name", "string", "The connector, such as DP-1."),
            field("description", "string"),
            field("make", "string"),
            field("model", "string"),
            field("serial", "string"),
            field("x", "integer", "The place in the layout of all outputs.", "px"),
            field("y", "integer", "The place in the layout of all outputs.", "px"),
            field("width", "integer", "The size after the scale.", "px"),
            field("height", "integer", "The size after the scale.", "px"),
            field("pixelWidth", "integer", "The size of the mode.", "px"),
            field("pixelHeight", "integer", "The size of the mode.", "px"),
            field("refreshMilliHz", "integer", "The refresh rate.", "mHz"),
            field("modes", "array",
                  "Each mode with width, height, refreshMilliHz, preferred and custom. outputs.addCustomMode adds a "
                  "custom one."),
            field("scale", "number"),
            field("wlScale", "integer", "The scale for apps that take only whole numbers."),
            field("transform", "string", "The rotation, as outputs.setTransform takes it."),
            field("enabled", "boolean", "The output is on."),
            field("fullscreen", "boolean", "A fullscreen window covers the output."),
            field("powered", "boolean",
                  "The output shows a picture. False: it is off, or a command or the idle time made it dark."),
            field("primary", "boolean"),
            field("mirrorOf", "string", "The name of the output that this one shows. Empty: it is no mirror."),
            field("vrrCapable", "boolean", "The output can change its refresh rate (VRR)."),
            field("adaptiveSync", "boolean", "The output changes its refresh rate now."),
            field("vrrMode", "string", "The VRR mode of all outputs."),
            field("vrrOverride", "string", "The VRR mode of this output, or inherit."),
            field("directScanoutOverride", "string", "on, off or inherit."),
            field("vfrOverride", "string", "on, off or inherit."),
            field("allowTearing", "boolean", "A fullscreen app can show a frame before the output is ready."),
            field("asyncPageFlip", "boolean", "The hardware can show such a frame."),
            field("hdrCapable", "boolean"),
            field("hdrEnabled", "boolean"),
            field("hdrMinLuminanceNits", "number", "The darkest value.", "nits"),
            field("hdrMaxLuminanceNits", "number", "The brightest value.", "nits"),
            field("sdrBrightnessNits", "number", "The brightness of normal content in HDR.", "nits"),
            field("nightLight", "boolean", "The night light can change the colors of this output."),
            field("usableArea", "object", "x, y, width and height of the area without panels, relative to the output."),
            field("exclusiveInsets", "object", "top, bottom, left and right: the space of the panels.")};
}

[[nodiscard]] Table outputsTable()
{
    const auto output = [] {
        return argument("output", "The name of an output, such as DP-1, or its ID.");
    };
    // The configuration file has the values that last. A new start of Phosphor, or a reload of the file, applies them.
    const auto setter = [&output](const char* name, const char* description, const QList<IpcArgumentInfo>& arguments,
                                  const QList<IpcErrorInfo>& errors) {
        return function(name, Refused, description, QList<IpcArgumentInfo>{output()} + arguments, result("True."),
                        QList<IpcErrorInfo>{noOutput()} + errors, Temporary);
    };
    const auto terminal = [] {
        return error(PhosphorIpc::ErrorCode::Unavailable,
                     "Another virtual terminal is active, so the outputs cannot change.");
    };
    const auto override = [](const char* description) {
        return choice("mode", description, {"inherit", "on", "off"});
    };
    return {
        QStringLiteral("outputs"),
        {
            function("list", Allowed, "Gives each output.", {}, result("The outputs.", outputFields())),
            setter("setMode", "Sets the size and the refresh rate of an output.",
                   {number("width", "The width.", 1, 16384, "px"), number("height", "The height.", 1, 16384, "px"),
                    number("refreshMilliHz", "The refresh rate.", 1, {}, "mHz", 60000)},
                   {invalidArgument(), notSupported("The output is off, or cannot use this mode."), terminal()}),
            setter("setScale", "Sets the scale of an output.", {number("scale", "The scale.", 0.1, 16)},
                   {invalidArgument(), notSupported("The scale cannot change.")}),
            setter("setTransform", "Turns or mirrors the picture of an output.",
                   {choice("transform", "The rotation in degrees. flipped also mirrors the picture.",
                           {"normal", "90", "180", "270", "flipped", "flipped-90", "flipped-180", "flipped-270"})},
                   {invalidArgument(), notSupported("The rotation cannot change.")}),
            setter("setPosition", "Moves an output in the layout of all outputs.",
                   {number("x", "The left edge.", {}, {}, "px"), number("y", "The top edge.", {}, {}, "px")},
                   {notSupported("The position cannot change.")}),
            setter("setEnabled",
                   "Turns an output on or off. Its windows go to another output. outputs.setPower only makes it dark.",
                   {argument("enabled", "True turns it on.")},
                   {notSupported("The hardware refused the change, or no other output is on."), terminal()}),
            setter("setHdr", "Turns HDR on or off.", {argument("enabled", "True turns it on.")},
                   {notSupported("The output has no HDR, or the change failed.")}),
            setter("setSdrBrightness", "Sets the brightness of normal content in HDR.",
                   {number("nits", "The brightness.", 80, 600, "nits")},
                   {invalidArgument(), notSupported("The change failed.")}),
            setter("setPrimary", "Makes an output the primary one.", {},
                   {notSupported("The output cannot be the primary one.")}),
            setter("setMirror", "Shows the picture of another output on an output.",
                   {argument("sourceOutput", "The name of the other output. An empty name ends the mirror.")},
                   {notSupported("The other output cannot be the source.")}),
            setter("setVrr", "Sets when one output changes its refresh rate (VRR).",
                   {choice("mode",
                           "off is never, on is always, fullscreen and on-demand only while a fullscreen window shows. "
                           "inherit takes the setting display.vrr.",
                           {"inherit", "off", "fullscreen", "on", "on-demand"})},
                   {invalidArgument(), notSupported("The change failed.")}),
            setter("setDirectScanout", "Sets if a fullscreen window can go to one output directly.",
                   {override("inherit takes the value of the configuration.")},
                   {invalidArgument(), notSupported("The change failed.")}),
            setter("setVfr",
                   "Sets if one output lets Phosphor draw nothing while nothing changes. Phosphor stops only when each "
                   "output lets it.",
                   {override("inherit takes the value of the configuration.")},
                   {invalidArgument(), notSupported("The change failed.")}),
            setter("setColorManagement", "Sets the HDR range and the night light of an output.",
                   {number("hdrMinLuminance", "The darkest value.", 0, 100, "nits"),
                    number("hdrMaxLuminance", "The brightest value, not below the darkest one. 0: no value.", 0, 10000,
                           "nits"),
                    argument("nightLight", "True: the night light can change the colors.")},
                   {invalidArgument(), notSupported("The change failed.")}),
            setter("addCustomMode", "Adds a mode to an output. outputs.setMode can then use it.",
                   {number("width", "The width.", 320, 16384, "px"), number("height", "The height.", 200, 16384, "px"),
                    number("refreshMilliHz", "The refresh rate.", 1000, 1000000, "mHz")},
                   {invalidArgument(), notSupported("The output cannot use this mode.")}),
            setter("removeCustomMode",
                   "Removes a custom mode. One of the configuration file comes back later, for example at a reload.",
                   {number("width", "The width.", 320, 16384, "px"), number("height", "The height.", 200, 16384, "px"),
                    number("refreshMilliHz", "The refresh rate.", 1000, 1000000, "mHz")},
                   {invalidArgument(),
                    notSupported(
                        "The output has no such mode, uses it or can go back to it, or its monitor reports it.")}),
            function(
                "setPower", Allowed,
                "Makes outputs dark, or turns them on again. The windows stay on them. An output that cannot sleep "
                "shows black, and its backlight stays on. When the last output with a picture goes away, the dark "
                "ones come on.",
                {argument("on", "True turns them on."),
                 argument("output", "The name of an output, such as DP-1, or its ID. Empty: all outputs.", QString()),
                 argument("wake",
                          "True: the next key press, click or movement turns them on. False: input does not, but "
                          "another command or the end of a sleep does. While the session is locked, input always turns "
                          "them on.",
                          true)},
                result("True."), {noOutput(), notSupported("The output is off, or the hardware refused.")}, Temporary),
            function(
                "layers", Allowed,
                "Gives each surface of a panel, a wallpaper or another part of the shell. The event outputChanged "
                "tells that they leave other space for the windows. No event tells another change, because Phosphor "
                "has no signal for these surfaces.",
                {argument("output", "The name of an output, such as DP-1, or its ID. Empty: all outputs.", QString())},
                result("The surfaces.",
                       {field("output", "string", "The name of the output."),
                        field("layer", "string", "background, bottom, top or overlay."),
                        field("namespace", "string", "The name that the program gives the surface."),
                        field("geometry", "object", "x, y, width and height, relative to the output."),
                        field("exclusiveZone", "integer",
                              "The space that windows leave free. -1: the surface ignores the space of others.", "px"),
                        field("keyboard", "string", "none, exclusive or on-demand.")}),
                {noOutput()}),
            function(
                "configure", Refused,
                "Changes several outputs in one step. All changes apply, or none. The old state comes back unless "
                "outputs.confirm comes in time, also when the caller is gone. What the user changed since then stays. "
                "A second "
                "call starts the time again.",
                {argument("changes",
                          "A list of objects. output is the name or the ID. The other members are optional. enabled "
                          "and hdr are true or false, and primary can only be true. mode has width, height and "
                          "refreshMilliHz, which is 60000 without a value. position has x and y, and ends a mirror. "
                          "mirror is the name of the output to show, or empty. transform is as in "
                          "outputs.setTransform, and vrr as in outputs.setVrr. scale and sdrBrightness are numbers."),
                 argument("test", "True checks the changes and applies nothing.", false),
                 argument("persist",
                          "True keeps the changes for this set of monitors after outputs.confirm. A value of the "
                          "configuration file still wins at the next start.",
                          false),
                 number(
                     "revertAfter",
                     "The time to confirm. 0: the changes need no confirmation, and one that waits is confirmed too.",
                     0, 3600, "s", 15)},
                result("What happened.",
                       {field("applied", "boolean", "False: it was a test."),
                        field("revertsInSeconds", "integer", "The time to confirm. 0: no confirmation is necessary.",
                              "s")}),
                {invalidArgument("A change is not possible, or no output would stay on. The detail has output and "
                                 "field."),
                 noOutput(),
                 notSupported("The monitor or the hardware cannot do it, or this session keeps no changes. The detail "
                              "has output and field if one is the reason."),
                 terminal(), error(PhosphorIpc::ErrorCode::WriteFailed, "The changes apply, but are not in the file.")},
                Temporary),
            function("confirm", Refused, "Keeps the changes of outputs.configure or outputs.applyProfile.", {},
                     result("True."),
                     {error(IpcErrorCode::NothingToConfirm, "No change waits for it."),
                      error(PhosphorIpc::ErrorCode::Unavailable,
                            "The monitors changed after the call, so the file does not keep the changes."),
                      error(PhosphorIpc::ErrorCode::WriteFailed,
                            "The changes apply, but are not in the file. A display profile goes back instead."),
                      error(IpcErrorCode::InvalidConfig,
                            "The configuration file has a mistake, so it cannot keep the display profile.")},
                     Temporary),
            function("profiles", Refused, "Gives each display profile of the configuration.", {},
                     result("The display profiles.",
                            {field("name", "string", "The name of the profile."),
                             field("active", "boolean", "The outputs use this profile."),
                             field("matches", "boolean",
                                   "Each connected monitor has an entry in the profile, and each entry has its "
                                   "monitor.")}),
                     {error(PhosphorIpc::ErrorCode::Unavailable, "There is no configuration.")}),
            function(
                "applyProfile", Refused,
                "Changes the outputs to a display profile in one step. The old state comes back unless "
                "outputs.confirm comes in time. The confirmation makes the profile the active one in the configuration "
                "file. A second call starts the time again, and a call of outputs.configure takes the place of the "
                "profile. config.set with activeDisplayProfile also changes the profile, but it saves at once, the old "
                "state does not come back, and its answer does not name the monitors that are not connected.",
                {argument("name",
                          "The name of the profile. Empty: the outputs of the configuration without a profile."),
                 number("revertAfter", "The time to confirm. 0: the profile is saved at once.", 0, 3600, "s", 15)},
                result(
                    "What happened.",
                    {field("revertsInSeconds", "integer", "The time to confirm. 0: no confirmation is necessary.", "s"),
                     field("missing", "array",
                           "The monitors of the profile that are not connected. The others have their values.")}),
                {error(IpcErrorCode::NoProfile, "There is no profile with this name."),
                 invalidArgument("The profile has no entry for a connected monitor, turns every connected monitor off, "
                                 "or has values that do not work together. Nothing changed."),
                 notSupported("The monitor or the hardware cannot do it, or this session uses no configuration file."),
                 terminal(),
                 error(IpcErrorCode::InvalidConfig,
                       "Without a time: the configuration file has a mistake. The old state is back."),
                 error(PhosphorIpc::ErrorCode::WriteFailed,
                       "Without a time: the file cannot change. The old state is back.")},
                Saved),
            function("saveProfile", Refused,
                     "Saves the present state of the connected monitors as a display profile. The profile does not "
                     "become the active one. outputs.applyProfile does that.",
                     {argument("name", "The name of the profile, with 1 to 64 characters."),
                      argument("replace",
                               "True replaces a profile that has this name. This removes the entries of monitors that "
                               "are not connected, also those that you wrote.",
                               false)},
                     result("True."),
                     {invalidArgument("The name is not possible, or a profile has it already."), noOutput(),
                      notSupported("This session uses no configuration file."),
                      error(IpcErrorCode::InvalidConfig, "The configuration file has a mistake. It did not change."),
                      error(PhosphorIpc::ErrorCode::WriteFailed, "The file cannot change."),
                      error(PhosphorIpc::ErrorCode::Unavailable,
                            "There is no configuration, or a change waits for outputs.confirm and this is the active "
                            "profile.")},
                     Saved),
        },
        {
            event("outputAdded", "An output came.", {argument("output", "The output, as outputs.list gives it.")},
                  "list"),
            event("outputChanged", "An output changed.", {argument("output", "The output, as outputs.list gives it.")},
                  "list"),
            event("configurationReverted",
                  "Nobody confirmed the changes of outputs.configure or outputs.applyProfile, so the old state is "
                  "back.",
                  {argument("state", "outputs has the name of each output that changed.")}, "list"),
            event("profileChanged",
                  "Another display profile is the active one. This event does not come before the confirmation.",
                  {argument("profile", "name is the name of the profile, or empty without a profile.")}, "profiles"),
            event("outputRemoved", "An output went away.", {argument("output", "id and name that the output had.")},
                  "list"),
        },
    };
}

// Only with --test-mode, so docs/phosphorctl.md does not have it. A test also takes pictures of the lock screen.
[[nodiscard]] Table testTable()
{
    const auto output = [](const char* description) {
        return argument("output", description, QString());
    };
    const IpcErrorInfo noRenderer = error(PhosphorIpc::ErrorCode::Unavailable, "There is no renderer.");
    return {
        QStringLiteral("test"),
        {
            function("capture", Allowed, "Takes a picture of an output.",
                     {output("The name of the output. An empty name is the first one that is on."),
                      argument("pngPath", "The PNG file to write. An empty path writes none.", QString())},
                     result("The picture.",
                            {field("ok", "boolean"), field("output", "string"), field("width", "integer", "", "px"),
                             field("height", "integer", "", "px"), field("path", "string"),
                             field("sha256", "string", "The hash of the pixels.")}),
                     {noRenderer, noOutput(), error(PhosphorIpc::ErrorCode::WriteFailed, "The file was not written."),
                      error(PhosphorIpc::ErrorCode::CallFailed, "The picture could not be read.")}),
            function("dump", Reduced, "Gives the state of the compositor and the renderer.", {},
                     result("The state. While the session is locked, no window has its title, tag or description.",
                            {field("socket", "string", "The name of the Wayland socket."), field("debugMode", "string"),
                             field("outputs", "array"), field("views", "array", "The windows."),
                             privateField("views.title", "string", "The title."),
                             privateField("views.windowTag", "string", "The tag that the app gave the window."),
                             privateField("views.windowDescription", "string",
                                          "The description that the app gave the window."),
                             field("surfaces", "array"), field("stats", "object", "The counters of the renderer."),
                             field("gpuMemory", "object"), field("vulkan", "boolean", "The renderer uses Vulkan."),
                             field("validation", "boolean", "The validation layers are active."),
                             field("validationRequested", "boolean", "The start asked for the validation layers."),
                             field("validationErrors", "integer", "The number of their errors.")})),
            function(
                "setDebugMode", Allowed, "Shows the damage or the transparent areas.",
                {argument(
                    "mode",
                    "none, or a list with commas of damage=rerender, damage=highlight and highlight-transparent.")},
                result("The mode.", {field("ok", "boolean"), field("debugMode", "string")}), {invalidArgument()},
                Temporary),
            function("renderNow", Allowed, "Draws a frame of each output at once.", {},
                     result("What was drawn.",
                            {field("ok", "boolean"), field("renderedOutputs", "integer", "The number of outputs.")}),
                     {noRenderer}),
            function("recordStart", Allowed, "Writes each frame of an output to a file as raw RGBA.",
                     {argument("output", "The name of the output. An empty name is the first one that is on."),
                      argument("path", "The absolute path of a file or a FIFO.")},
                     result("The format of the frames.",
                            {field("ok", "boolean"), field("output", "string"), field("path", "string"),
                             field("width", "integer", "", "px"), field("height", "integer", "", "px"),
                             field("pixelFormat", "string"), field("refreshMilliHz", "integer", "", "mHz"),
                             field("frameRate", "number", "", "Hz")}),
                     {noRenderer, noOutput(), invalidArgument("The path is not absolute."),
                      notSupported("The output cannot be recorded.")}),
            function(
                "recordStop", Allowed, "Ends a recording.",
                {output("The name of the output. An empty name is the only recording.")},
                result("The totals.",
                       {field("ok", "boolean"), field("output", "string"), field("framesPresented", "integer"),
                        field("framesWritten", "integer"), field("framesDropped", "integer"),
                        field("bytesWritten", "integer", "", "bytes"), field("readbacks", "integer"),
                        field("readbackMsAverage", "number", "", "ms"), field("error", "string")}),
                {noRenderer, error(IpcErrorCode::NoRecording, "There is no such recording."),
                 error(PhosphorIpc::ErrorCode::WriteFailed, "The recording ended early. The detail has the totals.")}),
            function("setTouchConnected", Allowed, "Connects or removes the virtual touch screen.",
                     {argument("connected", "Connect the touch screen, or remove it and cancel its touches.")},
                     result("The touch screens.", {field("ok", "boolean"), field("touchDeviceCount", "integer")})),
            function(
                "touchDown", Allowed, "Starts a virtual touch point at logical coordinates.",
                {number("touchId", "The touch slot ID, from 0.", 0, {}),
                 number("x", "The X coordinate in logical pixels (output-local when output is set).", {}, {}, "px"),
                 number("y", "The Y coordinate in logical pixels (output-local when output is set).", {}, {}, "px"),
                 output("The name of the target output. Empty uses global logical coordinates."),
                 argument("sendFrame", "Send wl_touch.frame immediately after the event.", true)},
                result("The touch state.",
                       {field("ok", "boolean"), field("touchId", "integer"),
                        field("target", "string",
                              "What took the touch: client, compositor, or none. An app that did not "
                              "react to a new touch screen yet gives none."),
                        field("activeTouchPoints", "integer")}),
                {noOutput(), invalidArgument("touchId is negative or down already, or a coordinate is not finite."),
                 error(IpcErrorCode::NoTouchScreen, "No touch screen is connected.")}),
            function(
                "touchMotion", Allowed, "Moves an active virtual touch point to logical coordinates.",
                {number("touchId", "The touch slot ID, from 0.", 0, {}),
                 number("x", "The X coordinate in logical pixels (output-local when output is set).", {}, {}, "px"),
                 number("y", "The Y coordinate in logical pixels (output-local when output is set).", {}, {}, "px"),
                 output("The name of the target output. Empty uses global logical coordinates."),
                 argument("sendFrame", "Send wl_touch.frame immediately after the event.", true)},
                result("The touch state.",
                       {field("ok", "boolean"), field("touchId", "integer"), field("activeTouchPoints", "integer")}),
                {noOutput(), invalidArgument("touchId is negative or a coordinate is not finite.")}),
            function(
                "touchUp", Allowed, "Releases an active virtual touch point.",
                {number("touchId", "The touch slot ID, from 0.", 0, {}),
                 argument("sendFrame", "Send wl_touch.frame immediately after the event.", true)},
                result("The touch state.",
                       {field("ok", "boolean"), field("touchId", "integer"), field("activeTouchPoints", "integer")}),
                {invalidArgument("touchId is negative.")}),
            function("touchFrame", Allowed, "Flushes wl_touch.frame for pending virtual touch events.", {},
                     result("The touch state.", {field("ok", "boolean"), field("activeTouchPoints", "integer")})),
            function("touchCancel", Allowed, "Cancels all active touch points.", {},
                     result("The touch state.", {field("ok", "boolean"), field("activeTouchPoints", "integer")})),
        },
        {},
    };
}

} // namespace

QList<Table> displayTables()
{
    return {accessibilityTable(), effectsTable(), inputTable(), outputsTable(), testTable()};
}

} // namespace Phosphor::IpcTables
