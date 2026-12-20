// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <session/TestSessionBus.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUrl>

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace Phosphor {

namespace {

bool sameFile(const QString& a, const QString& b)
{
    if (QDir::cleanPath(a) == QDir::cleanPath(b)) {
        return true;
    }
    const QString canonicalA = QFileInfo(a).canonicalFilePath();
    if (!canonicalA.isEmpty() && canonicalA == QFileInfo(b).canonicalFilePath()) {
        return true;
    }
    struct stat sa{};
    struct stat sb{};
    return ::stat(QFile::encodeName(a).constData(), &sa) == 0 && ::stat(QFile::encodeName(b).constData(), &sb) == 0
        && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

} // namespace

QStringList userSessionBusPaths()
{
    QStringList paths{QStringLiteral("/run/user/%1/bus").arg(static_cast<qulonglong>(::getuid()))};
    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!runtimeDir.isEmpty()) {
        paths.append(runtimeDir + QStringLiteral("/bus"));
    }
    return paths;
}

TestSessionBusVerdict classifyTestSessionBus(const QString& address, const QStringList& userBusPaths,
                                             const QString& privateBusMarker)
{
    const QString trimmed = address.trimmed();
    if (trimmed.isEmpty()) {
        return TestSessionBusVerdict::Unset;
    }
    bool everyEntryIsPrivatePath = true;
    const QStringList entries = trimmed.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString& entry : entries) {
        const qsizetype colon = entry.indexOf(QLatin1Char(':'));
        const QString transport = colon < 0 ? entry.trimmed() : entry.left(colon).trimmed();
        QString path;
        bool otherKey = false;
        const QStringList params = colon < 0 ? QStringList() : entry.mid(colon + 1).split(QLatin1Char(','));
        for (const QString& param : params) {
            const qsizetype eq = param.indexOf(QLatin1Char('='));
            const QString key = eq < 0 ? param.trimmed() : param.left(eq).trimmed();
            if (key == QLatin1String("path")) {
                // D-Bus addresses may percent-encode their values.
                path = QUrl::fromPercentEncoding(param.mid(eq + 1).trimmed().toUtf8());
            } else if (key == QLatin1String("abstract") || key == QLatin1String("dir") || key == QLatin1String("tmpdir")
                       || key == QLatin1String("runtime")) {
                otherKey = true;
            }
        }
        if (!path.isEmpty()) {
            for (const QString& userPath : userBusPaths) {
                if (sameFile(path, userPath)) {
                    return TestSessionBusVerdict::UserBus;
                }
            }
        }
        const bool dbusLaunchPath = QDir::cleanPath(path).startsWith(QLatin1String("/tmp/dbus-"));
        if (transport != QLatin1String("unix") || path.isEmpty() || otherKey || dbusLaunchPath) {
            everyEntryIsPrivatePath = false;
        }
    }
    if (!privateBusMarker.isEmpty() && privateBusMarker.trimmed() == trimmed) {
        return TestSessionBusVerdict::Private;
    }
    return everyEntryIsPrivatePath ? TestSessionBusVerdict::Private : TestSessionBusVerdict::Unconfirmed;
}

bool argumentsRequestTestSessionBus(int argc, const char* const* argv)
{
    bool testMode = false;
    bool sessionBus = false;
    for (int i = 1; i < argc && argv[i]; ++i) {
        if (std::strcmp(argv[i], "--") == 0) {
            break;
        }
        testMode = testMode || std::strcmp(argv[i], "--test-mode") == 0;
        sessionBus = sessionBus || std::strcmp(argv[i], "--session-bus") == 0;
    }
    return testMode && sessionBus;
}

} // namespace Phosphor
