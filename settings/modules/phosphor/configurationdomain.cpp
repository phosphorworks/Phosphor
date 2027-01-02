// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "configurationdomain.h"

#include "phosphorconfigstore.h"

#include <config/ConfigKeys.h>

#include <PhosphorFsLoader/SettingsFile.h>
#include <PhosphorFsLoader/SettingsFileWatcher.h>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>

namespace Phosphor::ControlModule {

namespace {

QString normalizeLocalPath(const QString& input)
{
    const QString trimmed = input.trimmed();
    if (trimmed.startsWith(QLatin1String("file://"))) {
        return QUrl(trimmed).toLocalFile();
    }
    return trimmed;
}

/// What is wrong in the file at @p path, or an empty text
QString messageAbout(const QString& path)
{
    const auto settings = PhosphorFsLoader::readSettingsFile(path);
    if (!settings) {
        return settings.error().line > 0
            ? QCoreApplication::translate("phosphor",
                                          "Line %1 of the file of Phosphor is not correct. Phosphor uses its last "
                                          "correct values.")
                  .arg(settings.error().line)
            : PhosphorFsLoader::settingsFileMessage(path, settings.error(),
                                                    PhosphorFsLoader::SettingsFallback::Current);
    }
    QStringList reasons;
    for (const ConfigMistake& mistake : checkConfig(*settings, {}).mistakes) {
        reasons.append(mistake.reason);
    }
    return PhosphorFsLoader::settingsFileMessage(path, reasons, PhosphorFsLoader::SettingsFallback::Current);
}

QString asSentence(const QString& reason)
{
    const QString text = reason.trimmed();
    if (text.isEmpty()) {
        return QCoreApplication::translate("phosphor", "An error occurred.");
    }
    return text.endsWith(QLatin1Char('.')) ? text : text + QLatin1Char('.');
}

QString notExported(const QString& path, const QString& reason)
{
    return QCoreApplication::translate("phosphor", "%1 is not exported. %2")
        .arg(QFileInfo(path).fileName(), asSentence(reason));
}

QString notImported(const QString& path, const QString& reason)
{
    return QCoreApplication::translate("phosphor", "%1 is not imported. %2")
        .arg(QFileInfo(path).fileName(), asSentence(reason));
}

} // namespace

ConfigurationDomain::ConfigurationDomain(PhosphorConfigStore* store, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
{
    QString error;
    if (bool isOn = true; loadFromStore(isOn, error)) {
        m_saved = isOn;
    }
    m_staged = m_saved;
    if (!m_store || m_store->configPath().isEmpty()) {
        return;
    }
    auto* const watcher = new PhosphorFsLoader::SettingsFileWatcher(m_store->configPath(), this);
    connect(watcher, &PhosphorFsLoader::SettingsFileWatcher::settingsRead, this, &ConfigurationDomain::checkFile);
    connect(watcher, &PhosphorFsLoader::SettingsFileWatcher::mistakeFound, this, &ConfigurationDomain::checkFile);
    connect(watcher, &PhosphorFsLoader::SettingsFileWatcher::fileRemoved, this, &ConfigurationDomain::checkFile);
    connect(m_store, &PhosphorConfigStore::fileWritten, this, &ConfigurationDomain::checkFile);
    checkFile();
}

bool ConfigurationDomain::configWatchReload() const noexcept
{
    return m_staged;
}

void ConfigurationDomain::setConfigWatchReload(bool isOn)
{
    setState(m_saved, isOn);
}

QString ConfigurationDomain::fileMessage() const
{
    return m_fileMessage;
}

bool ConfigurationDomain::hasFile() const noexcept
{
    return m_hasFile;
}

void ConfigurationDomain::openFile()
{
    if (m_store) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_store->configPath()));
    }
}

void ConfigurationDomain::checkFile()
{
    const QString path = m_store ? m_store->configPath() : QString();
    const bool hasFile = QFileInfo(path).isFile();
    const QString message = hasFile ? messageAbout(path) : QString();
    if (m_hasFile == hasFile && m_fileMessage == message) {
        return;
    }
    m_hasFile = hasFile;
    m_fileMessage = message;
    Q_EMIT fileChanged();
}

bool ConfigurationDomain::exportConfigToFile(const QString& destinationPath)
{
    const QString dest = normalizeLocalPath(destinationPath);
    if (dest.isEmpty() || !m_store) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Choose a valid destination file."));
        return false;
    }
    QJsonObject root;
    QString err;
    if (!m_store->readRoot(root, err)) {
        Q_EMIT ioActionFinished(false, notExported(dest, err));
        return false;
    }
    QSaveFile out(dest);
    const auto problem = [&out] {
        return PhosphorConfigStore::writeProblem(
            out, QCoreApplication::translate("phosphor", "The file cannot be written."));
    };
    if (!out.open(QIODevice::WriteOnly)) {
        Q_EMIT ioActionFinished(false, notExported(dest, problem()));
        return false;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(payload) != payload.size() || !out.commit()) {
        Q_EMIT ioActionFinished(false, notExported(dest, problem()));
        return false;
    }
    Q_EMIT ioActionFinished(true, QCoreApplication::translate("phosphor", "Exported configuration."));
    return true;
}

bool ConfigurationDomain::importConfigFromFile(const QString& sourcePath)
{
    const QString src = normalizeLocalPath(sourcePath);
    if (src.isEmpty() || !m_store) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Choose a valid configuration file."));
        return false;
    }
    const QFileInfo fi(src);
    if (!fi.exists() || !fi.isFile()) {
        Q_EMIT ioActionFinished(
            false, notImported(src, QCoreApplication::translate("phosphor", "The path must be a regular file.")));
        return false;
    }
    QFile in(src);
    if (!in.open(QIODevice::ReadOnly)) {
        Q_EMIT ioActionFinished(false, notImported(src, in.errorString()));
        return false;
    }
    constexpr qint64 kMaxImportBytes = 4 * 1024 * 1024;
    const QByteArray raw = in.read(kMaxImportBytes + 1);
    if (raw.size() > kMaxImportBytes) {
        Q_EMIT ioActionFinished(false,
                                notImported(src, QCoreApplication::translate("phosphor", "The file is too large.")));
        return false;
    }
    const auto settings = PhosphorFsLoader::parseSettings(raw);
    if (!settings) {
        const int line = settings.error().line;
        Q_EMIT ioActionFinished(
            false,
            notImported(src,
                        line > 0 ? QCoreApplication::translate("phosphor", "Line %1 is not correct.").arg(line)
                                 : QString()));
        return false;
    }

    const QJsonObject& imported = *settings;
    const ConfigReport report = configReport(imported);
    if (!report.errors.isEmpty()) {
        const QVariantMap firstErr = report.errors.first().toMap();
        const QString errPath = firstErr.value(QLatin1String("path")).toString();
        const QString errMsg = firstErr.value(QLatin1String("message")).toString();
        // Most reasons start with the name of the setting.
        Q_EMIT ioActionFinished(
            false, notImported(src, errMsg.startsWith(errPath) ? errMsg : errPath + QLatin1String(": ") + errMsg));
        return false;
    }

    QString err;
    if (!m_store->replaceRootDirect(imported, QStringLiteral("import"), err)) {
        Q_EMIT ioActionFinished(false, notImported(src, err));
        return false;
    }

    bool isOn = true;
    if (!loadFromStore(isOn, err)) {
        Q_EMIT ioActionFinished(false, notImported(src, err));
        return false;
    }
    setState(isOn, isOn);
    Q_EMIT ioActionFinished(true, QCoreApplication::translate("phosphor", "Imported configuration."));
    return true;
}

bool ConfigurationDomain::isDirty() const
{
    return m_staged != m_saved;
}

bool ConfigurationDomain::supportsReset() const
{
    return true;
}

void ConfigurationDomain::apply()
{
    if (!isDirty()) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }
    const auto write = [](bool isOn) {
        return [isOn](QJsonObject& root) {
            if (isOn) {
                root.remove(QLatin1StringView("configWatchReload"));
            } else {
                root.insert(QLatin1StringView("configWatchReload"), false);
            }
        };
    };
    QString error;
    if (!m_store->saveChanges(write(m_saved), write(m_staged), QStringLiteral("configWatchReload"), error)) {
        Q_EMIT applyResult(false, error);
        return;
    }
    setState(m_staged, m_staged);
    Q_EMIT applyResult(true, QString());
}

void ConfigurationDomain::discard()
{
    bool isOn = true;
    QString error;
    if (!loadFromStore(isOn, error)) {
        Q_EMIT discardResult(false, error);
        return;
    }
    setState(isOn, isOn);
    Q_EMIT discardResult(true, QString());
}

void ConfigurationDomain::resetToDefaults()
{
    setState(m_saved, true);
}

bool ConfigurationDomain::loadFromStore(bool& outIsOn, QString& errorOut) const
{
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    outIsOn = root.value(QLatin1StringView("configWatchReload")).toBool(true);
    return true;
}

void ConfigurationDomain::setState(bool saved, bool staged)
{
    const bool wasDirty = isDirty();
    const bool isChanged = m_staged != staged;
    m_saved = saved;
    m_staged = staged;
    if (isDirty() != wasDirty) {
        Q_EMIT dirtyChanged();
    }
    if (isChanged) {
        Q_EMIT valuesChanged();
    }
}

} // namespace Phosphor::ControlModule
