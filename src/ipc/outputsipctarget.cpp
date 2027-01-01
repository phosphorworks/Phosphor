// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/OutputsIpcTarget.h>

#include <backend/IBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <ipc/ConfigIpcTarget.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <utility>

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

/// The VRR mode of one output, or an inner value of nothing for the mode of all outputs. An unknown name gives nothing.
[[nodiscard]] std::optional<std::optional<VrrMode>> parseVrrOverride(const QString& text)
{
    const QString trimmed = text.trimmed().toLower();
    if (trimmed.isEmpty() || trimmed == QLatin1String("inherit") || trimmed == QLatin1String("default")) {
        return std::optional<VrrMode>{};
    }
    const QByteArray utf8 = trimmed.toUtf8();
    VrrMode mode = VrrMode::Off;
    if (!parseVrrMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), mode)) {
        return std::nullopt;
    }
    return std::optional(mode);
}

/// One hour. A longer wait would hide that nobody confirmed the change.
constexpr int MaxRevertSeconds = 3600;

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
        obs.onOutputPowerChanged = [](void* userData, OutputId id) {
            static_cast<OutputsIpcTarget*>(userData)->emitOutputChanged(id);
        };
        obs.onOutputChangesReverted = [](void* userData, std::span<const OutputId> outputs) {
            auto* const self = static_cast<OutputsIpcTarget*>(userData);
            self->m_unconfirmedProfile.reset();
            QStringList names;
            for (const OutputId id : outputs) {
                names.append(toQString(self->m_compositor->outputs().cold(id)->name));
            }
            const QVariantMap state{{QStringLiteral("outputs"), names}};
            Q_EMIT self->configurationReverted(state);
            if (self->m_router) {
                self->m_router->broadcastEvent(QStringLiteral("outputs"), QStringLiteral("configurationReverted"),
                                               QJsonArray{QJsonObject::fromVariantMap(state)});
            }
            const bool isConfigDue = std::exchange(self->m_isConfigDue, false);
            if ((std::exchange(self->m_isReturnDue, false) || isConfigDue) && self->m_config) {
                if (isConfigDue) {
                    self->m_config->config()->applyValuesForAllOutputs(*self->m_compositor);
                }
                self->m_config->config()->applyOutputs(*self->m_compositor);
            }
        };
        m_compositor->setDisplayPolicyObserver(obs);
        m_compositor->setStateObserver(StatePart::FullscreenOutputs,
                                       {this, [](void* userData) {
                                            static_cast<OutputsIpcTarget*>(userData)->m_fullscreen.check();
                                        }});
        // It also ends after the caller is gone, because phosphorctl closes its connection after each call.
        m_revertTimer.setSingleShot(true);
        QObject::connect(&m_revertTimer, &QTimer::timeout, this, [this]() {
            m_compositor->revertOutputChanges();
        });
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
    setConfig(nullptr);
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
            {QStringLiteral("custom"), m.isCustom},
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
        {QStringLiteral("powered"), oh->enabled && oh->powerOn},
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

bool OutputsIpcTarget::requireAnotherOutput(OutputId id)
{
    // Without a picture, the user cannot see what to type to get one again.
    return std::ranges::any_of(m_compositor->outputs().ids(),
                               [&](OutputId other) {
                                   return other != id && m_compositor->outputs().hot(other)->enabled;
                               })
        || fail(PhosphorIpc::ErrorCode::NotSupported,
                QStringLiteral("At least one output must stay on. outputs.setPower makes the last one dark"));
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
        if (!requireConfigurableOutputs() || (!enabled && !requireAnotherOutput(oid))) {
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

bool OutputsIpcTarget::setMirror(const QString& output, const QString& sourceOutput)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    OutputId srcId;
    if (!sourceOutput.trimmed().isEmpty()) {
        srcId = resolveOutput(sourceOutput.trimmed());
        if (!srcId.isValid()) {
            fail(PhosphorIpc::ErrorCode::NoOutput,
                 QStringLiteral("Unknown mirror source output: %1").arg(sourceOutput));
            return false;
        }
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const OutputId prevMirror = before ? before->mirrorOf : OutputId{};
    if (!m_compositor->setOutputMirror(oid, srcId)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Cannot mirror output %1 to %2").arg(output, sourceOutput));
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
    const std::optional<std::optional<VrrMode>> parsed = parseVrrOverride(mode);
    if (!parsed) {
        return failArgument(
            QLatin1StringView("mode"),
            QStringLiteral("Per-output VRR mode must be inherit, off, fullscreen, on, or on-demand: %1").arg(mode));
    }
    if (!m_compositor->setOutputVrrMode(oid, *parsed)) {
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

bool OutputsIpcTarget::requireCustomModeRange(int width, int height, int refreshMilliHz)
{
    const bool badWidth = width < 320 || width > 16384;
    const bool badHeight = height < 200 || height > 16384;
    if (!badWidth && !badHeight && refreshMilliHz >= 1000 && refreshMilliHz <= 1000000) {
        return true;
    }
    return failArgument(QLatin1StringView(badWidth ? "width" : (badHeight ? "height" : "refreshMilliHz")),
                        QStringLiteral("Custom mode must be 320..16384 x 200..16384 at 1..1000 Hz"));
}

bool OutputsIpcTarget::addCustomMode(const QString& output, int width, int height, int refreshMilliHz)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid() || !requireCustomModeRange(width, height, refreshMilliHz)) {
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

bool OutputsIpcTarget::removeCustomMode(const QString& output, int width, int height, int refreshMilliHz)
{
    const OutputId oid = requireOutput(output);
    if (!oid.isValid() || !requireCustomModeRange(width, height, refreshMilliHz)) {
        return false;
    }
    const auto removed = m_compositor->removeCustomOutputMode(oid, width, height, refreshMilliHz);
    if (removed) {
        if (!m_placement) {
            emitOutputChanged(oid);
        }
        return true;
    }
    switch (removed.error()) {
    case CustomModeProblem::NoSuchMode:
        return fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("Output %1 has no such mode").arg(output));
    case CustomModeProblem::ModeOfMonitor:
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("The monitor of output %1 reports this mode, so it stays").arg(output));
    case CustomModeProblem::InUse:
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Output %1 uses this mode, or can go back to it").arg(output));
    }
    return false;
}

bool OutputsIpcTarget::setPower(bool on, const QString& output, bool wake)
{
    const std::optional<OutputId> wanted = requireOutputOrNone(output);
    if (!wanted) {
        return false;
    }
    std::vector<OutputId> outputs;
    for (const OutputId id : m_compositor->outputs().ids()) {
        if (m_compositor->outputs().hot(id)->enabled && (!wanted->isValid() || id == *wanted)) {
            outputs.push_back(id);
        }
    }
    if (outputs.empty()) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    wanted->isValid() ? QStringLiteral("Output %1 is off. outputs.setEnabled turns it on").arg(output)
                                      : QStringLiteral("No output is on"));
    }
    QStringList refused;
    for (const OutputId id : outputs) {
        if (!(on ? m_compositor->setOutputPowerMode(id, true) : m_compositor->turnOutputOff(id, wake))) {
            refused.append(toQString(m_compositor->outputs().cold(id)->name));
        }
    }
    return refused.isEmpty()
        || fail(PhosphorIpc::ErrorCode::NotSupported,
                QStringLiteral("The hardware refused the change of %1").arg(refused.join(QLatin1String(", "))));
}

QVariantList OutputsIpcTarget::layers(const QString& output)
{
    const std::optional<OutputId> wanted = requireOutputOrNone(output);
    if (!wanted) {
        return {};
    }
    static constexpr std::array Layers{"background", "bottom", "top", "overlay"};
    static constexpr std::array Keyboards{"none", "exclusive", "on-demand"};
    QVariantList result;
    for (const LayerSurfaceId id : m_compositor->layerSurfaces().ids()) {
        const LayerSurfaceHot& hot = *m_compositor->layerSurfaces().hot(id);
        const SurfaceHot* const surface = m_compositor->surfaces().hot(hot.surface);
        const OutputCold* const cold = m_compositor->outputs().cold(hot.output);
        if (hot.closed || !surface || !surface->committed.mapped || !cold
            || (wanted->isValid() && hot.output != *wanted)) {
            continue;
        }
        const RectI& place = m_compositor->outputs().hot(hot.output)->logicalGeometry;
        result.append(QVariantMap{
            {QStringLiteral("output"), toQString(cold->name)},
            {QStringLiteral("layer"), QString::fromLatin1(Layers.at(std::min<std::size_t>(hot.layer, 3)))},
            {QStringLiteral("namespace"), toQString(m_compositor->layerSurfaces().cold(id)->namespaceName)},
            {QStringLiteral("geometry"),
             QVariantMap{
                 {QStringLiteral("x"), hot.geometry.x - place.x},
                 {QStringLiteral("y"), hot.geometry.y - place.y},
                 {QStringLiteral("width"), hot.geometry.width},
                 {QStringLiteral("height"), hot.geometry.height},
             }},
            {QStringLiteral("exclusiveZone"), hot.exclusiveZone},
            {QStringLiteral("keyboard"),
             QString::fromLatin1(Keyboards.at(std::min<std::size_t>(hot.keyboardInteractivity, 2)))},
        });
    }
    return result;
}

std::expected<OutputChange, OutputsIpcTarget::ChangeError> OutputsIpcTarget::readChange(const QVariant& value) const
{
    const auto wrong = [](const char* field, const QString& reason) {
        return std::unexpected(ChangeError{PhosphorIpc::ErrorCode::InvalidArg, QString::fromLatin1(field), reason});
    };
    if (value.typeId() != QMetaType::QVariantMap) {
        return wrong("", QStringLiteral("Each change must be an object"));
    }
    const QVariantMap members = value.toMap();
    const QVariant name = members.value(QStringLiteral("output"));
    if (name.typeId() != QMetaType::QString || name.toString().isEmpty()) {
        return wrong("output", QStringLiteral("It must be the name or the ID of an output"));
    }
    OutputChange change;
    change.output = resolveOutput(name.toString());
    if (!change.output.isValid()) {
        return std::unexpected(ChangeError{PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("output"),
                                           QStringLiteral("There is no such output")});
    }
    const auto number = [](const QVariant& from, double minimum, double maximum) -> std::optional<double> {
        const bool isNumber = from.typeId() == QMetaType::Double || from.typeId() == QMetaType::LongLong
            || from.typeId() == QMetaType::Int;
        const double real = from.toDouble();
        return isNumber && real >= minimum && real <= maximum ? std::optional(real) : std::nullopt;
    };
    const auto whole = [&number](const QVariant& from, double minimum, double maximum) -> std::optional<int> {
        const std::optional<double> real = number(from, minimum, maximum);
        return real && *real == std::floor(*real) ? std::optional(static_cast<int>(*real)) : std::nullopt;
    };
    // An object with other members has a mistake in a name, and a guess could set the wrong thing.
    const auto hasOnly = [](const QVariantMap& map, std::initializer_list<const char*> names) {
        return std::ranges::all_of(map.keys(), [&names](const QString& key) {
            return std::ranges::any_of(names, [&key](const char* known) {
                return key == QLatin1String(known);
            });
        });
    };
    constexpr double MaxPlace = 1'000'000.0;
    for (const auto& [key, member] : members.asKeyValueRange()) {
        const bool isBool = member.typeId() == QMetaType::Bool;
        const bool isText = member.typeId() == QMetaType::QString;
        const QVariantMap parts = member.typeId() == QMetaType::QVariantMap ? member.toMap() : QVariantMap{};
        if (key == QLatin1String("output")) {
            continue;
        }
        if (key == QLatin1String("enabled")) {
            if (!isBool) {
                return wrong("enabled", QStringLiteral("It must be true or false"));
            }
            change.enabled = member.toBool();
        } else if (key == QLatin1String("hdr")) {
            if (!isBool) {
                return wrong("hdr", QStringLiteral("It must be true or false"));
            }
            change.hdr = member.toBool();
        } else if (key == QLatin1String("primary")) {
            if (!isBool || !member.toBool()) {
                return wrong("primary", QStringLiteral("It must be true. Another output can become the primary one"));
            }
            change.primary = true;
        } else if (key == QLatin1String("mode")) {
            const std::optional<int> width = whole(parts.value(QStringLiteral("width")), 1, 16384);
            const std::optional<int> height = whole(parts.value(QStringLiteral("height")), 1, 16384);
            const std::optional<int> rate =
                whole(parts.value(QStringLiteral("refreshMilliHz"), 60000), 1, std::numeric_limits<int>::max());
            if (!width || !height || !rate || !hasOnly(parts, {"width", "height", "refreshMilliHz"})) {
                return wrong("mode",
                             QStringLiteral("It must be an object with width and height from 1 to 16384, and it can "
                                            "have refreshMilliHz above 0"));
            }
            change.mode = OutputModeInfo{.width = *width, .height = *height, .refreshMilliHz = *rate};
        } else if (key == QLatin1String("position")) {
            const std::optional<int> x = whole(parts.value(QStringLiteral("x")), -MaxPlace, MaxPlace);
            const std::optional<int> y = whole(parts.value(QStringLiteral("y")), -MaxPlace, MaxPlace);
            if (!x || !y || !hasOnly(parts, {"x", "y"})) {
                return wrong("position", QStringLiteral("It must be an object with the whole numbers x and y"));
            }
            change.position = std::pair{*x, *y};
        } else if (key == QLatin1String("scale")) {
            change.scale = number(member, 0.1, 16.0);
            if (!change.scale) {
                return wrong("scale", QStringLiteral("It must be a number from 0.1 to 16"));
            }
        } else if (key == QLatin1String("sdrBrightness")) {
            const std::optional<double> nits =
                number(member, static_cast<double>(kMinSdrBrightnessNits), static_cast<double>(kMaxSdrBrightnessNits));
            if (!nits) {
                return wrong("sdrBrightness", QStringLiteral("It must be a number from 80 to 600"));
            }
            change.sdrBrightnessNits = static_cast<float>(*nits);
        } else if (key == QLatin1String("transform")) {
            std::int32_t transform = 0;
            if (!isText || !parseTransform(member.toString(), transform)) {
                return wrong("transform", QStringLiteral("It must be a value that outputs.setTransform takes"));
            }
            change.transform = transform;
        } else if (key == QLatin1String("vrr")) {
            const std::optional<std::optional<VrrMode>> vrr =
                isText ? parseVrrOverride(member.toString()) : std::nullopt;
            if (!vrr) {
                return wrong("vrr", QStringLiteral("It must be inherit, off, fullscreen, on or on-demand"));
            }
            change.vrr = vrr;
        } else if (key == QLatin1String("mirror")) {
            const OutputId source = isText ? resolveOutput(member.toString()) : OutputId{};
            if (!isText || (!source.isValid() && !member.toString().isEmpty())) {
                return wrong("mirror", QStringLiteral("It must be the name of another output, or empty"));
            }
            change.mirrorOf = source;
        } else {
            return std::unexpected(
                ChangeError{PhosphorIpc::ErrorCode::InvalidArg, key,
                            QStringLiteral("There is no such member. The members are output, enabled, mode, scale, "
                                           "position, transform, vrr, hdr, sdrBrightness, mirror and primary")});
        }
    }
    return change;
}

bool OutputsIpcTarget::requireRevertTime(int seconds)
{
    return (seconds >= 0 && seconds <= MaxRevertSeconds)
        || failArgument(QLatin1StringView("revertAfter"),
                        QStringLiteral("The time must be from 0 to %1 seconds").arg(MaxRevertSeconds));
}

void OutputsIpcTarget::failChange(QLatin1StringView argument, const char* code, const QString& output,
                                  const QString& field, const QString& reason)
{
    QStringList where;
    QJsonObject detail;
    if (qstrcmp(code, PhosphorIpc::ErrorCode::InvalidArg) == 0) {
        detail.insert(QLatin1StringView(PhosphorIpc::ErrorDetail::Argument), argument);
    }
    for (const auto& [key, value] : {std::pair{"output", output}, std::pair{"field", field}}) {
        if (!value.isEmpty()) {
            where.append(value);
            detail.insert(QLatin1StringView(key), value);
        }
    }
    where.append(reason);
    fail(code, where.join(QLatin1String(": ")), detail);
}

void OutputsIpcTarget::failChange(QLatin1StringView argument, const OutputChangeProblem& problem)
{
    const OutputCold* const cold = m_compositor->outputs().cold(problem.output);
    const char* const code = problem.kind == OutputChangeProblem::Kind::Invalid ? PhosphorIpc::ErrorCode::InvalidArg
        : problem.kind == OutputChangeProblem::Kind::Unavailable                ? PhosphorIpc::ErrorCode::Unavailable
                                                                                : PhosphorIpc::ErrorCode::NotSupported;
    failChange(argument, code, cold ? toQString(cold->name) : QString(), toQString(problem.field),
               toQString(problem.reason));
}

void OutputsIpcTarget::onChangesApplied(const std::vector<OutputChange>& changes, int revertAfter)
{
    m_revertTimer.stop();
    if (revertAfter > 0) {
        m_revertTimer.start(std::chrono::seconds(revertAfter));
    } else {
        m_isConfigDue = false;
    }
    if (!m_placement) {
        for (const OutputChange& change : changes) {
            emitOutputChanged(change.output);
        }
    }
}

QVariantMap OutputsIpcTarget::configure(const QVariantList& changes, bool test, bool persist, int revertAfter)
{
    if (!requireCompositor()) {
        return {};
    }
    if (!requireRevertTime(revertAfter)) {
        return {};
    }
    if (changes.isEmpty()) {
        failArgument(QLatin1StringView("changes"), QStringLiteral("The list of changes is empty"));
        return {};
    }
    if (persist && m_compositor->outputConfigStore().path().empty()) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("This session keeps no changes of the outputs. Call without persist"));
        return {};
    }
    const QLatin1StringView argument("changes");
    std::vector<OutputChange> list;
    for (const QVariant& value : changes) {
        const std::expected<OutputChange, ChangeError> change = readChange(value);
        if (!change) {
            failChange(argument, change.error().code, value.toMap().value(QStringLiteral("output")).toString(),
                       change.error().field, change.error().reason);
            return {};
        }
        list.push_back(*change);
    }
    const auto applied = m_compositor->changeOutputs(
        list, OutputChangeOptions{.isTest = test, .waitsForConfirm = revertAfter > 0, .save = persist});
    if (!applied) {
        failChange(argument, applied.error());
        return {};
    }
    if (!test) {
        // The user confirms these changes, and the profile would replace them.
        m_unconfirmedProfile.reset();
        onChangesApplied(list, revertAfter);
    }
    if (*applied == OutputChangeResult::NotSaved) {
        failNotSaved();
        return {};
    }
    return QVariantMap{
        {QStringLiteral("applied"), !test},
        {QStringLiteral("revertsInSeconds"), test ? 0 : revertAfter},
    };
}

bool OutputsIpcTarget::confirm()
{
    if (!requireCompositor()) {
        return false;
    }
    if (m_unconfirmedProfile) {
        return confirmProfile();
    }
    if (m_isReturnDue) {
        return fail(IpcErrorCode::NothingToConfirm,
                    QStringLiteral("The configuration changed, so the display profile no longer waits"));
    }
    m_revertTimer.stop();
    m_isConfigDue = false; // The user keeps what the outputs show.
    switch (m_compositor->confirmOutputChanges()) {
    case OutputChangeResult::Done:
        return true;
    case OutputChangeResult::NotSaved:
        return failNotSaved();
    case OutputChangeResult::MonitorsChanged:
        return fail(PhosphorIpc::ErrorCode::Unavailable,
                    QStringLiteral("The monitors changed after outputs.configure, so the file does not keep the "
                                   "changes"));
    case OutputChangeResult::NothingToConfirm:
        break;
    }
    return fail(IpcErrorCode::NothingToConfirm, QStringLiteral("No change of the outputs waits for a confirmation"));
}

void OutputsIpcTarget::setConfig(ConfigIpcTarget* config)
{
    if (m_config) {
        m_config->setBeforeApplyCallback({});
        m_config->disconnect(this);
    }
    m_config = config;
    if (!config) {
        return;
    }
    m_activeProfile = config->config()->activeProfileName();
    config->setBeforeApplyCallback([this](bool appliesOutputs) {
        leaveUnconfirmedProfile(appliesOutputs);
    });
    QObject::connect(config, &ConfigIpcTarget::changed, this, [this]() {
        checkActiveProfile();
    });
}

bool OutputsIpcTarget::requireConfig()
{
    if (!requireCompositor()) {
        return false;
    }
    if (!m_config) {
        return fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Configuration manager is unavailable"));
    }
    return true;
}

void OutputsIpcTarget::leaveUnconfirmedProfile(bool appliesOutputs)
{
    if (!m_unconfirmedProfile) {
        m_isConfigDue |= appliesOutputs && m_compositor->hasUnconfirmedOutputChanges();
        return;
    }
    const PhosphorConfigManager& config = *m_config->config();
    const QString waiting = m_unconfirmedProfile->name;
    const bool isGone = !waiting.isEmpty()
        && !std::ranges::contains(config.data().displayProfiles, waiting, &DisplayProfileConfig::name);
    if (!appliesOutputs && !isGone) {
        return;
    }
    m_unconfirmedProfile.reset();
    m_isConfigDue = false;
    m_revertTimer.stop();
    if (!isGone && config.activeProfileName() == waiting) {
        (void)m_compositor->confirmOutputChanges(); // The outputs have the profile already.
        return;
    }
    m_compositor->revertOutputChanges();
    // While another virtual terminal is active, the outputs go back later, over the new configuration.
    m_isReturnDue = m_compositor->hasUnconfirmedOutputChanges();
    m_isConfigDue = m_isReturnDue && appliesOutputs;
}

void OutputsIpcTarget::checkActiveProfile()
{
    const QString name = m_config->config()->activeProfileName();
    if (name == m_activeProfile) {
        return;
    }
    m_activeProfile = name;
    const QVariantMap profile{{QStringLiteral("name"), name}};
    Q_EMIT profileChanged(profile);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("outputs"), QStringLiteral("profileChanged"),
                                 QJsonArray{QJsonObject::fromVariantMap(profile)});
    }
}

QVariantList OutputsIpcTarget::profiles()
{
    QVariantList result;
    if (!requireConfig()) {
        return result;
    }
    for (const DisplayProfileState& profile : m_config->config()->displayProfileStates(*m_compositor)) {
        result.append(QVariantMap{{QStringLiteral("name"), profile.name},
                                  {QStringLiteral("active"), profile.isActive},
                                  {QStringLiteral("matches"), profile.matches}});
    }
    return result;
}

QVariantMap OutputsIpcTarget::applyProfile(const QString& name, int revertAfter)
{
    if (!requireConfig() || !requireRevertTime(revertAfter)) {
        return {};
    }
    if (!m_config->config()->usesFile()) {
        fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("This session uses no settings file"));
        return {};
    }
    const QLatin1StringView argument("name");
    const QString wanted = name.trimmed();
    const auto profile = m_config->config()->displayProfileChanges(*m_compositor, wanted);
    if (!profile) {
        if (profile.error().kind == DisplayProfileProblem::Kind::NoProfile) {
            fail(IpcErrorCode::NoProfile, profile.error().reason);
        } else {
            failArgument(argument, profile.error().reason);
        }
        return {};
    }
    const auto applied = m_compositor->changeOutputs(
        profile->changes,
        OutputChangeOptions{.waitsForConfirm = true, .replacesUnconfirmed = true, .isHdrOptional = true});
    if (!applied) {
        failChange(argument, applied.error());
        return {};
    }
    m_unconfirmedProfile = UnconfirmedProfile{wanted, m_compositor->currentMonitorSetKey()};
    onChangesApplied(profile->changes, revertAfter);
    if (revertAfter == 0 && !confirmProfile()) {
        m_compositor->revertOutputChanges();
        return {};
    }
    return QVariantMap{
        {QStringLiteral("revertsInSeconds"), revertAfter},
        {QStringLiteral("missing"), profile->missing},
    };
}

bool OutputsIpcTarget::confirmProfile()
{
    if (!requireConfig()) {
        return false;
    }
    if (m_unconfirmedProfile->monitorSetKey != m_compositor->currentMonitorSetKey()) {
        return fail(PhosphorIpc::ErrorCode::Unavailable,
                    QStringLiteral("The monitors changed after outputs.applyProfile, so the old state comes back"));
    }
    // The save tells about the new profile, which must not look like the choice of somebody else.
    const UnconfirmedProfile profile = *std::exchange(m_unconfirmedProfile, std::nullopt);
    const auto saved = m_config->save(QStringLiteral("activeDisplayProfile"),
                                      profile.name.isEmpty() ? QJsonValue(QJsonValue::Undefined) : profile.name);
    if (!saved) {
        m_unconfirmedProfile = profile;
        return fail(ConfigIpcTarget::errorCodeOf(saved.error()), saved.error().reason);
    }
    m_revertTimer.stop();
    m_isConfigDue = false;
    (void)m_compositor->confirmOutputChanges();
    return true;
}

bool OutputsIpcTarget::saveProfile(const QString& name, bool replace)
{
    if (!requireConfig()) {
        return false;
    }
    const QLatin1StringView argument("name");
    const QString wanted = name.trimmed();
    if (wanted.isEmpty() || wanted.size() > 64) {
        return failArgument(argument, QStringLiteral("The name must have 1 to 64 characters"));
    }
    if (m_compositor->outputs().empty()) {
        return fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("No monitor is connected"));
    }
    if (m_compositor->hasUnconfirmedOutputChanges() && wanted == m_config->config()->data().activeDisplayProfile) {
        // The old state can still come back, and the active profile would then have another one.
        return fail(PhosphorIpc::ErrorCode::Unavailable,
                    QStringLiteral("Changes of the outputs wait for outputs.confirm, so the active profile cannot "
                                   "change now"));
    }
    const auto profiles = m_config->config()->displayProfilesWith(*m_compositor, wanted, replace);
    if (!profiles) {
        return profiles.error().kind == ConfigChangeError::Kind::WrongValue
            ? failArgument(argument, profiles.error().reason)
            : fail(ConfigIpcTarget::errorCodeOf(profiles.error()), profiles.error().reason);
    }
    const auto saved = m_config->save(QStringLiteral("displayProfiles"), *profiles);
    if (!saved) {
        // Another entry of the list is wrong. Phosphor writes no list with a mistake.
        return fail(saved.error().kind == ConfigChangeError::Kind::WrongValue
                        ? IpcErrorCode::InvalidConfig
                        : ConfigIpcTarget::errorCodeOf(saved.error()),
                    saved.error().reason);
    }
    return true;
}

bool OutputsIpcTarget::failNotSaved()
{
    return fail(PhosphorIpc::ErrorCode::WriteFailed,
                QStringLiteral("The outputs have the changes, but the file cannot keep them"));
}

} // namespace Phosphor
