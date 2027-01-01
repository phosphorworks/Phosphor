// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QList>
#include <QString>
#include <QStringList>

namespace Phosphor::ControlModule {

/// One layout of a keyboard. `variant` is empty for the usual form of the layout.
struct KeyboardLayout
{
    QString layout;
    QString variant;

    bool operator==(const KeyboardLayout& other) const = default;
};

/// What the keyboard data of the system (xkeyboard-config) offers, with its names
struct KeyboardCatalog
{
    struct Item
    {
        QString id;
        QString text;
    };
    struct Layout
    {
        KeyboardLayout id;
        QString text;
    };
    struct OptionGroup
    {
        QString id;
        QString text;
        /// More than one option of the group can be on.
        bool isMultiple = false;
        QList<Item> options;
    };

    /// In the order of their names
    QList<Layout> layouts;
    QList<Item> models;
    QList<OptionGroup> optionGroups;

    /// The folders in which libxkbcommon looks for keyboard data, in its order: the ones of the user come first
    [[nodiscard]] static QStringList systemFolders();
    /// Reads `rules/evdev.xml` of each of @p folders. The first folder that has an entry gives its name.
    [[nodiscard]] static KeyboardCatalog read(const QStringList& folders);

    /// The name of a layout, or its identifiers when the system does not have it
    [[nodiscard]] QString layoutText(const KeyboardLayout& layout) const;
    /// The name of an option, or its identifier when the system does not have it
    [[nodiscard]] QString optionText(const QString& id) const;
    [[nodiscard]] QString modelText(const QString& id) const;
};

} // namespace Phosphor::ControlModule
