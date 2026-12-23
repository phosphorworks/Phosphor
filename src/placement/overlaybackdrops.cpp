// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/OverlayBackdrops.h>

#include <core/Scene.h>

#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace Phosphor {

namespace {

struct Panel
{
    const QQuickItem* item = nullptr;
    RectI rect; ///< In the coordinates of the window
    std::uint16_t radius = 0;
    float opacity = 1.0f;
};

constexpr const char* kBlurredProperty = "backdropBlurred";

[[nodiscard]] qreal panelRadius(const QQuickItem& item)
{
    const QVariant own = item.property("backdropRadius");
    return (own.isValid() ? own : item.property("radius")).toReal();
}

/// The panel of @p item. The rect has only full pixels of the panel, so that no blur shows outside its edge.
[[nodiscard]] Panel panelOf(const QQuickItem& item, qreal opacity)
{
    constexpr qreal kSnap = 0.01;
    const QRectF rect = item.mapRectToScene(QRectF(0, 0, item.width(), item.height()));
    const qreal scale = item.width() > 0 ? rect.width() / item.width() : 1.0;
    Panel panel;
    panel.item = &item;
    panel.rect = RectI::fromEdges(static_cast<std::int64_t>(std::ceil(rect.left() - kSnap)),
                                  static_cast<std::int64_t>(std::ceil(rect.top() - kSnap)),
                                  static_cast<std::int64_t>(std::floor(rect.right() + kSnap)),
                                  static_cast<std::int64_t>(std::floor(rect.bottom() + kSnap)));
    panel.radius = static_cast<std::uint16_t>(std::clamp<qreal>(std::round(panelRadius(item) * scale), 0, 65535));
    panel.opacity = static_cast<float>(opacity);
    return panel;
}

/// Whether @p item is the picture of a card that a transition shader of SurfaceAnimator draws. The card itself is at
/// its end place all that time, so a blur there would show around the picture.
[[nodiscard]] bool isTransition(const QQuickItem& item)
{
    return qstrcmp(item.metaObject()->className(), "PhosphorRendering::ShaderEffect") == 0;
}

/// Calls @p visit for @p item and for each of its children that shows, with the opacity of the item in the window.
template<typename Visit>
void visitShown(QQuickItem& item, qreal parentOpacity, const Visit& visit)
{
    const qreal opacity = parentOpacity * item.opacity();
    if (!item.isVisible() || opacity <= 0) {
        return;
    }
    visit(item, opacity);
    const QList<QQuickItem*> children = item.childItems();
    for (QQuickItem* const child : children) {
        visitShown(*child, opacity, visit);
    }
}

/// Whether @p transition can be a picture of @p panel. The effect is beside the card that it shows, or in it. A
/// decoration draws the card at a different place, so its effect is in the decoration, which names the card in
/// `contentItem`.
[[nodiscard]] bool isPictureOf(const QQuickItem& transition, const QQuickItem& panel)
{
    const QQuickItem* const place = transition.parentItem();
    if (place && (place == &panel || place->isAncestorOf(&panel))) {
        return true;
    }
    for (const QQuickItem* item = place; item; item = item->parentItem()) {
        if (const auto* const card = item->property("contentItem").value<QQuickItem*>()) {
            return card == &panel || card->isAncestorOf(&panel);
        }
    }
    return false;
}

[[nodiscard]] bool isPanel(const QQuickItem& item)
{
    return item.metaObject()->indexOfProperty(kBlurredProperty) >= 0;
}

} // namespace

void OverlayBackdrops::mark(const QQuickWindow& window, bool blurred)
{
    std::vector<QPointer<QQuickItem>> panels;
    visitShown(*window.contentItem(), 1.0, [&](QQuickItem& item, qreal) {
        if (isPanel(item) && item.property(kBlurredProperty).toBool() != blurred) {
            panels.emplace_back(&item);
        }
    });
    for (const QPointer<QQuickItem>& panel : panels) {
        if (panel) {
            panel->setProperty(kBlurredProperty, blurred);
        }
    }
}

void OverlayBackdrops::update(Scene& scene, const QQuickWindow& window, NodeId windowNode, const RectI& windowGeometry,
                              const BlurParams& blur)
{
    std::vector<Panel> panels;
    std::vector<const QQuickItem*> transitions;
    if (blur.isActive()) {
        visitShown(*window.contentItem(), 1.0, [&](QQuickItem& item, qreal opacity) {
            if (isPanel(item)) {
                panels.push_back(panelOf(item, opacity));
            } else if (isTransition(item)) {
                transitions.push_back(&item);
            }
        });
    }
    std::erase_if(panels, [&](const Panel& panel) {
        return std::any_of(transitions.cbegin(), transitions.cend(), [&](const QQuickItem* transition) {
            return isPictureOf(*transition, *panel.item);
        });
    });

    std::size_t used = 0;
    for (const Panel& panel : panels) {
        const RectI rect = panel.rect.intersected(RectI{0, 0, windowGeometry.width, windowGeometry.height});
        if (rect.isEmpty()) {
            continue;
        }
        if (used == m_nodes.size()) {
            m_nodes.push_back(scene.createNode(NodeKind::Blur, {}, "overlay-blur"));
            scene.placeBefore(m_nodes.back(), windowNode);
        }
        const NodeId node = m_nodes[used++];
        scene.setGeometry(node, rect.translated(windowGeometry.x, windowGeometry.y));
        scene.setCornerRadii(node, {panel.radius, panel.radius, panel.radius, panel.radius});
        scene.setBlurParams(node, blur);
        scene.setOpacity(node, panel.opacity);
        scene.setEnabled(node, true);
    }
    for (; used < m_nodes.size(); ++used) {
        scene.setEnabled(m_nodes[used], false);
    }
}

void OverlayBackdrops::restack(Scene& scene, NodeId windowNode)
{
    for (const NodeId node : m_nodes) {
        scene.placeBefore(node, windowNode);
    }
}

void OverlayBackdrops::hide(Scene& scene)
{
    for (const NodeId node : m_nodes) {
        scene.setEnabled(node, false);
    }
}

void OverlayBackdrops::destroy(Scene& scene)
{
    for (const NodeId node : m_nodes) {
        scene.destroyNode(node);
    }
    m_nodes.clear();
}

} // namespace Phosphor
