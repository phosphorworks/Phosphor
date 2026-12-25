-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Type definitions for Phosphor Luau compositor plugins.

export type WindowSnapshot = {
	id: string,
	title: string,
	appId: string,
	windowTag: string,
	windowDescription: string,
	x: number,
	y: number,
	width: number,
	height: number,
	mapped: boolean,
	floating: boolean,
	maximized: boolean,
	fullscreen: boolean,
	minimized: boolean,
	shaded: boolean,
	xwayland: boolean,
	workspace: number,
	output: string,
	tags: { string },
	tabGroup: string,
	private: boolean,
	scratchpad: string,
}

export type WorkspaceSnapshot = {
	number: number,
	name: string,
	uuid: string,
	active: boolean,
	layoutMode: string,
	layoutScriptId: string,
	parts: { { id: string, layoutMode: string } },
}

export type OutputSnapshot = {
	name: string,
	x: number,
	y: number,
	width: number,
	height: number,
	pixelWidth: number,
	pixelHeight: number,
	scale: number,
	hdr: boolean,
	activeTags: { string },
}

export type TabGroupSnapshot = {
	id: string,
	activeWindow: string,
	workspace: number,
	windowCount: number,
	windows: { string },
}

export type PortalSnapshot = {
	id: string,
	windowId: string,
	x: number,
	y: number,
	width: number,
	height: number,
}

export type ScratchpadSnapshot = {
	name: string,
	scope: string,
	project: string,
	workspace: number,
	windowId: string,
	visible: boolean,
}

export type TagChangedInfo = {
	output: string,
	activeTags: { string },
	knownTags: { string },
	tagViewActive: boolean,
}

export type ScratchpadChangedInfo = {
	name: string,
	visible: boolean,
}

export type CompositorSnapshot = {
	locked: boolean,
	overviewActive: boolean,
	zoomFactor: number,
	invertColors: boolean,
	grayscale: boolean,
	activeWorkspace: number,
	activeWindowId: string,
	workspaces: { WorkspaceSnapshot },
	outputs: { OutputSnapshot },
	windows: { WindowSnapshot },
	activeTags: { string },
	knownTags: { string },
	tabGroups: { TabGroupSnapshot },
	portals: { PortalSnapshot },
	scratchpads: { ScratchpadSnapshot },
	activeProject: string,
}

export type HookContext = {
	compositor: CompositorSnapshot,
}

export type Action = { [string]: any }
export type HookReturn = Action | { Action } | nil

export type PluginModule = {
	id: string?,
	name: string?,
	version: string?,
	description: string?,
	author: string?,
	onLoad: ((context: HookContext) -> HookReturn)?,
	onUnload: ((context: HookContext) -> HookReturn)?,
	onWindowCreated: ((window: WindowSnapshot, context: HookContext) -> HookReturn)?,
	onWindowClosed: ((window: WindowSnapshot, context: HookContext) -> HookReturn)?,
	onWindowFocused: ((window: WindowSnapshot | {}, context: HookContext) -> HookReturn)?,
	onWindowMetadataChanged: ((window: WindowSnapshot, context: HookContext) -> HookReturn)?,
	onWindowRuleMatch: ((window: WindowSnapshot, context: HookContext) -> HookReturn)?,
	onWorkspaceChanged: ((workspace: WorkspaceSnapshot, context: HookContext) -> HookReturn)?,
	onOutputAdded: ((output: OutputSnapshot, context: HookContext) -> HookReturn)?,
	onOutputRemoved: ((output: { id: number, name: string }, context: HookContext) -> HookReturn)?,
	onOutputProfileChanged: ((output: OutputSnapshot | {}, context: HookContext) -> HookReturn)?,
	onTagChanged: ((info: TagChangedInfo, context: HookContext) -> HookReturn)?,
	onTabGroupChanged: ((groups: { TabGroupSnapshot }, context: HookContext) -> HookReturn)?,
	onScratchpadChanged: ((info: ScratchpadChangedInfo, context: HookContext) -> HookReturn)?,
	onAction: ((actionName: string, args: { [string]: any }, context: HookContext) -> HookReturn)?,
}

declare phosphor: {
	apiVersion: number,
	focusWindow: (windowId: string) -> Action,
	focusDirection: (direction: string) -> Action,
	closeWindow: (windowId: string) -> Action,
	moveWindowToWorkspace: (windowId: string, workspace: number | string) -> Action,
	setWindowGeometry: (windowId: string, x: number, y: number, width: number, height: number) -> Action,
	setWindowFloating: (windowId: string, floating: boolean) -> Action,
	setWindowMaximized: (windowId: string, maximized: boolean) -> Action,
	setWindowFullscreen: (windowId: string, fullscreen: boolean) -> Action,
	setWindowMinimized: (windowId: string, minimized: boolean) -> Action,
	setWindowShaded: (windowId: string, shaded: boolean) -> Action,
	switchWorkspace: (workspace: number | string) -> Action,
	setOverview: (active: boolean) -> Action,
	setZoom: (factor: number) -> Action,
	setInvertColors: (enabled: boolean) -> Action,
	setGrayscale: (enabled: boolean) -> Action,
	addWindowTag: (windowId: string, tag: string) -> Action,
	removeWindowTag: (windowId: string, tag: string) -> Action,
	toggleActiveTag: (tag: string) -> Action,
	groupWindows: (anchorWindowId: string, windowId: string) -> Action,
	ungroupWindow: (windowId: string) -> Action,
	setWorkspaceLayoutMode: (workspace: (number | string)?, mode: string, scriptId: string?) -> Action,
	bindScratchpad: (name: string, windowId: string, scope: string?, project: string?) -> Action,
	toggleScratchpad: (name: string) -> Action,
	showScratchpad: (name: string) -> Action,
	hideScratchpad: (name: string) -> Action,
	togglePortal: (windowId: string) -> Action,
	setWindowPrivate: (windowId: string, isPrivate: boolean) -> Action,
	log: (message: string) -> Action,
}
