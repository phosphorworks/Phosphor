// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "graphicscards.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QVariantMap>

#include <algorithm>
#include <utility>

namespace Phosphor::ControlModule {

namespace {

QByteArray contentOf(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

/// A PCI number as pci.ids has it: "1002" for "0x1002\n"
QByteArray pciNumber(const QString& path)
{
    const QByteArray number = contentOf(path).trimmed().toLower();
    return number.startsWith("0x") ? number.sliced(2) : number;
}

/// The name of a device in the text of pci.ids. The line of a vendor starts with its number. The lines of its devices
/// follow, with one tab, and the lines of their subsystems with two.
QString deviceName(const QByteArray& names, const QByteArray& vendor, const QByteArray& device)
{
    const qsizetype vendorLine = names.indexOf('\n' + vendor + "  ");
    if (vendor.isEmpty() || device.isEmpty() || vendorLine < 0) {
        return {};
    }
    const QByteArray start = '\t' + device + "  ";
    for (qsizetype end = names.indexOf('\n', vendorLine + 1); end >= 0;) {
        const qsizetype begin = end + 1;
        end = names.indexOf('\n', begin);
        const QByteArray line = names.sliced(begin, (end < 0 ? names.size() : end) - begin);
        if (line.startsWith(start)) {
            return QString::fromUtf8(line.sliced(start.size())).trimmed();
        }
        if (!line.startsWith('\t') && !line.startsWith('#')) {
            break;
        }
    }
    return {};
}

/// "AMD Radeon RX 7800 XT" for the device "Navi 32 [Radeon RX 7800 XT]": the brackets have the name that the user
/// knows.
QString shownName(QString name, const QByteArray& vendor)
{
    const qsizetype open = name.indexOf(u'[');
    const qsizetype close = name.lastIndexOf(u']');
    if (open >= 0 && close > open + 1) {
        name = name.sliced(open + 1, close - open - 1).trimmed();
    }
    const QString maker = vendor == "1002" ? QStringLiteral("AMD")
        : vendor == "8086"                 ? QStringLiteral("Intel")
        : vendor == "10de"                 ? QStringLiteral("NVIDIA")
                                           : QString();
    return name.isEmpty() || name.contains(maker, Qt::CaseInsensitive) ? name : maker + u' ' + name;
}

} // namespace

QVariantList graphicsCards(const QString& drmFolder, const QStringList& nameFiles)
{
    // The folder also has the connectors, for example "card1-DP-1".
    static const QRegularExpression isCard(QStringLiteral("^card[0-9]+$"));
    QStringList cards = QDir(drmFolder).entryList({QStringLiteral("card*")}, QDir::Dirs).filter(isCard);
    std::ranges::sort(cards, {}, [](const QString& card) {
        return card.sliced(4).toInt();
    });
    const auto nameFile = std::ranges::find_if(nameFiles, [](const QString& path) {
        return QFile::exists(path);
    });
    const QByteArray names = cards.isEmpty() || nameFile == nameFiles.end() ? QByteArray() : contentOf(*nameFile);

    QStringList texts;
    for (const QString& card : std::as_const(cards)) {
        const QString device = drmFolder + u'/' + card + QStringLiteral("/device/");
        const QByteArray vendor = pciNumber(device + QStringLiteral("vendor"));
        texts.append(shownName(deviceName(names, vendor, pciNumber(device + QStringLiteral("device"))), vendor));
    }
    QVariantList result;
    for (qsizetype i = 0; i < cards.size(); ++i) {
        const QString& card = cards.at(i);
        QString text = texts.at(i).isEmpty() ? card : texts.at(i);
        if (texts.count(text) > 1) {
            text += QStringLiteral(" (%1)").arg(card);
        }
        result.append(QVariantMap{{QStringLiteral("value"), QString(QStringLiteral("/dev/dri/") + card)},
                                  {QStringLiteral("text"), text}});
    }
    return result;
}

QVariantList systemGraphicsCards()
{
    return graphicsCards(QStringLiteral("/sys/class/drm"),
                         {QStringLiteral("/usr/share/hwdata/pci.ids"), QStringLiteral("/usr/share/misc/pci.ids"),
                          QStringLiteral("/usr/share/pci.ids")});
}

} // namespace Phosphor::ControlModule
