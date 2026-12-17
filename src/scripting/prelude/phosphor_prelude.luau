-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Read-only helper prelude for Phosphor Luau plugins.
-- Each helper constructs a plain action table that the C++ PluginHost validates
-- before executing on the compositor.

local function makeAction(actionType: string, fields: { [string]: any }?): { [string]: any }
	local action: { [string]: any } = { type = actionType }
	if type(fields) == "table" then
		for k, v in pairs(fields) do
			if k ~= "type" then
				action[k] = v
			end
		end
	end
	return action
end

local phosphor = {
	apiVersion = 2,

	focusWindow = function(windowId: string)
		return makeAction("focusWindow", { windowId = windowId })
	end,

	focusDirection = function(direction: string)
		return makeAction("focusDirection", { direction = direction })
	end,

	closeWindow = function(windowId: string)
		return makeAction("closeWindow", { windowId = windowId })
	end,

	moveWindowToWorkspace = function(windowId: string, workspace: number | string)
		return makeAction("moveWindowToWorkspace", { windowId = windowId, workspace = workspace })
	end,

	setWindowGeometry = function(windowId: string, x: number, y: number, width: number, height: number)
		return makeAction("setWindowGeometry", {
			windowId = windowId,
			x = x,
			y = y,
			width = width,
			height = height,
		})
	end,

	setWindowFloating = function(windowId: string, floating: boolean)
		return makeAction("setWindowFloating", { windowId = windowId, floating = floating })
	end,

	setWindowMaximized = function(windowId: string, maximized: boolean)
		return makeAction("setWindowMaximized", { windowId = windowId, maximized = maximized })
	end,

	setWindowFullscreen = function(windowId: string, fullscreen: boolean)
		return makeAction("setWindowFullscreen", { windowId = windowId, fullscreen = fullscreen })
	end,

	setWindowMinimized = function(windowId: string, minimized: boolean)
		return makeAction("setWindowMinimized", { windowId = windowId, minimized = minimized })
	end,

	setWindowShaded = function(windowId: string, shaded: boolean)
		return makeAction("setWindowShaded", { windowId = windowId, shaded = shaded })
	end,

	switchWorkspace = function(workspace: number | string)
		return makeAction("switchWorkspace", { workspace = workspace })
	end,

	setOverview = function(active: boolean)
		return makeAction("setOverview", { active = active })
	end,

	setZoom = function(factor: number)
		return makeAction("setZoom", { factor = factor })
	end,

	setInvertColors = function(enabled: boolean)
		return makeAction("setInvertColors", { enabled = enabled })
	end,

	setGrayscale = function(enabled: boolean)
		return makeAction("setGrayscale", { enabled = enabled })
	end,

	addWindowTag = function(windowId: string, tag: string)
		return makeAction("addWindowTag", { windowId = windowId, tag = tag })
	end,

	removeWindowTag = function(windowId: string, tag: string)
		return makeAction("removeWindowTag", { windowId = windowId, tag = tag })
	end,

	toggleActiveTag = function(tag: string)
		return makeAction("toggleActiveTag", { tag = tag })
	end,

	groupWindows = function(anchorWindowId: string, windowId: string)
		return makeAction("groupWindows", { anchorWindowId = anchorWindowId, windowId = windowId })
	end,

	ungroupWindow = function(windowId: string)
		return makeAction("ungroupWindow", { windowId = windowId })
	end,

	setWorkspaceLayoutMode = function(workspace: (number | string)?, mode: string, scriptId: string?)
		local fields: { [string]: any } = { mode = mode }
		if workspace ~= nil then
			fields.workspace = workspace
		end
		if scriptId ~= nil then
			fields.scriptId = scriptId
		end
		return makeAction("setWorkspaceLayoutMode", fields)
	end,

	bindScratchpad = function(name: string, windowId: string, scope: string?, project: string?)
		local fields: { [string]: any } = { name = name, windowId = windowId }
		if scope ~= nil then
			fields.scope = scope
		end
		if project ~= nil then
			fields.project = project
		end
		return makeAction("bindScratchpad", fields)
	end,

	toggleScratchpad = function(name: string)
		return makeAction("toggleScratchpad", { name = name })
	end,

	showScratchpad = function(name: string)
		return makeAction("showScratchpad", { name = name })
	end,

	hideScratchpad = function(name: string)
		return makeAction("hideScratchpad", { name = name })
	end,

	togglePortal = function(windowId: string)
		return makeAction("togglePortal", { windowId = windowId })
	end,

	setWindowPrivate = function(windowId: string, isPrivate: boolean)
		return makeAction("setWindowPrivate", { windowId = windowId, private = isPrivate })
	end,

	log = function(message: string)
		return makeAction("log", { message = message })
	end,
}

table.freeze(phosphor)
_G.phosphor = phosphor
