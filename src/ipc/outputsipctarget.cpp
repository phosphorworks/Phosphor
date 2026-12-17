// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/OutputsIpcTarget.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

#include <cmath>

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
    , m_compositor(compositor)
    , m_placement(placement)
    , m_router(router)
{
    if (m_compositor) {
        DisplayPolicyObserver obs;
        obs.userData = this;
        obs.onDisplayPolicyChanged = &OutputsIpcTarget::handleDisplayPolicyChanged;
        m_compositor->setDisplayPolicyObserver(obs);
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
        QObject::connect(m_placement, &PlacementController::outputRemoved, this, [this](OutputId id) {
            const QString idStr = QString::number(id.raw);
            Q_EMIT outputRemoved(idStr);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("outputs"), QStringLiteral("outputRemoved"), QJsonArray{idStr});
            }
        });
    }
}

OutputsIpcTarget::~OutputsIpcTarget()
{
    if (m_compositor) {
        m_compositor->setDisplayPolicyObserver(DisplayPolicyObserver{});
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

void OutputsIpcTarget::handleDisplayPolicyChanged(void* userData)
{
    if (auto* self = static_cast<OutputsIpcTarget*>(userData)) {
        self->broadcastAllOutputsChanged();
    }
}

OutputId OutputsIpcTarget::resolveOutput(const QString& name) const
{
    if (!m_compositor || name.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = name.toUtf8();
    const OutputId byName =
        m_compositor->outputByName(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (byName.isValid()) {
        return byName;
    }
    bool ok = false;
    const quint64 raw = name.toULongLong(&ok);
    if (ok && raw != 0) {
        const OutputId oid{raw};
        if (m_compositor->outputs().alive(oid)) {
            return oid;
        }
    }
    return {};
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
        {QStringLiteral("iccProfile"), toQString(oc->iccProfilePath)},
        {QStringLiteral("colorSpace"), toQString(oc->colorSpace)},
        {QStringLiteral("bitDepth"), oh->bitDepth},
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
    bool ok = false;
    const int num = lowered.toInt(&ok);
    if (ok && num >= 0 && num <= 7) {
        outTransform = num;
        return true;
    }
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

bool OutputsIpcTarget::setMode(const QString& name, int width, int height, int refreshMilliHz)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384 || refreshMilliHz <= 0) {
        sendErrorReply(QStringLiteral("Mode width and height must be in 1..16384 and refreshMilliHz must be positive"));
        return false;
    }
    return m_compositor->setOutputMode(oid, width, height, refreshMilliHz);
}

bool OutputsIpcTarget::setScale(const QString& name, double scale)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    if (!std::isfinite(scale) || scale < 0.1 || scale > 16.0) {
        sendErrorReply(QStringLiteral("Output scale must be finite and between 0.1 and 16.0"));
        return false;
    }
    return m_compositor->setOutputScale(oid, scale);
}

bool OutputsIpcTarget::setTransform(const QString& name, const QString& transform)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    std::int32_t parsed = 0;
    if (!parseTransform(transform, parsed)) {
        sendErrorReply(QStringLiteral("Invalid output transform: %1").arg(transform));
        return false;
    }
    return m_compositor->setOutputTransform(oid, parsed);
}

bool OutputsIpcTarget::setPosition(const QString& name, int x, int y)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    return m_compositor->setOutputPosition(oid, x, y);
}

bool OutputsIpcTarget::setEnabled(const QString& name, bool enabled)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    return m_compositor->setOutputEnabled(oid, enabled);
}

bool OutputsIpcTarget::setVrrMode(const QString& mode)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray utf8 = mode.toUtf8();
    VrrMode parsed = VrrMode::Off;
    if (!parseVrrMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), parsed)) {
        sendErrorReply(QStringLiteral("VRR mode must be off, fullscreen, on, or on-demand: %1").arg(mode));
        return false;
    }
    m_compositor->setVrrMode(parsed);
    return true;
}

bool OutputsIpcTarget::setAllowTearing(bool allow)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    m_compositor->setAllowTearing(allow);
    return true;
}

bool OutputsIpcTarget::setHdr(const QString& name, bool enabled)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(oid);
    if (enabled && (!oh || !oh->hdrCapable)) {
        sendErrorReply(QStringLiteral("Output %1 is not HDR capable").arg(name));
        return false;
    }
    const bool prevHdrEnabled = oh ? oh->hdrEnabled : false;
    if (!m_compositor->setOutputHdr(oid, enabled)) {
        sendErrorReply(QStringLiteral("Failed to update HDR state on output %1").arg(name));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->hdrEnabled != prevHdrEnabled) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

bool OutputsIpcTarget::setSdrBrightness(const QString& name, double nits)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    if (!std::isfinite(nits) || nits < static_cast<double>(kMinSdrBrightnessNits)
        || nits > static_cast<double>(kMaxSdrBrightnessNits)) {
        sendErrorReply(QStringLiteral("SDR brightness must be finite and between 80 and 600 nits"));
        return false;
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const float prevNits = before ? before->sdrBrightnessNits : kDefaultSdrBrightnessNits;
    if (!m_compositor->setOutputSdrBrightness(oid, static_cast<float>(nits))) {
        sendErrorReply(QStringLiteral("Failed to update SDR brightness on output %1").arg(name));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && std::abs(after->sdrBrightnessNits - prevNits) >= 1e-3f) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

bool OutputsIpcTarget::setPrimary(const QString& name)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    if (!m_compositor->setOutputPrimary(oid)) {
        sendErrorReply(QStringLiteral("Failed to mark output %1 as primary").arg(name));
        return false;
    }
    return true;
}

bool OutputsIpcTarget::setMirror(const QString& name, const QString& sourceName)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    OutputId srcId;
    if (!sourceName.trimmed().isEmpty()) {
        srcId = resolveOutput(sourceName.trimmed());
        if (!srcId.isValid()) {
            sendErrorReply(QStringLiteral("Unknown mirror source output: %1").arg(sourceName));
            return false;
        }
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const OutputId prevMirror = before ? before->mirrorOf : OutputId{};
    if (!m_compositor->setOutputMirror(oid, srcId)) {
        sendErrorReply(QStringLiteral("Cannot mirror output %1 to %2").arg(name, sourceName));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->mirrorOf != prevMirror) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

bool OutputsIpcTarget::setOutputVrr(const QString& name, const QString& mode)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    const QString trimmed = mode.trimmed().toLower();
    std::optional<VrrMode> parsed;
    if (!trimmed.isEmpty() && trimmed != QLatin1String("inherit") && trimmed != QLatin1String("default")) {
        const QByteArray utf8 = trimmed.toUtf8();
        VrrMode v = VrrMode::Off;
        if (!parseVrrMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), v)) {
            sendErrorReply(
                QStringLiteral("Per-output VRR mode must be inherit, off, fullscreen, on, or on-demand: %1").arg(mode));
            return false;
        }
        parsed = v;
    }
    if (!m_compositor->setOutputVrrMode(oid, parsed)) {
        sendErrorReply(QStringLiteral("Failed to update per-output VRR mode for %1").arg(name));
        return false;
    }
    return true;
}

bool OutputsIpcTarget::setOutputDirectScanout(const QString& name, const QString& mode)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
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
        sendErrorReply(QStringLiteral("Per-output direct scanout must be inherit, on, or off: %1").arg(mode));
        return false;
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const std::optional<bool> prevDs = before ? before->directScanoutOverride : std::nullopt;
    if (!m_compositor->setOutputDirectScanout(oid, parsed)) {
        sendErrorReply(QStringLiteral("Failed to update per-output direct scanout for %1").arg(name));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->directScanoutOverride != prevDs) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

bool OutputsIpcTarget::setOutputVfr(const QString& name, const QString& mode)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is not initialized"));
        return false;
    }
    const OutputId oid = resolveOutput(name);
    if (!oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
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
        sendErrorReply(QStringLiteral("Per-output VFR must be inherit, on, or off: %1").arg(mode));
        return false;
    }
    const OutputHot* const before = m_compositor->outputs().hot(oid);
    const std::optional<bool> prevVfr = before ? before->vfrIdleOverride : std::nullopt;
    if (!m_compositor->setOutputVfrOverride(oid, parsed)) {
        sendErrorReply(QStringLiteral("Failed to update per-output VFR for %1").arg(name));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const after = m_compositor->outputs().hot(oid);
        if (after && after->vfrIdleOverride != prevVfr) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

bool OutputsIpcTarget::setColorManagement(const QString& name, const QString& iccProfile, const QString& colorSpace,
                                          int bitDepth, double hdrMinLuminance, double hdrMaxLuminance, bool nightLight)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    if (bitDepth != 8 && bitDepth != 10) {
        sendErrorReply(QStringLiteral("Bit depth must be 8 or 10"));
        return false;
    }
    const QString csTrim = colorSpace.trimmed().toLower();
    if (!csTrim.isEmpty() && csTrim != QLatin1String("srgb") && csTrim != QLatin1String("display-p3")
        && csTrim != QLatin1String("bt2020") && csTrim != QLatin1String("scrgb") && csTrim != QLatin1String("icc")) {
        sendErrorReply(
            QStringLiteral("Color space must be srgb, display-p3, bt2020, scrgb, or icc: %1").arg(colorSpace));
        return false;
    }
    if (!std::isfinite(hdrMinLuminance) || !std::isfinite(hdrMaxLuminance) || hdrMinLuminance < 0.0
        || hdrMinLuminance > 100.0 || hdrMaxLuminance < 0.0 || hdrMaxLuminance > 10000.0
        || (hdrMaxLuminance > 0.0 && hdrMinLuminance > hdrMaxLuminance)) {
        sendErrorReply(QStringLiteral("HDR luminance range must be finite, within bounds, and min <= max"));
        return false;
    }
    const OutputHot* const beforeHot = m_compositor->outputs().hot(oid);
    const OutputCold* const beforeCold = m_compositor->outputs().cold(oid);
    const std::string prevIcc = beforeCold ? beforeCold->iccProfilePath : std::string{};
    const std::string prevCs = beforeCold ? beforeCold->colorSpace : std::string{};
    const std::int32_t prevBd = beforeHot ? beforeHot->bitDepth : 8;
    const float prevMin = beforeHot ? beforeHot->hdrMinLuminanceNits : 0.0f;
    const float prevMax = beforeHot ? beforeHot->hdrMaxLuminanceNits : 0.0f;
    const bool prevNl = beforeHot ? beforeHot->nightLightEnabled : true;

    const QByteArray iccUtf8 = iccProfile.trimmed().toUtf8();
    const QByteArray csUtf8 = (csTrim.isEmpty() ? QStringLiteral("srgb") : csTrim).toUtf8();
    if (!m_compositor->setOutputColorManagement(
            oid, std::string_view(iccUtf8.constData(), static_cast<std::size_t>(iccUtf8.size())),
            std::string_view(csUtf8.constData(), static_cast<std::size_t>(csUtf8.size())), bitDepth,
            static_cast<float>(hdrMinLuminance), static_cast<float>(hdrMaxLuminance), nightLight)) {
        sendErrorReply(QStringLiteral("Failed to update color management on output %1").arg(name));
        return false;
    }
    if (!m_placement) {
        const OutputHot* const afterHot = m_compositor->outputs().hot(oid);
        const OutputCold* const afterCold = m_compositor->outputs().cold(oid);
        if (afterHot && afterCold
            && (afterCold->iccProfilePath != prevIcc || afterCold->colorSpace != prevCs || afterHot->bitDepth != prevBd
                || std::abs(afterHot->hdrMinLuminanceNits - prevMin) >= 1e-4f
                || std::abs(afterHot->hdrMaxLuminanceNits - prevMax) >= 1e-4f
                || afterHot->nightLightEnabled != prevNl)) {
            emitOutputChanged(oid);
        }
    }
    return true;
}

bool OutputsIpcTarget::addCustomMode(const QString& name, int width, int height, int refreshMilliHz)
{
    const OutputId oid = resolveOutput(name);
    if (!m_compositor || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(name));
        return false;
    }
    if (width < 320 || height < 200 || width > 16384 || height > 16384 || refreshMilliHz < 1000
        || refreshMilliHz > 1000000) {
        sendErrorReply(QStringLiteral("Custom mode must be 320..16384 x 200..16384 at 1..1000 Hz"));
        return false;
    }
    const OutputCold* const beforeCold = m_compositor->outputs().cold(oid);
    const std::size_t prevModeCount = beforeCold ? beforeCold->modes.size() : 0;
    if (!m_compositor->addCustomOutputMode(oid, width, height, refreshMilliHz)) {
        sendErrorReply(QStringLiteral("Failed to add custom mode to output %1").arg(name));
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
