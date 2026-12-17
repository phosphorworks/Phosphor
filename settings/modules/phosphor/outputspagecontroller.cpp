// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "outputspagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Phosphor::ControlModule {

namespace {
constexpr double kMinSdrNits = 80.0;
constexpr double kMaxSdrNits = 600.0;
constexpr double kDefaultSdrNits = 200.0;
constexpr int kMinScalePercent = 50;
constexpr int kMaxScalePercent = 300;
constexpr int kMinOutputPos = -65536;
constexpr int kMaxOutputPos = 65536;

constexpr const char* kKnownOutputKeys[] = {
    "name",           "make", "model", "serial", "enabled",   "width", "height",
    "refreshMilliHz", "x",    "y",     "scale",  "transform", "hdr",   "sdrBrightnessNits",
};
} // namespace

bool OutputsPageController::DisplayState::operator==(const DisplayState& other) const noexcept
{
    return vrrMode == other.vrrMode && allowTearing == other.allowTearing && hdr == other.hdr
        && std::abs(sdrBrightnessNits - other.sdrBrightnessNits) < 1e-3 && savedOutputs == other.savedOutputs;
}

OutputsPageController::OutputsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                             QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString err;
    DisplayState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            Q_EMIT ipcConnectedChanged();
            if (isIpcConnected()) {
                refreshOutputs();
            } else {
                ++m_outputsRefreshGen;
                if (!m_outputs.isEmpty()) {
                    m_outputs.clear();
                    Q_EMIT outputsChanged();
                }
            }
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString&, const QJsonArray&) {
                    if (target == QLatin1String("outputs") || target == QLatin1String("config")) {
                        refreshOutputs();
                    }
                });
        if (m_ipc->isConnected()) {
            refreshOutputs();
        }
    }
}

bool OutputsPageController::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

QVariantList OutputsPageController::outputs() const
{
    return m_outputs;
}

QVariantList OutputsPageController::savedOutputs() const
{
    QVariantList result;
    result.reserve(m_staged.savedOutputs.size());
    for (const SavedOutputEntry& e : m_staged.savedOutputs) {
        result.append(e.normalized);
    }
    return result;
}

QString OutputsPageController::vrrMode() const
{
    return m_staged.vrrMode;
}

void OutputsPageController::setVrrMode(const QString& mode)
{
    DisplayState next = m_staged;
    next.vrrMode = normalizeVrrMode(mode);
    setStaged(next);
}

bool OutputsPageController::allowTearing() const noexcept
{
    return m_staged.allowTearing;
}

void OutputsPageController::setAllowTearing(bool allow)
{
    DisplayState next = m_staged;
    next.allowTearing = allow;
    setStaged(next);
}

bool OutputsPageController::hdr() const noexcept
{
    return m_staged.hdr;
}

void OutputsPageController::setHdr(bool enabled)
{
    DisplayState next = m_staged;
    next.hdr = enabled;
    setStaged(next);
}

double OutputsPageController::sdrBrightnessNits() const noexcept
{
    return m_staged.sdrBrightnessNits;
}

void OutputsPageController::setSdrBrightnessNits(double nits)
{
    DisplayState next = m_staged;
    next.sdrBrightnessNits = normalizeSdrBrightness(nits);
    setStaged(next);
}

int OutputsPageController::minSdrBrightnessNits() const noexcept
{
    return static_cast<int>(kMinSdrNits);
}

int OutputsPageController::maxSdrBrightnessNits() const noexcept
{
    return static_cast<int>(kMaxSdrNits);
}

int OutputsPageController::minOutputScalePercent() const noexcept
{
    return kMinScalePercent;
}

int OutputsPageController::maxOutputScalePercent() const noexcept
{
    return kMaxScalePercent;
}

int OutputsPageController::minOutputPos() const noexcept
{
    return kMinOutputPos;
}

int OutputsPageController::maxOutputPos() const noexcept
{
    return kMaxOutputPos;
}

bool OutputsPageController::isDirty() const
{
    return m_dirty;
}

bool OutputsPageController::supportsReset() const
{
    return true;
}

void OutputsPageController::refreshOutputs()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_outputsRefreshGen;
    const QPointer<OutputsPageController> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("list"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->isIpcConnected() || gen != guard->m_outputsRefreshGen || reply.isError()
                        || !reply.result.isArray()) {
                        return;
                    }
                    const QVariantList nextList = reply.result.toArray().toVariantList();
                    if (guard->m_outputs != nextList) {
                        guard->m_outputs = nextList;
                        Q_EMIT guard->outputsChanged();
                    }
                });
}

void OutputsPageController::applyOutputMode(const QString& name, int width, int height, int refreshMilliHz)
{
    sendLiveOutputCall(QStringLiteral("setMode"), {name, width, height, refreshMilliHz});
}

void OutputsPageController::applyOutputScale(const QString& name, double scale)
{
    sendLiveOutputCall(QStringLiteral("setScale"), {name, scale});
}

void OutputsPageController::applyOutputTransform(const QString& name, const QString& transform)
{
    sendLiveOutputCall(QStringLiteral("setTransform"), {name, transform});
}

void OutputsPageController::applyOutputPosition(const QString& name, int x, int y)
{
    sendLiveOutputCall(QStringLiteral("setPosition"), {name, x, y});
}

void OutputsPageController::applyOutputEnabled(const QString& name, bool enabled)
{
    sendLiveOutputCall(QStringLiteral("setEnabled"), {name, enabled});
}

void OutputsPageController::applyOutputHdr(const QString& name, bool enabled)
{
    sendLiveOutputCall(QStringLiteral("setHdr"), {name, enabled});
}

void OutputsPageController::applyOutputSdrBrightness(const QString& name, double nits)
{
    sendLiveOutputCall(QStringLiteral("setSdrBrightness"), {name, normalizeSdrBrightness(nits)});
}

bool OutputsPageController::saveOutputConfig(const QString& name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    for (const QVariant& item : m_outputs) {
        const QVariantMap m = item.toMap();
        if (m.value(QLatin1String("name")).toString() != trimmed) {
            continue;
        }
        QVariantMap entry;
        entry.insert(QStringLiteral("name"), trimmed);
        const QString make = m.value(QLatin1String("make")).toString().trimmed();
        const QString model = m.value(QLatin1String("model")).toString().trimmed();
        const QString serial = m.value(QLatin1String("serial")).toString().trimmed();
        if (!make.isEmpty()) {
            entry.insert(QStringLiteral("make"), make);
        }
        if (!model.isEmpty()) {
            entry.insert(QStringLiteral("model"), model);
        }
        if (!serial.isEmpty()) {
            entry.insert(QStringLiteral("serial"), serial);
        }
        entry.insert(QStringLiteral("enabled"), m.value(QLatin1String("enabled"), true).toBool());
        const int pw = m.value(QLatin1String("pixelWidth")).toInt();
        const int ph = m.value(QLatin1String("pixelHeight")).toInt();
        if (pw > 0 && ph > 0) {
            entry.insert(QStringLiteral("width"), pw);
            entry.insert(QStringLiteral("height"), ph);
        }
        const int refresh = m.value(QLatin1String("refreshMilliHz")).toInt();
        if (refresh > 0) {
            entry.insert(QStringLiteral("refreshMilliHz"), refresh);
        }
        entry.insert(QStringLiteral("x"), m.value(QLatin1String("x")).toInt());
        entry.insert(QStringLiteral("y"), m.value(QLatin1String("y")).toInt());
        entry.insert(QStringLiteral("scale"), m.value(QLatin1String("scale"), 1.0).toDouble());
        entry.insert(QStringLiteral("transform"),
                     normalizeTransform(m.value(QLatin1String("transform"), QStringLiteral("normal"))));
        if (m.value(QLatin1String("hdrCapable"), false).toBool()) {
            entry.insert(QStringLiteral("hdr"), m.value(QLatin1String("hdrEnabled"), false).toBool());
            entry.insert(
                QStringLiteral("sdrBrightnessNits"),
                normalizeSdrBrightness(m.value(QLatin1String("sdrBrightnessNits"), kDefaultSdrNits).toDouble()));
        }
        return upsertSavedOutput(entry);
    }
    return false;
}

bool OutputsPageController::upsertSavedOutput(const QVariantMap& entry)
{
    const QVariantMap norm = normalizeSavedOutput(entry);
    if (norm.isEmpty()) {
        return false;
    }
    DisplayState next = m_staged;
    bool replaced = false;
    for (int i = 0; i < next.savedOutputs.size(); ++i) {
        if (matchesSavedOutputKey(next.savedOutputs.at(i).normalized, norm)) {
            SavedOutputEntry updated;
            updated.normalized = norm;
            updated.rawObject = mergeEntryJson(next.savedOutputs.at(i).rawObject, norm);
            next.savedOutputs[i] = std::move(updated);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        SavedOutputEntry created;
        created.normalized = norm;
        created.rawObject = mergeEntryJson(QJsonObject{}, norm);
        next.savedOutputs.append(std::move(created));
    }
    setStaged(next);
    return true;
}

bool OutputsPageController::removeSavedOutput(int index)
{
    if (index < 0 || index >= m_staged.savedOutputs.size()) {
        return false;
    }
    DisplayState next = m_staged;
    next.savedOutputs.removeAt(index);
    setStaged(next);
    return true;
}

void OutputsPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    const bool outputsChanged = (m_staged.savedOutputs != m_saved.savedOutputs);
    QString err;
    const bool committed = m_store->mutateRoot(
        [&](QJsonObject& root) {
            QJsonObject dispObj = root.value(QLatin1String("display")).toObject();
            dispObj.insert(QLatin1String("vrr"), m_staged.vrrMode);
            dispObj.insert(QLatin1String("allowTearing"), m_staged.allowTearing);
            dispObj.insert(QLatin1String("hdr"), m_staged.hdr);
            dispObj.insert(QLatin1String("sdrBrightnessNits"), m_staged.sdrBrightnessNits);
            root.insert(QLatin1String("display"), dispObj);

            if (outputsChanged) {
                QJsonArray outArr;
                for (const SavedOutputEntry& e : m_staged.savedOutputs) {
                    outArr.append(mergeEntryJson(e.rawObject, e.normalized));
                }
                root.insert(QLatin1String("outputs"), outArr);
            }
        },
        QStringLiteral("display"), err);

    if (!committed) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();

    if (isIpcConnected()) {
        const QPointer<OutputsPageController> guard(this);
        m_ipc->call(QStringLiteral("outputs"), QStringLiteral("setVrrMode"), {m_saved.vrrMode},
                    [guard](const PhosphorIpc::IpcReply&) {
                        if (guard) {
                            guard->refreshOutputs();
                        }
                    });
        m_ipc->call(QStringLiteral("outputs"), QStringLiteral("setAllowTearing"), {m_saved.allowTearing}, {});
        m_store->scheduleReload(false);
    }

    Q_EMIT applyResult(true, QString());
}

void OutputsPageController::discard()
{
    DisplayState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void OutputsPageController::resetToDefaults()
{
    setStaged(DisplayState{});
}

bool OutputsPageController::loadFromStore(DisplayState& outState, QString& errorOut) const
{
    outState = DisplayState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject root;
    if (!m_store->readRoot(root, errorOut)) {
        return false;
    }
    const QJsonObject obj = root.value(QLatin1String("display")).toObject();
    if (obj.contains(QLatin1String("vrr"))) {
        outState.vrrMode = normalizeVrrMode(obj.value(QLatin1String("vrr")).toString());
    }
    if (obj.contains(QLatin1String("allowTearing"))) {
        outState.allowTearing = obj.value(QLatin1String("allowTearing")).toBool(false);
    }
    if (obj.contains(QLatin1String("hdr"))) {
        outState.hdr = obj.value(QLatin1String("hdr")).toBool(false);
    }
    if (obj.contains(QLatin1String("sdrBrightnessNits"))) {
        outState.sdrBrightnessNits =
            normalizeSdrBrightness(obj.value(QLatin1String("sdrBrightnessNits")).toDouble(kDefaultSdrNits));
    }
    const QJsonArray savedArr = root.value(QLatin1String("outputs")).toArray();
    for (const QJsonValue& item : savedArr) {
        if (!item.isObject()) {
            continue;
        }
        const QJsonObject rawObj = item.toObject();
        const QVariantMap norm = normalizeSavedOutput(rawObj.toVariantMap());
        if (!norm.isEmpty()) {
            outState.savedOutputs.append(SavedOutputEntry{norm, rawObj});
        }
    }
    return true;
}

QString OutputsPageController::normalizeVrrMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("on") || lower == QLatin1String("fullscreen") || lower == QLatin1String("off")) {
        return lower;
    }
    return QStringLiteral("off");
}

QString OutputsPageController::normalizeTransform(const QVariant& transform)
{
    auto fromInt = [](int n) -> QString {
        switch (n) {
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
        case 0:
        default:
            return QStringLiteral("normal");
        }
    };

    if (transform.metaType().id() == QMetaType::Int || transform.metaType().id() == QMetaType::LongLong
        || transform.metaType().id() == QMetaType::Double) {
        bool ok = false;
        const double d = transform.toDouble(&ok);
        if (ok && std::isfinite(d) && d >= -0.5 && d <= 7.5) {
            return fromInt(static_cast<int>(std::lround(d)));
        }
        return QStringLiteral("normal");
    }

    const QString lower = transform.toString().trimmed().toLower();
    bool ok = false;
    const int num = lower.toInt(&ok);
    if (ok && num >= 0 && num <= 7) {
        return fromInt(num);
    }
    if (lower == QLatin1String("90") || lower == QLatin1String("180") || lower == QLatin1String("270")
        || lower == QLatin1String("flipped") || lower == QLatin1String("flipped-90")
        || lower == QLatin1String("flipped-180") || lower == QLatin1String("flipped-270")) {
        return lower;
    }
    return QStringLiteral("normal");
}

QVariantMap OutputsPageController::normalizeSavedOutput(const QVariantMap& raw)
{
    const QString name = raw.value(QLatin1String("name")).toString().trimmed();
    const QString make = raw.value(QLatin1String("make")).toString().trimmed();
    const QString model = raw.value(QLatin1String("model")).toString().trimmed();
    const QString serial = raw.value(QLatin1String("serial")).toString().trimmed();
    if (name.isEmpty() && make.isEmpty() && model.isEmpty() && serial.isEmpty()) {
        return {};
    }
    QVariantMap out;
    if (!name.isEmpty()) {
        out.insert(QStringLiteral("name"), name);
    }
    if (!make.isEmpty()) {
        out.insert(QStringLiteral("make"), make);
    }
    if (!model.isEmpty()) {
        out.insert(QStringLiteral("model"), model);
    }
    if (!serial.isEmpty()) {
        out.insert(QStringLiteral("serial"), serial);
    }
    if (raw.contains(QLatin1String("enabled"))) {
        const QVariant enVal = raw.value(QLatin1String("enabled"));
        if (enVal.metaType().id() == QMetaType::Bool) {
            out.insert(QStringLiteral("enabled"), enVal.toBool());
        }
    }
    if (raw.contains(QLatin1String("width")) && raw.contains(QLatin1String("height"))) {
        bool okW = false;
        bool okH = false;
        const double dw = raw.value(QLatin1String("width")).toDouble(&okW);
        const double dh = raw.value(QLatin1String("height")).toDouble(&okH);
        if (okW && okH && std::isfinite(dw) && std::isfinite(dh) && dw >= 1.0 && dw <= 16384.0 && dh >= 1.0
            && dh <= 16384.0) {
            out.insert(QStringLiteral("width"), static_cast<int>(std::lround(dw)));
            out.insert(QStringLiteral("height"), static_cast<int>(std::lround(dh)));
        }
    }
    if (raw.contains(QLatin1String("refreshMilliHz"))) {
        bool okR = false;
        const double dr = raw.value(QLatin1String("refreshMilliHz")).toDouble(&okR);
        if (okR && std::isfinite(dr) && dr >= 1.0 && dr <= 1000000.0) {
            out.insert(QStringLiteral("refreshMilliHz"), static_cast<int>(std::lround(dr)));
        }
    }
    if (raw.contains(QLatin1String("x")) && raw.contains(QLatin1String("y"))) {
        bool okX = false;
        bool okY = false;
        const double dx = raw.value(QLatin1String("x")).toDouble(&okX);
        const double dy = raw.value(QLatin1String("y")).toDouble(&okY);
        if (okX && okY && std::isfinite(dx) && std::isfinite(dy)) {
            out.insert(QStringLiteral("x"),
                       static_cast<int>(std::lround(
                           std::clamp(dx, static_cast<double>(kMinOutputPos), static_cast<double>(kMaxOutputPos)))));
            out.insert(QStringLiteral("y"),
                       static_cast<int>(std::lround(
                           std::clamp(dy, static_cast<double>(kMinOutputPos), static_cast<double>(kMaxOutputPos)))));
        }
    }
    if (raw.contains(QLatin1String("scale"))) {
        bool ok = false;
        const double s = raw.value(QLatin1String("scale")).toDouble(&ok);
        if (ok && std::isfinite(s) && s >= 0.1 && s <= 16.0) {
            out.insert(QStringLiteral("scale"), s);
        }
    }
    if (raw.contains(QLatin1String("transform"))) {
        out.insert(QStringLiteral("transform"), normalizeTransform(raw.value(QLatin1String("transform"))));
    }
    if (raw.contains(QLatin1String("hdr"))) {
        const QVariant hdrVal = raw.value(QLatin1String("hdr"));
        if (hdrVal.metaType().id() == QMetaType::Bool) {
            out.insert(QStringLiteral("hdr"), hdrVal.toBool());
        }
    }
    if (raw.contains(QLatin1String("sdrBrightnessNits"))) {
        bool ok = false;
        const double nits = raw.value(QLatin1String("sdrBrightnessNits")).toDouble(&ok);
        if (ok && std::isfinite(nits)) {
            out.insert(QStringLiteral("sdrBrightnessNits"), normalizeSdrBrightness(nits));
        }
    }
    return out;
}

QJsonObject OutputsPageController::mergeEntryJson(const QJsonObject& base, const QVariantMap& normalized)
{
    QJsonObject merged = base;
    for (const char* key : kKnownOutputKeys) {
        const QLatin1String k(key);
        if (normalized.contains(k)) {
            merged.insert(k, QJsonValue::fromVariant(normalized.value(k)));
        } else {
            merged.remove(k);
        }
    }
    return merged;
}

bool OutputsPageController::matchesSavedOutputKey(const QVariantMap& a, const QVariantMap& b)
{
    const QString aSerial = a.value(QLatin1String("serial")).toString();
    const QString bSerial = b.value(QLatin1String("serial")).toString();
    const QString aMake = a.value(QLatin1String("make")).toString();
    const QString bMake = b.value(QLatin1String("make")).toString();
    const QString aModel = a.value(QLatin1String("model")).toString();
    const QString bModel = b.value(QLatin1String("model")).toString();
    const QString aName = a.value(QLatin1String("name")).toString();
    const QString bName = b.value(QLatin1String("name")).toString();

    // If either entry is pinned by serial, match only when both share the same serial + make + model.
    if (!aSerial.isEmpty() || !bSerial.isEmpty()) {
        return !aSerial.isEmpty() && !bSerial.isEmpty() && aSerial == bSerial && aMake == bMake && aModel == bModel;
    }

    const bool aHasEdid = !aMake.isEmpty() || !aModel.isEmpty();
    const bool bHasEdid = !bMake.isEmpty() || !bModel.isEmpty();
    if (aHasEdid || bHasEdid) {
        if (!aHasEdid || !bHasEdid || aMake != bMake || aModel != bModel) {
            return false;
        }
        // Two serial-less entries with identical make+model distinguish by connector name when both carry one.
        if (!aName.isEmpty() && !bName.isEmpty()) {
            return aName == bName;
        }
        return true;
    }

    return !aName.isEmpty() && !bName.isEmpty() && aName == bName;
}

double OutputsPageController::normalizeSdrBrightness(double nits)
{
    if (!std::isfinite(nits)) {
        return kDefaultSdrNits;
    }
    return std::clamp(nits, kMinSdrNits, kMaxSdrNits);
}

void OutputsPageController::setStaged(const DisplayState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
}

void OutputsPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

void OutputsPageController::sendLiveOutputCall(const QString& method, const QJsonArray& args)
{
    if (!isIpcConnected()) {
        Q_EMIT liveActionFinished(false, QCoreApplication::translate("phosphor", "Phosphor is not connected."));
        return;
    }
    const QPointer<OutputsPageController> guard(this);
    m_ipc->call(QStringLiteral("outputs"), method, args, [guard](const PhosphorIpc::IpcReply& reply) {
        if (!guard) {
            return;
        }
        if (reply.isError()) {
            Q_EMIT guard->liveActionFinished(false, reply.errorMessage);
            return;
        }
        const bool ok = reply.result.isBool() ? reply.result.toBool() : true;
        guard->refreshOutputs();
        Q_EMIT guard->liveActionFinished(
            ok, ok ? QString() : QCoreApplication::translate("phosphor", "Compositor rejected the output change."));
    });
}

} // namespace Phosphor::ControlModule
