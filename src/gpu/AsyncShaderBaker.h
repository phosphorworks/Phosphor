// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorShaders/ShaderEntryPoint.h>
#include <PhosphorShaders/ShaderParamPreamble.h>

#include <QFileSystemWatcher>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

// QRhi: Qt ships the rhi/ headers only in its private include directory, and no public API covers them.
#include <rhi/qshader.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace Phosphor {

/// Lifecycle state of an asynchronously baked custom shader program.
enum class ShaderBakeState : std::uint8_t {
    Pending = 0,
    Ready = 1,
    Failed = 2,
};

/// Input specification for one custom shader program (vertex + fragment + optional buffer passes).
struct ShaderProgramSpec
{
    QString packId; ///< Logical pack identifier for targeted invalidation
    QString vertexShaderPath; ///< Optional file path for the vertex stage
    QString vertexSource; ///< Optional inline GLSL vertex source (used when path is empty)
    QString fragmentShaderPath; ///< Optional file path for the fragment stage
    QString fragmentSource; ///< Optional inline GLSL fragment source (used when path is empty)
    QStringList bufferShaderPaths; ///< Optional multipass buffer fragment file paths (up to 8)
    QStringList bufferSources; ///< Optional inline multipass buffer fragment sources
    QString currentFileDir; ///< Base directory searched first for inline sources
    QStringList includePaths; ///< Additional #include search roots
    QString paramPreamble; ///< Optional pre-built #define p_<id> preamble
    QList<PhosphorShaders::PreambleParam> preambleParams; ///< Optional params built when paramPreamble is empty
    QString entryPrologue; ///< Optional entry-point harness prologue
    QList<PhosphorShaders::EntryCandidate> entryCandidates; ///< Optional entry-point candidates
    bool remapSharedBlurredBackdrop =
        false; ///< Remap surfaceBlurTexel() to shared output Dual-Kawase texture iChannel6
};

/// Snapshot of a compiled shader program returned by AsyncShaderBaker::lookup().
struct BakedShaderProgram
{
    std::uint64_t programId = 0;
    std::uint64_t generation = 0; ///< Incremented on every hot-reload or explicit re-bake
    ShaderBakeState state = ShaderBakeState::Pending;
    QShader vertexShader;
    QShader fragmentShader;
    QList<QShader> bufferShaders;
    QString error;
    QStringList watchedPaths; ///< Top-level shader files and all transitively included headers
};

/**
 * @brief Worker-thread GLSL-to-QShader baker with fail-closed error latching and hot-reload.
 *
 * Runs every QShaderBaker invocation on a dedicated worker thread, never the compositor main thread.
 * Reuses ShaderCompiler, its shared on-disk .qsb cache, ShaderEntryPoint, and ShaderParamPreamble.
 */
class AsyncShaderBaker
{
public:
    using ProgramCallback = std::function<void(std::uint64_t programId, ShaderBakeState state)>;

    AsyncShaderBaker();
    ~AsyncShaderBaker();

    AsyncShaderBaker(const AsyncShaderBaker&) = delete;
    AsyncShaderBaker& operator=(const AsyncShaderBaker&) = delete;
    AsyncShaderBaker(AsyncShaderBaker&&) = delete;
    AsyncShaderBaker& operator=(AsyncShaderBaker&&) = delete;

    /// Set an optional notification callback invoked on the worker thread when a program finishes baking.
    void setProgramCallback(ProgramCallback callback);

    /// Enable or disable filesystem watching on watched shader files and included headers.
    void setHotReloadEnabled(bool enabled);
    [[nodiscard]] bool hotReloadEnabled() const noexcept;

    /// Return true when @p glslSource can remap surfaceBlurTexel() to the shared blurred backdrop texture.
    [[nodiscard]] static bool canRemapSharedBlurredBackdrop(const QString& glslSource);

    /// Queue @p spec for asynchronous compilation on the worker thread and return its stable program ID.
    /// Deduplicates identical specs and never invokes QShaderBaker on the calling thread.
    [[nodiscard]] std::uint64_t requestCompile(const ShaderProgramSpec& spec);

    /// Non-blocking snapshot lookup for @p programId. Returns std::nullopt if unknown.
    [[nodiscard]] std::optional<BakedShaderProgram> lookup(std::uint64_t programId) const;

    /// Re-bake any program whose top-level file or transitive #include matches @p changedPath.
    /// Clears ShaderCompiler's in-memory cache and any fail-closed error latch on affected programs.
    std::size_t notifyPathChanged(const QString& changedPath);

    /// Re-bake every program tagged with @p packId and clear fail-closed error latches.
    std::size_t invalidatePack(const QString& packId);

    /// Re-bake every registered program and clear all fail-closed error latches.
    std::size_t invalidateAll();

    /// Wait until all queued compile jobs finish (for tests and graceful teardown, never hot paths).
    bool waitForIdle(std::chrono::milliseconds timeout = std::chrono::milliseconds(10000));

    /// Stop and join the background worker thread. Safe to call multiple times.
    void stop();

    /// Diagnostic counters for tests and status IPC.
    [[nodiscard]] std::uint64_t workerBakeCount() const noexcept
    {
        return m_workerBakeCount.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t mainThreadBakeCount() const noexcept
    {
        return m_mainThreadBakeCount.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t programCount() const;

    /// Counter that goes up each time the state or the generation of any program changes. A cache
    /// of lookup() results is valid while this value is the same.
    [[nodiscard]] std::uint64_t revision() const noexcept
    {
        return m_revision.load(std::memory_order_acquire);
    }

private:
    struct ProgramEntry
    {
        std::uint64_t programId = 0;
        std::uint64_t generation = 1;
        QString specKey;
        ShaderProgramSpec spec;
        ShaderBakeState state = ShaderBakeState::Pending;
        QShader vertexShader;
        QShader fragmentShader;
        QList<QShader> bufferShaders;
        QString error;
        QStringList watchedPaths;
    };

    struct BakeOutcome
    {
        bool success = false;
        QShader vertexShader;
        QShader fragmentShader;
        QList<QShader> bufferShaders;
        QString error;
        QStringList watchedPaths;
    };

    struct WatcherBridge;

    [[nodiscard]] static QString computeSpecKey(const ShaderProgramSpec& spec);
    [[nodiscard]] BakeOutcome executeBakeOnWorker(const ShaderProgramSpec& spec);
    void workerLoop();
    void registerWatchedPaths(const QStringList& paths);

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_idleCv;
    std::thread m_worker;
    std::thread::id m_ownerThreadId;
    bool m_stopping = false;
    bool m_workerBusy = false;
    bool m_hotReloadEnabled = true;

    std::uint64_t m_nextProgramId = 1;
    std::unordered_map<std::uint64_t, ProgramEntry> m_programs;
    std::unordered_map<QString, std::uint64_t> m_specKeyToId;
    std::deque<std::pair<std::uint64_t, std::uint64_t>> m_queue; // (programId, generation)
    ProgramCallback m_callback;

    std::atomic<std::uint64_t> m_workerBakeCount{0};
    std::atomic<std::uint64_t> m_mainThreadBakeCount{0};
    std::atomic<std::uint64_t> m_revision{1}; ///< Bumped under m_mutex, after the change that it reports

    std::unique_ptr<WatcherBridge> m_watcherBridge;
    std::unordered_set<QString> m_watchedFiles;
};

} // namespace Phosphor
