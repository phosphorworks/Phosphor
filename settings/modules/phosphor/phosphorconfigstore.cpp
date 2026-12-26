// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphorconfigstore.h"

#include "jsonedit.h"

#include "phosphoripcbridge.h"
#include "phosphormodulelogging.h"

#include <config/ConfigKeys.h>

#include <PhosphorConfig/JsonBackend.h>
#include <PhosphorControl/ApplicationController.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>

namespace Phosphor::ControlModule {

PhosphorConfigStore::PhosphorConfigStore(PhosphorConfig::JsonBackend* sharedBackend, PhosphorIpcBridge* ipc,
                                         QObject* parent)
    : QObject(parent)
    , m_backend(sharedBackend)
    , m_ipc(ipc)
{
}

PhosphorConfigStore::PhosphorConfigStore(QString configPath, PhosphorIpcBridge* ipc, QObject* parent)
    : QObject(parent)
    , m_ownedBackend(std::make_unique<PhosphorConfig::JsonBackend>(configPath.isEmpty() ? defaultConfigPath()
                                                                                        : std::move(configPath)))
    , m_backend(m_ownedBackend.get())
    , m_ipc(ipc)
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

bool PhosphorConfigStore::readRoot(QJsonObject& outRoot, QString& errorOut) const
{
    errorOut.clear();
    if (!m_backend) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration backend is unavailable.");
        return false;
    }
    QString reloadErr = m_backend->reload();
    if (reloadErr.isEmpty() && m_backend->loadFailed() && m_backend->blankFile()) {
        reloadErr = QCoreApplication::translate("phosphor", "%1 is empty").arg(m_backend->filePath());
    }
    if (!reloadErr.isEmpty() || m_backend->loadFailed()) {
        errorOut = reloadErr.isEmpty()
            ? QCoreApplication::translate("phosphor", "Could not read Phosphor configuration file.")
            : QCoreApplication::translate("phosphor", "Could not read Phosphor configuration file: %1").arg(reloadErr);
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
    if (!out.open(QIODevice::WriteOnly)) {
        errorOut = out.errorString();
        return false;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(payload) != payload.size() || !out.commit()) {
        errorOut = out.errorString();
        return false;
    }
    const QString reloadErr = m_backend->reload();
    if (!reloadErr.isEmpty() || m_backend->loadFailed()) {
        errorOut = reloadErr.isEmpty()
            ? QCoreApplication::translate("phosphor", "Could not reload imported Phosphor configuration.")
            : reloadErr;
        return false;
    }
    Q_EMIT fileWritten(sectionLabel);
    return true;
}

void PhosphorConfigStore::scheduleReload(bool bindsOnly)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        return;
    }
    if (bindsOnly) {
        if (m_bindsReloadPending || m_configReloadPending) {
            return;
        }
        m_bindsReloadPending = true;
        QTimer::singleShot(0, this, [this] {
            if (!m_bindsReloadPending) {
                return;
            }
            m_bindsReloadPending = false;
            if (m_configReloadPending || !m_ipc || !m_ipc->isConnected()) {
                return;
            }
            const QPointer<PhosphorConfigStore> guard(this);
            m_ipc->call(QStringLiteral("binds"), QStringLiteral("reload"), {}, [guard](const PhosphorIpc::IpcReply& r) {
                if (guard && r.isError()) {
                    qCWarning(lcPhosphorControlModule) << "binds.reload failed:" << r.errorCode << r.errorMessage;
                }
            });
        });
        return;
    }

    // A full config.reload supersedes any pending binds.reload.
    m_bindsReloadPending = false;
    if (m_configReloadPending) {
        return;
    }
    m_configReloadPending = true;
    QTimer::singleShot(0, this, [this] {
        if (!m_configReloadPending) {
            return;
        }
        m_configReloadPending = false;
        if (!m_ipc || !m_ipc->isConnected()) {
            return;
        }
        const QPointer<PhosphorConfigStore> guard(this);
        m_ipc->call(QStringLiteral("config"), QStringLiteral("reload"), {}, [guard](const PhosphorIpc::IpcReply& r) {
            if (guard && r.isError()) {
                qCWarning(lcPhosphorControlModule) << "config.reload failed:" << r.errorCode << r.errorMessage;
            }
        });
    });
}

void PhosphorConfigStore::reloadAfterWritesOf(PhosphorControl::ApplicationController* application)
{
    if (!application) {
        return;
    }
    const auto reload = [this] {
        if (!m_ipc || !m_ipc->isConnected()) {
            return;
        }
        ++m_placementReloadsPending;
        const QPointer<PhosphorConfigStore> guard(this);
        m_ipc->call(QStringLiteral("config"), QStringLiteral("reloadEngine"), {},
                    [guard](const PhosphorIpc::IpcReply& r) {
                        // The blocking flush sets the count to 0 before the answers are here.
                        if (guard && guard->m_placementReloadsPending > 0) {
                            --guard->m_placementReloadsPending;
                        }
                        if (r.isError()) {
                            qCWarning(lcPhosphorControlModule)
                                << "config.reloadEngine failed:" << r.errorCode << r.errorMessage;
                        }
                    });
    };
    // Also when one page could not save, because the other ones did.
    connect(application, &PhosphorControl::ApplicationController::applyAllComplete, this, reload);
    // Some actions write at once and not with a save, for example an import. A page can also tell of its files during a
    // save, and the end of the save reloads them then.
    connect(application, &PhosphorControl::ApplicationController::filesWritten, this, [application, reload] {
        if (!application->isApplying()) {
            reload();
        }
    });
}

bool PhosphorConfigStore::hasPendingReload() const noexcept
{
    return m_configReloadPending || m_bindsReloadPending || m_placementReloadsPending > 0;
}

void PhosphorConfigStore::flushPendingReloadsBlocking()
{
    const bool needConfig = m_configReloadPending;
    const bool needBinds = m_bindsReloadPending && !needConfig;
    const bool needPlacement = m_placementReloadsPending > 0 && !needConfig;
    m_configReloadPending = false;
    m_bindsReloadPending = false;
    m_placementReloadsPending = 0;
    if (!m_ipc || !m_ipc->isConnected()) {
        return;
    }
    if (needConfig) {
        (void)m_ipc->callBlocking(QStringLiteral("config"), QStringLiteral("reload"));
    } else if (needBinds) {
        (void)m_ipc->callBlocking(QStringLiteral("binds"), QStringLiteral("reload"));
    }
    if (needPlacement) {
        (void)m_ipc->callBlocking(QStringLiteral("config"), QStringLiteral("reloadEngine"));
    }
}

} // namespace Phosphor::ControlModule
