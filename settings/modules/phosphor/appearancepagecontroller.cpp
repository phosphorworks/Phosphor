// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "appearancepagecontroller.h"

#include "phosphorconfigstore.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QStandardPaths>
#include <QVariantMap>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {

constexpr int kMinFontSizePt = 6;
constexpr int kMaxFontSizePt = 36;
constexpr int kMaxNameLen = 128;

QString normalizeSubpixel(const QString& raw, const QString& fallback)
{
    const QString s = raw.trimmed().toLower();
    if (s == QLatin1String("rgb")) {
        return QStringLiteral("rgb");
    }
    if (s == QLatin1String("bgr")) {
        return QStringLiteral("bgr");
    }
    if (s == QLatin1String("grayscale") || s == QLatin1String("gray")) {
        return QStringLiteral("grayscale");
    }
    if (s == QLatin1String("off") || s == QLatin1String("none")) {
        return QStringLiteral("off");
    }
    return fallback;
}

QString normalizeHinting(const QString& raw, const QString& fallback)
{
    const QString s = raw.trimmed().toLower();
    if (s == QLatin1String("none") || s == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    if (s == QLatin1String("slight")) {
        return QStringLiteral("slight");
    }
    if (s == QLatin1String("medium")) {
        return QStringLiteral("medium");
    }
    if (s == QLatin1String("full")) {
        return QStringLiteral("full");
    }
    return fallback;
}

QString normalizePortalScheme(const QString& raw, const QString& fallback)
{
    const QString s = raw.trimmed().toLower();
    if (s == QLatin1String("follow") || s == QLatin1String("auto") || s == QLatin1String("default")) {
        return QStringLiteral("follow");
    }
    if (s == QLatin1String("dark") || s == QLatin1String("prefer-dark")) {
        return QStringLiteral("dark");
    }
    if (s == QLatin1String("light") || s == QLatin1String("prefer-light")) {
        return QStringLiteral("light");
    }
    return fallback;
}

QString sanitizeName(const QString& raw, const QString& fallback)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > kMaxNameLen) {
        return fallback;
    }
    return trimmed;
}

// As sanitizeName(), but an empty family is a value: the bundled font.
QString sanitizeFontFamily(const QString& raw, const QString& fallback)
{
    return raw.trimmed().isEmpty() ? QString() : sanitizeName(raw, fallback);
}

int readClampedSize(const QJsonObject& obj, QLatin1String key, int fallback)
{
    const QJsonValue v = obj.value(key);
    if (!v.isDouble()) {
        return fallback;
    }
    const double d = v.toDouble();
    if (!std::isfinite(d)) {
        return fallback;
    }
    return static_cast<int>(
        std::lround(std::clamp(d, static_cast<double>(kMinFontSizePt), static_cast<double>(kMaxFontSizePt))));
}

} // namespace

AppearancePageController::AppearancePageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    QString err;
    State initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;
    refreshIconThemes();
}

QString AppearancePageController::interfaceFont() const
{
    return m_staged.interfaceFont;
}

void AppearancePageController::setInterfaceFont(const QString& family)
{
    const QString norm = sanitizeFontFamily(family, m_staged.interfaceFont);
    if (m_staged.interfaceFont == norm) {
        return;
    }
    m_staged.interfaceFont = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

int AppearancePageController::interfaceFontSize() const noexcept
{
    return m_staged.interfaceFontSize;
}

void AppearancePageController::setInterfaceFontSize(int sizePt)
{
    const int clamped = std::clamp(sizePt, kMinFontSizePt, kMaxFontSizePt);
    if (m_staged.interfaceFontSize == clamped) {
        return;
    }
    m_staged.interfaceFontSize = clamped;
    updateDirty();
    Q_EMIT stateChanged();
}

QString AppearancePageController::fixedWidthFont() const
{
    return m_staged.fixedWidthFont;
}

void AppearancePageController::setFixedWidthFont(const QString& family)
{
    const QString norm = sanitizeFontFamily(family, m_staged.fixedWidthFont);
    if (m_staged.fixedWidthFont == norm) {
        return;
    }
    m_staged.fixedWidthFont = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

int AppearancePageController::fixedWidthFontSize() const noexcept
{
    return m_staged.fixedWidthFontSize;
}

void AppearancePageController::setFixedWidthFontSize(int sizePt)
{
    const int clamped = std::clamp(sizePt, kMinFontSizePt, kMaxFontSizePt);
    if (m_staged.fixedWidthFontSize == clamped) {
        return;
    }
    m_staged.fixedWidthFontSize = clamped;
    updateDirty();
    Q_EMIT stateChanged();
}

QString AppearancePageController::subpixelRendering() const
{
    return m_staged.subpixelRendering;
}

void AppearancePageController::setSubpixelRendering(const QString& mode)
{
    const QString norm = normalizeSubpixel(mode, m_staged.subpixelRendering);
    if (m_staged.subpixelRendering == norm) {
        return;
    }
    m_staged.subpixelRendering = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString AppearancePageController::fontHinting() const
{
    return m_staged.fontHinting;
}

void AppearancePageController::setFontHinting(const QString& mode)
{
    const QString norm = normalizeHinting(mode, m_staged.fontHinting);
    if (m_staged.fontHinting == norm) {
        return;
    }
    m_staged.fontHinting = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QString AppearancePageController::iconTheme() const
{
    return m_staged.iconTheme;
}

void AppearancePageController::setIconTheme(const QString& theme)
{
    const QString norm = sanitizeName(theme, m_staged.iconTheme);
    if (m_staged.iconTheme == norm) {
        return;
    }
    m_staged.iconTheme = norm;
    if (!m_iconThemes.contains(norm)) {
        m_iconThemes.append(norm);
        Q_EMIT iconThemesChanged();
    }
    updateDirty();
    Q_EMIT stateChanged();
}

QString AppearancePageController::portalColorScheme() const
{
    return m_staged.portalColorScheme;
}

void AppearancePageController::setPortalColorScheme(const QString& scheme)
{
    const QString norm = normalizePortalScheme(scheme, m_staged.portalColorScheme);
    if (m_staged.portalColorScheme == norm) {
        return;
    }
    m_staged.portalColorScheme = norm;
    updateDirty();
    Q_EMIT stateChanged();
}

QStringList AppearancePageController::availableIconThemes() const
{
    return m_iconThemes;
}

QVariantList AppearancePageController::iconThemeModel() const
{
    QVariantList model;
    model.reserve(m_iconThemes.size());
    for (const QString& theme : m_iconThemes) {
        model.append(QVariantMap{
            {QStringLiteral("text"), theme},
            {QStringLiteral("value"), theme},
        });
    }
    return model;
}

void AppearancePageController::refreshIconThemes()
{
    QStringList dirs;
    auto addDir = [&dirs](const QString& d) {
        if (!d.isEmpty() && !dirs.contains(d)) {
            dirs.append(d);
        }
    };
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (!home.isEmpty()) {
        addDir(QDir(home).filePath(QStringLiteral(".icons")));
    }
    for (const QString& base : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) {
        addDir(QDir(base).filePath(QStringLiteral("icons")));
    }
    addDir(QStringLiteral("/usr/share/icons"));

    // Per the Freedesktop Icon Theme Specification, cursor-only themes also ship an index.theme
    // without Directories=/ScaledDirectories= inside [Icon Theme]; filter those out.
    auto hasIconDirectories = [](const QString& indexPath) -> bool {
        const QFileInfo fi(indexPath);
        if (!fi.exists() || !fi.isFile() || fi.size() <= 0 || fi.size() > 512 * 1024) {
            return false;
        }
        QFile f(indexPath);
        if (!f.open(QIODevice::ReadOnly)) {
            return false;
        }
        bool inIconThemeSection = false;
        while (!f.atEnd()) {
            const QByteArray rawLine = f.readLine(4096).trimmed();
            if (rawLine.isEmpty() || rawLine.startsWith('#')) {
                continue;
            }
            if (rawLine.startsWith('[')) {
                inIconThemeSection = (rawLine == "[Icon Theme]");
                continue;
            }
            if (!inIconThemeSection) {
                continue;
            }
            if (rawLine.startsWith("Directories=") || rawLine.startsWith("ScaledDirectories=")) {
                const qsizetype eq = rawLine.indexOf('=');
                if (eq >= 0 && !rawLine.mid(eq + 1).trimmed().isEmpty()) {
                    return true;
                }
            }
        }
        return false;
    };

    QStringList discovered;
    for (const QString& dirPath : dirs) {
        const QDir d(dirPath);
        if (!d.exists()) {
            continue;
        }
        for (const QFileInfo& fi : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
            const QString themeName = fi.fileName();
            if (themeName == QLatin1String("default") || themeName == QLatin1String("hicolor")
                || themeName == QLatin1String("locolor") || discovered.contains(themeName)) {
                continue;
            }
            if (hasIconDirectories(QDir(fi.absoluteFilePath()).filePath(QStringLiteral("index.theme")))) {
                discovered.append(themeName);
            }
        }
    }
    if (discovered.isEmpty()) {
        discovered = {
            QStringLiteral("breeze-dark"),
            QStringLiteral("breeze"),
            QStringLiteral("Papirus-Dark"),
            QStringLiteral("Adwaita"),
        };
    }
    if (!m_staged.iconTheme.isEmpty() && !discovered.contains(m_staged.iconTheme)) {
        discovered.prepend(m_staged.iconTheme);
    }
    if (m_iconThemes != discovered) {
        m_iconThemes = std::move(discovered);
        Q_EMIT iconThemesChanged();
    }
}

bool AppearancePageController::isDirty() const
{
    return m_dirty;
}

bool AppearancePageController::supportsReset() const
{
    return true;
}

void AppearancePageController::apply()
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
    const State target = m_staged;
    const State defaults{};
    const bool ok = m_store->mutateRoot(
        [&target, &defaults](QJsonObject& root) {
            QJsonObject obj = root.value(QLatin1String("appearance")).toObject();
            auto setOrRemoveStr = [&](QLatin1String key, const QString& val, const QString& defVal) {
                if (val == defVal) {
                    obj.remove(key);
                } else {
                    obj.insert(key, val);
                }
            };
            auto setOrRemoveInt = [&](QLatin1String key, int val, int defVal) {
                if (val == defVal) {
                    obj.remove(key);
                } else {
                    obj.insert(key, val);
                }
            };

            setOrRemoveStr(QLatin1String("interfaceFont"), target.interfaceFont, defaults.interfaceFont);
            setOrRemoveInt(QLatin1String("interfaceFontSize"), target.interfaceFontSize, defaults.interfaceFontSize);
            setOrRemoveStr(QLatin1String("fixedWidthFont"), target.fixedWidthFont, defaults.fixedWidthFont);
            setOrRemoveInt(QLatin1String("fixedWidthFontSize"), target.fixedWidthFontSize, defaults.fixedWidthFontSize);
            setOrRemoveStr(QLatin1String("subpixelRendering"), target.subpixelRendering, defaults.subpixelRendering);
            setOrRemoveStr(QLatin1String("fontHinting"), target.fontHinting, defaults.fontHinting);
            setOrRemoveStr(QLatin1String("iconTheme"), target.iconTheme, defaults.iconTheme);
            setOrRemoveStr(QLatin1String("portalColorScheme"), target.portalColorScheme, defaults.portalColorScheme);

            if (obj.isEmpty()) {
                root.remove(QLatin1String("appearance"));
            } else {
                root.insert(QLatin1String("appearance"), obj);
            }
        },
        QStringLiteral("appearance"), err);

    if (!ok) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void AppearancePageController::discard()
{
    State reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    const bool changed = !(m_staged == reloaded);
    m_saved = reloaded;
    m_staged = m_saved;
    refreshIconThemes();
    updateDirty();
    if (changed) {
        Q_EMIT stateChanged();
    }
    Q_EMIT discardResult(true, QString());
}

void AppearancePageController::resetToDefaults()
{
    const State defaults{};
    if (m_staged == defaults) {
        return;
    }
    m_staged = defaults;
    refreshIconThemes();
    updateDirty();
    Q_EMIT stateChanged();
}

bool AppearancePageController::loadFromStore(State& outState, QString& errorOut) const
{
    outState = State{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("appearance"), obj, errorOut)) {
        return false;
    }
    if (obj.value(QLatin1String("interfaceFont")).isString()) {
        outState.interfaceFont =
            sanitizeFontFamily(obj.value(QLatin1String("interfaceFont")).toString(), outState.interfaceFont);
    }
    outState.interfaceFontSize = readClampedSize(obj, QLatin1String("interfaceFontSize"), outState.interfaceFontSize);
    if (obj.value(QLatin1String("fixedWidthFont")).isString()) {
        outState.fixedWidthFont =
            sanitizeFontFamily(obj.value(QLatin1String("fixedWidthFont")).toString(), outState.fixedWidthFont);
    }
    outState.fixedWidthFontSize =
        readClampedSize(obj, QLatin1String("fixedWidthFontSize"), outState.fixedWidthFontSize);
    if (obj.value(QLatin1String("subpixelRendering")).isString()) {
        outState.subpixelRendering =
            normalizeSubpixel(obj.value(QLatin1String("subpixelRendering")).toString(), outState.subpixelRendering);
    }
    if (obj.value(QLatin1String("fontHinting")).isString()) {
        outState.fontHinting =
            normalizeHinting(obj.value(QLatin1String("fontHinting")).toString(), outState.fontHinting);
    }
    if (obj.value(QLatin1String("iconTheme")).isString()) {
        outState.iconTheme = sanitizeName(obj.value(QLatin1String("iconTheme")).toString(), outState.iconTheme);
    }
    if (obj.value(QLatin1String("portalColorScheme")).isString()) {
        outState.portalColorScheme =
            normalizePortalScheme(obj.value(QLatin1String("portalColorScheme")).toString(), outState.portalColorScheme);
    }
    return true;
}

void AppearancePageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
