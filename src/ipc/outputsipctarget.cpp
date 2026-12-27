// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/OutputsIpcTarget.h>

#include <backend/IBackend.h>
#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

#include <cmath>
#include <optional>

namespace Phosphor {

namespace {

[[nodiscard]] QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] QString transformToString(std::int32_t transform)
{
    switch (transform) {
    case 0:
        return QStringLiteral("normal");
    case 1:
        return QStringLiteral("90");
    case 2:
        return QStringLiteral("180");
    case 3:
        return QStringLiteral("270");
    case 4:
        return QStringLiteral("flipped");
    case 5:
        return QStringLiteral("flipped-90");
    case 6:
        return QStringLiteral("flipped-180");
    case 7:
        return QStringLiteral("flipped-270");
    default:
        return QStringLiteral("normal");
    }
}

} // namespace

OutputsIpcTarget::OutputsIpcTarget(Compositor* compositor, PlacementController* placement,
                                   PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor, placement)
    , m_router(router)
    , m_fullscreen(
          this,
          [this]() {
              return fullscreenOutputs();
          },
          [this](const QVariantMap& before, const QVariantMap& now) {
              for (const OutputId id : m_compositor->outputs().ids()) {
                  if (const QString key = QString::number(id.raw); before.contains(key) != now.contains(key)) {
                      emitOutputChanged(id);
                  }
              }
          })
{
    if (m_compositor) {
        DisplayPolicyObserver obs;
        obs.userData = this;
        obs.onDisplayPolicyChanged = &OutputsIpcTarget::handleDisplayPolicyChanged;
        m_compositor->setDisplayPolicyObserver(obs);
        m_compositor->setStateObserver(StatePart::FullscreenOutputs,
                                       {this, [](void* userData) {
                                            static_cast<OutputsIpcTarget*>(userData)->m_fullscreen.check();
                                        }});
    }
    if (m_placement) {
        QObject::connect(m_placement, &PlacementController::outputAdded, this, [this](OutputId id) {
            const QVariantMap desc = describeOutput(id);
            if (desc.isEmpty()) {
                return;
            }
            Q_EMIT outputAdded(desc);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("outputs"), QStringLiteral("outputAdded"),
                                         QJsonArray{QJsonObject::fromVariantMap(desc)});
            }
        });
        QObject::connect(m_placement, &PlacementController::outputChanged, this, [this](OutputId id) {
            emitOutputChanged(id);
        });
        QObject::connect(m_placement, &PlacementController::outputRemoved, this,
                         [this](OutputId id, const QString& name) {
                             const QVariantMap output{{QStringLiteral("id"), QString::number(id.raw)},
                                                      {QStringLiteral("name"), name}};
                             Q_EMIT outputRemoved(output);
                             if (m_router) {
                                 m_router->broadcastEvent(QStringLiteral("outputs"), QStringLiteral("outputRemoved"),
                                                          QJsonArray{QJsonObject::fromVariantMap(output)});
                             }
                         });
    }
}

OutputsIpcTarget::~OutputsIpcTarget()
{
    if (m_compositor) {
        m_compositor->setDisplayPolicyObserver(DisplayPolicyObserver{});
        m_compositor->setStateObserver(StatePart::FullscreenOutputs, {});
    }
}

void OutputsIpcTarget::emitOutputChanged(OutputId id)
{
    const QVariantMap desc = describeOutput(id);
    if (desc.isEmpty()) {
        return;
    }
    Q_EMIT outputChanged(desc);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("outputs"), QStringLiteral("outputChanged"),
                                 QJsonArray{QJsonObject::fromVariantMap(desc)});
    }
}

void OutputsIpcTarget::broadcastAllOutputsChanged()
{
    if (!m_compositor) {
        return;
    }
    for (const OutputId oid : m_compositor->outputs().ids()) {
        emitOutputChanged(oid);
    }
}

QVariantMap OutputsIpcTarget::fullscreenOutputs() const
{
    QVariantMap out;
    if (!m_compositor) {
        return out;
    }
    for (const OutputId id : m_compositor->outputs().ids()) {
        if (m_compositor->showedFullscreenView(id)) {
            out.insert(QString::number(id.raw), true);
        }
    }
    return out;
}

void OutputsIpcTarget::handleDisplayPolicyChanged(void* userData)
{
    if (auto* self = static_cast<OutputsIpcTarget*>(userData)) {
        self->broadcastAllOutputsChanged();
    }
}

QVariantMap OutputsIpcTarget::describeOutput(OutputId id) const
{
    if (!m_compositor || !id.isValid()) {
        return {};
    }
    const OutputHot* const oh = m_compositor->outputs().hot(id);
    const OutputCold* const oc = m_compositor->outputs().cold(id);
    if (!oh || !oc) {
        return {};
    }
    const bool vrrCapable = m_compositor->backend() && m_compositor->backend()->supportsVrr(id);
    const bool adaptiveSync = m_compositor->resolveOutputAdaptiveSync(id);
    const bool asyncPageFlip = m_compositor->backend() && m_compositor->backend()->supportsAsyncPageFlip();
    QVariantList modesList;
    modesList.reserve(static_cast<qsizetype>(oc->modes.size()));
    for (const OutputModeInfo& m : oc->modes) {
        modesList.append(QVariantMap{
            {QStringLiteral("width"), m.width},
            {QStringLiteral("height"), m.height},
            {QStringLiteral("refreshMilliHz"), m.refreshMilliHz},
            {QStringLiteral("preferred"), m.preferred},
        });
    }
    QString mirrorSourceName;
    if (oh->mirrorOf.isValid()) {
        if (const OutputCold* const mc = m_compositor->outputs().cold(oh->mirrorOf)) {
            mirrorSourceName = toQString(mc->name);
        }
    }
    const QString vrrOverrideStr =
        oh->vrrOverride.has_value() ? QString::fromLatin1(vrrModeName(*oh->vrrOverride)) : QStringLiteral("inherit");
    const QString directScanoutOverrideStr = oh->directScanoutOverride.has_value()
        ? (*oh->directScanoutOverride ? QStringLiteral("on") : QStringLiteral("off"))
        : QStringLiteral("inherit");
    const QString vfrOverrideStr = oh->vfrIdleOverride.has_value()
        ? (*oh->vfrIdleOverride ? QStringLiteral("on") : QStringLiteral("off"))
        : QStringLiteral("inherit");
    return QVariantMap{
        {QStringLiteral("id"), QString::number(id.raw)},
        {QStringLiteral("name"), toQString(oc->name)},
        {QStringLiteral("description"), toQString(oc->description)},
        {QStringLiteral("make"), toQString(oc->make)},
        {QStringLiteral("model"), toQString(oc->model)},
        {QStringLiteral("serial"), toQString(oc->serial)},
        {QStringLiteral("x"), oh->logicalGeometry.x},
        {QStringLiteral("y"), oh->logicalGeometry.y},
        {QStringLiteral("width"), oh->logicalGeometry.width},
        {QStringLiteral("height"), oh->logicalGeometry.height},
        {QStringLiteral("pixelWidth"), oh->pixelWidth},
        {QStringLiteral("pixelHeight"), oh->pixelHeight},
        {QStringLiteral("refreshMilliHz"), oh->refreshMilliHz},
        {QStringLiteral("modes"), modesList},
        {QStringLiteral("scale"), oh->fractionalScale},
        {QStringLiteral("wlScale"), oh->wlScale},
        {QStringLiteral("transform"), transformToString(oh->transform)},
        {QStringLiteral("enabled"), oh->enabled},
        {QStringLiteral("fullscreen"), m_compositor->showedFullscreenView(id)},
        {QStringLiteral("primary"), oh->primary},
        {QStringLiteral("mirrorOf"), mirrorSourceName},
        {QStringLiteral("vrrCapable"), vrrCapable},
        {QStringLiteral("adaptiveSync"), adaptiveSync},
        {QStringLiteral("vrrMode"), QString::fromLatin1(vrrModeName(m_compositor->vrrMode()))},
        {QStringLiteral("vrrOverride"), vrrOverrideStr},
        {QStringLiteral("directScanoutOverride"), directScanoutOverrideStr},
        {QStringLiteral("vfrOverride"), vfrOverrideStr},
        {QStringLiteral("allowTearing"), m_compositor->allowTearing()},
        {QStringLiteral("asyncPageFlip"), asyncPageFlip},
        {QStringLiteral("hdrCapable"), oh->hdrCapable},
        {QStringLiteral("hdrEnabled"), oh->hdrEnabled},
        {QStringLiteral("hdrMinLuminanceNits"), static_cast<double>(oh->hdrMinLuminanceNits)},
        {QStringLiteral("hdrMaxLuminanceNits"), static_cast<double>(oh->hdrMaxLuminanceNits)},
        {QStringLiteral("sdrBrightnessNits"), static_cast<double>(oh->sdrBrightnessNits)},
        {QStringLiteral("nightLight"), oh->nightLightEnabled},
        {QStringLiteral("usableArea"),
         QVariantMap{
             {QStringLiteral("x"), oh->usableArea.x},
             {QStringLiteral("y"), oh->usableArea.y},
             {QStringLiteral("width"), oh->usableArea.width},
             {QStringLiteral("height"), oh->usableArea.height},
         }},
        {QStringLiteral("exclusiveInsets"),
         QVariantMap{
             {QStringLiteral("top"), oh->exclusiveInsets.top},
             {QStringLiteral("bottom"), oh->exclusiveInsets.bottom},
             {QStringLiteral("left"), oh->exclusiveInsets.left},
             {QStringLiteral("right"), oh->exclusiveInsets.right},
         }},
    };
}

bool OutputsIpcTarget::parseTransform(const QString& transform, std::int32_t& outTransform)
{
    const QString lowered = transform.trimmed().toLower();
    if (lowered == QLatin1String("normal")) {
        outTransform = 0;
        return true;
    }
    if (lowered == QLatin1String("90")) {
        outTransform = 1;
        return true;
    }
    if (lowered == QLatin1String("180")) {
        outTransform = 2;
        return true;
    }
    if (lowered == QLatin1String("270")) {
        outTransform = 3;
        return true;
    }
    if (lowered == QLatin1String("flipped")) {
        outTransform = 4;
        return true;
    }
    if (lowered == QLatin1String("flipped-90")) {
        outTransform = 5;
        return true;
    }
    if (lowered == QLatin1String("flipped-180")) {
        outTransform = 6;
        return true;
    }
    if (lowered == QLatin1String("flipped-270")) {
        outTransform = 7;
        return true;
    }
    return false;
}

QVariantList OutputsIpcTarget::list()
{
    QVariantList result;
    if (!m_compositor) {
        return result;
    }
    for (const OutputId oid : m_compositor->outputs().ids()) {
        result.push_back(describeOutput(oid));
    }
    return result;
}

bool OutputsIpcTarget::keepChoice(OutputId id)
{
    // While another virtual terminal is active, the output waits for its whole configuration. One choice is no reason
    // to drop the rest of it.
    if (const IBackend* const backend = m_compositor->backend(); !backend || backend->canConfigureOutputs()) {
        m_compositor->forgetDueOutputConfiguration(id);
    }
    return true;
}

bool OutputsIpcTarget::requireConfigurableOutputs()
{
    const IBackend* const backend = m_compositor->backend();
    return !backend || backend->canConfigureOutputs()
        || fail(PhosphorIpc::ErrorCode::Unavailable,
                QStringLiteral("Another virtual terminal is active, so the outputs cannot change now"));
}

bool OutputsIpcTarget::setMode(const QString& output, int width, int height, int refreshMilliHz)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    const bool badWidth = width <= 0 || width > 16384;
    if (badWidth || height <= 0 || height > 16384 || refreshMilliHz <= 0) {
        const bool badHeight = height <= 0 || height > 16384;
        return failArgument(
            QLatin1StringView(badWidth ? "width" : (badHeight ? "height" : "refreshMilliHz")),
            QStringLiteral("Mode width and height must be in 1..16384 and refreshMilliHz must be positive"));
    }
    const auto cannotUse = [this, &output]() {
        return fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("Output %1 cannot use this mode").arg(output));
    };
    IBackend* const backend = m_compositor->backend();
    if (backend) {
        // The compositor keeps the refresh rate that the output has, not the one of the request.
        const std::optional<OutputModeInfo> mode = backend->findOutputMode(oid, width, height, refreshMilliHz);
        if (!mode || !isNearRefresh(mode->refreshMilliHz, refreshMilliHz)) {
            return cannotUse();
        }
        refreshMilliHz = mode->refreshMilliHz;
    }
    const OutputHot& hot = *m_compositor->outputs().hot(oid);
    if (hot.pixelWidth == width && hot.pixelHeight == height && hot.refreshMilliHz == refreshMilliHz) {
        return keepChoice(oid);
    }
    if (!hot.enabled) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Output %1 is off, so its mode cannot change").arg(output));
    }
    if (!requireConfigurableOutputs()) {
        return false;
    }
    OutputConfigProposal proposal;
    proposal.output = oid;
    proposal.hasMode = true;
    proposal.width = width;
    proposal.height = height;
    proposal.refreshMilliHz = refreshMilliHz;
    if ((backend && !backend->applyOutputConfiguration({proposal}, /*commit=*/true))
        || !m_compositor->setOutputMode(oid, width, height, refreshMilliHz)) {
        return cannotUse();
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setScale(const QString& output, double scale)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (!std::isfinite(scale) || scale < 0.1 || scale > 16.0) {
        failArgument(QLatin1StringView("scale"),
                     QStringLiteral("Output scale must be finite and between 0.1 and 16.0"));
        return false;
    }
    if (!m_compositor->setOutputScale(oid, scale)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot change the scale of output %1").arg(output));
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setTransform(const QString& output, const QString& transform)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    std::int32_t parsed = 0;
    if (!parseTransform(transform, parsed)) {
        failArgument(QLatin1StringView("transform"),
                     QStringLiteral("Invalid output transform: %1. Use normal, 90, 180, 270, flipped, flipped-90, "
                                    "flipped-180 or flipped-270")
                         .arg(transform));
        return false;
    }
    if (!m_compositor->setOutputTransform(oid, parsed)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot change the transform of output %1").arg(output));
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setPosition(const QString& output, int x, int y)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (!m_compositor->setOutputPosition(oid, x, y)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot change the position of output %1").arg(output));
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setEnabled(const QString& output, bool enabled)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    // The hardware goes first. An output that is off only here still shows its last frame.
    if (IBackend* const backend = m_compositor->backend();
        backend && m_compositor->outputs().hot(oid)->enabled != enabled) {
        if (!requireConfigurableOutputs()) {
            return false;
        }
        OutputConfigProposal proposal;
        proposal.output = oid;
        proposal.enabled = enabled;
        if (!backend->applyOutputConfiguration({proposal}, /*commit=*/true)) {
            fail(PhosphorIpc::ErrorCode::NotSupported,
                 QStringLiteral("Failed to turn output %1 on or off").arg(output));
            return false;
        }
    }
    if (!m_compositor->setOutputEnabled(oid, enabled)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot change the enabled state of output %1").arg(output));
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setVrrMode(const QString& mode)
{
    if (!requireCompositor()) {
        return false;
    }
    const QByteArray utf8 = mode.toUtf8();
    VrrMode parsed = VrrMode::Off;
    if (!parseVrrMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), parsed)) {
        failArgument(QLatin1StringView("mode"),
                     QStringLiteral("VRR mode must be off, fullscreen, on, or on-demand: %1").arg(mode));
        return false;
    }
    m_compositor->setVrrMode(parsed);
    return true;
}

bool OutputsIpcTarget::setAllowTearing(bool allow)
{
    if (!requireCompositor()) {
        return false;
    }
    m_compositor->setAllowTearing(allow);
    return true;
}

bool OutputsIpcTarget::setHdr(const QString& output, bool enabled)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(oid);
    if (enabled && (!oh || !oh->hdrCapable)) {
        fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("Output %1 is not HDR capable").arg(output));
        return false;
    }
    const bool prevHdrEnabled = oh ? oh->hdrEnabled : false;
    if (!m_compositor->setOutputHdr(oid, enabled)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Failed to update HDR state on output %1").arg(output));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->hdrEnabled != prevHdrEnabled) {
            emitOutputChanged(oid);
        }
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setSdrBrightness(const QString& output, double nits)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (!std::isfinite(nits) || nits < static_cast<double>(kMinSdrBrightnessNits)
        || nits > static_cast<double>(kMaxSdrBrightnessNits)) {
        failArgument(QLatin1StringView("nits"),
                     QStringLiteral("SDR brightness must be finite and between 80 and 600 nits"));
        return false;
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const float prevNits = before ? before->sdrBrightnessNits : kDefaultSdrBrightnessNits;
    if (!m_compositor->setOutputSdrBrightness(oid, static_cast<float>(nits))) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Failed to update SDR brightness on output %1").arg(output));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && std::abs(after->sdrBrightnessNits - prevNits) >= 1e-3f) {
            emitOutputChanged(oid);
        }
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setPrimary(const QString& output)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (!m_compositor->setOutputPrimary(oid)) {
        fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("Failed to mark output %1 as primary").arg(output));
        return false;
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setMirror(const QString& output, const QString& sourceName)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    OutputId srcId;
    if (!sourceName.trimmed().isEmpty()) {
        srcId = resolveOutput(sourceName.trimmed());
        if (!srcId.isValid()) {
            fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("Unknown mirror source output: %1").arg(sourceName));
            return false;
        }
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const OutputId prevMirror = before ? before->mirrorOf : OutputId{};
    if (!m_compositor->setOutputMirror(oid, srcId)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Cannot mirror output %1 to %2").arg(output, sourceName));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->mirrorOf != prevMirror) {
            emitOutputChanged(oid);
        }
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setVrr(const QString& output, const QString& mode)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    const QString trimmed = mode.trimmed().toLower();
    std::optional<VrrMode> parsed;
    if (!trimmed.isEmpty() && trimmed != QLatin1String("inherit") && trimmed != QLatin1String("default")) {
        const QByteArray utf8 = trimmed.toUtf8();
        VrrMode v = VrrMode::Off;
        if (!parseVrrMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), v)) {
            failArgument(
                QLatin1StringView("mode"),
                QStringLiteral("Per-output VRR mode must be inherit, off, fullscreen, on, or on-demand: %1").arg(mode));
            return false;
        }
        parsed = v;
    }
    if (!m_compositor->setOutputVrrMode(oid, parsed)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Failed to update per-output VRR mode for %1").arg(output));
        return false;
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setDirectScanout(const QString& output, const QString& mode)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    const QString trimmed = mode.trimmed().toLower();
    std::optional<bool> parsed;
    if (trimmed == QLatin1String("on") || trimmed == QLatin1String("true") || trimmed == QLatin1String("enabled")) {
        parsed = true;
    } else if (trimmed == QLatin1String("off") || trimmed == QLatin1String("false")
               || trimmed == QLatin1String("disabled")) {
        parsed = false;
    } else if (!trimmed.isEmpty() && trimmed != QLatin1String("inherit") && trimmed != QLatin1String("default")) {
        failArgument(QLatin1StringView("mode"),
                     QStringLiteral("Per-output direct scanout must be inherit, on, or off: %1").arg(mode));
        return false;
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const std::optional<bool> prevDs = before ? before->directScanoutOverride : std::nullopt;
    if (!m_compositor->setOutputDirectScanout(oid, parsed)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Failed to update per-output direct scanout for %1").arg(output));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->directScanoutOverride != prevDs) {
            emitOutputChanged(oid);
        }
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setVfr(const QString& output, const QString& mode)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    const QString trimmed = mode.trimmed().toLower();
    std::optional<bool> parsed;
    if (trimmed == QLatin1String("on") || trimmed == QLatin1String("true") || trimmed == QLatin1String("enabled")) {
        parsed = true;
    } else if (trimmed == QLatin1String("off") || trimmed == QLatin1String("false")
               || trimmed == QLatin1String("disabled")) {
        parsed = false;
    } else if (!trimmed.isEmpty() && trimmed != QLatin1String("inherit") && trimmed != QLatin1String("default")) {
        failArgument(QLatin1StringView("mode"),
                     QStringLiteral("Per-output VFR must be inherit, on, or off: %1").arg(mode));
        return false;
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const std::optional<bool> prevVfr = before ? before->vfrIdleOverride : std::nullopt;
    if (!m_compositor->setOutputVfrOverride(oid, parsed)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Failed to update per-output VFR for %1").arg(output));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->vfrIdleOverride != prevVfr) {
            emitOutputChanged(oid);
        }
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::setColorManagement(const QString& output, double hdrMinLuminance, double hdrMaxLuminance,
                                          bool nightLight)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (!std::isfinite(hdrMinLuminance) || !std::isfinite(hdrMaxLuminance) || hdrMinLuminance < 0.0
        || hdrMinLuminance > 100.0 || hdrMaxLuminance < 0.0 || hdrMaxLuminance > 10000.0
        || (hdrMaxLuminance > 0.0 && hdrMinLuminance > hdrMaxLuminance)) {
        failArgument(
            QLatin1StringView(std::isfinite(hdrMinLuminance) && hdrMinLuminance >= 0.0 && hdrMinLuminance <= 100.0
                                  ? "hdrMaxLuminance"
                                  : "hdrMinLuminance"),
            QStringLiteral("HDR luminance range must be finite, within bounds, and min <= max"));
        return false;
    }
    const OutputHot* const beforeHot = m_compositor->outputs().hot(oid);
    const float prevMin = beforeHot ? beforeHot->hdrMinLuminanceNits : 0.0f;
    const float prevMax = beforeHot ? beforeHot->hdrMaxLuminanceNits : 0.0f;
    const bool prevNl = beforeHot ? beforeHot->nightLightEnabled : true;

    if (!m_compositor->setOutputColorManagement(oid, static_cast<float>(hdrMinLuminance),
                                                static_cast<float>(hdrMaxLuminance), nightLight)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Failed to update color management on output %1").arg(output));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const afterHot = m_compositor->outputs().hot(oid);
        if (afterHot
            && (std::abs(afterHot->hdrMinLuminanceNits - prevMin) >= 1e-4f
                || std::abs(afterHot->hdrMaxLuminanceNits - prevMax) >= 1e-4f
                || afterHot->nightLightEnabled != prevNl)) {
            emitOutputChanged(oid);
        }
    }
    return keepChoice(oid);
}

bool OutputsIpcTarget::addCustomMode(const QString& output, int width, int height, int refreshMilliHz)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (width < 320 || height < 200 || width > 16384 || height > 16384 || refreshMilliHz < 1000
        || refreshMilliHz > 1000000) {
        failArgument(QLatin1StringView(width < 320 || width > 16384         ? "width"
                                           : height < 200 || height > 16384 ? "height"
                                                                            : "refreshMilliHz"),
                     QStringLiteral("Custom mode must be 320..16384 x 200..16384 at 1..1000 Hz"));
        return false;
    }
    const OutputCold* const beforeCold = m_compositor->outputs().cold(oid);
    const std::size_t prevModeCount = beforeCold ? beforeCold->modes.size() : 0;
    if (!m_compositor->addCustomOutputMode(oid, width, height, refreshMilliHz)) {
        fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("Output %1 cannot use this mode").arg(output));
        return false;
    }
    if (!m_placement) {
        const OutputCold* const afterCold = m_compositor->outputs().cold(oid);
        if (afterCold && afterCold->modes.size() != prevModeCount) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

} // namespace Phosphor
