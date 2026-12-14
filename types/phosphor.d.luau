-- SPDX-FileCopyrightText: 2026 Phosphor Works Team
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Type definitions for Phosphor Luau compositor plugins.

export type WindowSnapshot = {
	id: string,
	title: string,
	appId: string,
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
}

export type WorkspaceSnapshot = {
	number: number,
	name: string,
	uuid: string,
	active: boolean,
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
	onWorkspaceChanged: ((workspace: WorkspaceSnapshot, context: HookContext) -> HookReturn)?,
	onOutputAdded: ((output: OutputSnapshot, context: HookContext) -> HookReturn)?,
	onOutputRemoved: ((output: { id: number, name: string }, context: HookContext) -> HookReturn)?,
	onAction: ((actionName: string, args: { [string]: any }, context: HookContext) -> HookReturn)?,
}

declare phosphor: {
	apiVersion: number,
	focusWindow: (windowId: string) -> Action,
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
	log: (message: string) -> Action,
}
