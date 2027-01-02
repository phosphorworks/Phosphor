// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphorconfigstore.h"

#include "jsonedit.h"
#include "phosphormodulelogging.h"

#include <config/ConfigKeys.h>

#include <PhosphorConfig/JsonBackend.h>
#include <PhosphorFsLoader/SettingsFile.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>

#include <algorithm>

namespace Phosphor::ControlModule {

PhosphorConfigStore::PhosphorConfigStore(PhosphorConfig::JsonBackend* sharedBackend, QObject* parent)
    : QObject(parent)
    , m_backend(sharedBackend)
{
}

PhosphorConfigStore::PhosphorConfigStore(QString configPath, QObject* parent)
    : QObject(parent)
    , m_ownedBackend(std::make_unique<PhosphorConfig::JsonBackend>(configPath.isEmpty() ? defaultConfigPath()
                                                                                        : std::move(configPath)))
    , m_backend(m_ownedBackend.get())
{
}

PhosphorConfigStore::~PhosphorConfigStore() = default;

QString PhosphorConfigStore::defaultConfigPath()
{
    const QString configBase = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    return QDir(configBase).filePath(QStringLiteral("phosphor/config.json"));
}

QString PhosphorConfigStore::configPath() const
{
    return m_backend ? m_backend->filePath() : QString();
}

QString PhosphorConfigStore::writeProblem(const QSaveFile& file, const QString& cannotWrite)
{
    const QString reason = file.errorString();
    if (!reason.contains(file.fileName())) {
        return reason;
    }
    qCWarning(lcPhosphorControlModule).noquote() << reason;
    return cannotWrite;
}

QString PhosphorConfigStore::readProblem(const QString& reason) const
{
    if (m_backend->blankFile()) {
        qCWarning(lcPhosphorControlModule).noquote() << m_backend->filePath() << "is empty";
        return QCoreApplication::translate("phosphor", "The file of Phosphor is empty.");
    }
    qCWarning(lcPhosphorControlModule).noquote() << reason;
    const auto settings = PhosphorFsLoader::readSettingsFile(m_backend->filePath());
    if (!settings && settings.error().line > 0) {
        return QCoreApplication::translate("phosphor", "Line %1 of the file of Phosphor is not correct.")
            .arg(settings.error().line);
    }
    return QCoreApplication::translate("phosphor", "The file of Phosphor cannot be read.");
}

bool PhosphorConfigStore::readRoot(QJsonObject& outRoot, QString& errorOut) const
{
    errorOut.clear();
    if (!m_backend) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration backend is unavailable.");
        return false;
    }
    const QString reason = m_backend->reload();
    if (!reason.isEmpty() || m_backend->loadFailed()) {
        errorOut = readProblem(reason);
        return false;
    }
    outRoot = m_backend->jsonRootSnapshot();
    return true;
}

bool PhosphorConfigStore::readSectionObject(const QString& section, QJsonObject& outObj, QString& errorOut) const
{
    QJsonObject root;
    if (!readRoot(root, errorOut)) {
        return false;
    }
    outObj = withOneSpelling(root).value(section).toObject();
    return true;
}

bool PhosphorConfigStore::readSectionArray(const QString& section, QJsonArray& outArr, QString& errorOut) const
{
    QJsonObject root;
    if (!readRoot(root, errorOut)) {
        return false;
    }
    outArr = root.value(section).toArray();
    return true;
}

bool PhosphorConfigStore::writeSectionObject(const QString& section, const QJsonObject& obj, QString& errorOut)
{
    QJsonObject root;
    if (!readRoot(root, errorOut)) {
        return false;
    }
    root.insert(section, obj);
    m_backend->replaceRoot(root);
    if (!m_backend->commit()) {
        errorOut = QCoreApplication::translate("phosphor", "Could not save Phosphor configuration file.");
        return false;
    }
    Q_EMIT fileWritten(section);
    return true;
}

bool PhosphorConfigStore::writeSectionArray(const QString& section, const QJsonArray& arr, QString& errorOut)
{
    return mutateRoot(
        [&](QJsonObject& root) {
            root.insert(section, arr);
        },
        section, errorOut);
}

bool PhosphorConfigStore::mutateRoot(const std::function<void(QJsonObject&)>& mutator, const QString& sectionLabel,
                                     QString& errorOut)
{
    QJsonObject root;
    if (!readRoot(root, errorOut)) {
        return false;
    }
    if (mutator) {
        mutator(root);
    }
    m_backend->replaceRoot(root);
    if (!m_backend->commit()) {
        errorOut = QCoreApplication::translate("phosphor", "Could not save Phosphor configuration file.");
        return false;
    }
    Q_EMIT fileWritten(sectionLabel);
    return true;
}

bool PhosphorConfigStore::saveChanges(const std::function<void(QJsonObject&)>& writeShown,
                                      const std::function<void(QJsonObject&)>& writeEdited, const QString& sectionLabel,
                                      QString& errorOut)
{
    return mutateRoot(
        [&](QJsonObject& root) {
            QJsonObject shown = withOneSpelling(root);
            QJsonObject edited = shown;
            writeShown(shown);
            writeEdited(edited);
            // The new value goes to the first spelling of a setting, so the others must not stay beside it.
            const auto isChanged = [&shown, &edited](const QString& path) {
                const QStringList names = path.split(u'.');
                QJsonValue from = shown;
                QJsonValue to = edited;
                // One hot corner in the new form hides all of them in the old form.
                for (const QString& name : names.first(std::min<qsizetype>(names.size(), 2))) {
                    from = from.toObject().value(name);
                    to = to.toObject().value(name);
                }
                return from != to;
            };
            root = withChanges(withOneSpelling(root, isChanged), shown, edited);
        },
        sectionLabel, errorOut);
}

bool PhosphorConfigStore::replaceRootDirect(const QJsonObject& root, const QString& sectionLabel, QString& errorOut)
{
    errorOut.clear();
    if (!m_backend) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration backend is unavailable.");
        return false;
    }
    const QString targetPath = m_backend->filePath();
    if (targetPath.isEmpty()) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration path is empty.");
        return false;
    }
    const QString parentDir = QFileInfo(targetPath).absolutePath();
    if (!parentDir.isEmpty() && !QDir().mkpath(parentDir)) {
        errorOut = QCoreApplication::translate("phosphor", "Could not create configuration directory.");
        return false;
    }
    QSaveFile out(targetPath);
    const auto problem = [&out] {
        return writeProblem(out, QCoreApplication::translate("phosphor", "The file of Phosphor cannot be written."));
    };
    if (!out.open(QIODevice::WriteOnly)) {
        errorOut = problem();
        return false;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(payload) != payload.size() || !out.commit()) {
        errorOut = problem();
        return false;
    }
    const QString reason = m_backend->reload();
    if (!reason.isEmpty() || m_backend->loadFailed()) {
        errorOut = readProblem(reason);
        return false;
    }
    Q_EMIT fileWritten(sectionLabel);
    return true;
}

} // namespace Phosphor::ControlModule
