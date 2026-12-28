// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <config/ProjectSessionStore.h>

#include <core/Compositor.h>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QStandardPaths>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Phosphor {

namespace {

constexpr int kMaxSavedOutputs = 64;
constexpr int kMaxSavedWorkspaces = 2048; // Each output can have WorkspaceConfig::kMaxCount of them.
constexpr int kMaxSavedTabGroups = 1024;
constexpr int kMaxSavedWindows = 2048;

[[nodiscard]] QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] std::string toStdString(const QString& s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

[[nodiscard]] QJsonObject rectToJson(const RectI& r)
{
    return QJsonObject{
        {QStringLiteral("x"), r.x},
        {QStringLiteral("y"), r.y},
        {QStringLiteral("width"), r.width},
        {QStringLiteral("height"), r.height},
    };
}

[[nodiscard]] RectI rectFromJson(const QJsonObject& obj)
{
    const double x = obj.value(QStringLiteral("x")).toDouble(0.0);
    const double y = obj.value(QStringLiteral("y")).toDouble(0.0);
    const double w = obj.value(QStringLiteral("width")).toDouble(0.0);
    const double h = obj.value(QStringLiteral("height")).toDouble(0.0);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) || w <= 0.0 || h <= 0.0) {
        return {};
    }
    constexpr double kMinCoord = -1000000.0;
    constexpr double kMaxCoord = 1000000.0;
    constexpr double kMaxDim = 1000000.0;
    return RectI{
        static_cast<std::int32_t>(std::lround(std::clamp(x, kMinCoord, kMaxCoord))),
        static_cast<std::int32_t>(std::lround(std::clamp(y, kMinCoord, kMaxCoord))),
        static_cast<std::int32_t>(std::lround(std::clamp(w, 1.0, kMaxDim))),
        static_cast<std::int32_t>(std::lround(std::clamp(h, 1.0, kMaxDim))),
    };
}

[[nodiscard]] RectI adaptGeometryToOutput(const RectI& savedRect, const RectI& savedOutputRect,
                                          const RectI& targetOutputArea) noexcept
{
    if (savedRect.width <= 0 || savedRect.height <= 0) {
        return {};
    }
    if (targetOutputArea.width <= 0 || targetOutputArea.height <= 0) {
        return savedRect;
    }

    const double tgtX = static_cast<double>(targetOutputArea.x);
    const double tgtY = static_cast<double>(targetOutputArea.y);
    const double tgtW = static_cast<double>(targetOutputArea.width);
    const double tgtH = static_cast<double>(targetOutputArea.height);
    const double minW = std::min(32.0, tgtW);
    const double minH = std::min(32.0, tgtH);

    double desiredW = static_cast<double>(savedRect.width);
    double desiredH = static_cast<double>(savedRect.height);
    double desiredX = static_cast<double>(savedRect.x);
    double desiredY = static_cast<double>(savedRect.y);

    if (savedOutputRect.width > 0 && savedOutputRect.height > 0 && savedOutputRect != targetOutputArea) {
        const double sx = tgtW / static_cast<double>(savedOutputRect.width);
        const double sy = tgtH / static_cast<double>(savedOutputRect.height);
        desiredW *= sx;
        desiredH *= sy;
        desiredX = tgtX + (static_cast<double>(savedRect.x) - static_cast<double>(savedOutputRect.x)) * sx;
        desiredY = tgtY + (static_cast<double>(savedRect.y) - static_cast<double>(savedOutputRect.y)) * sy;
    }

    const double clampedW = std::clamp(desiredW, minW, tgtW);
    const double clampedH = std::clamp(desiredH, minH, tgtH);
    const double maxX = tgtX + std::max(0.0, tgtW - clampedW);
    const double maxY = tgtY + std::max(0.0, tgtH - clampedH);
    const double clampedX = std::clamp(desiredX, tgtX, maxX);
    const double clampedY = std::clamp(desiredY, tgtY, maxY);

    return RectI{
        static_cast<std::int32_t>(std::lround(clampedX)),
        static_cast<std::int32_t>(std::lround(clampedY)),
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(clampedW))),
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(clampedH))),
    };
}

[[nodiscard]] int openSessionDirectoryNoFollow(const QString& base, bool createIfMissing, QString* outError)
{
    if (base.isEmpty()) {
        if (outError) {
            *outError = QStringLiteral("Could not resolve project session directory");
        }
        return -1;
    }
    const QByteArray encodedBase = QFile::encodeName(base);
    int dirFd = ::open(encodedBase.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirFd >= 0) {
        return dirFd;
    }
    if (!createIfMissing || errno != ENOENT) {
        if (outError) {
            if (errno == ELOOP) {
                *outError = QStringLiteral("Refusing to access symlinked session directory");
            } else {
                *outError = QStringLiteral("Failed to open session directory: %1").arg(base);
            }
        }
        return -1;
    }
    QDir dir(base);
    if (!dir.mkpath(QStringLiteral("."))) {
        if (outError) {
            *outError = QStringLiteral("Failed to create session directory: %1").arg(base);
        }
        return -1;
    }
    dirFd = ::open(encodedBase.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirFd < 0) {
        if (outError) {
            *outError = QStringLiteral("Failed to open created session directory: %1").arg(base);
        }
        return -1;
    }
    (void)::fchmod(dirFd, S_IRWXU);
    return dirFd;
}

[[nodiscard]] bool writeAllFd(int fd, const char* data, std::size_t size) noexcept
{
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return true;
}

[[nodiscard]] bool validateOptionalType(const QJsonObject& obj, const QString& key, QJsonValue::Type expected,
                                        QString& outError)
{
    if (!obj.contains(key)) {
        return true;
    }
    if (obj.value(key).type() != expected) {
        outError = QStringLiteral("Invalid JSON type for field '%1'").arg(key);
        return false;
    }
    return true;
}

} // namespace

QVariantMap ProjectSessionRestoreResult::toVariantMap() const
{
    return QVariantMap{
        {QStringLiteral("ok"), ok},
        {QStringLiteral("error"), error},
        {QStringLiteral("name"), name},
        {QStringLiteral("restoredWorkspaces"), restoredWorkspaces},
        {QStringLiteral("matchedWindows"), matchedWindows},
        {QStringLiteral("restoredGroups"), restoredGroups},
        {QStringLiteral("restoredActiveTags"), restoredActiveTags},
        {QStringLiteral("transactionId"), static_cast<qulonglong>(transactionId)},
    };
}

ProjectSessionStore::ProjectSessionStore(QString baseDirectory)
    : m_baseDirectory(std::move(baseDirectory))
{
}

QString ProjectSessionStore::baseDirectory() const
{
    return resolveBaseDirectory();
}

void ProjectSessionStore::setBaseDirectory(const QString& directory)
{
    m_baseDirectory = directory;
}

bool ProjectSessionStore::isValidSessionName(const QString& name) noexcept
{
    if (name.isEmpty() || name.size() > 64) {
        return false;
    }
    if (name.startsWith(QLatin1Char('.'))) {
        return false;
    }
    for (const QChar ch : name) {
        const ushort uc = ch.unicode();
        const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') || uc == '-'
            || uc == '_' || uc == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

QString ProjectSessionStore::resolveBaseDirectory() const
{
    if (!m_baseDirectory.isEmpty()) {
        return QDir::cleanPath(m_baseDirectory);
    }
    QString dataRoot = qEnvironmentVariable("XDG_DATA_HOME");
    if (dataRoot.isEmpty() || !QDir::isAbsolutePath(dataRoot)) {
        dataRoot = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    }
    if (dataRoot.isEmpty()) {
        return {};
    }
    return QDir::cleanPath(dataRoot + QStringLiteral("/phosphor/sessions"));
}

QString ProjectSessionStore::sessionFilePath(const QString& name, QString* outError) const
{
    if (!isValidSessionName(name)) {
        if (outError) {
            *outError = QStringLiteral("Invalid project session name: %1").arg(name);
        }
        return {};
    }
    const QString base = resolveBaseDirectory();
    if (base.isEmpty()) {
        if (outError) {
            *outError = QStringLiteral("Could not resolve project session directory");
        }
        return {};
    }
    const QString candidate = QDir::cleanPath(base + QLatin1Char('/') + name + QStringLiteral(".json"));
    const QFileInfo fi(candidate);
    if (fi.dir().path() != base) {
        if (outError) {
            *outError = QStringLiteral("Session path escapes session directory");
        }
        return {};
    }
    return candidate;
}

bool ProjectSessionStore::saveSession(const Compositor& compositor, const QString& name, QString* outError,
                                      QVariantMap* outSummary) const
{
    const QString path = sessionFilePath(name, outError);
    if (path.isEmpty()) {
        return false;
    }
    const QString base = resolveBaseDirectory();
    const int dirFd = openSessionDirectoryNoFollow(base, /*createIfMissing=*/true, outError);
    if (dirFd < 0) {
        return false;
    }
    const auto closeDir = qScopeGuard([dirFd]() {
        ::close(dirFd);
    });

    const QByteArray fileName = QFile::encodeName(name + QStringLiteral(".json"));
    struct stat existingSt{};
    if (::fstatat(dirFd, fileName.constData(), &existingSt, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(existingSt.st_mode)) {
            if (outError) {
                *outError = QStringLiteral("Refusing to overwrite symlinked session file");
            }
            return false;
        }
        if (!S_ISREG(existingSt.st_mode)) {
            if (outError) {
                *outError = QStringLiteral("Refusing to overwrite non-regular session entry");
            }
            return false;
        }
    }

    QJsonArray outputsArr;
    for (const OutputId oid : compositor.outputs().ids()) {
        const OutputHot* const oh = compositor.outputs().hot(oid);
        const OutputCold* const oc = compositor.outputs().cold(oid);
        if (!oh || !oc || !oh->enabled) {
            continue;
        }
        const RectI area = oh->workArea();
        outputsArr.append(QJsonObject{
            {QStringLiteral("name"), toQString(oc->name)},
            {QStringLiteral("primary"), oh->primary},
            {QStringLiteral("scale"), oh->fractionalScale},
            {QStringLiteral("geometry"), rectToJson(area)},
        });
    }

    QJsonArray workspacesArr;
    int activeWorkspaceNumber = 1;
    if (const WorkspaceHot* const awh = compositor.workspaces().hot(compositor.activeWorkspace())) {
        activeWorkspaceNumber = static_cast<int>(awh->number);
    }
    for (const WorkspaceId wid : compositor.orderedWorkspaces()) {
        const WorkspaceHot* const wh = compositor.workspaces().hot(wid);
        const WorkspaceCold* const wc = compositor.workspaces().cold(wid);
        if (!wh || !wc) {
            continue;
        }
        QString outName;
        if (wh->output.isValid()) {
            if (const OutputCold* const oc = compositor.outputs().cold(wh->output)) {
                outName = toQString(oc->name);
            }
        }
        workspacesArr.append(QJsonObject{
            {QStringLiteral("number"), static_cast<int>(wh->number)},
            {QStringLiteral("name"), toQString(wc->name)},
            {QStringLiteral("pinned"), wh->pinned},
            {QStringLiteral("output"), outName},
            {QStringLiteral("layoutMode"), toQString(workspaceLayoutModeName(wh->layoutMode))},
            {QStringLiteral("layoutScriptId"), toQString(wc->layoutScriptId)},
        });
    }

    QJsonArray activeTagsArr;
    for (const std::string& tag : compositor.activeTagsForOutput({})) {
        activeTagsArr.append(toQString(tag));
    }
    QJsonObject perOutputActiveTags;
    for (const OutputId oid : compositor.outputs().ids()) {
        const OutputCold* const oc = compositor.outputs().cold(oid);
        if (!oc || oc->name.empty()) {
            continue;
        }
        const std::vector<std::string> oTags = compositor.activeTagsForOutput(oid);
        if (!oTags.empty()) {
            QJsonArray arr;
            for (const std::string& t : oTags) {
                arr.append(toQString(t));
            }
            perOutputActiveTags.insert(toQString(oc->name), arr);
        }
    }

    std::unordered_map<std::uint64_t, QString> groupKeyByRaw;
    QJsonArray groupsArr;
    int nextGroupIdx = 0;
    for (const TabGroupId gid : compositor.tabGroups().ids()) {
        const TabGroupHot* const gh = compositor.tabGroups().hot(gid);
        const TabGroupCold* const gc = compositor.tabGroups().cold(gid);
        if (!gh || !gc || gc->views.size() < 2) {
            continue;
        }
        const QString gKey = QStringLiteral("g%1").arg(nextGroupIdx++);
        groupKeyByRaw.emplace(gid.raw, gKey);
        int activeIndex = 0;
        for (std::size_t i = 0; i < gc->views.size(); ++i) {
            if (gc->views[i] == gh->activeView) {
                activeIndex = static_cast<int>(i);
                break;
            }
        }
        int wsNumber = 1;
        if (const WorkspaceHot* const wh = compositor.workspaces().hot(gh->workspace)) {
            wsNumber = static_cast<int>(wh->number);
        }
        QString outName;
        if (const ViewHot* const avh = compositor.views().hot(gh->activeView)) {
            if (const OutputCold* const oc = compositor.outputs().cold(avh->output)) {
                outName = toQString(oc->name);
            }
        }
        const RectI place = compositor.ownTabGroupGeometry(*gh);
        groupsArr.append(QJsonObject{
            {QStringLiteral("groupKey"), gKey},
            {QStringLiteral("workspaceNumber"), wsNumber},
            {QStringLiteral("output"), outName},
            {QStringLiteral("activeIndex"), activeIndex},
            {QStringLiteral("geometry"),
             rectToJson(compositor.placeWithoutTabs(gh->activeView, place.isEmpty() ? gh->geometry : place))},
        });
    }

    QJsonArray windowsArr;
    for (const ViewId vid : compositor.stackingOrder()) {
        const ViewHot* const vh = compositor.views().hot(vid);
        const ViewCold* const vc = compositor.views().cold(vid);
        if (!vh || !vc || !vh->mapped) {
            continue;
        }
        int wsNumber = 1;
        if (const WorkspaceHot* const wh = compositor.workspaces().hot(vh->workspace)) {
            wsNumber = static_cast<int>(wh->number);
        }
        QJsonArray pinnedArr;
        for (const WorkspaceId pwid : vc->pinnedWorkspaces) {
            if (const WorkspaceHot* const pwh = compositor.workspaces().hot(pwid)) {
                pinnedArr.append(static_cast<int>(pwh->number));
            }
        }
        QJsonArray tagsArr;
        for (const std::string& t : vc->tags) {
            tagsArr.append(toQString(t));
        }
        QString outName;
        if (const OutputCold* const oc = compositor.outputs().cold(vh->output)) {
            outName = toQString(oc->name);
        }
        QString groupKey;
        int tabIndex = -1;
        if (vh->tabGroup.isValid()) {
            if (const auto it = groupKeyByRaw.find(vh->tabGroup.raw); it != groupKeyByRaw.end()) {
                groupKey = it->second;
                if (const TabGroupCold* const gc = compositor.tabGroups().cold(vh->tabGroup)) {
                    for (std::size_t i = 0; i < gc->views.size(); ++i) {
                        if (gc->views[i] == vid) {
                            tabIndex = static_cast<int>(i);
                            break;
                        }
                    }
                }
            }
        }
        // The area of a maximized or fullscreen window is not its place, and the session has no such state.
        const RectI place = compositor.ownGeometry(vid);
        windowsArr.append(QJsonObject{
            {QStringLiteral("stableId"), toQString(vc->stableId)},
            {QStringLiteral("appId"), toQString(vc->appId)},
            {QStringLiteral("title"), toQString(vc->title)},
            {QStringLiteral("output"), outName},
            {QStringLiteral("workspaceNumber"), wsNumber},
            {QStringLiteral("pinnedWorkspaceNumbers"), pinnedArr},
            {QStringLiteral("tags"), tagsArr},
            {QStringLiteral("tabGroupKey"), groupKey},
            {QStringLiteral("tabIndex"), tabIndex},
            {QStringLiteral("floating"), vh->floating},
            {QStringLiteral("sticky"), vh->sticky},
            {QStringLiteral("keepPlacement"), vh->keepPlacement},
            {QStringLiteral("geometry"),
             rectToJson(compositor.placeWithoutTabs(vid, place.isEmpty() ? vh->geometry : place))},
        });
    }

    const QJsonObject root{
        {QStringLiteral("version"), kSchemaVersion},
        {QStringLiteral("name"), name},
        {QStringLiteral("savedAtUtc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {QStringLiteral("monitorProfile"), QJsonObject{{QStringLiteral("outputs"), outputsArr}}},
        {QStringLiteral("workspaceMode"),
         compositor.workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput ? QStringLiteral("per-output")
                                                                            : QStringLiteral("global")},
        {QStringLiteral("activeWorkspaceNumber"), activeWorkspaceNumber},
        {QStringLiteral("activeTags"), activeTagsArr},
        {QStringLiteral("perOutputActiveTags"), perOutputActiveTags},
        {QStringLiteral("workspaces"), workspacesArr},
        {QStringLiteral("tabGroups"), groupsArr},
        {QStringLiteral("windows"), windowsArr},
    };

    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (payload.size() > kMaxSessionFileBytes) {
        if (outError) {
            *outError = QStringLiteral("Serialized project session exceeds maximum allowed size");
        }
        return false;
    }

    // Create a 0600 temp file inside dirFd, fsync, and atomically renameat into place (no symlink/umask window).
    QByteArray tmpName;
    int tmpFd = -1;
    for (int attempt = 0; attempt < 32 && tmpFd < 0; ++attempt) {
        tmpName = QByteArrayLiteral(".session-") + QByteArray::number(::getpid()) + QByteArrayLiteral("-")
            + QByteArray::number(QDateTime::currentMSecsSinceEpoch()) + QByteArrayLiteral("-")
            + QByteArray::number(attempt) + QByteArrayLiteral(".tmp");
        tmpFd = ::openat(dirFd, tmpName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                         S_IRUSR | S_IWUSR);
    }
    if (tmpFd < 0) {
        if (outError) {
            *outError = QStringLiteral("Failed to create temporary session file");
        }
        return false;
    }
    bool committed = false;
    const auto cleanupTmp = qScopeGuard([&]() {
        if (tmpFd >= 0) {
            ::close(tmpFd);
        }
        if (!committed) {
            (void)::unlinkat(dirFd, tmpName.constData(), 0);
        }
    });

    if (::fchmod(tmpFd, S_IRUSR | S_IWUSR) != 0
        || !writeAllFd(tmpFd, payload.constData(), static_cast<std::size_t>(payload.size())) || ::fsync(tmpFd) != 0) {
        if (outError) {
            *outError = QStringLiteral("Failed to write temporary session file");
        }
        return false;
    }
    ::close(tmpFd);
    tmpFd = -1;

    // Re-check target entry with O_NOFOLLOW semantics before atomic renameat.
    if (::fstatat(dirFd, fileName.constData(), &existingSt, AT_SYMLINK_NOFOLLOW) == 0
        && (S_ISLNK(existingSt.st_mode) || !S_ISREG(existingSt.st_mode))) {
        if (outError) {
            *outError = QStringLiteral("Refusing to overwrite symlinked or non-regular session file");
        }
        return false;
    }
    if (::renameat(dirFd, tmpName.constData(), dirFd, fileName.constData()) != 0) {
        if (outError) {
            *outError = QStringLiteral("Failed to commit session file atomically");
        }
        return false;
    }
    committed = true;

    if (outSummary) {
        *outSummary = QVariantMap{
            {QStringLiteral("ok"), true},
            {QStringLiteral("name"), name},
            {QStringLiteral("path"), path},
            {QStringLiteral("workspaceCount"), static_cast<int>(workspacesArr.size())},
            {QStringLiteral("windowCount"), static_cast<int>(windowsArr.size())},
            {QStringLiteral("groupCount"), static_cast<int>(groupsArr.size())},
            {QStringLiteral("outputCount"), static_cast<int>(outputsArr.size())},
        };
    }
    return true;
}

ProjectSessionRestoreResult ProjectSessionStore::restoreSession(Compositor& compositor, const QString& name) const
{
    ProjectSessionRestoreResult res;
    res.name = name;
    if (sessionFilePath(name, &res.error).isEmpty()) {
        return res;
    }
    const QString base = resolveBaseDirectory();
    const int dirFd = openSessionDirectoryNoFollow(base, /*createIfMissing=*/false, &res.error);
    if (dirFd < 0) {
        return res;
    }
    const auto closeDir = qScopeGuard([dirFd]() {
        ::close(dirFd);
    });

    const QByteArray fileName = QFile::encodeName(name + QStringLiteral(".json"));
    const int fd = ::openat(dirFd, fileName.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ELOOP) {
            res.error = QStringLiteral("Refusing to read symlinked project session file");
        } else if (errno == ENOENT) {
            res.error = QStringLiteral("Project session not found: %1").arg(name);
        } else {
            res.error = QStringLiteral("Failed to open project session: %1").arg(name);
        }
        return res;
    }
    const auto closeFd = qScopeGuard([fd]() {
        ::close(fd);
    });

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        res.error = QStringLiteral("Project session path is not a regular file");
        return res;
    }
    if (st.st_size <= 0 || st.st_size > kMaxSessionFileBytes) {
        res.error = QStringLiteral("Project session file exceeds allowed size bounds");
        return res;
    }

    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::DontCloseHandle)) {
        res.error = QStringLiteral("Failed to read project session: %1").arg(file.errorString());
        return res;
    }
    const QByteArray bytes = file.read(kMaxSessionFileBytes + 1);
    if (bytes.isEmpty() || bytes.size() > kMaxSessionFileBytes) {
        res.error = QStringLiteral("Project session file exceeds allowed size bounds");
        return res;
    }

    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        res.error = QStringLiteral("Malformed project session JSON: %1").arg(parseErr.errorString());
        return res;
    }
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt(0) != kSchemaVersion) {
        res.error = QStringLiteral("Unsupported project session schema version");
        return res;
    }

    // Pre-validate all top-level field types and collection caps BEFORE mutating live compositor state.
    if (!validateOptionalType(root, QStringLiteral("monitorProfile"), QJsonValue::Object, res.error)
        || !validateOptionalType(root, QStringLiteral("workspaceMode"), QJsonValue::String, res.error)
        || !validateOptionalType(root, QStringLiteral("workspaces"), QJsonValue::Array, res.error)
        || !validateOptionalType(root, QStringLiteral("tabGroups"), QJsonValue::Array, res.error)
        || !validateOptionalType(root, QStringLiteral("windows"), QJsonValue::Array, res.error)
        || !validateOptionalType(root, QStringLiteral("activeTags"), QJsonValue::Array, res.error)
        || !validateOptionalType(root, QStringLiteral("perOutputActiveTags"), QJsonValue::Object, res.error)) {
        return res;
    }
    const QJsonObject profileObj = root.value(QStringLiteral("monitorProfile")).toObject();
    if (!validateOptionalType(profileObj, QStringLiteral("outputs"), QJsonValue::Array, res.error)) {
        return res;
    }
    const QJsonArray savedOutputs = profileObj.value(QStringLiteral("outputs")).toArray();
    const QJsonArray workspacesArr = root.value(QStringLiteral("workspaces")).toArray();
    const QJsonArray groupsArr = root.value(QStringLiteral("tabGroups")).toArray();
    const QJsonArray windowsArr = root.value(QStringLiteral("windows")).toArray();
    if (savedOutputs.size() > kMaxSavedOutputs || workspacesArr.size() > kMaxSavedWorkspaces
        || groupsArr.size() > kMaxSavedTabGroups || windowsArr.size() > kMaxSavedWindows) {
        res.error = QStringLiteral("Project session exceeds collection limits");
        return res;
    }

    // 1. Parse saved monitor profile geometries by output name for cross-profile geometry scaling.
    std::unordered_map<std::string, RectI> savedOutputRects;
    RectI savedPrimaryRect;
    for (const QJsonValue& val : savedOutputs) {
        if (!val.isObject()) {
            continue;
        }
        const QJsonObject o = val.toObject();
        const std::string oName = toStdString(o.value(QStringLiteral("name")).toString());
        const RectI geom = rectFromJson(o.value(QStringLiteral("geometry")).toObject());
        if (!oName.empty() && !geom.isEmpty()) {
            savedOutputRects.emplace(oName, geom);
            if (o.value(QStringLiteral("primary")).toBool() || savedPrimaryRect.isEmpty()) {
                savedPrimaryRect = geom;
            }
        }
    }

    // 2. Restore the workspace mode. The other workspace settings are the choice of the user, not of a project.
    if (const QString modeStr = root.value(QStringLiteral("workspaceMode")).toString(); !modeStr.isEmpty()) {
        compositor.setWorkspaceSwitchMode(modeStr == QLatin1String("per-output") ? WorkspaceSwitchMode::PerOutput
                                                                                 : WorkspaceSwitchMode::GlobalSync);
    }

    // 3. Give each saved workspace (deduplicated by number, capped) one live workspace of its own, and restore its
    // layout mode. An empty workspace stays until its windows are back.
    compositor.setWorkspaceSettlingPaused(true);
    const auto settle = qScopeGuard([&compositor] {
        compositor.setWorkspaceSettlingPaused(false);
    });
    struct SavedWorkspace
    {
        QJsonObject obj;
        std::uint32_t number = 0;
        std::string name;
        WorkspaceId live;
    };
    std::vector<SavedWorkspace> savedWorkspaces;
    std::unordered_set<std::uint32_t> processedSavedWsNums;
    for (const QJsonValue& val : workspacesArr) {
        const QJsonObject wObj = val.toObject();
        const int numInt = wObj.value(QStringLiteral("number")).toInt(0);
        if (numInt <= 0 || !processedSavedWsNums.insert(static_cast<std::uint32_t>(numInt)).second) {
            continue;
        }
        std::string wsName = toStdString(wObj.value(QStringLiteral("name")).toString());
        if (wsName.size() > WorkspaceConfig::kMaxNameBytes) {
            std::size_t cut = WorkspaceConfig::kMaxNameBytes;
            while (cut > 0 && (static_cast<unsigned char>(wsName[cut]) & 0xC0u) == 0x80u) {
                --cut;
            }
            wsName.resize(cut);
        }
        savedWorkspaces.push_back({wObj, static_cast<std::uint32_t>(numInt), std::move(wsName), {}});
    }
    std::unordered_set<std::uint64_t> claimedWorkspaces;
    const auto claim = [&claimedWorkspaces](SavedWorkspace& saved, WorkspaceId wid) {
        if (wid.isValid() && claimedWorkspaces.insert(wid.raw).second) {
            saved.live = wid;
        }
    };
    const auto liveName = [&compositor](WorkspaceId wid) {
        const WorkspaceCold* const wc = compositor.workspaces().cold(wid);
        return wc ? wc->name : std::string{};
    };
    // The names first: a name says more than a number, which changes when a workspace goes away.
    for (SavedWorkspace& saved : savedWorkspaces) {
        for (const WorkspaceId wid : compositor.orderedWorkspaces()) {
            if (!saved.live.isValid() && !saved.name.empty() && liveName(wid) == saved.name) {
                claim(saved, wid);
            }
        }
    }
    // The output that a saved workspace must stay on. None when all outputs show one row.
    const auto targetOutput = [&compositor](const SavedWorkspace& saved) {
        const std::string outName = toStdString(saved.obj.value(QStringLiteral("output")).toString());
        return outName.empty() || compositor.workspaceSwitchMode() != WorkspaceSwitchMode::PerOutput
            ? OutputId{}
            : compositor.outputByName(outName);
    };
    // A live workspace with another name belongs to the user, not to this entry. One on another output would take
    // the windows there.
    const auto fits = [&](const SavedWorkspace& saved, WorkspaceId wid) {
        const WorkspaceHot* const wh = compositor.workspaces().hot(wid);
        const OutputId targetOut = targetOutput(saved);
        return wh && liveName(wid).empty() && (!targetOut.isValid() || wh->output == targetOut);
    };
    // Then the numbers of all entries, so that no other entry takes the workspace with the number of this one.
    for (SavedWorkspace& saved : savedWorkspaces) {
        if (const WorkspaceId wid = compositor.workspaceByNumber(saved.number);
            !saved.live.isValid() && fits(saved, wid)) {
            claim(saved, wid);
        }
    }
    std::unordered_map<std::uint32_t, WorkspaceId> wsBySavedNumber;
    for (SavedWorkspace& saved : savedWorkspaces) {
        for (const WorkspaceId wid : compositor.orderedWorkspaces()) {
            if (!saved.live.isValid() && fits(saved, wid)) {
                claim(saved, wid);
            }
        }
        if (!saved.live.isValid()) {
            claim(saved, compositor.createWorkspace(saved.name, targetOutput(saved)));
        }
        const WorkspaceId wid = saved.live;
        if (!wid.isValid()) {
            continue;
        }
        wsBySavedNumber[saved.number] = wid;
        if (!saved.name.empty() && liveName(wid).empty()) {
            (void)compositor.setWorkspaceName(wid, saved.name);
        }
        if (saved.obj.value(QStringLiteral("pinned")).toBool()) {
            (void)compositor.setWorkspacePinned(wid, true);
        }
        WorkspaceLayoutMode mode = WorkspaceLayoutMode::Default;
        const std::string modeStr = toStdString(saved.obj.value(QStringLiteral("layoutMode")).toString());
        const std::string scriptId = toStdString(saved.obj.value(QStringLiteral("layoutScriptId")).toString());
        if (parseWorkspaceLayoutMode(modeStr, mode)
            && compositor.setWorkspaceLayoutMode(wid, mode, scriptId, /*chosen=*/false)) {
            ++res.restoredWorkspaces;
        }
    }

    // 4. Match live mapped views against saved window records (stableId -> appId+title -> appId).
    std::vector<ViewId> liveViews;
    for (const ViewId vid : compositor.stackingOrder()) {
        if (const ViewHot* const vh = compositor.views().hot(vid); vh && vh->mapped) {
            liveViews.push_back(vid);
        }
    }
    std::unordered_set<std::uint64_t> claimedViews;

    struct SavedWindowRecord
    {
        QJsonObject obj;
        ViewId matchedView;
    };
    std::vector<SavedWindowRecord> records;
    records.reserve(static_cast<std::size_t>(windowsArr.size()));
    for (const QJsonValue& val : windowsArr) {
        if (val.isObject()) {
            records.push_back(SavedWindowRecord{val.toObject(), ViewId{}});
        }
    }

    auto tryClaim = [&](std::size_t recIdx, int pass) {
        if (records[recIdx].matchedView.isValid()) {
            return;
        }
        const QJsonObject& obj = records[recIdx].obj;
        const std::string wantStable = toStdString(obj.value(QStringLiteral("stableId")).toString());
        const std::string wantApp = toStdString(obj.value(QStringLiteral("appId")).toString());
        const std::string wantTitle = toStdString(obj.value(QStringLiteral("title")).toString());
        for (const ViewId vid : liveViews) {
            if (claimedViews.contains(vid.raw)) {
                continue;
            }
            const ViewCold* const vc = compositor.views().cold(vid);
            if (!vc) {
                continue;
            }
            bool match = false;
            if (pass == 0) {
                match = (!wantStable.empty() && vc->stableId == wantStable);
            } else if (pass == 1) {
                match = (!wantApp.empty() && vc->appId == wantApp && vc->title == wantTitle);
            } else {
                match = (!wantApp.empty() && vc->appId == wantApp);
            }
            if (match) {
                records[recIdx].matchedView = vid;
                claimedViews.insert(vid.raw);
                return;
            }
        }
    };
    for (int pass = 0; pass < 3; ++pass) {
        for (std::size_t i = 0; i < records.size(); ++i) {
            tryClaim(i, pass);
        }
    }

    OutputId currentPrimaryOut = compositor.primaryOutput();
    if (!currentPrimaryOut.isValid() && !compositor.outputs().empty()) {
        currentPrimaryOut = compositor.outputs().ids().front();
    }
    auto outputUsableArea = [&](OutputId oid) -> RectI {
        if (const OutputHot* const oh = compositor.outputs().hot(oid)) {
            return oh->workArea();
        }
        return {};
    };
    // A window that is maximized now keeps the area of that state, and the saved geometry is its place.
    auto sessionTarget = [&](ViewId vid, const RectI& savedGeometry) -> LayoutTransactionTarget {
        // The session has the place without the room of a tab indicator.
        const RectI geometry = compositor.placeBesideTabs(vid, savedGeometry);
        const RectI frame = compositor.placeFrame(vid, geometry);
        RectI target = geometry;
        if (compositor.isViewMaximized(vid)) {
            const RectI area = outputUsableArea(compositor.outputForFrame(frame));
            target =
                area.isEmpty() ? compositor.views().hot(vid)->geometry : compositor.frameToContentGeometry(vid, area);
        }
        return LayoutTransactionTarget{vid, target, /*resizing=*/false, frame};
    };
    auto resolveSavedOutRect = [&](const std::string& savedOutName) -> RectI {
        if (const auto oit = savedOutputRects.find(savedOutName); oit != savedOutputRects.end()) {
            return oit->second;
        }
        return savedPrimaryRect;
    };

    // Parse saved tab group metadata (active index + group geometry) in deterministic order.
    struct SavedGroupMeta
    {
        int activeIndex = 0;
        RectI adaptedGeometry;
    };
    std::map<std::string, SavedGroupMeta> savedGroupMeta;
    for (const QJsonValue& gv : groupsArr) {
        if (!gv.isObject()) {
            continue;
        }
        const QJsonObject gObj = gv.toObject();
        const std::string gKey = toStdString(gObj.value(QStringLiteral("groupKey")).toString());
        if (gKey.empty()) {
            continue;
        }
        const std::string gOutName = toStdString(gObj.value(QStringLiteral("output")).toString());
        OutputId gTargetOut = gOutName.empty() ? OutputId{} : compositor.outputByName(gOutName);
        if (!gTargetOut.isValid()) {
            gTargetOut = currentPrimaryOut;
        }
        const RectI savedGroupGeom = rectFromJson(gObj.value(QStringLiteral("geometry")).toObject());
        savedGroupMeta[gKey] = SavedGroupMeta{
            gObj.value(QStringLiteral("activeIndex")).toInt(0),
            adaptGeometryToOutput(savedGroupGeom, resolveSavedOutRect(gOutName), outputUsableArea(gTargetOut)),
        };
    }

    // 5. Restore workspace memberships, tags, flags, and separate grouped vs standalone geometry targets.
    struct PendingGroupMember
    {
        ViewId view;
        int tabIndex = 0;
        RectI adaptedGeometry;
    };
    std::map<std::string, std::vector<PendingGroupMember>> groupMembersByKey;
    std::vector<LayoutTransactionTarget> txTargets;

    for (const SavedWindowRecord& rec : records) {
        if (!rec.matchedView.isValid()) {
            continue;
        }
        const ViewId vid = rec.matchedView;
        ++res.matchedWindows;

        (void)compositor.removeViewFromTabGroup(vid);

        // First: a window that is not on all workspaces any more goes to the one that shows.
        (void)compositor.setViewSticky(vid, rec.obj.value(QStringLiteral("sticky")).toBool(false));
        const int wsNum = rec.obj.value(QStringLiteral("workspaceNumber")).toInt(0);
        if (wsNum > 0) {
            if (const auto it = wsBySavedNumber.find(static_cast<std::uint32_t>(wsNum)); it != wsBySavedNumber.end()) {
                (void)compositor.moveViewToWorkspace(vid, it->second);
            }
        }
        for (const QJsonValue& pv : rec.obj.value(QStringLiteral("pinnedWorkspaceNumbers")).toArray()) {
            const int pNum = pv.toInt(0);
            if (pNum > 0) {
                if (const auto pit = wsBySavedNumber.find(static_cast<std::uint32_t>(pNum));
                    pit != wsBySavedNumber.end()) {
                    (void)compositor.pinViewToWorkspace(vid, pit->second);
                }
            }
        }

        std::vector<std::string> viewTags;
        for (const QJsonValue& tv : rec.obj.value(QStringLiteral("tags")).toArray()) {
            const std::string norm = Compositor::normalizeTagName(toStdString(tv.toString()));
            if (norm.empty() || std::find(viewTags.begin(), viewTags.end(), norm) != viewTags.end()) {
                continue;
            }
            if (viewTags.size() >= Compositor::kMaxTagsPerView) {
                break;
            }
            viewTags.push_back(norm);
        }
        (void)compositor.setViewTags(vid, viewTags);
        (void)compositor.setViewFloating(vid, rec.obj.value(QStringLiteral("floating")).toBool(false));
        (void)compositor.setViewKeepPlacement(vid, rec.obj.value(QStringLiteral("keepPlacement")).toBool(false));

        const std::string savedOutName = toStdString(rec.obj.value(QStringLiteral("output")).toString());
        OutputId targetOut = savedOutName.empty() ? OutputId{} : compositor.outputByName(savedOutName);
        if (!targetOut.isValid()) {
            targetOut = currentPrimaryOut;
        }
        const RectI savedGeom = rectFromJson(rec.obj.value(QStringLiteral("geometry")).toObject());
        const RectI adaptedGeom =
            adaptGeometryToOutput(savedGeom, resolveSavedOutRect(savedOutName), outputUsableArea(targetOut));

        const std::string gKey = toStdString(rec.obj.value(QStringLiteral("tabGroupKey")).toString());
        if (!gKey.empty()) {
            groupMembersByKey[gKey].push_back(
                PendingGroupMember{vid, rec.obj.value(QStringLiteral("tabIndex")).toInt(0), adaptedGeom});
        } else if (!adaptedGeom.isEmpty()) {
            txTargets.push_back(sessionTarget(vid, adaptedGeom));
        }
    }

    // 6. Rebuild window tab groups deterministically, using unified group geometry so inactive tabs never stall TX.
    for (auto& [gKey, members] : groupMembersByKey) {
        if (members.size() < 2) {
            if (members.size() == 1 && !members.front().adaptedGeometry.isEmpty()) {
                const PendingGroupMember& only = members.front();
                txTargets.push_back(sessionTarget(only.view, only.adaptedGeometry));
            }
            continue;
        }
        std::sort(members.begin(), members.end(), [](const PendingGroupMember& a, const PendingGroupMember& b) {
            return a.tabIndex < b.tabIndex;
        });
        const TabGroupId gid = compositor.createTabGroup(members.front().view);
        if (!gid.isValid()) {
            continue;
        }
        bool attachedAny = false;
        for (std::size_t i = 1; i < members.size(); ++i) {
            if (compositor.addViewToTabGroup(gid, members[i].view)) {
                attachedAny = true;
            }
        }
        if (!attachedAny) {
            (void)compositor.removeViewFromTabGroup(members.front().view);
            continue;
        }
        const auto metaIt = savedGroupMeta.find(gKey);
        const int wantActive = (metaIt != savedGroupMeta.end()) ? metaIt->second.activeIndex : 0;
        const auto clampedActive =
            static_cast<std::size_t>(std::clamp(wantActive, 0, static_cast<int>(members.size()) - 1));
        const ViewId activeMember = members[clampedActive].view;
        (void)compositor.activateTabInGroup(gid, activeMember);

        RectI groupGeom = (metaIt != savedGroupMeta.end()) ? metaIt->second.adaptedGeometry : RectI{};
        if (groupGeom.isEmpty()) {
            groupGeom = members[clampedActive].adaptedGeometry;
        }
        if (!groupGeom.isEmpty()) {
            txTargets.push_back(sessionTarget(activeMember, groupGeom));
        }
        ++res.restoredGroups;
    }

    // 7. Apply all visible standalone and active-tab geometries atomically in a single LayoutTransaction.
    if (!txTargets.empty()) {
        res.transactionId = compositor.beginLayoutTransaction(txTargets);
    }

    // 8. Restore active workspace and active multi-tag filters.
    const int activeWsNum = root.value(QStringLiteral("activeWorkspaceNumber")).toInt(0);
    if (activeWsNum > 0) {
        if (const auto it = wsBySavedNumber.find(static_cast<std::uint32_t>(activeWsNum));
            it != wsBySavedNumber.end()) {
            (void)compositor.activateWorkspace(it->second);
        }
    }
    compositor.clearActiveTags({});

    auto deduplicateTags = [](const QJsonArray& arr) {
        std::vector<std::string> out;
        for (const QJsonValue& tv : arr) {
            const std::string norm = Compositor::normalizeTagName(toStdString(tv.toString()));
            if (!norm.empty() && std::find(out.begin(), out.end(), norm) == out.end()) {
                out.push_back(norm);
            }
        }
        return out;
    };

    const std::vector<std::string> globalActiveTags =
        deduplicateTags(root.value(QStringLiteral("activeTags")).toArray());
    if (!globalActiveTags.empty() && compositor.setActiveTags(globalActiveTags, {})) {
        res.restoredActiveTags += static_cast<int>(globalActiveTags.size());
    }
    const QJsonObject perOutTags = root.value(QStringLiteral("perOutputActiveTags")).toObject();
    if (compositor.workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput) {
        for (auto it = perOutTags.begin(); it != perOutTags.end(); ++it) {
            if (!it.value().isArray()) {
                continue;
            }
            const OutputId oid = compositor.outputByName(toStdString(it.key()));
            if (!oid.isValid()) {
                continue;
            }
            const std::vector<std::string> tags = deduplicateTags(it.value().toArray());
            if (!tags.empty() && compositor.setActiveTags(tags, oid)) {
                res.restoredActiveTags += static_cast<int>(tags.size());
            }
        }
    }

    res.ok = true;
    return res;
}

QStringList ProjectSessionStore::listSessions() const
{
    QStringList out;
    const QString base = resolveBaseDirectory();
    const int dirFd = openSessionDirectoryNoFollow(base, /*createIfMissing=*/false, nullptr);
    if (dirFd < 0) {
        return out;
    }
    const auto closeDir = qScopeGuard([dirFd]() {
        ::close(dirFd);
    });

    const QDir dir(base);
    const QFileInfoList entries = dir.entryInfoList(QStringList{QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    for (const QFileInfo& fi : entries) {
        const QByteArray fName = QFile::encodeName(fi.fileName());
        struct stat st{};
        if (::fstatat(dirFd, fName.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        const QString stem = fi.completeBaseName();
        if (isValidSessionName(stem)) {
            out.append(stem);
        }
    }
    return out;
}

bool ProjectSessionStore::isMissing(const QString& name) const
{
    const QString path = sessionFilePath(name);
    struct stat st{};
    return !path.isEmpty() && ::lstat(QFile::encodeName(path).constData(), &st) != 0 && errno == ENOENT;
}

bool ProjectSessionStore::deleteSession(const QString& name, QString* outError) const
{
    if (sessionFilePath(name, outError).isEmpty()) {
        return false;
    }
    const QString base = resolveBaseDirectory();
    const int dirFd = openSessionDirectoryNoFollow(base, /*createIfMissing=*/false, outError);
    if (dirFd < 0) {
        return false;
    }
    const auto closeDir = qScopeGuard([dirFd]() {
        ::close(dirFd);
    });

    const QByteArray fileName = QFile::encodeName(name + QStringLiteral(".json"));
    struct stat st{};
    if (::fstatat(dirFd, fileName.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        const bool isMissing = errno == ENOENT;
        if (outError) {
            *outError = (isMissing ? QStringLiteral("Project session not found: %1")
                                   : QStringLiteral("Failed to open project session: %1"))
                            .arg(name);
        }
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        if (outError) {
            *outError = QStringLiteral("Refusing to remove symlinked session file");
        }
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        if (outError) {
            *outError = QStringLiteral("Refusing to remove non-regular session entry");
        }
        return false;
    }
    if (::unlinkat(dirFd, fileName.constData(), 0) != 0) {
        if (outError) {
            *outError = QStringLiteral("Failed to delete project session: %1").arg(name);
        }
        return false;
    }
    return true;
}

} // namespace Phosphor
