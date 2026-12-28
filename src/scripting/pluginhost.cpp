// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <scripting/PluginHost.h>

#include <core/AccessibilityState.h>
#include <core/Compositor.h>

#include <PhosphorScripting/LuauEngine.h>
#include <PhosphorScripting/LuauWatchdog.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMetaType>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static void ensurePhosphorScriptingResources()
{
    Q_INIT_RESOURCE(phosphor_scripting);
}

namespace Phosphor {

Q_LOGGING_CATEGORY(lcPhosphorScripting, "phosphor.scripting", QtInfoMsg)

namespace {

constexpr std::int32_t kMinWindowCoord = -32768;
constexpr std::int32_t kMaxWindowCoord = 32768;
constexpr std::int32_t kMinWindowSize = 1;
constexpr std::int32_t kMaxWindowSize = 16384;
constexpr std::int32_t kMaxWorkspaceIndex = 1024;
constexpr int kMaxWindowIdLen = 128;

const QStringList& knownHookNames()
{
    static const QStringList hooks = {
        QStringLiteral("onLoad"),
        QStringLiteral("onUnload"),
        QStringLiteral("onWindowCreated"),
        QStringLiteral("onWindowClosed"),
        QStringLiteral("onWindowFocused"),
        QStringLiteral("onWindowMetadataChanged"),
        QStringLiteral("onWindowRuleMatch"),
        QStringLiteral("onWorkspaceChanged"),
        QStringLiteral("onOutputAdded"),
        QStringLiteral("onOutputRemoved"),
        QStringLiteral("onOutputProfileChanged"),
        QStringLiteral("onTagChanged"),
        QStringLiteral("onTabGroupChanged"),
        QStringLiteral("onScratchpadChanged"),
        QStringLiteral("onAction"),
    };
    return hooks;
}

[[nodiscard]] bool isValidPluginId(const QString& id)
{
    if (id.isEmpty() || id.size() > PluginHost::kMaxPluginIdLen) {
        return false;
    }
    for (const QChar ch : id) {
        const ushort u = ch.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.'
            || u == '_' || u == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] QString sanitizePluginId(const QString& raw)
{
    QString out;
    out.reserve(std::min<qsizetype>(raw.size(), PluginHost::kMaxPluginIdLen));
    for (const QChar ch : raw) {
        if (out.size() >= PluginHost::kMaxPluginIdLen) {
            break;
        }
        const ushort u = ch.unicode();
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.' || u == '_'
            || u == '-') {
            out.append(ch);
        } else {
            out.append(QLatin1Char('_'));
        }
    }
    return out;
}

[[nodiscard]] QString sanitizeMetaString(const QVariant& value, int maxLen = PluginHost::kMaxMetaStringLen)
{
    if (value.typeId() != QMetaType::QString) {
        return {};
    }
    QString s = value.toString().trimmed();
    if (s.size() > maxLen) {
        s.truncate(maxLen);
    }
    return s;
}

[[nodiscard]] QString sanitizeLogText(const QString& raw)
{
    QString out;
    const qsizetype limit = std::min<qsizetype>(raw.size(), PluginHost::kMaxLogMessageLen);
    out.reserve(limit);
    for (qsizetype i = 0; i < limit; ++i) {
        const QChar ch = raw.at(i);
        if (ch.unicode() < 0x20 || ch.unicode() == 0x7f) {
            out.append(QLatin1Char(' '));
        } else {
            out.append(ch);
        }
    }
    return out;
}

[[nodiscard]] bool extractStrictBool(const QVariantMap& map, const QString& key, bool& out)
{
    const auto it = map.constFind(key);
    if (it == map.constEnd() || it.value().typeId() != QMetaType::Bool) {
        return false;
    }
    out = it.value().toBool();
    return true;
}

[[nodiscard]] bool extractStrictDouble(const QVariantMap& map, const QString& key, double& out)
{
    const auto it = map.constFind(key);
    if (it == map.constEnd()) {
        return false;
    }
    const int tid = it.value().typeId();
    if (tid != QMetaType::Double && tid != QMetaType::Float && tid != QMetaType::Int && tid != QMetaType::LongLong
        && tid != QMetaType::UInt && tid != QMetaType::ULongLong) {
        return false;
    }
    const double val = it.value().toDouble();
    if (!std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

[[nodiscard]] bool extractStrictInt32(const QVariantMap& map, const QString& key, std::int32_t minVal,
                                      std::int32_t maxVal, std::int32_t& out)
{
    double val = 0.0;
    if (!extractStrictDouble(map, key, val)) {
        return false;
    }
    if (std::floor(val) != val) {
        return false;
    }
    if (val < static_cast<double>(minVal) || val > static_cast<double>(maxVal)) {
        return false;
    }
    out = static_cast<std::int32_t>(val);
    return true;
}

[[nodiscard]] bool extractStrictString(const QVariantMap& map, const QString& key, int maxLen, QString& out)
{
    const auto it = map.constFind(key);
    if (it == map.constEnd() || it.value().typeId() != QMetaType::QString) {
        return false;
    }
    const QString s = it.value().toString();
    if (s.isEmpty() || s.size() > maxLen) {
        return false;
    }
    out = s;
    return true;
}

[[nodiscard]] WorkspaceId resolveWorkspaceArg(const Compositor& compositor, const QVariantMap& action)
{
    const auto it = action.constFind(QStringLiteral("workspace"));
    if (it == action.constEnd()) {
        return {};
    }
    const QVariant& v = it.value();
    if (v.typeId() == QMetaType::QString) {
        const QString s = v.toString().trimmed();
        if (s.isEmpty() || s.size() > 128) {
            return {};
        }
        const QByteArray utf8 = s.toUtf8();
        return compositor.workspaceByUuid(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    }
    std::int32_t wsNum = 0;
    if (!extractStrictInt32(action, QStringLiteral("workspace"), 1, kMaxWorkspaceIndex, wsNum)) {
        return {};
    }
    const auto uNum = static_cast<std::uint32_t>(wsNum);
    WorkspaceId ws = compositor.workspaceByNumber(uNum);
    if (!ws.isValid()) {
        ws = compositor.workspaceAtPosition(uNum);
    }
    return ws;
}

[[nodiscard]] bool isMemoryExhaustedError(const QString& message)
{
    return message.contains(QLatin1String("not enough memory"), Qt::CaseInsensitive)
        || message.contains(QLatin1String("out of memory"), Qt::CaseInsensitive);
}

} // namespace

QVariantMap PluginInfo::toVariantMap() const
{
    QVariantMap m;
    m.insert(QStringLiteral("id"), id);
    m.insert(QStringLiteral("name"), name);
    m.insert(QStringLiteral("version"), version);
    m.insert(QStringLiteral("description"), description);
    m.insert(QStringLiteral("author"), author);
    m.insert(QStringLiteral("path"), path);
    m.insert(QStringLiteral("hooks"), hooks);
    m.insert(QStringLiteral("enabled"), enabled);
    m.insert(QStringLiteral("autoDisabled"), autoDisabled);
    m.insert(QStringLiteral("callCount"), static_cast<qulonglong>(callCount));
    m.insert(QStringLiteral("errorCount"), static_cast<qulonglong>(errorCount));
    m.insert(QStringLiteral("timeoutCount"), static_cast<qulonglong>(timeoutCount));
    m.insert(QStringLiteral("rejectedActionCount"), static_cast<qulonglong>(rejectedActionCount));
    m.insert(QStringLiteral("lastError"), lastError);
    m.insert(QStringLiteral("memoryUsedBytes"), static_cast<qulonglong>(memoryUsedBytes));
    m.insert(QStringLiteral("peakMemoryBytes"), static_cast<qulonglong>(peakMemoryBytes));
    return m;
}

QVariantMap PluginInvokeResult::toVariantMap() const
{
    QVariantMap m;
    m.insert(QStringLiteral("ok"), ok);
    m.insert(QStringLiteral("appliedActions"), appliedActions);
    m.insert(QStringLiteral("rejectedActions"), rejectedActions);
    m.insert(QStringLiteral("error"), error);
    if (result.isValid()) {
        m.insert(QStringLiteral("result"), result);
    }
    return m;
}

PluginHost::PluginHost(Compositor* compositor, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_watchdog(std::make_shared<PhosphorScripting::LuauWatchdog>())
{
    ensurePhosphorScriptingResources();
    QFile preludeFile(QStringLiteral(":/phosphor/scripting/phosphor_prelude.luau"));
    if (preludeFile.open(QIODevice::ReadOnly)) {
        m_preludeSource = preludeFile.readAll();
    } else {
        qCCritical(lcPhosphorScripting) << "Failed to open bundled phosphor_prelude.luau resource";
    }

    if (m_compositor) {
        m_compositor->setScriptingObserver(ScriptingObserver{
            this,
            &PluginHost::handleOutputAdded,
            &PluginHost::handleOutputRemoved,
            &PluginHost::handleViewMapped,
            &PluginHost::handleViewUnmapped,
            &PluginHost::handleViewDestroyed,
            &PluginHost::handleViewFocusChanged,
            &PluginHost::handleViewMetadataChanged,
            &PluginHost::handleWorkspaceChanged,
            &PluginHost::handleOutputProfileChanged,
            &PluginHost::handleTagChanged,
            &PluginHost::handleTabGroupChanged,
            &PluginHost::handleScratchpadChanged,
        });
        m_observerAttached = true;
    }
}

PluginHost::~PluginHost()
{
    m_suppressChangedSignals = true;
    if (m_compositor && m_observerAttached) {
        m_compositor->setScriptingObserver(ScriptingObserver{});
        m_observerAttached = false;
    }
    unloadAll();
}

void PluginHost::setPartsProvider(std::function<QVariantList(WorkspaceId)> provider)
{
    m_parts = std::move(provider);
}

QString PluginHost::defaultPluginDirectory()
{
    const QString configBase = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    if (configBase.isEmpty()) {
        return {};
    }
    return QDir(configBase).filePath(QStringLiteral("phosphor/plugins"));
}

QStringList PluginHost::searchPaths() const
{
    QStringList dirs;
    auto appendUnique = [&dirs](const QString& candidate) {
        const QString cleaned = QDir::cleanPath(candidate);
        if (!cleaned.isEmpty() && !dirs.contains(cleaned)) {
            dirs.append(cleaned);
        }
    };
    const QString defDir = defaultPluginDirectory();
    if (!defDir.isEmpty()) {
        appendUnique(defDir);
    }
    for (const QString& extra : m_config.paths) {
        appendUnique(extra);
    }
    // Installed phosphor-packages stores (user and system Luau plugin packages).
    const QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!dataHome.isEmpty()) {
        appendUnique(QDir(dataHome).filePath(QStringLiteral("phosphor-works/phosphor/packages")));
        appendUnique(QDir(dataHome).filePath(QStringLiteral("phosphor-works/packages")));
    }
    for (const QString& base : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) {
        appendUnique(QDir(base).filePath(QStringLiteral("phosphor-works/phosphor/packages")));
        appendUnique(QDir(base).filePath(QStringLiteral("phosphor-works/packages")));
    }
    return dirs;
}

void PluginHost::applyConfig(const PluginsConfig& config)
{
    PluginsConfig next = config;
    next.timeoutMs = std::clamp(next.timeoutMs, PluginsConfig::kMinTimeoutMs, PluginsConfig::kMaxTimeoutMs);
    next.memoryCapMiB = std::clamp(next.memoryCapMiB, PluginsConfig::kMinMemoryCapMiB, PluginsConfig::kMaxMemoryCapMiB);

    const bool configChanged = (next.enabled != m_config.enabled) || (next.paths != m_config.paths)
        || (next.disabled != m_config.disabled) || (next.timeoutMs != m_config.timeoutMs)
        || (next.memoryCapMiB != m_config.memoryCapMiB);
    m_config = std::move(next);

    const bool emitted = reloadAllInternal();
    if (!emitted && configChanged) {
        notifyChanged();
    }
}

void PluginHost::unloadAll()
{
    if (m_plugins.empty()) {
        return;
    }
    std::vector<std::shared_ptr<LoadedPlugin>> removed = std::move(m_plugins);
    m_plugins.clear();
    for (const auto& plugin : removed) {
        if (plugin && plugin->info.enabled) {
            plugin->info.enabled = false;
            (void)callPluginHook(plugin, QStringLiteral("onUnload"), {buildContextMap()});
        }
    }
    notifyChanged();
}

void PluginHost::reloadAll()
{
    (void)reloadAllInternal();
}

bool PluginHost::reloadAllInternal()
{
    const bool hadPlugins = !m_plugins.empty();
    std::vector<std::shared_ptr<LoadedPlugin>> previous = std::move(m_plugins);
    m_plugins.clear();

    const bool prevSuppress = m_suppressChangedSignals;
    m_suppressChangedSignals = true;
    const auto restoreSuppress = qScopeGuard([this, prevSuppress]() {
        m_suppressChangedSignals = prevSuppress;
    });

    for (const auto& plugin : previous) {
        if (plugin && plugin->info.enabled) {
            plugin->info.enabled = false;
            (void)callPluginHook(plugin, QStringLiteral("onUnload"), {buildContextMap()});
        }
    }
    previous.clear();

    if (m_config.enabled) {
        QSet<QString> seenCanonicalPaths;
        auto isContained = [](const QString& canonRoot, const QString& canonTarget) -> bool {
            if (canonRoot.isEmpty() || canonTarget.isEmpty()) {
                return false;
            }
            if (canonRoot == QLatin1String("/")) {
                return canonTarget.startsWith(QLatin1Char('/'));
            }
            return canonTarget == canonRoot || canonTarget.startsWith(canonRoot + QLatin1Char('/'));
        };
        auto tryLoadFile = [&](const QFileInfo& fi, const QString& requiredRoot, const QString& explicitFallbackId) {
            if (!fi.exists() || !fi.isFile()) {
                return;
            }
            const QString canonical = fi.canonicalFilePath();
            if (canonical.isEmpty()) {
                return;
            }
            if (!requiredRoot.isEmpty() && !isContained(requiredRoot, canonical)) {
                return;
            }
            if (seenCanonicalPaths.contains(canonical)) {
                return;
            }
            seenCanonicalPaths.insert(canonical);
            QString err;
            if (!loadPluginFileInternal(canonical, explicitFallbackId, &err)) {
                qCWarning(lcPhosphorScripting) << "Skipping plugin" << canonical << ":" << err;
            }
        };

        for (const QString& dirPath : searchPaths()) {
            QDir dir(dirPath);
            if (!dir.exists()) {
                continue;
            }
            const QFileInfoList entries =
                dir.entryInfoList(QStringList{QStringLiteral("*.luau")}, QDir::Files | QDir::Readable, QDir::Name);
            for (const QFileInfo& fi : entries) {
                tryLoadFile(fi, QString(), QString());
            }
            // Scan installed phosphor-packages subdirectories (<pkg>/plugin.luau or <pkg>/init.luau, plus
            // <pkg>/plugins/*.luau), checking canonical containment before enumerating nested directories.
            const QFileInfoList pkgDirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
            for (const QFileInfo& pkgFi : pkgDirs) {
                const QString canonPkg = pkgFi.canonicalFilePath();
                if (canonPkg.isEmpty()) {
                    continue;
                }
                const QDir pkgDir(canonPkg);
                const QString pkgFallbackId = sanitizePluginId(pkgFi.fileName());
                const QFileInfo pluginEntry(pkgDir.filePath(QStringLiteral("plugin.luau")));
                const QFileInfo initEntry(pkgDir.filePath(QStringLiteral("init.luau")));
                if (pluginEntry.exists() && pluginEntry.isFile()) {
                    tryLoadFile(pluginEntry, canonPkg, pkgFallbackId);
                } else if (initEntry.exists() && initEntry.isFile()) {
                    tryLoadFile(initEntry, canonPkg, pkgFallbackId);
                }
                const QFileInfo nestedPluginsInfo(pkgDir.filePath(QStringLiteral("plugins")));
                const QString canonNested = nestedPluginsInfo.canonicalFilePath();
                if (!canonNested.isEmpty() && nestedPluginsInfo.isDir() && isContained(canonPkg, canonNested)) {
                    const QDir nestedPlugins(canonNested);
                    const QFileInfoList nestedEntries = nestedPlugins.entryInfoList(
                        QStringList{QStringLiteral("*.luau")}, QDir::Files | QDir::Readable, QDir::Name);
                    for (const QFileInfo& nestedFi : nestedEntries) {
                        tryLoadFile(nestedFi, canonPkg, QString());
                    }
                }
            }
        }
    }

    m_suppressChangedSignals = prevSuppress;
    if (hadPlugins || !m_plugins.empty()) {
        notifyChanged();
        return true;
    }
    return false;
}

bool PluginHost::loadPluginFile(const QString& filePath, QString* error)
{
    return loadPluginFileInternal(filePath, QString(), error);
}

bool PluginHost::loadPluginFileInternal(const QString& filePath, const QString& explicitFallbackId, QString* error)
{
    const QFileInfo fi(filePath);
    if (!fi.exists() || !fi.isFile()) {
        if (error) {
            *error = QStringLiteral("Plugin file does not exist or is not a regular file");
        }
        return false;
    }
    const QString canonical = fi.canonicalFilePath();
    const QString targetPath = canonical.isEmpty() ? fi.absoluteFilePath() : canonical;
    const QByteArray nativePath = QFile::encodeName(targetPath);
    const int fd = ::open(nativePath.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (error) {
            *error = QStringLiteral("Failed to open plugin file: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        }
        return false;
    }
    const auto closeFd = qScopeGuard([fd]() {
        ::close(fd);
    });
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (error) {
            *error = QStringLiteral("Plugin path is not a regular file");
        }
        return false;
    }
    if (st.st_size > static_cast<off_t>(kMaxScriptSizeBytes)) {
        if (error) {
            *error = QStringLiteral("Plugin file exceeds maximum size of %1 bytes").arg(kMaxScriptSizeBytes);
        }
        return false;
    }

    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::DontCloseHandle)) {
        if (error) {
            *error = QStringLiteral("Failed to open plugin descriptor: %1").arg(file.errorString());
        }
        return false;
    }

    const QByteArray bytes = file.read(static_cast<qint64>(kMaxScriptSizeBytes) + 1);
    if (bytes.size() > static_cast<qsizetype>(kMaxScriptSizeBytes)) {
        if (error) {
            *error = QStringLiteral("Plugin file exceeds maximum size of %1 bytes").arg(kMaxScriptSizeBytes);
        }
        return false;
    }

    const QString fallbackId =
        explicitFallbackId.isEmpty() ? sanitizePluginId(fi.completeBaseName()) : sanitizePluginId(explicitFallbackId);
    return loadPluginSource(fallbackId, bytes, targetPath, error);
}

bool PluginHost::loadPluginSource(const QString& fallbackId, const QByteArray& source, const QString& originPath,
                                  QString* error)
{
    if (source.isEmpty()) {
        if (error) {
            *error = QStringLiteral("Plugin source is empty");
        }
        return false;
    }
    if (static_cast<std::size_t>(source.size()) > kMaxScriptSizeBytes) {
        if (error) {
            *error = QStringLiteral("Plugin source exceeds maximum size of %1 bytes").arg(kMaxScriptSizeBytes);
        }
        return false;
    }
    if (m_preludeSource.isEmpty()) {
        if (error) {
            *error = QStringLiteral("Bundled Phosphor Luau prelude is unavailable");
        }
        return false;
    }

    const std::size_t capBytes =
        static_cast<std::size_t>(
            std::clamp(m_config.memoryCapMiB, PluginsConfig::kMinMemoryCapMiB, PluginsConfig::kMaxMemoryCapMiB))
        * 1024ull * 1024ull;

    auto engine = std::make_unique<PhosphorScripting::LuauEngine>(m_watchdog, capBytes);
    engine->setWatchdogClock(PhosphorScripting::WatchdogClock::ThreadCpu);

    QString localErr;
    if (!engine->init(&localErr)) {
        if (error) {
            *error = QStringLiteral("Failed to initialize Luau engine: %1").arg(localErr);
        }
        return false;
    }
    if (!engine->runPrelude(QStringLiteral("phosphor_prelude"), m_preludeSource, &localErr)) {
        if (error) {
            *error = QStringLiteral("Failed to load Phosphor prelude: %1").arg(localErr);
        }
        return false;
    }
    engine->sandbox();

    const QString chunkName = originPath.isEmpty() ? fallbackId : originPath;
    const int handle = engine->loadModule(chunkName, source, &localErr);
    if (handle < 0) {
        if (error) {
            *error = localErr.isEmpty() ? QStringLiteral("Failed to load Luau module") : localErr;
        }
        return false;
    }

    QString resolvedId;
    const QVariant idVal = engine->moduleField(handle, QStringLiteral("id"));
    if (idVal.isValid()) {
        if (idVal.typeId() != QMetaType::QString) {
            if (error) {
                *error = QStringLiteral("Plugin metadata 'id' must be a string");
            }
            return false;
        }
        resolvedId = idVal.toString().trimmed();
    } else {
        resolvedId = fallbackId;
    }
    if (!isValidPluginId(resolvedId)) {
        if (error) {
            *error = QStringLiteral("Invalid plugin id: %1").arg(resolvedId);
        }
        return false;
    }
    if (findPlugin(resolvedId) != nullptr) {
        if (error) {
            *error = QStringLiteral("Duplicate plugin id: %1").arg(resolvedId);
        }
        return false;
    }

    auto loaded = std::make_shared<LoadedPlugin>();
    loaded->engine = std::move(engine);
    loaded->moduleHandle = handle;
    loaded->info.id = resolvedId;
    loaded->info.name = sanitizeMetaString(loaded->engine->moduleField(handle, QStringLiteral("name")));
    if (loaded->info.name.isEmpty()) {
        loaded->info.name = resolvedId;
    }
    loaded->info.version = sanitizeMetaString(loaded->engine->moduleField(handle, QStringLiteral("version")));
    if (loaded->info.version.isEmpty()) {
        loaded->info.version = QStringLiteral("0.0.0");
    }
    loaded->info.description = sanitizeMetaString(loaded->engine->moduleField(handle, QStringLiteral("description")));
    loaded->info.author = sanitizeMetaString(loaded->engine->moduleField(handle, QStringLiteral("author")));
    loaded->info.path = originPath;

    for (const QString& hook : knownHookNames()) {
        if (loaded->engine->hasFunction(handle, hook)) {
            loaded->info.hooks.append(hook);
        }
    }

    const bool initiallyDisabled = !m_config.enabled || m_config.disabled.contains(resolvedId);
    loaded->info.enabled = !initiallyDisabled;
    refreshMemoryStats(*loaded);

    m_plugins.push_back(loaded);

    if (loaded->info.enabled) {
        (void)callPluginHook(loaded, QStringLiteral("onLoad"), {buildContextMap()});
    }

    notifyChanged();
    return true;
}

bool PluginHost::unloadPlugin(const QString& pluginId)
{
    for (auto it = m_plugins.begin(); it != m_plugins.end(); ++it) {
        if ((*it) && (*it)->info.id == pluginId) {
            std::shared_ptr<LoadedPlugin> removed = std::move(*it);
            m_plugins.erase(it);
            if (removed->info.enabled) {
                removed->info.enabled = false;
                (void)callPluginHook(removed, QStringLiteral("onUnload"), {buildContextMap()});
            }
            notifyChanged();
            return true;
        }
    }
    return false;
}

bool PluginHost::enablePlugin(const QString& pluginId, QString* error)
{
    const std::shared_ptr<LoadedPlugin> plugin = findPlugin(pluginId);
    if (!plugin) {
        if (error) {
            *error = QStringLiteral("Unknown plugin: %1").arg(pluginId);
        }
        return false;
    }
    if (!m_config.enabled) {
        if (error) {
            *error = QStringLiteral("Plugin execution is disabled in configuration");
        }
        return false;
    }
    if (plugin->info.enabled) {
        return true;
    }
    plugin->info.enabled = true;
    plugin->info.autoDisabled = false;
    plugin->info.consecutiveTimeouts = 0;
    plugin->info.lastError.clear();
    (void)callPluginHook(plugin, QStringLiteral("onLoad"), {buildContextMap()});
    if (!plugin->info.enabled) {
        if (error) {
            *error = plugin->info.lastError.isEmpty() ? QStringLiteral("Plugin failed during onLoad")
                                                      : plugin->info.lastError;
        }
        return false;
    }
    notifyChanged();
    return true;
}

bool PluginHost::disablePlugin(const QString& pluginId, QString* error)
{
    const std::shared_ptr<LoadedPlugin> plugin = findPlugin(pluginId);
    if (!plugin) {
        if (error) {
            *error = QStringLiteral("Unknown plugin: %1").arg(pluginId);
        }
        return false;
    }
    if (!plugin->info.enabled) {
        return true;
    }
    plugin->info.enabled = false;
    (void)callPluginHook(plugin, QStringLiteral("onUnload"), {buildContextMap()});
    notifyChanged();
    return true;
}

PluginInvokeResult PluginHost::invokeAction(const QString& pluginId, const QString& actionName, const QVariantMap& args)
{
    PluginInvokeResult out;
    if (!m_config.enabled) {
        out.failure = PluginInvokeFailure::PluginsOff;
        out.error = QStringLiteral("Plugin execution is disabled");
        return out;
    }
    const std::shared_ptr<LoadedPlugin> plugin = findPlugin(pluginId);
    if (!plugin) {
        out.failure = PluginInvokeFailure::UnknownPlugin;
        out.error = QStringLiteral("Unknown plugin: %1").arg(pluginId);
        return out;
    }
    if (!plugin->info.enabled) {
        out.failure = PluginInvokeFailure::PluginOff;
        out.error = QStringLiteral("Plugin is disabled: %1").arg(pluginId);
        return out;
    }
    if (actionName.isEmpty() || actionName.size() > kMaxMetaStringLen) {
        out.failure = PluginInvokeFailure::BadActionName;
        out.error = QStringLiteral("Invalid action name");
        return out;
    }
    if (!plugin->engine || !plugin->engine->hasFunction(plugin->moduleHandle, QStringLiteral("onAction"))) {
        out.failure = PluginInvokeFailure::NoActions;
        out.error = QStringLiteral("Plugin does not define onAction: %1").arg(pluginId);
        return out;
    }

    return callPluginHook(plugin, QStringLiteral("onAction"), {actionName, args, buildContextMap()});
}

QList<PluginInfo> PluginHost::plugins() const
{
    QList<PluginInfo> out;
    out.reserve(static_cast<qsizetype>(m_plugins.size()));
    for (const auto& plugin : m_plugins) {
        if (plugin) {
            refreshMemoryStats(*plugin);
            out.append(plugin->info);
        }
    }
    return out;
}

bool PluginHost::hasPlugin(const QString& pluginId) const
{
    return findPlugin(pluginId) != nullptr;
}

QVariantList PluginHost::listVariantList() const
{
    QVariantList list;
    for (const auto& plugin : m_plugins) {
        if (plugin) {
            refreshMemoryStats(*plugin);
            list.append(plugin->info.toVariantMap());
        }
    }
    return list;
}

QVariantMap PluginHost::statusVariantMap() const
{
    int enabledCount = 0;
    for (const auto& plugin : m_plugins) {
        if (plugin && plugin->info.enabled) {
            ++enabledCount;
        }
    }
    QVariantMap m;
    m.insert(QStringLiteral("enabled"), m_config.enabled);
    m.insert(QStringLiteral("timeoutMs"), m_config.timeoutMs);
    m.insert(QStringLiteral("memoryCapMiB"), m_config.memoryCapMiB);
    m.insert(QStringLiteral("pluginCount"), static_cast<int>(m_plugins.size()));
    m.insert(QStringLiteral("enabledCount"), enabledCount);
    m.insert(QStringLiteral("paths"), searchPaths());
    m.insert(QStringLiteral("plugins"), listVariantList());
    return m;
}

bool PluginHost::hasEnabledHook(const QString& hookName) const noexcept
{
    if (m_plugins.empty()) {
        return false;
    }
    for (const auto& plugin : m_plugins) {
        if (plugin && plugin->info.enabled && plugin->info.hooks.contains(hookName)) {
            return true;
        }
    }
    return false;
}

void PluginHost::handleOutputAdded(void* userData, OutputId id)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onOutputAdded");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    self->dispatchHook(hook, {self->buildOutputSnapshot(id), self->buildContextMap()});
}

void PluginHost::handleOutputRemoved(void* userData, OutputId id, std::string_view name)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onOutputRemoved");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    QVariantMap outMap;
    outMap.insert(QStringLiteral("id"), static_cast<qulonglong>(id.raw));
    outMap.insert(QStringLiteral("name"), QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())));
    self->dispatchHook(hook, {outMap, self->buildContextMap()});
}

void PluginHost::handleViewMapped(void* userData, ViewId id)
{
    auto* self = static_cast<PluginHost*>(userData);
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->m_compositor) {
        return;
    }
    const QString createdHook = QStringLiteral("onWindowCreated");
    if (self->hasEnabledHook(createdHook)) {
        self->dispatchHook(createdHook, {self->buildViewSnapshot(id), self->buildContextMap()});
    }
    const QString ruleHook = QStringLiteral("onWindowRuleMatch");
    if (self->hasEnabledHook(ruleHook) && !self->m_compositor->isRuleShieldedView(id)) {
        if (const ViewHot* const vh = self->m_compositor->views().hot(id); vh && vh->mapped) {
            self->dispatchHook(ruleHook, {self->buildViewSnapshot(id), self->buildContextMap()});
        }
    }
}

void PluginHost::handleViewUnmapped(void* userData, ViewId id)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onWindowClosed");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    const ViewId prevClosing = self->m_closingView;
    self->m_closingView = id;
    const auto closingGuard = qScopeGuard([self, prevClosing]() {
        self->m_closingView = prevClosing;
    });
    self->dispatchHook(hook, {self->buildViewSnapshot(id), self->buildContextMap()});
}

void PluginHost::handleViewDestroyed(void* userData, ViewId id, bool wasMapped)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onWindowClosed");
    if (!wasMapped || !self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->m_compositor
        || !self->hasEnabledHook(hook)) {
        return;
    }
    const ViewId prevClosing = self->m_closingView;
    self->m_closingView = id;
    const auto closingGuard = qScopeGuard([self, prevClosing]() {
        self->m_closingView = prevClosing;
    });
    self->dispatchHook(hook, {self->buildViewSnapshot(id), self->buildContextMap()});
}

void PluginHost::handleViewFocusChanged(void* userData, ViewId id)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onWindowFocused");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    const QVariantMap viewSnap = id.isValid() ? self->buildViewSnapshot(id) : QVariantMap{};
    self->dispatchHook(hook, {viewSnap, self->buildContextMap()});
}

void PluginHost::handleViewMetadataChanged(void* userData, ViewId id)
{
    auto* self = static_cast<PluginHost*>(userData);
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->m_compositor) {
        return;
    }
    const QString metaHook = QStringLiteral("onWindowMetadataChanged");
    if (self->hasEnabledHook(metaHook)) {
        self->dispatchHook(metaHook, {self->buildViewSnapshot(id), self->buildContextMap()});
    }
    const QString ruleHook = QStringLiteral("onWindowRuleMatch");
    if (self->hasEnabledHook(ruleHook) && !self->m_compositor->isRuleShieldedView(id)) {
        if (const ViewHot* const vh = self->m_compositor->views().hot(id); vh && vh->mapped) {
            self->dispatchHook(ruleHook, {self->buildViewSnapshot(id), self->buildContextMap()});
        }
    }
}

void PluginHost::handleWorkspaceChanged(void* userData, WorkspaceId activeWorkspace)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onWorkspaceChanged");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    self->dispatchHook(hook, {self->buildWorkspaceSnapshot(activeWorkspace), self->buildContextMap()});
}

void PluginHost::handleOutputProfileChanged(void* userData, OutputId id)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onOutputProfileChanged");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    const QVariantMap outSnap = id.isValid() ? self->buildOutputSnapshot(id) : QVariantMap{};
    self->dispatchHook(hook, {outSnap, self->buildContextMap()});
}

void PluginHost::handleTagChanged(void* userData, OutputId output)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onTagChanged");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->m_compositor
        || !self->hasEnabledHook(hook)) {
        return;
    }
    QString outputName;
    if (output.isValid()) {
        if (const OutputCold* const oc = self->m_compositor->outputs().cold(output)) {
            outputName = QString::fromStdString(oc->name);
        }
    }
    QStringList activeTags;
    for (const std::string& t : self->m_compositor->activeTagsForOutput(output)) {
        activeTags.append(QString::fromStdString(t));
    }
    QStringList knownTags;
    for (const std::string& t : self->m_compositor->allKnownTags()) {
        knownTags.append(QString::fromStdString(t));
    }
    QVariantMap payload;
    payload.insert(QStringLiteral("output"), outputName);
    payload.insert(QStringLiteral("activeTags"), activeTags);
    payload.insert(QStringLiteral("knownTags"), knownTags);
    payload.insert(QStringLiteral("tagViewActive"), self->m_compositor->isTagViewActive(output));
    self->dispatchHook(hook, {payload, self->buildContextMap()});
}

void PluginHost::handleTabGroupChanged(void* userData)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onTabGroupChanged");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    self->dispatchHook(hook, {self->buildTabGroupsSnapshot(), self->buildContextMap()});
}

void PluginHost::handleScratchpadChanged(void* userData, std::string_view name, bool visible)
{
    auto* self = static_cast<PluginHost*>(userData);
    const QString hook = QStringLiteral("onScratchpadChanged");
    if (!self || !self->m_config.enabled || self->m_dispatchDepth > 0 || !self->hasEnabledHook(hook)) {
        return;
    }
    QVariantMap payload;
    payload.insert(QStringLiteral("name"), QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())));
    payload.insert(QStringLiteral("visible"), visible);
    self->dispatchHook(hook, {payload, self->buildContextMap()});
}

void PluginHost::dispatchHook(const QString& hookName, const QVariantList& args)
{
    if (m_plugins.empty()) {
        return;
    }
    // Snapshot IDs so a reload/unload cannot invalidate iteration.
    QStringList ids;
    ids.reserve(static_cast<qsizetype>(m_plugins.size()));
    for (const auto& plugin : m_plugins) {
        if (plugin && plugin->info.enabled) {
            ids.append(plugin->info.id);
        }
    }
    for (const QString& id : ids) {
        const std::shared_ptr<LoadedPlugin> plugin = findPlugin(id);
        if (!plugin || !plugin->info.enabled) {
            continue;
        }
        (void)callPluginHook(plugin, hookName, args);
    }
}

PluginInvokeResult PluginHost::callPluginHook(const std::shared_ptr<LoadedPlugin>& plugin, const QString& hookName,
                                              const QVariantList& args)
{
    PluginInvokeResult res;
    if (!plugin || !plugin->engine || plugin->moduleHandle < 0) {
        res.error = QStringLiteral("Plugin engine is not initialized");
        return res;
    }
    if (!plugin->engine->hasFunction(plugin->moduleHandle, hookName)) {
        res.ok = true;
        return res;
    }

    ++m_dispatchDepth;
    const auto depthGuard = qScopeGuard([this]() {
        --m_dispatchDepth;
    });

    ++plugin->info.callCount;
    const int timeoutMs = std::clamp(m_config.timeoutMs, PluginsConfig::kMinTimeoutMs, PluginsConfig::kMaxTimeoutMs);
    const PhosphorScripting::LuauEngine::CallOutcome outcome =
        plugin->engine->callModule(plugin->moduleHandle, hookName, args, timeoutMs);
    refreshMemoryStats(*plugin);

    if (outcome.status == PhosphorScripting::LuauEngine::CallStatus::TimedOut) {
        ++plugin->info.timeoutCount;
        ++plugin->info.errorCount;
        ++plugin->info.consecutiveTimeouts;
        plugin->info.lastError = outcome.message.isEmpty() ? QStringLiteral("Plugin call timed out") : outcome.message;
        res.error = plugin->info.lastError;
        qCWarning(lcPhosphorScripting) << "Plugin" << plugin->info.id << "timed out in" << hookName << ":"
                                       << plugin->info.lastError;
        if (plugin->info.consecutiveTimeouts >= kMaxConsecutiveTimeouts) {
            plugin->info.enabled = false;
            plugin->info.autoDisabled = true;
            plugin->info.lastError =
                QStringLiteral("Auto-disabled after %1 consecutive timeouts").arg(plugin->info.consecutiveTimeouts);
            qCWarning(lcPhosphorScripting) << "Auto-disabling plugin" << plugin->info.id << "after repeated timeouts";
            notifyChanged();
        }
        return res;
    }

    if (outcome.status != PhosphorScripting::LuauEngine::CallStatus::Ok) {
        ++plugin->info.errorCount;
        plugin->info.consecutiveTimeouts = 0;
        plugin->info.lastError = outcome.message.isEmpty() ? QStringLiteral("Plugin runtime error") : outcome.message;
        res.error = plugin->info.lastError;
        qCWarning(lcPhosphorScripting) << "Plugin" << plugin->info.id << "error in" << hookName << ":"
                                       << plugin->info.lastError;
        if (isMemoryExhaustedError(plugin->info.lastError)) {
            plugin->info.enabled = false;
            plugin->info.autoDisabled = true;
            qCWarning(lcPhosphorScripting) << "Auto-disabling plugin" << plugin->info.id << "after memory cap error";
            notifyChanged();
        }
        return res;
    }

    plugin->info.consecutiveTimeouts = 0;
    res.ok = true;
    res.result = outcome.result;

    if (outcome.result.isValid()) {
        applyReturnedActions(plugin, outcome.result, res.appliedActions, res.rejectedActions);
    }
    return res;
}

void PluginHost::applyReturnedActions(const std::shared_ptr<LoadedPlugin>& plugin, const QVariant& returnedValue,
                                      int& outApplied, int& outRejected)
{
    QVariantList candidates;
    if (returnedValue.typeId() == QMetaType::QVariantMap) {
        if (returnedValue.toMap().isEmpty()) {
            // Empty Luau table `{}` marshals as an empty QVariantMap and denotes zero actions.
            return;
        }
        candidates.append(returnedValue);
    } else if (returnedValue.typeId() == QMetaType::QVariantList) {
        candidates = returnedValue.toList();
    } else {
        // Non-table return value (e.g. string/number/bool from onAction): not an action list.
        return;
    }

    if (candidates.size() > kMaxActionsPerCall) {
        const int excess = static_cast<int>(candidates.size()) - kMaxActionsPerCall;
        outRejected += excess;
        plugin->info.rejectedActionCount += static_cast<std::uint64_t>(excess);
        plugin->info.lastError = QStringLiteral("Action list truncated: %1 exceeds maximum %2")
                                     .arg(candidates.size())
                                     .arg(kMaxActionsPerCall);
        qCWarning(lcPhosphorScripting) << "Plugin" << plugin->info.id << plugin->info.lastError;
        candidates = candidates.mid(0, kMaxActionsPerCall);
    }

    for (const QVariant& item : candidates) {
        if (item.typeId() != QMetaType::QVariantMap) {
            ++outRejected;
            ++plugin->info.rejectedActionCount;
            plugin->info.lastError = QStringLiteral("Rejected non-table entry in action list");
            continue;
        }
        QString reason;
        if (executeSingleAction(plugin, item.toMap(), &reason)) {
            ++outApplied;
        } else {
            ++outRejected;
            ++plugin->info.rejectedActionCount;
            plugin->info.lastError = reason.isEmpty() ? QStringLiteral("Rejected invalid plugin action") : reason;
            qCWarning(lcPhosphorScripting)
                << "Plugin" << plugin->info.id << "action rejected:" << plugin->info.lastError;
        }
    }
}

bool PluginHost::executeSingleAction(const std::shared_ptr<LoadedPlugin>& plugin, const QVariantMap& action,
                                     QString* rejectReason)
{
    QString type;
    if (!extractStrictString(action, QStringLiteral("type"), 64, type)) {
        if (rejectReason) {
            *rejectReason = QStringLiteral("Action is missing a valid string 'type' field");
        }
        return false;
    }

    if (type == QLatin1String("log")) {
        QString msg;
        if (!extractStrictString(action, QStringLiteral("message"), kMaxLogMessageLen * 4, msg)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("log action requires a non-empty string 'message'");
            }
            return false;
        }
        const QString clean = sanitizeLogText(msg);
        const QString pluginId = plugin->info.id;
        qCInfo(lcPhosphorScripting) << "[" << pluginId << "]" << clean;
        Q_EMIT logMessage(pluginId, clean);
        return true;
    }

    if (!m_compositor) {
        if (rejectReason) {
            *rejectReason = QStringLiteral("Compositor is unavailable");
        }
        return false;
    }

    if (m_compositor->isSessionLocked()) {
        if (rejectReason) {
            *rejectReason = QStringLiteral("Mutating plugin actions are blocked while the session is locked");
        }
        return false;
    }

    auto resolveView = [&](ViewId& outView) -> bool {
        QString winId;
        if (!extractStrictString(action, QStringLiteral("windowId"), kMaxWindowIdLen, winId)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Action requires a valid string 'windowId'");
            }
            return false;
        }
        const QByteArray utf8 = winId.toUtf8();
        outView =
            m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (!outView.isValid()) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Unknown windowId: %1").arg(winId);
            }
            return false;
        }
        const ViewHot* vh = m_compositor->views().hot(outView);
        if (!vh || !vh->mapped || outView == m_closingView) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Window is not mapped or is closing: %1").arg(winId);
            }
            return false;
        }
        return true;
    };

    if (type == QLatin1String("focusWindow")) {
        ViewId vid;
        if (!resolveView(vid)) {
            return false;
        }
        if (!m_compositor->isViewVisibleOnActiveWorkspace(vid)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Window is not visible on the active workspace");
            }
            return false;
        }
        m_compositor->focusView(vid);
        return true;
    }

    if (type == QLatin1String("closeWindow")) {
        ViewId vid;
        if (!resolveView(vid)) {
            return false;
        }
        m_compositor->closeView(vid);
        return true;
    }

    if (type == QLatin1String("moveWindowToWorkspace")) {
        ViewId vid;
        if (!resolveView(vid)) {
            return false;
        }
        const WorkspaceId ws = resolveWorkspaceArg(*m_compositor, action);
        if (!ws.isValid()) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Unknown or invalid 'workspace' target");
            }
            return false;
        }
        if (!m_compositor->moveViewToWorkspace(vid, ws)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Failed to move window to workspace");
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("setWindowGeometry")) {
        ViewId vid;
        if (!resolveView(vid)) {
            return false;
        }
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t w = 0;
        std::int32_t h = 0;
        if (!extractStrictInt32(action, QStringLiteral("x"), kMinWindowCoord, kMaxWindowCoord, x)
            || !extractStrictInt32(action, QStringLiteral("y"), kMinWindowCoord, kMaxWindowCoord, y)
            || !extractStrictInt32(action, QStringLiteral("width"), kMinWindowSize, kMaxWindowSize, w)
            || !extractStrictInt32(action, QStringLiteral("height"), kMinWindowSize, kMaxWindowSize, h)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("setWindowGeometry requires bounded integer x, y, width, height");
            }
            return false;
        }
        m_compositor->noteChosenGeometry(vid);
        return m_compositor->setViewGeometry(vid, RectI{x, y, w, h}, /*interactive=*/false, /*forceConfigure=*/false);
    }

    if (type == QLatin1String("setWindowFloating")) {
        ViewId vid;
        bool flag = false;
        if (!resolveView(vid) || !extractStrictBool(action, QStringLiteral("floating"), flag)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("setWindowFloating requires boolean 'floating'");
            }
            return false;
        }
        return m_compositor->setViewFloating(vid, flag);
    }

    if (type == QLatin1String("setWindowMaximized")) {
        ViewId vid;
        bool flag = false;
        if (!resolveView(vid) || !extractStrictBool(action, QStringLiteral("maximized"), flag)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("setWindowMaximized requires boolean 'maximized'");
            }
            return false;
        }
        return m_compositor->setViewMaximized(vid, flag);
    }

    if (type == QLatin1String("setWindowFullscreen")) {
        ViewId vid;
        bool flag = false;
        if (!resolveView(vid) || !extractStrictBool(action, QStringLiteral("fullscreen"), flag)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("setWindowFullscreen requires boolean 'fullscreen'");
            }
            return false;
        }
        return m_compositor->setViewFullscreen(vid, flag);
    }

    if (type == QLatin1String("setWindowMinimized")) {
        ViewId vid;
        bool flag = false;
        if (!resolveView(vid) || !extractStrictBool(action, QStringLiteral("minimized"), flag)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("setWindowMinimized requires boolean 'minimized'");
            }
            return false;
        }
        return m_compositor->setViewMinimized(vid, flag);
    }

    if (type == QLatin1String("setWindowShaded")) {
        ViewId vid;
        bool flag = false;
        if (!resolveView(vid) || !extractStrictBool(action, QStringLiteral("shaded"), flag)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("setWindowShaded requires boolean 'shaded'");
            }
            return false;
        }
        return m_compositor->setViewShaded(vid, flag);
    }

    if (type == QLatin1String("switchWorkspace")) {
        const WorkspaceId ws = resolveWorkspaceArg(*m_compositor, action);
        if (!ws.isValid()) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Unknown or invalid 'workspace' target");
            }
            return false;
        }
        return m_compositor->activateWorkspace(ws);
    }

    if (type == QLatin1String("setOverview")) {
        bool active = false;
        if (!extractStrictBool(action, QStringLiteral("active"), active)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("setOverview requires boolean 'active'");
            }
            return false;
        }
        m_compositor->setWorkspaceOverview(active);
        return true;
    }

    if (type == QLatin1String("setZoom")) {
        double factor = 0.0;
        if (!extractStrictDouble(action, QStringLiteral("factor"), factor)
            || factor < static_cast<double>(kMinZoomFactor) || factor > static_cast<double>(kMaxZoomFactor)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("setZoom requires finite 'factor' in [%1, %2]")
                                    .arg(static_cast<double>(kMinZoomFactor))
                                    .arg(static_cast<double>(kMaxZoomFactor));
            }
            return false;
        }
        m_compositor->setZoomFactor(static_cast<float>(factor));
        return true;
    }

    if (type == QLatin1String("setInvertColors")) {
        bool enabled = false;
        if (!extractStrictBool(action, QStringLiteral("enabled"), enabled)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("setInvertColors requires boolean 'enabled'");
            }
            return false;
        }
        m_compositor->setInvertColors(enabled);
        return true;
    }

    if (type == QLatin1String("setGrayscale")) {
        bool enabled = false;
        if (!extractStrictBool(action, QStringLiteral("enabled"), enabled)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("setGrayscale requires boolean 'enabled'");
            }
            return false;
        }
        m_compositor->setGrayscale(enabled);
        return true;
    }

    if (type == QLatin1String("focusDirection")) {
        QString dirStr;
        if (!extractStrictString(action, QStringLiteral("direction"), 16, dirStr)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("focusDirection requires string 'direction'");
            }
            return false;
        }
        const QString norm = dirStr.trimmed().toLower();
        WorkspaceDirection dir = WorkspaceDirection::Right;
        if (norm == QLatin1String("left")) {
            dir = WorkspaceDirection::Left;
        } else if (norm == QLatin1String("right")) {
            dir = WorkspaceDirection::Right;
        } else if (norm == QLatin1String("up")) {
            dir = WorkspaceDirection::Up;
        } else if (norm == QLatin1String("down")) {
            dir = WorkspaceDirection::Down;
        } else {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Invalid direction: %1").arg(dirStr);
            }
            return false;
        }
        (void)m_compositor->focusViewInDirection(dir);
        return true;
    }

    if (type == QLatin1String("addWindowTag") || type == QLatin1String("removeWindowTag")) {
        ViewId vid;
        QString tag;
        if (!resolveView(vid) || !extractStrictString(action, QStringLiteral("tag"), 48, tag)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("%1 requires string 'tag'").arg(type);
            }
            return false;
        }
        const QByteArray utf8 = tag.toUtf8();
        const std::string_view sv(utf8.constData(), static_cast<std::size_t>(utf8.size()));
        const bool ok = (type == QLatin1String("addWindowTag")) ? m_compositor->addViewTag(vid, sv)
                                                                : m_compositor->removeViewTag(vid, sv);
        if (!ok && rejectReason) {
            *rejectReason = QStringLiteral("Invalid tag or tag limit reached: %1").arg(tag);
        }
        return ok;
    }

    if (type == QLatin1String("toggleActiveTag")) {
        QString tag;
        if (!extractStrictString(action, QStringLiteral("tag"), 48, tag)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("toggleActiveTag requires string 'tag'");
            }
            return false;
        }
        OutputId activeOut;
        if (const WorkspaceHot* const awh = m_compositor->workspaces().hot(m_compositor->activeWorkspace())) {
            activeOut = awh->output;
        }
        const QByteArray utf8 = tag.toUtf8();
        if (!m_compositor->toggleActiveTag(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                           activeOut)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Invalid tag name: %1").arg(tag);
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("groupWindows")) {
        QString anchorStr;
        ViewId vid;
        if (!extractStrictString(action, QStringLiteral("anchorWindowId"), kMaxWindowIdLen, anchorStr)
            || !resolveView(vid)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("groupWindows requires string 'anchorWindowId' and 'windowId'");
            }
            return false;
        }
        const QByteArray anchorUtf8 = anchorStr.toUtf8();
        const ViewId anchorVid = m_compositor->viewIdFromStableId(
            std::string_view(anchorUtf8.constData(), static_cast<std::size_t>(anchorUtf8.size())));
        const ViewHot* const anchorVh = anchorVid.isValid() ? m_compositor->views().hot(anchorVid) : nullptr;
        if (!anchorVh || !anchorVh->mapped || anchorVid == m_closingView || anchorVid == vid) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Invalid anchorWindowId for groupWindows");
            }
            return false;
        }
        if (m_compositor->isRuleShieldedView(anchorVid) || m_compositor->isRuleShieldedView(vid)
            || m_compositor->isViewFullscreen(anchorVid) || m_compositor->isViewFullscreen(vid)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Cannot tab-group rule-shielded or fullscreen windows");
            }
            return false;
        }
        TabGroupId gid = anchorVh->tabGroup;
        bool createdAnchor = false;
        if (!gid.isValid() || !m_compositor->tabGroups().alive(gid)) {
            gid = m_compositor->createTabGroup(anchorVid);
            if (!gid.isValid()) {
                if (rejectReason) {
                    *rejectReason = QStringLiteral("Failed to create tab group");
                }
                return false;
            }
            createdAnchor = true;
        }
        if (!m_compositor->addViewToTabGroup(gid, vid)) {
            if (createdAnchor) {
                (void)m_compositor->removeViewFromTabGroup(anchorVid);
            }
            if (rejectReason) {
                *rejectReason = QStringLiteral("Failed to add window to tab group");
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("ungroupWindow")) {
        ViewId vid;
        if (!resolveView(vid)) {
            return false;
        }
        if (!m_compositor->removeViewFromTabGroup(vid)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Window is not in a tab group");
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("setWorkspaceLayoutMode")) {
        WorkspaceId ws = resolveWorkspaceArg(*m_compositor, action);
        if (!ws.isValid() && !action.contains(QStringLiteral("workspace"))) {
            ws = m_compositor->activeWorkspace();
        }
        QString modeStr;
        if (!ws.isValid() || !extractStrictString(action, QStringLiteral("mode"), 32, modeStr)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("setWorkspaceLayoutMode requires valid 'workspace' and string 'mode'");
            }
            return false;
        }
        QString scriptId;
        if (const auto it = action.constFind(QStringLiteral("scriptId")); it != action.constEnd()) {
            if (it.value().typeId() != QMetaType::QString || it.value().toString().size() > 128) {
                if (rejectReason) {
                    *rejectReason = QStringLiteral("setWorkspaceLayoutMode 'scriptId' must be a bounded string");
                }
                return false;
            }
            scriptId = it.value().toString();
        }
        const QByteArray modeUtf8 = modeStr.toUtf8();
        WorkspaceLayoutMode parsed = WorkspaceLayoutMode::Default;
        if (!parseWorkspaceLayoutMode(std::string_view(modeUtf8.constData(), static_cast<std::size_t>(modeUtf8.size())),
                                      parsed)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Unknown workspace layout mode: %1").arg(modeStr);
            }
            return false;
        }
        const QByteArray scriptUtf8 = scriptId.toUtf8();
        bool refused = false;
        if (!m_compositor->setWorkspaceLayoutMode(
                ws, parsed, std::string_view(scriptUtf8.constData(), static_cast<std::size_t>(scriptUtf8.size())),
                /*chosen=*/true, &refused)) {
            if (rejectReason) {
                *rejectReason = refused ? QStringLiteral("The placement engine cannot save the layout mode")
                                        : QStringLiteral("Invalid layout scriptId: %1").arg(scriptId);
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("bindScratchpad")) {
        QString name;
        ViewId vid;
        if (!extractStrictString(action, QStringLiteral("name"), static_cast<int>(ScratchpadEntry::kMaxNameLen), name)
            || !resolveView(vid)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("bindScratchpad requires string 'name' and 'windowId'");
            }
            return false;
        }
        QString scopeStr = QStringLiteral("global");
        if (const auto it = action.constFind(QStringLiteral("scope")); it != action.constEnd()) {
            if (it.value().typeId() != QMetaType::QString || it.value().toString().size() > 32) {
                if (rejectReason) {
                    *rejectReason = QStringLiteral("bindScratchpad 'scope' must be a string");
                }
                return false;
            }
            scopeStr = it.value().toString();
        }
        QString projectStr;
        if (const auto it = action.constFind(QStringLiteral("project")); it != action.constEnd()) {
            if (it.value().typeId() != QMetaType::QString
                || it.value().toString().size() > static_cast<int>(ScratchpadEntry::kMaxProjectLen)) {
                if (rejectReason) {
                    *rejectReason = QStringLiteral("bindScratchpad 'project' must be a bounded string");
                }
                return false;
            }
            projectStr = it.value().toString();
        }
        const QByteArray scopeUtf8 = scopeStr.toUtf8();
        ScratchpadScope scope = ScratchpadScope::Global;
        if (!parseScratchpadScope(std::string_view(scopeUtf8.constData(), static_cast<std::size_t>(scopeUtf8.size())),
                                  scope)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Unknown scratchpad scope: %1").arg(scopeStr);
            }
            return false;
        }
        const QByteArray nameUtf8 = name.toUtf8();
        const QByteArray projUtf8 = projectStr.toUtf8();
        if (!m_compositor->bindScratchpad(
                std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())), vid, scope,
                std::string_view(projUtf8.constData(), static_cast<std::size_t>(projUtf8.size())))) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Failed to bind scratchpad: %1").arg(name);
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("toggleScratchpad") || type == QLatin1String("showScratchpad")
        || type == QLatin1String("hideScratchpad")) {
        QString name;
        if (!extractStrictString(action, QStringLiteral("name"), static_cast<int>(ScratchpadEntry::kMaxNameLen),
                                 name)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("%1 requires string 'name'").arg(type);
            }
            return false;
        }
        const QByteArray nameUtf8 = name.toUtf8();
        const std::string_view sv(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size()));
        bool ok = false;
        if (type == QLatin1String("toggleScratchpad")) {
            ok = m_compositor->toggleScratchpad(sv);
        } else if (type == QLatin1String("showScratchpad")) {
            ok = m_compositor->showScratchpad(sv);
        } else {
            ok = m_compositor->hideScratchpad(sv);
        }
        if (!ok && rejectReason) {
            *rejectReason = QStringLiteral("Unknown or unavailable scratchpad: %1").arg(name);
        }
        return ok;
    }

    if (type == QLatin1String("togglePortal")) {
        ViewId vid;
        if (!resolveView(vid)) {
            return false;
        }
        if (!m_compositor->togglePortalMirror(vid)) {
            if (rejectReason) {
                *rejectReason = QStringLiteral("Failed to toggle portal mirror");
            }
            return false;
        }
        return true;
    }

    if (type == QLatin1String("setWindowPrivate")) {
        ViewId vid;
        bool isPrivate = false;
        if (!resolveView(vid) || !extractStrictBool(action, QStringLiteral("private"), isPrivate)) {
            if (rejectReason && rejectReason->isEmpty()) {
                *rejectReason = QStringLiteral("setWindowPrivate requires boolean 'private'");
            }
            return false;
        }
        return m_compositor->setViewPrivate(vid, isPrivate);
    }

    if (rejectReason) {
        *rejectReason = QStringLiteral("Unknown action type: %1").arg(type);
    }
    return false;
}

QVariantMap PluginHost::buildContextMap() const
{
    QVariantMap ctx;
    ctx.insert(QStringLiteral("compositor"), buildCompositorSnapshot());
    return ctx;
}

QVariantMap PluginHost::buildCompositorSnapshot() const
{
    QVariantMap snap;
    if (!m_compositor) {
        return snap;
    }

    snap.insert(QStringLiteral("locked"), m_compositor->isSessionLocked());
    snap.insert(QStringLiteral("overviewActive"), m_compositor->isWorkspaceOverview());
    snap.insert(QStringLiteral("zoomFactor"), static_cast<double>(m_compositor->accessibilityState().zoomFactor));
    snap.insert(QStringLiteral("invertColors"), m_compositor->accessibilityState().invertColors);
    snap.insert(QStringLiteral("grayscale"), m_compositor->accessibilityState().grayscale);

    if (const WorkspaceHot* ws = m_compositor->workspaces().hot(m_compositor->activeWorkspace())) {
        snap.insert(QStringLiteral("activeWorkspace"), static_cast<int>(ws->number));
    } else {
        snap.insert(QStringLiteral("activeWorkspace"), 0);
    }

    if (const ViewCold* vc = m_compositor->views().cold(m_compositor->activeView())) {
        snap.insert(QStringLiteral("activeWindowId"), QString::fromStdString(vc->stableId));
    } else {
        snap.insert(QStringLiteral("activeWindowId"), QString());
    }

    QVariantList wsList;
    for (const WorkspaceId wsId : m_compositor->orderedWorkspaces()) {
        wsList.append(buildWorkspaceSnapshot(wsId));
    }
    snap.insert(QStringLiteral("workspaces"), wsList);

    QVariantList outList;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        outList.append(buildOutputSnapshot(oid));
    }
    snap.insert(QStringLiteral("outputs"), outList);

    QVariantList winList;
    for (const ViewId vid : m_compositor->stackingOrder()) {
        if (vid == m_closingView) {
            continue;
        }
        if (const ViewHot* vh = m_compositor->views().hot(vid); vh && vh->mapped) {
            winList.append(buildViewSnapshot(vid));
        }
    }
    snap.insert(QStringLiteral("windows"), winList);

    OutputId activeOut;
    if (const WorkspaceHot* const awh = m_compositor->workspaces().hot(m_compositor->activeWorkspace())) {
        activeOut = awh->output;
    }
    QStringList activeTags;
    for (const std::string& t : m_compositor->activeTagsForOutput(activeOut)) {
        activeTags.append(QString::fromStdString(t));
    }
    QStringList knownTags;
    for (const std::string& t : m_compositor->allKnownTags()) {
        knownTags.append(QString::fromStdString(t));
    }
    snap.insert(QStringLiteral("activeTags"), activeTags);
    snap.insert(QStringLiteral("knownTags"), knownTags);
    snap.insert(QStringLiteral("tabGroups"), buildTabGroupsSnapshot());
    snap.insert(QStringLiteral("portals"), buildPortalsSnapshot());
    snap.insert(QStringLiteral("scratchpads"), buildScratchpadsSnapshot());
    snap.insert(QStringLiteral("activeProject"),
                QString::fromUtf8(m_compositor->activeProjectName().data(),
                                  static_cast<qsizetype>(m_compositor->activeProjectName().size())));
    return snap;
}

QVariantMap PluginHost::buildViewSnapshot(ViewId id) const
{
    QVariantMap m;
    if (!m_compositor) {
        return m;
    }
    const ViewHot* vh = m_compositor->views().hot(id);
    const ViewCold* vc = m_compositor->views().cold(id);
    if (!vh || !vc) {
        return m;
    }
    m.insert(QStringLiteral("id"), QString::fromStdString(vc->stableId));
    m.insert(QStringLiteral("title"), QString::fromStdString(vc->title));
    m.insert(QStringLiteral("appId"), QString::fromStdString(vc->appId));
    m.insert(QStringLiteral("windowTag"), QString::fromStdString(vc->windowTag));
    m.insert(QStringLiteral("windowDescription"), QString::fromStdString(vc->windowDescription));
    m.insert(QStringLiteral("x"), vh->geometry.x);
    m.insert(QStringLiteral("y"), vh->geometry.y);
    m.insert(QStringLiteral("width"), vh->geometry.width);
    m.insert(QStringLiteral("height"), vh->geometry.height);
    m.insert(QStringLiteral("mapped"), vh->mapped);
    m.insert(QStringLiteral("floating"), vh->floating);
    m.insert(QStringLiteral("maximized"), m_compositor->isViewMaximized(id));
    m.insert(QStringLiteral("fullscreen"), m_compositor->isViewFullscreen(id));
    m.insert(QStringLiteral("minimized"), vh->minimized);
    m.insert(QStringLiteral("shaded"), vh->shaded);
    m.insert(QStringLiteral("xwayland"), vh->isXwayland);
    if (const WorkspaceHot* ws = m_compositor->workspaces().hot(vh->workspace)) {
        m.insert(QStringLiteral("workspace"), static_cast<int>(ws->number));
    } else {
        m.insert(QStringLiteral("workspace"), 0);
    }
    if (const OutputCold* oc = m_compositor->outputs().cold(vh->output)) {
        m.insert(QStringLiteral("output"), QString::fromStdString(oc->name));
    } else {
        m.insert(QStringLiteral("output"), QString());
    }
    QStringList tags;
    for (const std::string& t : vc->tags) {
        tags.append(QString::fromStdString(t));
    }
    m.insert(QStringLiteral("tags"), tags);
    m.insert(QStringLiteral("tabGroup"),
             vh->tabGroup.isValid() ? QStringLiteral("group:%1").arg(vh->tabGroup.raw) : QString());
    m.insert(QStringLiteral("private"), vh->privateInCapture);
    const std::string_view sp = m_compositor->scratchpadNameForView(id);
    m.insert(QStringLiteral("scratchpad"), QString::fromUtf8(sp.data(), static_cast<qsizetype>(sp.size())));
    return m;
}

QVariantMap PluginHost::buildWorkspaceSnapshot(WorkspaceId id) const
{
    QVariantMap m;
    if (!m_compositor) {
        return m;
    }
    const WorkspaceHot* wh = m_compositor->workspaces().hot(id);
    const WorkspaceCold* wc = m_compositor->workspaces().cold(id);
    if (!wh || !wc) {
        return m;
    }
    m.insert(QStringLiteral("number"), static_cast<int>(wh->number));
    m.insert(QStringLiteral("name"), QString::fromStdString(wc->name));
    m.insert(QStringLiteral("uuid"), QString::fromStdString(wc->uuid));
    m.insert(QStringLiteral("active"), wh->active);
    const std::string_view modeSv = workspaceLayoutModeName(wh->layoutMode);
    m.insert(QStringLiteral("layoutMode"), QString::fromUtf8(modeSv.data(), static_cast<qsizetype>(modeSv.size())));
    m.insert(QStringLiteral("parts"), m_parts ? m_parts(id) : QVariantList{});
    m.insert(QStringLiteral("layoutScriptId"), QString::fromStdString(wc->layoutScriptId));
    return m;
}

QVariantMap PluginHost::buildOutputSnapshot(OutputId id) const
{
    QVariantMap m;
    if (!m_compositor) {
        return m;
    }
    const OutputHot* oh = m_compositor->outputs().hot(id);
    const OutputCold* oc = m_compositor->outputs().cold(id);
    if (!oh || !oc) {
        return m;
    }
    m.insert(QStringLiteral("name"), QString::fromStdString(oc->name));
    m.insert(QStringLiteral("x"), oh->logicalGeometry.x);
    m.insert(QStringLiteral("y"), oh->logicalGeometry.y);
    m.insert(QStringLiteral("width"), oh->logicalGeometry.width);
    m.insert(QStringLiteral("height"), oh->logicalGeometry.height);
    m.insert(QStringLiteral("pixelWidth"), oh->pixelWidth);
    m.insert(QStringLiteral("pixelHeight"), oh->pixelHeight);
    m.insert(QStringLiteral("scale"), oh->fractionalScale);
    m.insert(QStringLiteral("hdr"), oh->hdrEnabled);
    QStringList outTags;
    for (const std::string& t : m_compositor->activeTagsForOutput(id)) {
        outTags.append(QString::fromStdString(t));
    }
    m.insert(QStringLiteral("activeTags"), outTags);
    return m;
}

QVariantList PluginHost::buildTabGroupsSnapshot() const
{
    QVariantList list;
    if (!m_compositor) {
        return list;
    }
    for (const TabGroupId gid : m_compositor->tabGroups().ids()) {
        const TabGroupHot* const gh = m_compositor->tabGroups().hot(gid);
        const TabGroupCold* const gc = m_compositor->tabGroups().cold(gid);
        if (!gh || !gc) {
            continue;
        }
        QStringList members;
        for (const ViewId vid : gc->views) {
            if (const ViewCold* const vc = m_compositor->views().cold(vid)) {
                members.append(QString::fromStdString(vc->stableId));
            }
        }
        QString activeWin;
        if (const ViewCold* const avc = m_compositor->views().cold(gh->activeView)) {
            activeWin = QString::fromStdString(avc->stableId);
        }
        int wsNum = 0;
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(gh->workspace)) {
            wsNum = static_cast<int>(wh->number);
        }
        list.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("group:%1").arg(gid.raw)},
            {QStringLiteral("activeWindow"), activeWin},
            {QStringLiteral("workspace"), wsNum},
            {QStringLiteral("windowCount"), static_cast<int>(members.size())},
            {QStringLiteral("windows"), members},
        });
    }
    return list;
}

QVariantList PluginHost::buildPortalsSnapshot() const
{
    QVariantList list;
    if (!m_compositor) {
        return list;
    }
    for (const PortalMirror& pm : m_compositor->portalMirrors()) {
        QString stableId;
        if (const ViewCold* const vc = m_compositor->views().cold(pm.sourceView)) {
            stableId = QString::fromStdString(vc->stableId);
        }
        list.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("portal:%1").arg(pm.id)},
            {QStringLiteral("windowId"), stableId},
            {QStringLiteral("x"), pm.geometry.x},
            {QStringLiteral("y"), pm.geometry.y},
            {QStringLiteral("width"), pm.geometry.width},
            {QStringLiteral("height"), pm.geometry.height},
        });
    }
    return list;
}

QVariantList PluginHost::buildScratchpadsSnapshot() const
{
    QVariantList list;
    if (!m_compositor) {
        return list;
    }
    for (const ScratchpadEntry& entry : m_compositor->scratchpads()) {
        QString stableId;
        bool visibleNow = false;
        if (const ViewCold* const vc = m_compositor->views().cold(entry.view)) {
            stableId = QString::fromStdString(vc->stableId);
        }
        if (const ViewHot* const vh = m_compositor->views().hot(entry.view)) {
            visibleNow = vh->mapped && !vh->minimized && m_compositor->isViewVisibleOnActiveWorkspace(entry.view);
        }
        int wsNum = 0;
        if (entry.boundWorkspace.isValid()) {
            if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(entry.boundWorkspace)) {
                wsNum = static_cast<int>(wh->number);
            }
        }
        const std::string_view scopeSv = scratchpadScopeName(entry.scope);
        list.append(QVariantMap{
            {QStringLiteral("name"), QString::fromStdString(entry.name)},
            {QStringLiteral("scope"), QString::fromUtf8(scopeSv.data(), static_cast<qsizetype>(scopeSv.size()))},
            {QStringLiteral("project"), QString::fromStdString(entry.projectName)},
            {QStringLiteral("workspace"), wsNum},
            {QStringLiteral("windowId"), stableId},
            {QStringLiteral("visible"), visibleNow},
        });
    }
    return list;
}

std::shared_ptr<PluginHost::LoadedPlugin> PluginHost::findPlugin(const QString& pluginId) const
{
    for (const auto& plugin : m_plugins) {
        if (plugin && plugin->info.id == pluginId) {
            return plugin;
        }
    }
    return nullptr;
}

void PluginHost::refreshMemoryStats(LoadedPlugin& plugin) const
{
    if (plugin.engine) {
        plugin.info.memoryUsedBytes = plugin.engine->memoryUsedBytes();
        plugin.info.peakMemoryBytes = plugin.engine->peakMemoryBytes();
    }
}

void PluginHost::notifyChanged()
{
    if (!m_suppressChangedSignals) {
        Q_EMIT changed();
    }
}

} // namespace Phosphor
