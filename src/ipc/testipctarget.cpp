// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/TestIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>

#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>

#include <PhosphorIpc/IpcProtocol.h>

#include <QCryptographicHash>
#include <QDir>
#include <QImage>
#include <QJsonObject>
#include <QVariantList>

#include <cmath>
#include <optional>
#include <utility>

namespace Phosphor {

TestIpcTarget::TestIpcTarget(Compositor* compositor, GpuDevice* device, Renderer* renderer,
                             std::function<std::uint32_t()> clockMsFn, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_device(device)
    , m_renderer(renderer)
    , m_clockMsFn(std::move(clockMsFn))
{
}

bool TestIpcTarget::parseDebugModeString(const QString& text, DebugRenderMode& outMode)
{
    DebugRenderMode mode = DebugRenderMode::None;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || trimmed == QLatin1String("none")) {
        outMode = DebugRenderMode::None;
        return true;
    }

    const QStringList tokens = trimmed.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& rawToken : tokens) {
        const QString tok = rawToken.trimmed();
        if (tok == QLatin1String("none")) {
            continue;
        }
        if (tok == QLatin1String("damage=rerender") || tok == QLatin1String("rerender")) {
            mode = mode | DebugRenderMode::DamageRerender;
        } else if (tok == QLatin1String("damage=highlight") || tok == QLatin1String("highlight")) {
            mode = mode | DebugRenderMode::DamageHighlight;
        } else if (tok == QLatin1String("highlight-transparent")) {
            mode = mode | DebugRenderMode::HighlightTransparent;
        } else {
            return false;
        }
    }
    outMode = mode;
    return true;
}

QString TestIpcTarget::formatDebugModeString(DebugRenderMode mode)
{
    if (mode == DebugRenderMode::None) {
        return QStringLiteral("none");
    }
    QStringList parts;
    if (hasDebugMode(mode, DebugRenderMode::DamageRerender)) {
        parts.append(QStringLiteral("damage=rerender"));
    }
    if (hasDebugMode(mode, DebugRenderMode::DamageHighlight)) {
        parts.append(QStringLiteral("damage=highlight"));
    }
    if (hasDebugMode(mode, DebugRenderMode::HighlightTransparent)) {
        parts.append(QStringLiteral("highlight-transparent"));
    }
    return parts.join(QLatin1Char(','));
}

OutputId TestIpcTarget::findOutput(const QString& output, QString* resolvedName) const
{
    OutputId targetId;
    m_compositor->outputs().forEach([&](OutputId id, const OutputHot& oh, const OutputCold& oc) {
        if (targetId.isValid() || !oh.enabled) {
            return;
        }
        const QString name = QString::fromStdString(oc.name);
        if (output.isEmpty() || name == output) {
            targetId = id;
            if (resolvedName) {
                *resolvedName = name;
            }
        }
    });
    return targetId;
}

QVariantMap TestIpcTarget::recordStart(const QString& output, const QString& path)
{
    if (!m_compositor || !m_renderer) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Compositor or renderer is not available"));
        return {};
    }
    if (!QDir::isAbsolutePath(path)) {
        failArgument(QLatin1StringView("path"), QStringLiteral("The recording path must be absolute: %1").arg(path));
        return {};
    }
    QString resolvedName;
    const OutputId targetId = findOutput(output, &resolvedName);
    if (!targetId.isValid()) {
        fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("Output not found: %1").arg(output));
        return {};
    }
    const Renderer::RecordingInfo info = m_renderer->startRecording(*m_compositor, targetId, path);
    if (!info.ok) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Cannot record %1: %2").arg(resolvedName, info.error));
        return {};
    }
    QVariantMap out;
    out.insert(QStringLiteral("ok"), true);
    out.insert(QStringLiteral("output"), resolvedName);
    out.insert(QStringLiteral("path"), path);
    out.insert(QStringLiteral("width"), info.width);
    out.insert(QStringLiteral("height"), info.height);
    out.insert(QStringLiteral("pixelFormat"), QStringLiteral("rgba"));
    out.insert(QStringLiteral("refreshMilliHz"), static_cast<qulonglong>(info.refreshMilliHz));
    out.insert(QStringLiteral("frameRate"), static_cast<double>(info.refreshMilliHz) / 1000.0);
    return out;
}

QVariantMap TestIpcTarget::recordStop(const QString& output)
{
    if (!m_compositor || !m_renderer) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Compositor or renderer is not available"));
        return {};
    }
    const std::optional<Renderer::StoppedRecording> stopped =
        m_renderer->stopRecording(*m_compositor, output.toStdString());
    if (!stopped) {
        fail(IpcErrorCode::NoRecording,
             output.isEmpty() ? QStringLiteral("No single recording to stop")
                              : QStringLiteral("No recording on output: %1").arg(output));
        return {};
    }
    const OutputRecorder::Stats& stats = stopped->stats;
    QVariantMap out;
    out.insert(QStringLiteral("ok"), stats.error.isEmpty());
    out.insert(QStringLiteral("output"), QString::fromStdString(stopped->output));
    out.insert(QStringLiteral("framesPresented"), static_cast<qulonglong>(stats.framesPresented));
    out.insert(QStringLiteral("framesWritten"), static_cast<qulonglong>(stats.framesWritten));
    out.insert(QStringLiteral("framesDropped"), static_cast<qulonglong>(stats.framesDropped));
    out.insert(QStringLiteral("bytesWritten"), static_cast<qulonglong>(stats.bytesWritten));
    out.insert(QStringLiteral("readbacks"), static_cast<qulonglong>(stats.readbacks));
    out.insert(QStringLiteral("readbackMsAverage"),
               stats.readbacks > 0
                   ? static_cast<double>(stats.readbackNsTotal) / 1e6 / static_cast<double>(stats.readbacks)
                   : 0.0);
    out.insert(QStringLiteral("error"), stats.error);
    if (!stats.error.isEmpty()) {
        // The totals stay useful: a recording that stopped early has frames.
        fail(PhosphorIpc::ErrorCode::WriteFailed, stats.error, QJsonObject::fromVariantMap(out));
    }
    return out;
}

QVariantMap TestIpcTarget::capture(const QString& output, const QString& pngPath)
{
    if (!m_compositor || !m_renderer) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Compositor or renderer is not available"));
        return {};
    }

    QString resolvedName;
    const OutputId targetId = findOutput(output, &resolvedName);
    if (!targetId.isValid()) {
        fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("Output not found: %1").arg(output));
        return {};
    }

    QImage captured;
    if (!m_renderer->captureOutput(*m_compositor, targetId, captured) || captured.isNull()) {
        sendErrorReply(QStringLiteral("Failed to read back output framebuffer"));
        return {};
    }

    if (!pngPath.isEmpty()) {
        if (!captured.save(pngPath, "PNG")) {
            fail(PhosphorIpc::ErrorCode::WriteFailed, QStringLiteral("Failed to write PNG to %1").arg(pngPath));
            return {};
        }
    }

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    for (int y = 0; y < captured.height(); ++y) {
        hasher.addData(QByteArrayView(reinterpret_cast<const char*>(captured.constScanLine(y)),
                                      static_cast<qsizetype>(captured.width()) * 4));
    }

    QVariantMap out;
    out.insert(QStringLiteral("ok"), true);
    out.insert(QStringLiteral("output"), resolvedName);
    out.insert(QStringLiteral("width"), captured.width());
    out.insert(QStringLiteral("height"), captured.height());
    out.insert(QStringLiteral("path"), pngPath);
    out.insert(QStringLiteral("sha256"), QString::fromLatin1(hasher.result().toHex()));
    return out;
}

QVariantMap TestIpcTarget::dump()
{
    const bool reduced = isReduced();
    if (!requireCompositor()) {
        return {};
    }

    QVariantList outputsList;
    m_compositor->outputs().forEach([&](OutputId id, const OutputHot& oh, const OutputCold& oc) {
        QVariantMap item;
        item.insert(QStringLiteral("id"), static_cast<qulonglong>(id.raw));
        item.insert(QStringLiteral("name"), QString::fromStdString(oc.name));
        item.insert(QStringLiteral("pixelWidth"), oh.pixelWidth);
        item.insert(QStringLiteral("pixelHeight"), oh.pixelHeight);
        item.insert(QStringLiteral("x"), oh.logicalGeometry.x);
        item.insert(QStringLiteral("y"), oh.logicalGeometry.y);
        item.insert(QStringLiteral("width"), oh.logicalGeometry.width);
        item.insert(QStringLiteral("height"), oh.logicalGeometry.height);
        item.insert(QStringLiteral("scale"), oh.fractionalScale);
        item.insert(QStringLiteral("refreshMilliHz"), oh.refreshMilliHz);
        item.insert(QStringLiteral("enabled"), oh.enabled);
        outputsList.append(item);
    });

    QVariantList viewsList;
    for (const ViewId vid : m_compositor->stackingOrder()) {
        const ViewHot* vh = m_compositor->views().hot(vid);
        const ViewCold* vc = m_compositor->views().cold(vid);
        if (!vh || !vc) {
            continue;
        }
        QVariantMap item;
        item.insert(QStringLiteral("id"), static_cast<qulonglong>(vid.raw));
        item.insert(QStringLiteral("surfaceId"), static_cast<qulonglong>(vh->surface.raw));
        item.insert(QStringLiteral("appId"), QString::fromStdString(vc->appId));
        if (!reduced) {
            addPrivateViewFields(item, *vc);
        }
        item.insert(QStringLiteral("mapped"), vh->mapped);
        item.insert(QStringLiteral("x"), vh->geometry.x);
        item.insert(QStringLiteral("y"), vh->geometry.y);
        item.insert(QStringLiteral("width"), vh->geometry.width);
        item.insert(QStringLiteral("height"), vh->geometry.height);
        viewsList.append(item);
    }

    QVariantList surfacesList;
    m_compositor->surfaces().forEach([&](SurfaceId sid, const SurfaceHot& sh, const SurfaceCold&) {
        QVariantMap item;
        item.insert(QStringLiteral("id"), static_cast<qulonglong>(sid.raw));
        item.insert(QStringLiteral("mapped"), sh.committed.mapped);
        item.insert(QStringLiteral("visible"), sh.committed.visible);
        item.insert(QStringLiteral("width"), sh.committed.surfaceWidth);
        item.insert(QStringLiteral("height"), sh.committed.surfaceHeight);
        item.insert(QStringLiteral("bufferTransform"), sh.committed.bufferTransform);
        item.insert(QStringLiteral("bufferScale"), sh.committed.bufferScale);
        item.insert(QStringLiteral("activeOutputsMask"), static_cast<qulonglong>(sh.committed.activeOutputsMask));
        surfacesList.append(item);
    });

    QVariantMap statsMap;
    if (m_renderer) {
        const RendererStats& s = m_renderer->stats();
        statsMap.insert(QStringLiteral("framesRendered"), static_cast<qulonglong>(s.framesRendered));
        statsMap.insert(QStringLiteral("outputsPresented"), static_cast<qulonglong>(s.outputsPresented));
        statsMap.insert(QStringLiteral("outputsSkippedNoDamage"), static_cast<qulonglong>(s.outputsSkippedNoDamage));
        statsMap.insert(QStringLiteral("drawsSubmitted"), static_cast<qulonglong>(s.drawsSubmitted));
        statsMap.insert(QStringLiteral("backgroundClearsSubmitted"),
                        static_cast<qulonglong>(s.backgroundClearsSubmitted));
        statsMap.insert(QStringLiteral("backgroundClearsCulled"), static_cast<qulonglong>(s.backgroundClearsCulled));
        statsMap.insert(QStringLiteral("shmUploads"), static_cast<qulonglong>(s.shmUploads));
    }
    if (const IBackend* const backend = m_compositor->backend()) {
        const IBackend::HostBufferWaits waits = backend->hostBufferWaits();
        statsMap.insert(QStringLiteral("hostBufferWaitsReleased"), static_cast<qulonglong>(waits.released));
        statsMap.insert(QStringLiteral("hostBufferWaitsTimedOut"), static_cast<qulonglong>(waits.timedOut));
    }

    QVariantMap gpuMemoryMap;
    if (m_renderer) {
        const GpuMemoryStats mem = m_renderer->gpuMemoryStats();
        const auto bucket = [](const GpuMemoryStats::Bucket& b) {
            return QVariantMap{
                {QStringLiteral("count"), b.count},
                {QStringLiteral("bytes"), static_cast<qulonglong>(b.bytes)},
            };
        };
        gpuMemoryMap.insert(QStringLiteral("renderTargetPool"), bucket(mem.renderTargetPool));
        gpuMemoryMap.insert(QStringLiteral("staticBlurCaches"), bucket(mem.staticBlurCaches));
        gpuMemoryMap.insert(QStringLiteral("snapshots"), bucket(mem.snapshots));
        gpuMemoryMap.insert(QStringLiteral("surfaceTextures"), bucket(mem.surfaceTextures));
        gpuMemoryMap.insert(QStringLiteral("headlessSwapchains"), bucket(mem.headlessSwapchains));
        gpuMemoryMap.insert(QStringLiteral("externalTextures"), bucket(mem.externalTextures));
        gpuMemoryMap.insert(QStringLiteral("multipassSlots"), mem.multipassSlots);
        gpuMemoryMap.insert(QStringLiteral("clientDmabufImports"), mem.clientDmabufImports);
        gpuMemoryMap.insert(QStringLiteral("deferredDestroyPending"), mem.deferredDestroyPending);
    }

    QVariantMap result;
    result.insert(QStringLiteral("gpuMemory"), gpuMemoryMap);
    result.insert(QStringLiteral("socket"), QString::fromStdString(m_compositor->display().socketName()));
    result.insert(QStringLiteral("debugMode"), formatDebugModeString(m_compositor->debugRenderMode()));
    result.insert(QStringLiteral("outputs"), outputsList);
    result.insert(QStringLiteral("views"), viewsList);
    result.insert(QStringLiteral("surfaces"), surfacesList);
    result.insert(QStringLiteral("stats"), statsMap);
    result.insert(QStringLiteral("vulkan"), m_device && m_device->isVulkan());
    result.insert(QStringLiteral("validation"), m_device && m_device->capabilities().validationEnabled);
    result.insert(QStringLiteral("validationRequested"), m_device && m_device->capabilities().validationRequested);
    result.insert(QStringLiteral("validationErrors"),
                  m_device ? static_cast<qulonglong>(m_device->validationErrorCount()) : 0ULL);
    return result;
}

QVariantMap TestIpcTarget::setDebugMode(const QString& mode)
{
    if (!requireCompositor()) {
        return {};
    }
    DebugRenderMode parsed = DebugRenderMode::None;
    if (!parseDebugModeString(mode, parsed)) {
        failArgument(QLatin1StringView("mode"), QStringLiteral("Unknown debug mode: %1").arg(mode));
        return {};
    }
    m_compositor->setDebugRenderMode(parsed);

    QVariantMap result;
    result.insert(QStringLiteral("ok"), true);
    result.insert(QStringLiteral("debugMode"), formatDebugModeString(parsed));
    return result;
}

QVariantMap TestIpcTarget::renderNow()
{
    if (!m_compositor || !m_renderer) {
        fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Compositor or renderer is not available"));
        return {};
    }
    m_compositor->display().dispatchPending(0);
    const std::uint32_t ts = m_clockMsFn ? m_clockMsFn() : 0;
    const std::uint32_t rendered = m_renderer->renderFrame(*m_compositor, ts, /*forceRenderAll=*/true);

    QVariantMap result;
    result.insert(QStringLiteral("ok"), true);
    result.insert(QStringLiteral("renderedOutputs"), static_cast<int>(rendered));
    return result;
}

namespace {

QString touchTargetName(TouchTargetKind kind)
{
    switch (kind) {
    case TouchTargetKind::None:
        return QStringLiteral("none");
    case TouchTargetKind::ClientSurface:
        return QStringLiteral("client");
    case TouchTargetKind::Overview:
    case TouchTargetKind::SsdButton:
    case TouchTargetKind::SsdTitleBar:
    case TouchTargetKind::SsdResize:
        break;
    }
    return QStringLiteral("compositor");
}

} // namespace

QVariantMap TestIpcTarget::setTouchConnected(bool connected)
{
    if (!requireCompositor()) {
        return {};
    }
    m_compositor->setVirtualTouchConnected(connected);
    m_compositor->display().flushClients();
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("touchDeviceCount"), static_cast<int>(m_compositor->touchDeviceCount())},
    };
}

QVariantMap TestIpcTarget::touchDown(int touchId, double x, double y, const QString& output, bool sendFrame)
{
    if (!requireCompositor()) {
        return {};
    }
    if (touchId < 0) {
        failArgument(QLatin1StringView("touchId"), QStringLiteral("Touch ID must be 0 or greater"));
        return {};
    }
    if (!std::isfinite(x)) {
        failArgument(QLatin1StringView("x"), QStringLiteral("Touch X coordinate must be finite"));
        return {};
    }
    if (!std::isfinite(y)) {
        failArgument(QLatin1StringView("y"), QStringLiteral("Touch Y coordinate must be finite"));
        return {};
    }
    OutputId targetId;
    double gx = x;
    double gy = y;
    if (!output.isEmpty()) {
        QString resolvedName;
        targetId = findOutput(output, &resolvedName);
        if (!targetId.isValid()) {
            fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("Output not found: %1").arg(output));
            return {};
        }
        if (const OutputHot* const oh = m_compositor->outputs().hot(targetId)) {
            gx = static_cast<double>(oh->logicalGeometry.x) + x;
            gy = static_cast<double>(oh->logicalGeometry.y) + y;
        }
    }
    // A client makes its wl_touch only after the seat announces a touch screen. A touch that connects the screen
    // itself would reach no client.
    if (!m_compositor->hasTouchCapability()) {
        fail(IpcErrorCode::NoTouchScreen,
             QStringLiteral("No touch screen is connected. Call test.setTouchConnected first"));
        return {};
    }
    if (m_compositor->touchTarget(touchId)) {
        failArgument(QLatin1StringView("touchId"), QStringLiteral("This touch point is down already"));
        return {};
    }
    const std::uint32_t ts =
        m_clockMsFn ? m_clockMsFn() : static_cast<std::uint32_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL);
    m_compositor->injectTouchDownGlobal(ts, touchId, gx, gy, targetId, Compositor::kDefaultVirtualTouchDeviceId);
    if (sendFrame) {
        m_compositor->injectTouchFrame();
    }
    m_compositor->display().flushClients();
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("touchId"), touchId},
        {QStringLiteral("target"), touchTargetName(m_compositor->touchTarget(touchId).value_or(TouchTargetKind::None))},
        {QStringLiteral("activeTouchPoints"), static_cast<int>(m_compositor->activeTouchPointCount())},
    };
}

QVariantMap TestIpcTarget::touchMotion(int touchId, double x, double y, const QString& output, bool sendFrame)
{
    if (!requireCompositor()) {
        return {};
    }
    if (touchId < 0) {
        failArgument(QLatin1StringView("touchId"), QStringLiteral("Touch ID must be 0 or greater"));
        return {};
    }
    if (!std::isfinite(x)) {
        failArgument(QLatin1StringView("x"), QStringLiteral("Touch X coordinate must be finite"));
        return {};
    }
    if (!std::isfinite(y)) {
        failArgument(QLatin1StringView("y"), QStringLiteral("Touch Y coordinate must be finite"));
        return {};
    }
    double gx = x;
    double gy = y;
    if (!output.isEmpty()) {
        QString resolvedName;
        const OutputId targetId = findOutput(output, &resolvedName);
        if (!targetId.isValid()) {
            fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("Output not found: %1").arg(output));
            return {};
        }
        if (const OutputHot* const oh = m_compositor->outputs().hot(targetId)) {
            gx = static_cast<double>(oh->logicalGeometry.x) + x;
            gy = static_cast<double>(oh->logicalGeometry.y) + y;
        }
    }
    const std::uint32_t ts =
        m_clockMsFn ? m_clockMsFn() : static_cast<std::uint32_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL);
    m_compositor->injectTouchMotionGlobal(ts, touchId, gx, gy);
    if (sendFrame) {
        m_compositor->injectTouchFrame();
    }
    m_compositor->display().flushClients();
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("touchId"), touchId},
        {QStringLiteral("activeTouchPoints"), static_cast<int>(m_compositor->activeTouchPointCount())},
    };
}

QVariantMap TestIpcTarget::touchUp(int touchId, bool sendFrame)
{
    if (!requireCompositor()) {
        return {};
    }
    if (touchId < 0) {
        failArgument(QLatin1StringView("touchId"), QStringLiteral("Touch ID must be 0 or greater"));
        return {};
    }
    const std::uint32_t ts =
        m_clockMsFn ? m_clockMsFn() : static_cast<std::uint32_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL);
    m_compositor->injectTouchUp(ts, touchId);
    if (sendFrame) {
        m_compositor->injectTouchFrame();
    }
    m_compositor->display().flushClients();
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("touchId"), touchId},
        {QStringLiteral("activeTouchPoints"), static_cast<int>(m_compositor->activeTouchPointCount())},
    };
}

QVariantMap TestIpcTarget::touchFrame()
{
    if (!requireCompositor()) {
        return {};
    }
    m_compositor->injectTouchFrame();
    m_compositor->display().flushClients();
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("activeTouchPoints"), static_cast<int>(m_compositor->activeTouchPointCount())},
    };
}

QVariantMap TestIpcTarget::touchCancel()
{
    if (!requireCompositor()) {
        return {};
    }
    m_compositor->injectTouchCancel();
    m_compositor->display().flushClients();
    return {
        {QStringLiteral("ok"), true},
        {QStringLiteral("activeTouchPoints"), static_cast<int>(m_compositor->activeTouchPointCount())},
    };
}

} // namespace Phosphor
