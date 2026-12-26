// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/OverlayPart.h>

#include <placement/InProcessOverlayHost.h>

#include <QGuiApplication>
#include <QLoggingCategory>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScreen>

#include <algorithm>

namespace Phosphor {

Q_LOGGING_CATEGORY(lcPhosphorOverlayPart, "phosphor.overlaypart", QtInfoMsg)

namespace {

QScreen* screenForOutput(const Compositor& compositor, OutputId output)
{
    const OutputCold* const cold = compositor.outputs().cold(output);
    if (!cold) {
        return nullptr;
    }
    const QString name = QString::fromStdString(cold->name);
    const QList<QScreen*> screens = QGuiApplication::screens();
    const auto it = std::find_if(screens.cbegin(), screens.cend(), [&name](const QScreen* screen) {
        return screen->name() == name;
    });
    return it == screens.cend() ? nullptr : *it;
}

} // namespace

bool OverlayPart::open(const Compositor& compositor, InProcessOverlayManager& overlays, QQmlEngine& engine,
                       const QUrl& file, const QVariantMap& properties, const Options& options)
{
    if (window) {
        return true;
    }
    QScreen* const screen = screenForOutput(compositor, options.output);
    QQmlComponent component(&engine, file);
    std::unique_ptr<QObject> object(component.createWithInitialProperties(properties));
    auto* const root = qobject_cast<QQuickItem*>(object.get());
    if (!root) {
        qCWarning(lcPhosphorOverlayPart) << "Cannot make" << file << component.errors();
        return false;
    }
    PhosphorLayer::WindowCreateArgs create;
    create.screen = screen;
    create.layer = options.layer;
    create.scope = options.scope;
    QQuickWindow* const made = overlays.createOverlayWindow(create);
    if (!made) {
        return false;
    }
    made->setColor(Qt::transparent);
    made->setFlag(Qt::WindowTransparentForInput, !options.interactive);
    (void)object.release();
    root->setParent(made);
    root->setParentItem(made->contentItem());

    PhosphorLayer::TransportAttachArgs attach;
    attach.screen = screen;
    attach.layer = create.layer;
    attach.anchors = PhosphorLayer::Anchors(PhosphorLayer::Anchor::Top) | PhosphorLayer::Anchor::Left;
    attach.exclusiveZone = -1;
    attach.keyboard =
        options.keyboard ? PhosphorLayer::KeyboardInteractivity::Exclusive : PhosphorLayer::KeyboardInteractivity::None;
    attach.scope = create.scope;
    window = made;
    item = root;
    handle = overlays.attachOverlayWindow(made, attach);
    return true;
}

void OverlayPart::place(const Compositor& compositor, OutputId output, const RectI& rect)
{
    if (!window || !handle || geometry == rect) {
        return;
    }
    geometry = rect;
    const RectI bounds = compositor.outputs().hot(output)->logicalGeometry;
    item->setSize(QSizeF(rect.width, rect.height));
    handle->setMargins(QMargins(rect.x - bounds.x, rect.y - bounds.y, 0, 0));
    handle->setDesiredSize(QSize(rect.width, rect.height));
    window->setVisible(true);
}

void OverlayPart::setKeyboard(bool exclusive)
{
    if (handle) {
        handle->setKeyboardInteractivity(exclusive ? PhosphorLayer::KeyboardInteractivity::Exclusive
                                                   : PhosphorLayer::KeyboardInteractivity::None);
    }
}

void OverlayPart::close()
{
    handle.reset();
    if (window) {
        // A press on a control can end the overlay, so its window stays until the event is done.
        window->setVisible(false);
        window->deleteLater();
    }
    *this = OverlayPart{};
}

void OverlayPart::destroy()
{
    const std::unique_ptr<QQuickWindow> made(window);
    *this = OverlayPart{};
}

} // namespace Phosphor
