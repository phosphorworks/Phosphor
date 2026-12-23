// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>

#include <PhosphorEngineRuntime/IWorkspaceHost.h>

namespace Phosphor {

/// Tells the engine that the compositor owns the workspaces. The engine then runs no dynamic workspaces of its own, and
/// a changed workspace number leaves the window rules as they are.
class CompositorWorkspaceHost final : public PhosphorEngineRuntime::IWorkspaceHost
{
public:
    explicit CompositorWorkspaceHost(const Compositor* compositor)
        : m_compositor(compositor)
    {
    }

    bool supportsDynamicWorkspaces() const override
    {
        return false;
    }
    bool runsOwnDynamicWorkspaces() const override
    {
        return m_compositor->workspaceConfig().dynamic;
    }

    // The engine asks the rest only while it runs dynamic workspaces of its own.
    bool perOutputDesktopsConfigured() const override
    {
        return false;
    }
    bool perOutputDesktopsConsented() const override
    {
        return false;
    }
    bool enablePerOutputDesktops() override
    {
        return false;
    }
    void perOutputDesktopsConsentUsed() override
    {
    }
    bool stockDesktopShortcutsTakeoverWanted() const override
    {
        return false;
    }
    void takeOverStockDesktopShortcuts() override
    {
    }
    void restoreStockDesktopShortcuts() override
    {
    }

private:
    const Compositor* m_compositor;
};

} // namespace Phosphor
