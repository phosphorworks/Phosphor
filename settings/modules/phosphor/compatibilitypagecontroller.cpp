// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compatibilitypagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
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

} // namespace

CompatibilityPageController::CompatibilityPageController(const QString& id, PhosphorConfigStore* store,
                                                         PhosphorIpcBridge* ipc, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    State initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QString CompatibilityPageController::primaryGpu() const
{
    return m_staged.primaryGpu;
}

void CompatibilityPageController::setPrimaryGpu(const QString& value)
{
    const QString trimmed = value.trimmed();
    if (m_staged.primaryGpu == trimmed) {
        return;
    }
    m_staged.primaryGpu = trimmed;
    updateDirty();
    Q_EMIT gpuOptionsChanged();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::directScanout() const noexcept
{
    return m_staged.directScanout;
}

void CompatibilityPageController::setDirectScanout(bool value)
{
    if (m_staged.directScanout == value) {
        return;
    }
    m_staged.directScanout = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::explicitSync() const noexcept
{
    return m_staged.explicitSync;
}

void CompatibilityPageController::setExplicitSync(bool value)
{
    if (m_staged.explicitSync == value) {
        return;
    }
    m_staged.explicitSync = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::vfrIdle() const noexcept
{
    return m_staged.vfrIdle;
}

void CompatibilityPageController::setVfrIdle(bool value)
{
    if (m_staged.vfrIdle == value) {
        return;
    }
    m_staged.vfrIdle = value;
    updateDirty();
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::configWatchReload() const noexcept
{
    return m_staged.configWatchReload;
}

void CompatibilityPageController::setConfigWatchReload(bool value)
{
    if (m_staged.configWatchReload == value) {
        return;
    }
    m_staged.configWatchReload = value;
    updateDirty();
    Q_EMIT stateChanged();
}

QString CompatibilityPageController::configPath() const
{
    return m_store ? m_store->configPath() : QString();
}

QVariantList CompatibilityPageController::gpuOptions() const
{
    QVariantList out;
    auto addOpt = [&](const QString& text, const QString& value) {
        QVariantMap m;
        m.insert(QStringLiteral("text"), text);
        m.insert(QStringLiteral("value"), value);
        out.append(m);
    };
    addOpt(QCoreApplication::translate("phosphor", "Automatic"), QString());

    const QDir driDir(QStringLiteral("/dev/dri"));
    if (driDir.exists()) {
        const QStringList nodes = driDir.entryList(QStringList{QStringLiteral("card*"), QStringLiteral("renderD*")},
                                                   QDir::System, QDir::Name);
        for (const QString& node : nodes) {
            const QString fullPath = driDir.filePath(node);
            addOpt(fullPath, fullPath);
        }
    }
    if (!m_staged.primaryGpu.isEmpty()) {
        bool present = false;
        for (const QVariant& item : out) {
            if (item.toMap().value(QLatin1String("value")).toString() == m_staged.primaryGpu) {
                present = true;
                break;
            }
        }
        if (!present) {
            addOpt(m_staged.primaryGpu, m_staged.primaryGpu);
        }
    }
    return out;
}

bool CompatibilityPageController::validationValid() const noexcept
{
    return m_validationValid;
}

QString CompatibilityPageController::validationSummary() const
{
    return m_validationSummary;
}

QVariantList CompatibilityPageController::validationDiagnostics() const
{
    return m_validationDiagnostics;
}

void CompatibilityPageController::validateConfig()
{
    const quint64 gen = ++m_validateGen;
    if (m_ipc && m_ipc->isConnected()) {
        const QPointer<CompatibilityPageController> guard(this);
        QJsonArray params;
        if (m_store && !m_store->configPath().isEmpty()) {
            params.append(m_store->configPath());
        }
        m_ipc->call(QStringLiteral("config"), QStringLiteral("validate"), params,
                    [guard, gen](const PhosphorIpc::IpcReply& reply) {
                        if (!guard || gen != guard->m_validateGen) {
                            return;
                        }
                        if (reply.isError() || !reply.result.isObject()) {
                            QVariantMap err;
                            err.insert(QStringLiteral("path"), QStringLiteral("$"));
                            err.insert(QStringLiteral("severity"), QStringLiteral("error"));
                            err.insert(QStringLiteral("message"), reply.errorMessage);
                            guard->applyValidationResult(false, QVariantList{err}, {});
                            return;
                        }
                        const QJsonObject obj = reply.result.toObject();
                        guard->applyValidationResult(obj.value(QLatin1String("valid")).toBool(false),
                                                     obj.value(QLatin1String("errors")).toArray().toVariantList(),
                                                     obj.value(QLatin1String("warnings")).toArray().toVariantList());
                    });
        return;
    }

    // Offline fallback: validate syntax and structured config schema locally.
    QJsonObject root;
    QString err;
    if (!m_store || !m_store->readRoot(root, err)) {
        QVariantMap diag;
        diag.insert(QStringLiteral("path"), QStringLiteral("$"));
        diag.insert(QStringLiteral("severity"), QStringLiteral("error"));
        diag.insert(QStringLiteral("message"),
                    err.isEmpty() ? QCoreApplication::translate("phosphor", "Configuration store is unavailable.")
                                  : err);
        applyValidationResult(false, QVariantList{diag}, {});
        return;
    }
    const ConfigReport report = configReport(root);
    applyValidationResult(report.errors.isEmpty(), report.errors, report.warnings);
}

bool CompatibilityPageController::exportConfigToFile(const QString& destinationPath)
{
    const QString dest = normalizeLocalPath(destinationPath);
    if (dest.isEmpty() || !m_store) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Choose a valid destination file."));
        return false;
    }
    QJsonObject root;
    QString err;
    if (!m_store->readRoot(root, err)) {
        Q_EMIT ioActionFinished(false, err);
        return false;
    }
    QSaveFile out(dest);
    if (!out.open(QIODevice::WriteOnly)) {
        Q_EMIT ioActionFinished(false, out.errorString());
        return false;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(payload) != payload.size() || !out.commit()) {
        Q_EMIT ioActionFinished(false, out.errorString());
        return false;
    }
    Q_EMIT ioActionFinished(true, QCoreApplication::translate("phosphor", "Exported configuration."));
    return true;
}

bool CompatibilityPageController::importConfigFromFile(const QString& sourcePath)
{
    const QString src = normalizeLocalPath(sourcePath);
    if (src.isEmpty() || !m_store) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Choose a valid configuration file."));
        return false;
    }
    const QFileInfo fi(src);
    if (!fi.exists() || !fi.isFile()) {
        Q_EMIT ioActionFinished(false,
                                QCoreApplication::translate("phosphor", "Imported path must be a regular file."));
        return false;
    }
    QFile in(src);
    if (!in.open(QIODevice::ReadOnly)) {
        Q_EMIT ioActionFinished(false, in.errorString());
        return false;
    }
    constexpr qint64 kMaxImportBytes = 4 * 1024 * 1024;
    const QByteArray raw = in.read(kMaxImportBytes + 1);
    if (raw.size() > kMaxImportBytes) {
        Q_EMIT ioActionFinished(false, QCoreApplication::translate("phosphor", "Configuration file is too large."));
        return false;
    }
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        Q_EMIT ioActionFinished(
            false,
            parseErr.error != QJsonParseError::NoError
                ? parseErr.errorString()
                : QCoreApplication::translate("phosphor", "Imported file must contain a JSON object."));
        return false;
    }

    const QJsonObject imported = doc.object();
    const ConfigReport report = configReport(imported);
    if (!report.errors.isEmpty()) {
        const QVariantMap firstErr = report.errors.first().toMap();
        const QString errPath = firstErr.value(QLatin1String("path")).toString();
        const QString errMsg = firstErr.value(QLatin1String("message")).toString();
        // Most reasons start with the name of the setting.
        Q_EMIT ioActionFinished(
            false,
            errMsg.startsWith(errPath)
                ? QCoreApplication::translate("phosphor", "Invalid configuration: %1").arg(errMsg)
                : QCoreApplication::translate("phosphor", "Invalid configuration at %1: %2").arg(errPath, errMsg));
        return false;
    }

    QString err;
    if (!m_store->replaceRootDirect(imported, QStringLiteral("import"), err)) {
        Q_EMIT ioActionFinished(false, err);
        return false;
    }

    State reloaded;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT ioActionFinished(false, err);
        return false;
    }
    const bool gpuChanged = (m_staged.primaryGpu != reloaded.primaryGpu);
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (gpuChanged) {
        Q_EMIT gpuOptionsChanged();
    }
    if (changed) {
        Q_EMIT stateChanged();
    }
    m_store->scheduleReload(false);
    Q_EMIT ioActionFinished(true, QCoreApplication::translate("phosphor", "Imported configuration."));
    return true;
}

bool CompatibilityPageController::isDirty() const
{
    return m_dirty;
}

bool CompatibilityPageController::supportsReset() const
{
    return true;
}

void CompatibilityPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QString err;
    const auto write = [](const State& state) {
        return [&state](QJsonObject& root) {
            const State defaults{};
            QJsonObject renObj = root.value(QLatin1String("render")).toObject();
            if (state.primaryGpu.isEmpty()) {
                renObj.remove(QLatin1String("primaryGpu"));
            } else {
                renObj.insert(QLatin1String("primaryGpu"), state.primaryGpu);
            }
            if (state.directScanout == defaults.directScanout) {
                renObj.remove(QLatin1String("directScanout"));
            } else {
                renObj.insert(QLatin1String("directScanout"), state.directScanout);
            }
            if (state.explicitSync == defaults.explicitSync) {
                renObj.remove(QLatin1String("explicitSync"));
            } else {
                renObj.insert(QLatin1String("explicitSync"), state.explicitSync);
            }
            if (state.vfrIdle == defaults.vfrIdle) {
                renObj.remove(QLatin1String("vfrIdle"));
            } else {
                renObj.insert(QLatin1String("vfrIdle"), state.vfrIdle);
            }

            if (renObj.isEmpty()) {
                root.remove(QLatin1String("render"));
            } else {
                root.insert(QLatin1String("render"), renObj);
            }

            if (state.configWatchReload == defaults.configWatchReload) {
                root.remove(QLatin1String("configWatchReload"));
            } else {
                root.insert(QLatin1String("configWatchReload"), state.configWatchReload);
            }
        };
    };
    const bool ok = m_store->saveChanges(write(m_saved), write(m_staged), QStringLiteral("render"), err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void CompatibilityPageController::discard()
{
    State reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool gpuChanged = (m_staged.primaryGpu != reloaded.primaryGpu);
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    updateDirty();
    if (gpuChanged) {
        Q_EMIT gpuOptionsChanged();
    }
    if (changed) {
        Q_EMIT stateChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void CompatibilityPageController::resetToDefaults()
{
    const State defaults{};
    if (m_staged == defaults) {
        return;
    }
    const bool gpuChanged = (m_staged.primaryGpu != defaults.primaryGpu);
    m_staged = defaults;
    updateDirty();
    if (gpuChanged) {
        Q_EMIT gpuOptionsChanged();
    }
    Q_EMIT stateChanged();
}

bool CompatibilityPageController::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonObject renObj = root.value(QLatin1String("render")).toObject();
    if (renObj.value(QLatin1String("primaryGpu")).isString()) {
        outState.primaryGpu = renObj.value(QLatin1String("primaryGpu")).toString().trimmed();
    }
    if (renObj.value(QLatin1String("directScanout")).isBool()) {
        outState.directScanout = renObj.value(QLatin1String("directScanout")).toBool();
    }
    if (renObj.value(QLatin1String("explicitSync")).isBool()) {
        outState.explicitSync = renObj.value(QLatin1String("explicitSync")).toBool();
    }
    if (renObj.value(QLatin1String("vfrIdle")).isBool()) {
        outState.vfrIdle = renObj.value(QLatin1String("vfrIdle")).toBool();
    }
    if (root.value(QLatin1String("configWatchReload")).isBool()) {
        outState.configWatchReload = root.value(QLatin1String("configWatchReload")).toBool();
    }
    return true;
}

void CompatibilityPageController::applyValidationResult(bool valid, const QVariantList& errors,
                                                        const QVariantList& warnings)
{
    m_validationValid = valid;
    QVariantList all;
    all.reserve(errors.size() + warnings.size());
    for (const QVariant& e : errors) {
        all.append(e);
    }
    for (const QVariant& w : warnings) {
        all.append(w);
    }
    m_validationDiagnostics = all;
    if (valid && warnings.isEmpty()) {
        m_validationSummary = QCoreApplication::translate("phosphor", "Configuration is valid.");
    } else if (valid) {
        m_validationSummary =
            QCoreApplication::translate("phosphor", "Valid with %1 warning(s).").arg(QString::number(warnings.size()));
    } else {
        m_validationSummary = QCoreApplication::translate("phosphor", "Found %1 error(s) and %2 warning(s).")
                                  .arg(QString::number(errors.size()), QString::number(warnings.size()));
    }
    Q_EMIT validationChanged();
}

void CompatibilityPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
