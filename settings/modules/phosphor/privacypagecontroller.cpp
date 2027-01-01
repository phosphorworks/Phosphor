// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "privacypagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>

namespace Phosphor::ControlModule {

namespace {

bool isShownAppId(const QString& appId)
{
    return !appId.isEmpty() && appId.size() <= 128;
}

QString shownAppId(const QJsonValue& value)
{
    const QString appId = value.toString().trimmed();
    return isShownAppId(appId) ? appId : QString();
}

} // namespace

PrivacyPageController::PrivacyPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    QStringList initial;
    if (loadFromStore(initial, m_hasHidden, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
}

QStringList PrivacyPageController::screencastBlockAppIds() const
{
    return m_staged;
}

bool PrivacyPageController::addBlockedAppId(const QString& appId)
{
    const QString trimmed = appId.trimmed();
    if (!isShownAppId(trimmed) || m_staged.contains(trimmed)) {
        return false;
    }
    setStaged(m_staged + QStringList{trimmed});
    return true;
}

bool PrivacyPageController::removeBlockedAppId(int index)
{
    if (index < 0 || index >= m_staged.size()) {
        return false;
    }
    QStringList next = m_staged;
    next.removeAt(index);
    setStaged(next);
    return true;
}

bool PrivacyPageController::isDirty() const
{
    return m_dirty;
}

bool PrivacyPageController::supportsReset() const
{
    return true;
}

void PrivacyPageController::apply()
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
    const QString label = QStringLiteral("privacy");
    const auto write = [this](const QStringList& appIds) {
        return [this, &appIds](QJsonObject& root) {
            writeAppIds(root, m_saved, appIds);
        };
    };
    const bool ok = m_isReset ? m_store->mutateRoot(
                                    [this](QJsonObject& root) {
                                        root = withOneSpelling(root, [](const QString& path) {
                                            return path.startsWith(QLatin1String("privacy."));
                                        });
                                        QJsonObject privacy = root.value(QLatin1String("privacy")).toObject();
                                        privacy.remove(QLatin1String("screencastBlockAppIds"));
                                        setSection(root, QLatin1StringView("privacy"), privacy);
                                        writeAppIds(root, {}, m_staged);
                                    },
                                    label, err)
                              : m_store->saveChanges(write(m_saved), write(m_staged), label, err);
    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    // The file can have entries that came after the page read it.
    if (!readAgain(err)) {
        m_saved = m_staged;
        m_isReset = false;
        updateDirty();
    }
    Q_EMIT applyResult(true, QString());
}

void PrivacyPageController::writeAppIds(QJsonObject& root, const QStringList& shown, const QStringList& appIds)
{
    QJsonObject privacy = root.value(QLatin1String("privacy")).toObject();
    writeTexts(
        privacy, QLatin1StringView("screencastBlockAppIds"), shown, appIds, &shownAppId,
        [](const QString& appId) {
            return QJsonValue(appId);
        },
        true);
    setSection(root, QLatin1StringView("privacy"), privacy);
}

bool PrivacyPageController::readAgain(QString& errorOut)
{
    QStringList reloaded;
    bool hasHidden = false;
    if (!loadFromStore(reloaded, hasHidden, errorOut)) {
        return false;
    }
    m_saved = reloaded;
    m_hasHidden = hasHidden;
    m_isReset = false;
    setStaged(reloaded);
    return true;
}

void PrivacyPageController::discard()
{
    QString err;
    const bool ok = readAgain(err);
    Q_EMIT discardResult(ok, err);
}

void PrivacyPageController::resetToDefaults()
{
    m_isReset = true;
    setStaged({});
}

bool PrivacyPageController::loadFromStore(QStringList& outAppIds, bool& outHasHidden, QString& errorOut) const
{
    outAppIds.clear();
    outHasHidden = false;
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonValue section = withOneSpelling(root).value(QLatin1String("privacy"));
    outHasHidden = !section.isUndefined() && !section.isObject();
    outAppIds = shownTexts(section.toObject().value(QLatin1String("screencastBlockAppIds")), &shownAppId, outHasHidden);
    outAppIds.removeDuplicates();
    return true;
}

void PrivacyPageController::setStaged(const QStringList& next)
{
    const bool changed = m_staged != next;
    m_staged = next;
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
}

void PrivacyPageController::updateDirty()
{
    const bool nextDirty = m_staged != m_saved || (m_isReset && m_hasHidden);
    // A reset that changes nothing is over.
    m_isReset = m_isReset && nextDirty;
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
