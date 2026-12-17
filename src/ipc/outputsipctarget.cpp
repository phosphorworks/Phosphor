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
        {QStringLiteral("vrrCapable"), vrrCapable},
        {QStringLiteral("adaptiveSync"), adaptiveSync},
        {QStringLiteral("vrrMode"), QString::fromLatin1(vrrModeName(m_compositor->vrrMode()))},
        {QStringLiteral("allowTearing"), m_compositor->allowTearing()},
        {QStringLiteral("asyncPageFlip"), asyncPageFlip},
        {QStringLiteral("hdrCapable"), oh->hdrCapable},
        {QStringLiteral("hdrEnabled"), oh->hdrEnabled},
        {QStringLiteral("hdrMaxLuminanceNits"), static_cast<double>(oh->hdrMaxLuminanceNits)},
        {QStringLiteral("sdrBrightnessNits"), static_cast<double>(oh->sdrBrightnessNits)},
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
        sendErrorReply(QStringLiteral("VRR mode must be off, fullscreen, or on: %1").arg(mode));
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

} // namespace Phosphor
