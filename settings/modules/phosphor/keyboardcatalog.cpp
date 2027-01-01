// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "keyboardcatalog.h"

#include "phosphormodulelogging.h"

#include <QFile>
#include <QXmlStreamReader>

#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <memory>

namespace Phosphor::ControlModule {

namespace {

/// Calls @p readChild for each element in the current one. What it does not read is left out.
template<typename ReadChild>
void readChildren(QXmlStreamReader& xml, const ReadChild& readChild)
{
    while (xml.readNextStartElement()) {
        if (!readChild(xml.name())) {
            xml.skipCurrentElement();
        }
    }
}

/// Reads a `configItem`
KeyboardCatalog::Item readItem(QXmlStreamReader& xml)
{
    KeyboardCatalog::Item item;
    readChildren(xml, [&](QStringView name) {
        if (name == QLatin1StringView("name")) {
            item.id = xml.readElementText().trimmed();
        } else if (name == QLatin1StringView("description")) {
            item.text = xml.readElementText().trimmed();
        } else {
            return false;
        }
        return true;
    });
    if (item.text.isEmpty()) {
        item.text = item.id;
    }
    return item;
}

/// Reads an element that has only a `configItem` of interest
KeyboardCatalog::Item readEntry(QXmlStreamReader& xml)
{
    KeyboardCatalog::Item item;
    readChildren(xml, [&](QStringView name) {
        if (name != QLatin1StringView("configItem")) {
            return false;
        }
        item = readItem(xml);
        return true;
    });
    return item;
}

void addItem(QList<KeyboardCatalog::Item>& items, const KeyboardCatalog::Item& item)
{
    const bool isKnown = std::ranges::contains(items, item.id, &KeyboardCatalog::Item::id);
    if (!item.id.isEmpty() && !isKnown) {
        items.append(item);
    }
}

void addLayout(QList<KeyboardCatalog::Layout>& layouts, const KeyboardLayout& id, const QString& text)
{
    if (!id.layout.isEmpty() && !std::ranges::contains(layouts, id, &KeyboardCatalog::Layout::id)) {
        layouts.append({.id = id, .text = text});
    }
}

void readLayout(QXmlStreamReader& xml, QList<KeyboardCatalog::Layout>& layouts)
{
    KeyboardCatalog::Item layout;
    QList<KeyboardCatalog::Item> variants;
    readChildren(xml, [&](QStringView name) {
        if (name == QLatin1StringView("configItem")) {
            layout = readItem(xml);
        } else if (name == QLatin1StringView("variantList")) {
            readChildren(xml, [&](QStringView child) {
                if (child != QLatin1StringView("variant")) {
                    return false;
                }
                variants.append(readEntry(xml));
                return true;
            });
        } else {
            return false;
        }
        return true;
    });
    addLayout(layouts, {.layout = layout.id, .variant = {}}, layout.text);
    for (const KeyboardCatalog::Item& variant : std::as_const(variants)) {
        if (!variant.id.isEmpty()) {
            addLayout(layouts, {.layout = layout.id, .variant = variant.id}, variant.text);
        }
    }
}

void readOptionGroup(QXmlStreamReader& xml, QList<KeyboardCatalog::OptionGroup>& groups)
{
    KeyboardCatalog::OptionGroup group;
    group.isMultiple = xml.attributes().value(QLatin1StringView("allowMultipleSelection")) == QLatin1StringView("true");
    readChildren(xml, [&](QStringView name) {
        if (name == QLatin1StringView("configItem")) {
            const KeyboardCatalog::Item item = readItem(xml);
            group.id = item.id;
            group.text = item.text;
        } else if (name == QLatin1StringView("option")) {
            addItem(group.options, readEntry(xml));
        } else {
            return false;
        }
        return true;
    });
    if (group.id.isEmpty()) {
        return;
    }
    const auto known = std::ranges::find(groups, group.id, &KeyboardCatalog::OptionGroup::id);
    if (known == groups.end()) {
        groups.append(group);
        return;
    }
    for (const KeyboardCatalog::Item& option : std::as_const(group.options)) {
        addItem(known->options, option);
    }
}

void readRegistry(QXmlStreamReader& xml, KeyboardCatalog& catalog)
{
    readChildren(xml, [&](QStringView list) {
        if (list != QLatin1StringView("modelList") && list != QLatin1StringView("layoutList")
            && list != QLatin1StringView("optionList")) {
            return false;
        }
        readChildren(xml, [&](QStringView entry) {
            if (entry == QLatin1StringView("model")) {
                addItem(catalog.models, readEntry(xml));
            } else if (entry == QLatin1StringView("layout")) {
                readLayout(xml, catalog.layouts);
            } else if (entry == QLatin1StringView("group")) {
                readOptionGroup(xml, catalog.optionGroups);
            } else {
                return false;
            }
            return true;
        });
        return true;
    });
}

QString itemText(const QList<KeyboardCatalog::Item>& items, const QString& id)
{
    const auto it = std::ranges::find(items, id, &KeyboardCatalog::Item::id);
    return it == items.end() ? QString() : it->text;
}

} // namespace

QStringList KeyboardCatalog::systemFolders()
{
    QStringList folders;
    const std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> context(xkb_context_new(XKB_CONTEXT_NO_FLAGS),
                                                                             &xkb_context_unref);
    if (context) {
        for (unsigned int i = 0; i < xkb_context_num_include_paths(context.get()); ++i) {
            folders.append(QFile::decodeName(xkb_context_include_path_get(context.get(), i)));
        }
    }
    return folders;
}

KeyboardCatalog KeyboardCatalog::read(const QStringList& folders)
{
    KeyboardCatalog catalog;
    for (const QString& folder : folders) {
        QFile file(folder + QStringLiteral("/rules/evdev.xml"));
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        QXmlStreamReader xml(&file);
        if (xml.readNextStartElement()) {
            readRegistry(xml, catalog);
        }
        if (xml.hasError()) {
            qCWarning(lcPhosphorControlModule) << "Cannot read" << file.fileName() << ':' << xml.errorString();
        }
    }
    std::ranges::stable_sort(catalog.layouts, [](const Layout& a, const Layout& b) {
        return QString::localeAwareCompare(a.text, b.text) < 0;
    });
    return catalog;
}

QString KeyboardCatalog::layoutText(const KeyboardLayout& layout) const
{
    const auto it = std::ranges::find(layouts, layout, &Layout::id);
    if (it != layouts.end()) {
        return it->text;
    }
    return layout.variant.isEmpty() ? layout.layout : QStringLiteral("%1 (%2)").arg(layout.layout, layout.variant);
}

QString KeyboardCatalog::optionText(const QString& id) const
{
    for (const OptionGroup& group : optionGroups) {
        const QString text = itemText(group.options, id);
        if (!text.isEmpty()) {
            return text;
        }
    }
    return id;
}

QString KeyboardCatalog::modelText(const QString& id) const
{
    const QString text = itemText(models, id);
    return text.isEmpty() ? id : text;
}

} // namespace Phosphor::ControlModule
