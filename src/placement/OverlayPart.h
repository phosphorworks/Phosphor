// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Compositor.h>

#include <PhosphorLayer/ILayerShellTransport.h>

#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QUrl>
#include <QVariantMap>

#include <memory>

class QQmlEngine;

namespace Phosphor {

class InProcessOverlayManager;

/// One window of the overlay host with the QML item that fills it.
struct OverlayPart
{
    struct Options
    {
        OutputId output;
        PhosphorLayer::Layer layer = PhosphorLayer::Layer::Top;
        QString scope;
        bool interactive = false;
        bool keyboard = false;
    };

    /// Makes the window with the item of @p file, and place() shows it. False when the item cannot be made.
    bool open(const Compositor& compositor, InProcessOverlayManager& overlays, QQmlEngine& engine, const QUrl& file,
              const QVariantMap& properties, const Options& options);
    /// Gives the window the global rect @p rect on @p output and shows it.
    void place(const Compositor& compositor, OutputId output, const RectI& rect);
    /// Gives the window the keyboard before all clients, or takes it away.
    void setKeyboard(bool exclusive);
    void close();
    /// Deletes the window now, before the engine of its item goes. Not for use in a handler of the item.
    void destroy();

    QPointer<QQuickWindow> window;
    std::unique_ptr<PhosphorLayer::ITransportHandle> handle;
    QPointer<QQuickItem> item;
    RectI geometry;
};

} // namespace Phosphor
