// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/AsyncShaderBaker.h>

#include <PhosphorRendering/ShaderCompiler.h>
#include <PhosphorShaders/ShaderBindings.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QTextStream>

namespace Phosphor {

namespace {

[[nodiscard]] QString canonicalOrAbsolute(const QString& path)
{
    if (path.isEmpty()) {
        return {};
    }
    const QFileInfo fi(path);
    const QString canon = fi.canonicalFilePath();
    return canon.isEmpty() ? fi.absoluteFilePath() : canon;
}

[[nodiscard]] bool readTextFile(const QString& path, QString& outText, QString& outError)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        outError = QStringLiteral("Failed to open shader file '%1': %2").arg(path, file.errorString());
        return false;
    }
    QTextStream stream(&file);
    outText = stream.readAll();
    return true;
}

[[nodiscard]] bool isGlslIdentChar(QChar ch) noexcept
{
    return ch.isLetterOrNumber() || ch == QLatin1Char('_');
}

[[nodiscard]] QString stripGlslCommentsPreserveOffsets(const QString& src)
{
    QString out = src;
    const qsizetype n = out.size();
    bool inLineComment = false;
    bool inBlockComment = false;
    for (qsizetype i = 0; i < n; ++i) {
        const QChar c = out[i];
        const QChar next = (i + 1 < n) ? out[i + 1] : QChar{};
        if (inLineComment) {
            if (c == QLatin1Char('\n')) {
                inLineComment = false;
            } else {
                out[i] = QLatin1Char(' ');
            }
            continue;
        }
        if (inBlockComment) {
            if (c == QLatin1Char('*') && next == QLatin1Char('/')) {
                out[i] = QLatin1Char(' ');
                out[i + 1] = QLatin1Char(' ');
                inBlockComment = false;
                ++i;
            } else if (c != QLatin1Char('\n')) {
                out[i] = QLatin1Char(' ');
            }
            continue;
        }
        if (c == QLatin1Char('/') && next == QLatin1Char('/')) {
            out[i] = QLatin1Char(' ');
            out[i + 1] = QLatin1Char(' ');
            inLineComment = true;
            ++i;
        } else if (c == QLatin1Char('/') && next == QLatin1Char('*')) {
            out[i] = QLatin1Char(' ');
            out[i + 1] = QLatin1Char(' ');
            inBlockComment = true;
            ++i;
        }
    }
    return out;
}

[[nodiscard]] bool findSharedBackdropRemapOffset(const QString& src, qsizetype& outInsertOffset)
{
    outInsertOffset = -1;
    const QString stripped = stripGlslCommentsPreserveOffsets(src);
    const qsizetype n = stripped.size();

    // 1. Find an uncommented #include <surface_multipass.glsl> preprocessor directive.
    qsizetype lineStart = 0;
    while (lineStart < n) {
        qsizetype lineEnd = stripped.indexOf(QLatin1Char('\n'), lineStart);
        const qsizetype nextLineStart = (lineEnd >= 0) ? (lineEnd + 1) : n;
        if (lineEnd < 0) {
            lineEnd = n;
        }
        const QStringView line = QStringView(stripped).mid(lineStart, lineEnd - lineStart).trimmed();
        if (line.startsWith(QLatin1Char('#'))) {
            const QStringView afterHash = line.mid(1).trimmed();
            if (afterHash.startsWith(QLatin1StringView("include"))) {
                const QStringView afterInclude = afterHash.mid(7);
                if (!afterInclude.isEmpty() && afterInclude[0].isSpace()) {
                    const QStringView target = afterInclude.trimmed();
                    if (target == QLatin1StringView("<surface_multipass.glsl>")) {
                        outInsertOffset = nextLineStart;
                        break;
                    }
                }
            }
        }
        lineStart = nextLineStart;
    }
    if (outInsertOffset < 0) {
        return false;
    }

    // 2. Require a call to surfaceBlurTexel(...) outside comments.
    bool hasSurfaceBlurCall = false;
    qsizetype pos = 0;
    const QString blurToken = QStringLiteral("surfaceBlurTexel");
    while ((pos = stripped.indexOf(blurToken, pos)) >= 0) {
        const bool prevOk = (pos == 0) || !isGlslIdentChar(stripped[pos - 1]);
        qsizetype after = pos + blurToken.size();
        const bool nextOk = (after >= n) || !isGlslIdentChar(stripped[after]);
        if (prevOk && nextOk) {
            while (after < n && stripped[after].isSpace()) {
                ++after;
            }
            if (after < n && stripped[after] == QLatin1Char('(')) {
                hasSurfaceBlurCall = true;
                break;
            }
        }
        pos += blurToken.size();
    }
    if (!hasSurfaceBlurCall) {
        return false;
    }

    // 3. Reject bare iChannel* identifiers outside comments so third-party multipass packs stay on Tier 2.
    pos = 0;
    const QString channelPrefix = QStringLiteral("iChannel");
    while ((pos = stripped.indexOf(channelPrefix, pos)) >= 0) {
        const bool prevOk = (pos == 0) || !isGlslIdentChar(stripped[pos - 1]);
        if (prevOk) {
            return false;
        }
        pos += channelPrefix.size();
    }
    return true;
}

[[nodiscard]] bool bakeOneStage(const QString& path, const QString& inlineSource, const QString& fallbackDir,
                                const QStringList& includePaths, const QString& paramPreamble,
                                const QString& entryPrologue,
                                const QList<PhosphorShaders::EntryCandidate>& entryCandidates,
                                bool remapSharedBlurredBackdrop, QShader::Stage stage, QShader& outShader,
                                QStringList& outWatchedPaths, QString& outError)
{
    QString rawSource;
    QString currentDir = fallbackDir;
    if (!path.isEmpty()) {
        const QString resolvedPath = canonicalOrAbsolute(path);
        if (!resolvedPath.isEmpty()) {
            outWatchedPaths.append(resolvedPath);
        }
        if (!readTextFile(path, rawSource, outError)) {
            return false;
        }
        currentDir = QFileInfo(path).absolutePath();
    } else {
        rawSource = inlineSource;
    }

    if (rawSource.trimmed().isEmpty()) {
        outError = QStringLiteral("Shader source is empty");
        return false;
    }

    if (stage == QShader::FragmentStage && remapSharedBlurredBackdrop) {
        qsizetype insertOffset = -1;
        if (!findSharedBackdropRemapOffset(rawSource, insertOffset)) {
            outError = QStringLiteral("Shader is not eligible for shared blurred backdrop remapping");
            return false;
        }
        const QString overrideMacro = QStringLiteral(
            "#undef surfaceBlurTexel\n"
            "#define surfaceBlurTexel(uv) "
            "texture(iChannel6, uBackdropRect.xy + clamp((uv), vec2(0.0), vec2(1.0)) * uBackdropRect.zw)\n");
        rawSource.insert(insertOffset, overrideMacro);
    }

    // Apply entry-point harness before include expansion so prologue includes resolve normally.
    if (stage == QShader::FragmentStage && !entryCandidates.isEmpty()) {
        rawSource = PhosphorShaders::assembleEntryPoint(rawSource, entryPrologue, entryCandidates);
    }

    QString expandError;
    QStringList includedPaths;
    QString expanded = PhosphorRendering::ShaderCompiler::expandSource(rawSource, currentDir, includePaths,
                                                                       &expandError, &includedPaths);
    for (const QString& inc : includedPaths) {
        const QString canon = canonicalOrAbsolute(inc);
        if (!canon.isEmpty()) {
            outWatchedPaths.append(canon);
        }
    }
    if (expanded.isEmpty()) {
        outError = expandError.isEmpty() ? QStringLiteral("Failed to expand shader includes") : expandError;
        return false;
    }

    if (!paramPreamble.isEmpty()) {
        expanded = PhosphorShaders::spliceAfterVersion(expanded, paramPreamble);
    }

    const PhosphorRendering::ShaderCompiler::Result compiled =
        PhosphorRendering::ShaderCompiler::compile(expanded.toUtf8(), stage);
    if (!compiled.success || !compiled.shader.isValid()) {
        outError = compiled.error.isEmpty() ? QStringLiteral("Shader compilation failed") : compiled.error;
        return false;
    }
    outShader = compiled.shader;
    return true;
}

} // namespace

struct AsyncShaderBaker::WatcherBridge
{
    AsyncShaderBaker* owner = nullptr;
    std::unique_ptr<QFileSystemWatcher> watcher;

    explicit WatcherBridge(AsyncShaderBaker* baker)
        : owner(baker)
    {
        if (QCoreApplication::instance()) {
            watcher = std::make_unique<QFileSystemWatcher>();
            QFileSystemWatcher* const raw = watcher.get();
            QObject::connect(raw, &QFileSystemWatcher::fileChanged, raw, [this](const QString& path) {
                if (!owner || !owner->hotReloadEnabled()) {
                    return;
                }
                // Editors often replace files via atomic rename. Re-arm the watch if the file still exists.
                if (watcher && QFileInfo::exists(path) && !watcher->files().contains(path)) {
                    watcher->addPath(path);
                }
                owner->notifyPathChanged(path);
            });
        }
    }

    ~WatcherBridge()
    {
        owner = nullptr;
        watcher.reset();
    }
};

AsyncShaderBaker::AsyncShaderBaker()
    : m_ownerThreadId(std::this_thread::get_id())
{
    if (QCoreApplication::instance()) {
        m_watcherBridge = std::make_unique<WatcherBridge>(this);
    }
    m_worker = std::thread(&AsyncShaderBaker::workerLoop, this);
}

AsyncShaderBaker::~AsyncShaderBaker()
{
    stop();
    m_watcherBridge.reset();
}

void AsyncShaderBaker::setProgramCallback(ProgramCallback callback)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_callback = std::move(callback);
}

void AsyncShaderBaker::setHotReloadEnabled(bool enabled)
{
    QStringList allWatched;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool wasEnabled = m_hotReloadEnabled;
        m_hotReloadEnabled = enabled;
        if (enabled && !wasEnabled && !m_stopping) {
            for (const auto& [id, entry] : m_programs) {
                allWatched.append(entry.watchedPaths);
            }
        }
    }
    if (!allWatched.isEmpty()) {
        allWatched.removeDuplicates();
        registerWatchedPaths(allWatched);
    }
}

bool AsyncShaderBaker::hotReloadEnabled() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hotReloadEnabled;
}

QString AsyncShaderBaker::computeSpecKey(const ShaderProgramSpec& spec)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const auto feed = [&hash](const QString& tag, const QString& value) {
        hash.addData(tag.toUtf8());
        hash.addData(QByteArrayView("\0", 1));
        hash.addData(value.toUtf8());
        hash.addData(QByteArrayView("\0", 1));
    };

    feed(QStringLiteral("pack"), spec.packId);
    feed(QStringLiteral("vpath"), canonicalOrAbsolute(spec.vertexShaderPath));
    feed(QStringLiteral("vsrc"), spec.vertexSource);
    feed(QStringLiteral("fpath"), canonicalOrAbsolute(spec.fragmentShaderPath));
    feed(QStringLiteral("fsrc"), spec.fragmentSource);
    feed(QStringLiteral("dir"), canonicalOrAbsolute(spec.currentFileDir));
    for (const QString& bp : spec.bufferShaderPaths) {
        feed(QStringLiteral("bpath"), canonicalOrAbsolute(bp));
    }
    for (const QString& bs : spec.bufferSources) {
        feed(QStringLiteral("bsrc"), bs);
    }
    for (const QString& inc : spec.includePaths) {
        feed(QStringLiteral("inc"), canonicalOrAbsolute(inc));
    }
    const QString effectivePreamble = spec.paramPreamble.isEmpty() && !spec.preambleParams.isEmpty()
        ? PhosphorShaders::buildParamPreamble(spec.preambleParams)
        : spec.paramPreamble;
    feed(QStringLiteral("preamble"), effectivePreamble);
    feed(QStringLiteral("prologue"), spec.entryPrologue);
    feed(QStringLiteral("sharedblur"), spec.remapSharedBlurredBackdrop ? QStringLiteral("1") : QStringLiteral("0"));
    for (const auto& c : spec.entryCandidates) {
        feed(QStringLiteral("cand"), c.functionName);
        feed(QStringLiteral("cmain"), c.generatedMain);
        for (const QString& req : c.alsoRequires) {
            feed(QStringLiteral("creq"), req);
        }
    }
    return QString::fromLatin1(hash.result().toHex());
}

bool AsyncShaderBaker::canRemapSharedBlurredBackdrop(const QString& glslSource)
{
    qsizetype insertOffset = -1;
    return findSharedBackdropRemapOffset(glslSource, insertOffset);
}

std::uint64_t AsyncShaderBaker::requestCompile(const ShaderProgramSpec& spec)
{
    const QString key = computeSpecKey(spec);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping) {
        return 0;
    }
    if (auto it = m_specKeyToId.find(key); it != m_specKeyToId.end()) {
        return it->second;
    }

    const std::uint64_t id = m_nextProgramId++;
    ProgramEntry entry;
    entry.programId = id;
    entry.generation = 1;
    entry.specKey = key;
    entry.spec = spec;
    entry.state = ShaderBakeState::Pending;

    m_specKeyToId.emplace(key, id);
    m_programs.emplace(id, std::move(entry));
    m_revision.fetch_add(1, std::memory_order_release);
    m_queue.emplace_back(id, std::uint64_t{1});
    m_cv.notify_one();
    return id;
}

std::optional<BakedShaderProgram> AsyncShaderBaker::lookup(std::uint64_t programId) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_programs.find(programId);
    if (it == m_programs.end()) {
        return std::nullopt;
    }
    const ProgramEntry& e = it->second;
    BakedShaderProgram out;
    out.programId = e.programId;
    out.generation = e.generation;
    out.state = e.state;
    out.vertexShader = e.vertexShader;
    out.fragmentShader = e.fragmentShader;
    out.bufferShaders = e.bufferShaders;
    out.error = e.error;
    out.watchedPaths = e.watchedPaths;
    return out;
}

std::size_t AsyncShaderBaker::notifyPathChanged(const QString& changedPath)
{
    const QString target = canonicalOrAbsolute(changedPath);
    if (target.isEmpty()) {
        return 0;
    }

    std::size_t affected = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            return 0;
        }
        for (auto& [id, entry] : m_programs) {
            bool matches = false;
            for (const QString& wp : entry.watchedPaths) {
                if (canonicalOrAbsolute(wp) == target) {
                    matches = true;
                    break;
                }
            }
            if (!matches) {
                if (canonicalOrAbsolute(entry.spec.vertexShaderPath) == target
                    || canonicalOrAbsolute(entry.spec.fragmentShaderPath) == target) {
                    matches = true;
                } else {
                    for (const QString& bp : entry.spec.bufferShaderPaths) {
                        if (canonicalOrAbsolute(bp) == target) {
                            matches = true;
                            break;
                        }
                    }
                }
            }
            if (!matches) {
                continue;
            }
            ++affected;
            ++entry.generation;
            entry.state = ShaderBakeState::Pending;
            entry.error.clear();
            m_revision.fetch_add(1, std::memory_order_release);
            m_queue.emplace_back(id, entry.generation);
        }
    }

    if (affected > 0) {
        PhosphorRendering::ShaderCompiler::clearCache();
        m_cv.notify_one();
    }
    return affected;
}

std::size_t AsyncShaderBaker::invalidatePack(const QString& packId)
{
    if (packId.isEmpty()) {
        return 0;
    }
    std::size_t affected = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            return 0;
        }
        for (auto& [id, entry] : m_programs) {
            if (entry.spec.packId != packId) {
                continue;
            }
            ++affected;
            ++entry.generation;
            entry.state = ShaderBakeState::Pending;
            entry.error.clear();
            m_revision.fetch_add(1, std::memory_order_release);
            m_queue.emplace_back(id, entry.generation);
        }
    }
    if (affected > 0) {
        PhosphorRendering::ShaderCompiler::clearCache();
        m_cv.notify_one();
    }
    return affected;
}

std::size_t AsyncShaderBaker::invalidateAll()
{
    std::size_t affected = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            return 0;
        }
        for (auto& [id, entry] : m_programs) {
            ++affected;
            ++entry.generation;
            entry.state = ShaderBakeState::Pending;
            entry.error.clear();
            m_revision.fetch_add(1, std::memory_order_release);
            m_queue.emplace_back(id, entry.generation);
        }
    }
    if (affected > 0) {
        PhosphorRendering::ShaderCompiler::clearCache();
        m_cv.notify_one();
    }
    return affected;
}

bool AsyncShaderBaker::waitForIdle(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_idleCv.wait_for(lock, timeout, [this]() {
        return (m_queue.empty() || m_stopping) && !m_workerBusy;
    });
}

void AsyncShaderBaker::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            return;
        }
        m_stopping = true;
        m_queue.clear();
    }
    m_cv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_idleCv.notify_all();
}

std::size_t AsyncShaderBaker::programCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_programs.size();
}

AsyncShaderBaker::BakeOutcome AsyncShaderBaker::executeBakeOnWorker(const ShaderProgramSpec& spec)
{
    if (std::this_thread::get_id() == m_ownerThreadId) {
        m_mainThreadBakeCount.fetch_add(1, std::memory_order_relaxed);
    } else {
        m_workerBakeCount.fetch_add(1, std::memory_order_relaxed);
    }

    BakeOutcome outcome;
    const QString effectivePreamble = spec.paramPreamble.isEmpty() && !spec.preambleParams.isEmpty()
        ? PhosphorShaders::buildParamPreamble(spec.preambleParams)
        : spec.paramPreamble;

    QString err;
    if (!bakeOneStage(spec.vertexShaderPath, spec.vertexSource, spec.currentFileDir, spec.includePaths,
                      effectivePreamble, QString{}, {}, /*remapSharedBlurredBackdrop=*/false, QShader::VertexStage,
                      outcome.vertexShader, outcome.watchedPaths, err)) {
        outcome.error = QStringLiteral("Vertex stage error: ") + err;
        return outcome;
    }

    if (!bakeOneStage(spec.fragmentShaderPath, spec.fragmentSource, spec.currentFileDir, spec.includePaths,
                      effectivePreamble, spec.entryPrologue, spec.entryCandidates, spec.remapSharedBlurredBackdrop,
                      QShader::FragmentStage, outcome.fragmentShader, outcome.watchedPaths, err)) {
        outcome.error = QStringLiteral("Fragment stage error: ") + err;
        return outcome;
    }

    const int bufPathCount = static_cast<int>(spec.bufferShaderPaths.size());
    const int bufSrcCount = static_cast<int>(spec.bufferSources.size());
    const int bufCount = std::max(bufPathCount, bufSrcCount);
    if (bufCount > PhosphorShaders::kMaxBufferPasses) {
        outcome.error = QStringLiteral("Buffer pass count %1 exceeds limit %2")
                            .arg(bufCount)
                            .arg(PhosphorShaders::kMaxBufferPasses);
        return outcome;
    }

    outcome.bufferShaders.reserve(bufCount);
    for (int i = 0; i < bufCount; ++i) {
        const QString bPath = i < bufPathCount ? spec.bufferShaderPaths[i] : QString{};
        const QString bSrc = i < bufSrcCount ? spec.bufferSources[i] : QString{};
        QShader bufShader;
        if (!bakeOneStage(bPath, bSrc, spec.currentFileDir, spec.includePaths, effectivePreamble, QString{}, {},
                          /*remapSharedBlurredBackdrop=*/false, QShader::FragmentStage, bufShader, outcome.watchedPaths,
                          err)) {
            outcome.error = QStringLiteral("Buffer stage %1 error: %2").arg(i).arg(err);
            outcome.bufferShaders.clear();
            return outcome;
        }
        outcome.bufferShaders.append(bufShader);
    }

    outcome.watchedPaths.removeDuplicates();
    outcome.success = true;
    return outcome;
}

void AsyncShaderBaker::registerWatchedPaths(const QStringList& paths)
{
    if (paths.isEmpty()) {
        return;
    }
    QStringList toAdd;
    QPointer<QFileSystemWatcher> watcherTarget;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_hotReloadEnabled || m_stopping || !m_watcherBridge || !m_watcherBridge->watcher) {
            return;
        }
        watcherTarget = m_watcherBridge->watcher.get();
        for (const QString& p : paths) {
            const QString canon = canonicalOrAbsolute(p);
            if (!canon.isEmpty() && QFileInfo::exists(canon) && m_watchedFiles.insert(canon).second) {
                toAdd.append(canon);
            }
        }
    }
    if (toAdd.isEmpty() || !watcherTarget) {
        return;
    }

    QMetaObject::invokeMethod(
        watcherTarget.data(),
        [watcherTarget, toAdd]() {
            if (!watcherTarget) {
                return;
            }
            for (const QString& p : toAdd) {
                if (!watcherTarget->files().contains(p)) {
                    watcherTarget->addPath(p);
                }
            }
        },
        Qt::QueuedConnection);
}

void AsyncShaderBaker::workerLoop()
{
    for (;;) {
        std::uint64_t programId = 0;
        std::uint64_t expectedGen = 0;
        ShaderProgramSpec spec;

        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() {
                return m_stopping || !m_queue.empty();
            });
            if (m_stopping) {
                return;
            }
            const auto job = m_queue.front();
            m_queue.pop_front();
            programId = job.first;
            expectedGen = job.second;
            const auto it = m_programs.find(programId);
            if (it == m_programs.end() || it->second.generation != expectedGen) {
                if (m_queue.empty()) {
                    m_idleCv.notify_all();
                }
                continue;
            }
            spec = it->second.spec;
            m_workerBusy = true;
        }

        const BakeOutcome outcome = executeBakeOnWorker(spec);

        ProgramCallback cb;
        ShaderBakeState finalState = ShaderBakeState::Failed;
        QStringList watched;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_workerBusy = false;
            if (const auto it = m_programs.find(programId);
                it != m_programs.end() && it->second.generation == expectedGen) {
                ProgramEntry& entry = it->second;
                if (outcome.success) {
                    entry.watchedPaths = outcome.watchedPaths;
                    entry.vertexShader = outcome.vertexShader;
                    entry.fragmentShader = outcome.fragmentShader;
                    entry.bufferShaders = outcome.bufferShaders;
                    entry.error.clear();
                    entry.state = ShaderBakeState::Ready;
                    finalState = ShaderBakeState::Ready;
                } else {
                    // Merge partial paths on failure so previously discovered includes stay watched.
                    entry.watchedPaths.append(outcome.watchedPaths);
                    entry.watchedPaths.removeDuplicates();
                    // Latch the failed state until hot-reload or an explicit re-bake clears it.
                    entry.vertexShader = QShader{};
                    entry.fragmentShader = QShader{};
                    entry.bufferShaders.clear();
                    entry.error = outcome.error;
                    entry.state = ShaderBakeState::Failed;
                    finalState = ShaderBakeState::Failed;
                }
                m_revision.fetch_add(1, std::memory_order_release);
                watched = entry.watchedPaths;
                cb = m_callback;
            }
            if (m_queue.empty()) {
                m_idleCv.notify_all();
            }
        }

        if (!watched.isEmpty()) {
            registerWatchedPaths(watched);
        }
        if (cb) {
            cb(programId, finalState);
        }
    }
}

} // namespace Phosphor
