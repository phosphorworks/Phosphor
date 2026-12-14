-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Example Phosphor Luau plugin.
-- Copy into $XDG_CONFIG_HOME/phosphor/plugins/ to log window lifecycle events
-- and expose a custom IPC action through `phosphorctl call plugins.invoke`.

local plugin = {
	id = "example.window-logger",
	name = "Window Logger",
	version = "1.0.0",
	description = "Logs window map and focus events and exposes a zoom toggle action.",
	author = "Phosphor Works Team",
}

function plugin.onLoad(_context)
	return phosphor.log("Window Logger plugin loaded")
end

function plugin.onWindowCreated(window, _context)
	return phosphor.log("Mapped window " .. tostring(window.id) .. " (" .. tostring(window.appId) .. ")")
end

function plugin.onWindowFocused(window, _context)
	if window.id and window.id ~= "" then
		return phosphor.log("Focused window " .. tostring(window.id))
	end
	return nil
end

function plugin.onAction(actionName, args, context)
	if actionName == "toggle-zoom" then
		local current = context.compositor.zoomFactor or 1.0
		local target = if current > 1.05 then 1.0 else (args.factor or 2.0)
		return {
			phosphor.setZoom(target),
			phosphor.log("Set zoom factor to " .. tostring(target)),
		}
	end
	return nil
end

return plugin
