// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Effects.h>
#include <core/Handle.h>
#include <core/RectRegion.h>

#include <QtCore/qtclasshelpermacros.h>

#include <vector>

class QQuickWindow;

namespace Phosphor {

class Scene;

/// The blur behind the glass panels of one overlay window.
///
/// A panel is an item with the property `bool backdropBlurred`, which is false in its QML. The host sets it to true
/// while it draws the blur, and the panel then uses its glass color. Without the blur it stays false, and the panel
/// uses its solid color, so its text stays readable. The panel has the corners of its `backdropRadius`, or of its
/// `radius` when it has no `backdropRadius`.
class OverlayBackdrops
{
public:
    OverlayBackdrops() = default;
    Q_DISABLE_COPY_MOVE(OverlayBackdrops)

    /// Tells each panel that @p window shows if it has its blur. The bindings and handlers of the panels run here, so
    /// a caller must look again if the window and its entry still exist.
    static void mark(const QQuickWindow& window, bool blurred);
    /// Puts one blur node below @p windowNode for each panel that @p window shows, with the place, the corners and the
    /// opacity of the panel. Call it after the polish of the items and mark(), and before their sync, so that the
    /// panel and its blur change in the same frame. With @p blur inactive, it hides the nodes. While a shader draws the
    /// transition of a card, that card has no node. It keeps its glass color, so that the color does not change in the
    /// picture that the shader draws.
    void update(Scene& scene, const QQuickWindow& window, NodeId windowNode, const RectI& windowGeometry,
                const BlurParams& blur);
    /// Moves the nodes below @p windowNode again, after that node moved in the scene.
    void restack(Scene& scene, NodeId windowNode);
    void hide(Scene& scene);
    void destroy(Scene& scene);

    [[nodiscard]] const std::vector<NodeId>& nodes() const noexcept
    {
        return m_nodes;
    }

private:
    std::vector<NodeId> m_nodes;
};

} // namespace Phosphor
