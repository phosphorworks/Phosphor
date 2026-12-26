// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "outputspagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <config/ConfigKeys.h>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace Phosphor::ControlModule {

namespace {
constexpr double kMinSdrNits = 80.0;
constexpr double kMaxSdrNits = 600.0;
constexpr double kDefaultSdrNits = 200.0;
constexpr int kMinScalePercent = 50;
constexpr int kMaxScalePercent = 300;
constexpr int kMinOutputPos = -65536;
constexpr int kMaxOutputPos = 65536;
constexpr int kMinCustomModeWidth = 320;
constexpr int kMaxCustomModeWidth = 16384;
constexpr int kMinCustomModeHeight = 200;
constexpr int kMaxCustomModeHeight = 16384;
constexpr int kMinCustomModeHz = 1;
constexpr int kMaxCustomModeHz = 1000;

constexpr const char* kKnownOutputKeys[] = {
    "name",
    "make",
    "model",
    "serial",
    "enabled",
    "primary",
    "mirrorOf",
    "width",
    "height",
    "refreshMilliHz",
    "x",
    "y",
    "scale",
    "transform",
    "vrr",
    "directScanout",
    "vfrIdle",
    "hdr",
    "sdrBrightnessNits",
    "hdrMinLuminance",
    "hdrMaxLuminance",
    "nightLight",
    "customModes",
};
bool isProfileName(const QString& name)
{
    return !name.isEmpty() && name.size() <= 64;
}

} // namespace

bool OutputsPageController::DisplayState::operator==(const DisplayState& other) const noexcept
{
    return vrrMode == other.vrrMode && allowTearing == other.allowTearing && hdr == other.hdr
        && std::abs(sdrBrightnessNits - other.sdrBrightnessNits) < 1e-3
        && namesFallbackPlacement == other.namesFallbackPlacement && fallbackPlacement == other.fallbackPlacement
        && std::abs(fallbackScale - other.fallbackScale) < 1e-3 && fallbackVrr == other.fallbackVrr
        && fallbackHdr == other.fallbackHdr && savedOutputs == other.savedOutputs
        && activeDisplayProfile == other.activeDisplayProfile && displayProfiles == other.displayProfiles;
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

QVariantList OutputsPageController::displayProfiles() const
{
    QVariantList result;
    result.reserve(m_staged.displayProfiles.size());
    for (const DisplayProfileEntry& prof : m_staged.displayProfiles) {
        QVariantList outs;
        outs.reserve(prof.outputs.size());
        for (const SavedOutputEntry& e : prof.outputs) {
            outs.append(e.normalized);
        }
        result.append(QVariantMap{
            {QStringLiteral("name"), prof.name},
            {QStringLiteral("outputCount"), prof.outputs.size()},
            {QStringLiteral("outputs"), outs},
        });
    }
    return result;
}

QString OutputsPageController::activeDisplayProfile() const
{
    return m_staged.activeDisplayProfile;
}

void OutputsPageController::setActiveDisplayProfile(const QString& profileName)
{
    const QString trimmed = profileName.trimmed();
    if (!trimmed.isEmpty()) {
        bool found = false;
        for (const DisplayProfileEntry& prof : m_staged.displayProfiles) {
            if (prof.name == trimmed) {
                found = true;
                break;
            }
        }
        if (!found) {
            return;
        }
    }
    DisplayState next = m_staged;
    next.activeDisplayProfile = trimmed;
    setStaged(next);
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

QString OutputsPageController::fallbackPlacement() const
{
    return m_staged.fallbackPlacement;
}

void OutputsPageController::setFallbackPlacement(const QString& placement)
{
    DisplayState next = m_staged;
    next.fallbackPlacement = normalizeFallbackPlacement(placement);
    // A placement that the file names stays named. Only a reset takes it out.
    next.namesFallbackPlacement =
        m_saved.namesFallbackPlacement || next.fallbackPlacement != DisplayState{}.fallbackPlacement;
    setStaged(next);
}

double OutputsPageController::fallbackScale() const noexcept
{
    return m_staged.fallbackScale;
}

void OutputsPageController::setFallbackScale(double scale)
{
    DisplayState next = m_staged;
    if (!std::isfinite(scale) || scale <= 0.0) {
        next.fallbackScale = 0.0;
    } else {
        next.fallbackScale = std::clamp(scale, 0.1, 16.0);
    }
    setStaged(next);
}

QString OutputsPageController::fallbackVrr() const
{
    return m_staged.fallbackVrr;
}

void OutputsPageController::setFallbackVrr(const QString& vrr)
{
    DisplayState next = m_staged;
    next.fallbackVrr = normalizeOptionalVrrMode(vrr);
    setStaged(next);
}

QString OutputsPageController::fallbackHdr() const
{
    return m_staged.fallbackHdr;
}

void OutputsPageController::setFallbackHdr(const QString& hdrMode)
{
    DisplayState next = m_staged;
    next.fallbackHdr = normalizeOptionalTriState(hdrMode);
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

int OutputsPageController::minCustomModeWidth() const noexcept
{
    return kMinCustomModeWidth;
}

int OutputsPageController::maxCustomModeWidth() const noexcept
{
    return kMaxCustomModeWidth;
}

int OutputsPageController::minCustomModeHeight() const noexcept
{
    return kMinCustomModeHeight;
}

int OutputsPageController::maxCustomModeHeight() const noexcept
{
    return kMaxCustomModeHeight;
}

int OutputsPageController::minCustomModeHz() const noexcept
{
    return kMinCustomModeHz;
}

int OutputsPageController::maxCustomModeHz() const noexcept
{
    return kMaxCustomModeHz;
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

void OutputsPageController::applyOutputPrimary(const QString& name)
{
    sendLiveOutputCall(QStringLiteral("setPrimary"), {name});
}

void OutputsPageController::applyOutputMirror(const QString& name, const QString& sourceName)
{
    sendLiveOutputCall(QStringLiteral("setMirror"), {name, sourceName.trimmed()});
}

void OutputsPageController::applyOutputVrr(const QString& name, const QString& mode)
{
    sendLiveOutputCall(QStringLiteral("setOutputVrr"), {name, normalizeOptionalVrrMode(mode)});
}

void OutputsPageController::applyOutputDirectScanout(const QString& name, const QString& mode)
{
    sendLiveOutputCall(QStringLiteral("setOutputDirectScanout"), {name, normalizeOptionalTriState(mode)});
}

void OutputsPageController::applyOutputVfr(const QString& name, const QString& mode)
{
    sendLiveOutputCall(QStringLiteral("setOutputVfr"), {name, normalizeOptionalTriState(mode)});
}

void OutputsPageController::applyOutputColorManagement(const QString& name, double hdrMinLuminance,
                                                       double hdrMaxLuminance, bool nightLight)
{
    const double minLum = std::isfinite(hdrMinLuminance) ? std::clamp(hdrMinLuminance, 0.0, 100.0) : 0.0;
    const double maxLum = std::isfinite(hdrMaxLuminance) ? std::clamp(hdrMaxLuminance, 0.0, 10000.0) : 0.0;
    sendLiveOutputCall(QStringLiteral("setColorManagement"), {name, minLum, maxLum, nightLight});
}

void OutputsPageController::addOutputCustomMode(const QString& name, int width, int height, int refreshMilliHz)
{
    sendLiveOutputCall(QStringLiteral("addCustomMode"), {name, width, height, refreshMilliHz});
}

void OutputsPageController::autoArrangeHorizontal()
{
    if (!isIpcConnected() || m_outputs.isEmpty()) {
        return;
    }
    struct Item
    {
        QString name;
        int x = 0;
        int y = 0;
        int logicalWidth = 1920;
    };
    QList<Item> enabled;
    for (const QVariant& item : m_outputs) {
        const QVariantMap m = item.toMap();
        if (!m.value(QLatin1String("enabled"), true).toBool()) {
            continue;
        }
        const QString name = m.value(QLatin1String("name")).toString().trimmed();
        if (name.isEmpty()) {
            continue;
        }
        int logicalW = m.value(QLatin1String("width")).toInt();
        if (logicalW <= 0) {
            const int pw = m.value(QLatin1String("pixelWidth"), 1920).toInt();
            const double sc = std::max(0.1, m.value(QLatin1String("scale"), 1.0).toDouble());
            logicalW = std::max(1, static_cast<int>(std::lround(pw / sc)));
        }
        enabled.append(Item{name, m.value(QLatin1String("x")).toInt(), m.value(QLatin1String("y")).toInt(), logicalW});
    }
    std::sort(enabled.begin(), enabled.end(), [](const Item& a, const Item& b) {
        if (a.x != b.x) {
            return a.x < b.x;
        }
        if (a.y != b.y) {
            return a.y < b.y;
        }
        return a.name < b.name;
    });
    int cursorX = 0;
    for (const Item& it : enabled) {
        applyOutputPosition(it.name, cursorX, 0);
        cursorX += it.logicalWidth;
    }
}

QVariantMap OutputsPageController::snapshotLiveOutput(const QVariantMap& m)
{
    const QString name = m.value(QLatin1String("name")).toString().trimmed();
    if (name.isEmpty()) {
        return {};
    }
    QVariantMap entry;
    entry.insert(QStringLiteral("name"), name);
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
    if (m.value(QLatin1String("primary"), false).toBool()) {
        entry.insert(QStringLiteral("primary"), true);
    }
    const QString mirrorOf = m.value(QLatin1String("mirrorOf")).toString().trimmed();
    if (!mirrorOf.isEmpty()) {
        entry.insert(QStringLiteral("mirrorOf"), mirrorOf);
    }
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
    const QString vrrOverride = normalizeOptionalVrrMode(m.value(QLatin1String("vrrOverride")).toString());
    if (vrrOverride != QLatin1String("inherit")) {
        entry.insert(QStringLiteral("vrr"), vrrOverride);
    }
    const QString dsOverride = normalizeOptionalTriState(m.value(QLatin1String("directScanoutOverride")).toString());
    if (dsOverride != QLatin1String("inherit")) {
        entry.insert(QStringLiteral("directScanout"), dsOverride == QLatin1String("on"));
    }
    const QString vfrOverride = normalizeOptionalTriState(m.value(QLatin1String("vfrOverride")).toString());
    if (vfrOverride != QLatin1String("inherit")) {
        entry.insert(QStringLiteral("vfrIdle"), vfrOverride == QLatin1String("on"));
    }
    if (m.value(QLatin1String("hdrCapable"), false).toBool()) {
        entry.insert(QStringLiteral("hdr"), m.value(QLatin1String("hdrEnabled"), false).toBool());
        entry.insert(QStringLiteral("sdrBrightnessNits"),
                     normalizeSdrBrightness(m.value(QLatin1String("sdrBrightnessNits"), kDefaultSdrNits).toDouble()));
    }
    const double minLum = m.value(QLatin1String("hdrMinLuminanceNits"), 0.0).toDouble();
    if (std::isfinite(minLum) && minLum > 0.0) {
        entry.insert(QStringLiteral("hdrMinLuminance"), std::clamp(minLum, 0.0, 100.0));
    }
    const double maxLum = m.value(QLatin1String("hdrMaxLuminanceNits"), 0.0).toDouble();
    if (std::isfinite(maxLum) && maxLum > 0.0) {
        entry.insert(QStringLiteral("hdrMaxLuminance"), std::clamp(maxLum, 0.0, 10000.0));
    }
    if (!m.value(QLatin1String("nightLight"), true).toBool()) {
        entry.insert(QStringLiteral("nightLight"), false);
    }
    return entry;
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
        QVariantMap snap = snapshotLiveOutput(m);
        if (!snap.contains(QLatin1String("customModes"))) {
            for (const SavedOutputEntry& existing : m_staged.savedOutputs) {
                if (matchesSavedOutputKey(existing.normalized, snap)
                    && existing.normalized.contains(QLatin1String("customModes"))) {
                    snap.insert(QStringLiteral("customModes"), existing.normalized.value(QLatin1String("customModes")));
                    break;
                }
            }
        }
        return upsertSavedOutput(snap);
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
            updated.rawObject = replacedEntryJson(next.savedOutputs.at(i).rawObject, norm);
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

bool OutputsPageController::saveDisplayProfile(const QString& name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 64) {
        return false;
    }
    const DisplayProfileEntry* existingProfile = nullptr;
    for (const DisplayProfileEntry& prof : m_staged.displayProfiles) {
        if (prof.name == trimmed) {
            existingProfile = &prof;
            break;
        }
    }
    QList<SavedOutputEntry> entries;
    if (!m_outputs.isEmpty()) {
        for (const QVariant& item : m_outputs) {
            QVariantMap norm = normalizeSavedOutput(snapshotLiveOutput(item.toMap()));
            if (norm.isEmpty()) {
                continue;
            }
            QJsonObject baseRaw;
            const SavedOutputEntry* matchedExisting = nullptr;
            if (existingProfile) {
                for (const SavedOutputEntry& ex : existingProfile->outputs) {
                    if (matchesSavedOutputKey(ex.normalized, norm)) {
                        matchedExisting = &ex;
                        break;
                    }
                }
            }
            if (!matchedExisting) {
                for (const SavedOutputEntry& ex : m_staged.savedOutputs) {
                    if (matchesSavedOutputKey(ex.normalized, norm)) {
                        matchedExisting = &ex;
                        break;
                    }
                }
            }
            if (matchedExisting) {
                baseRaw = matchedExisting->rawObject;
                if (!norm.contains(QLatin1String("customModes"))
                    && matchedExisting->normalized.contains(QLatin1String("customModes"))) {
                    norm.insert(QStringLiteral("customModes"),
                                matchedExisting->normalized.value(QLatin1String("customModes")));
                }
            }
            entries.append(SavedOutputEntry{norm, replacedEntryJson(baseRaw, norm)});
        }
    } else {
        for (const SavedOutputEntry& entry : std::as_const(m_staged.savedOutputs)) {
            entries.append(SavedOutputEntry{entry.normalized, replacedEntryJson(entry.rawObject, entry.normalized)});
        }
    }

    DisplayState next = m_staged;
    bool replaced = false;
    for (int i = 0; i < next.displayProfiles.size(); ++i) {
        if (next.displayProfiles.at(i).name == trimmed) {
            next.displayProfiles[i].outputs = std::move(entries);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        DisplayProfileEntry prof;
        prof.name = trimmed;
        prof.outputs = std::move(entries);
        next.displayProfiles.append(std::move(prof));
    }
    next.activeDisplayProfile = trimmed;
    setStaged(next);
    return true;
}

bool OutputsPageController::removeDisplayProfile(const QString& name)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    DisplayState next = m_staged;
    bool removed = false;
    for (int i = 0; i < next.displayProfiles.size(); ++i) {
        if (next.displayProfiles.at(i).name == trimmed) {
            next.displayProfiles.removeAt(i);
            removed = true;
            break;
        }
    }
    if (!removed) {
        return false;
    }
    if (next.activeDisplayProfile == trimmed) {
        next.activeDisplayProfile.clear();
    }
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

    QString err;
    const auto write = [this](const DisplayState& state) {
        return [this, &state](QJsonObject& root) {
            writeState(root, state);
        };
    };
    if (!m_store->saveChanges(write(m_saved), write(m_staged), QStringLiteral("display"), err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    // The file can have entries that came after the page read it.
    DisplayState reloaded;
    m_saved = loadFromStore(reloaded, err) ? reloaded : m_staged;
    setStaged(m_saved);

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

void OutputsPageController::writeState(QJsonObject& root, const DisplayState& state) const
{
    QJsonObject display = root.value(QLatin1String("display")).toObject();
    display.insert(QLatin1String("vrr"), state.vrrMode);
    display.insert(QLatin1String("allowTearing"), state.allowTearing);
    display.insert(QLatin1String("hdr"), state.hdr);
    display.insert(QLatin1String("sdrBrightnessNits"), state.sdrBrightnessNits);
    QJsonObject fallback = display.value(QLatin1String("newOutputFallback")).toObject();
    for (const char* key : {"placement", "scale", "vrr", "hdr"}) {
        fallback.remove(QLatin1String(key));
    }
    if (state.namesFallbackPlacement) {
        fallback.insert(QLatin1String("placement"), state.fallbackPlacement);
    }
    if (state.fallbackScale > 0.0) {
        fallback.insert(QLatin1String("scale"), state.fallbackScale);
    }
    if (state.fallbackVrr != QLatin1String("inherit")) {
        fallback.insert(QLatin1String("vrr"), state.fallbackVrr);
    }
    if (state.fallbackHdr != QLatin1String("inherit")) {
        fallback.insert(QLatin1String("hdr"), state.fallbackHdr == QLatin1String("on"));
    }
    if (fallback.isEmpty()) {
        display.remove(QLatin1String("newOutputFallback"));
    } else {
        display.insert(QLatin1String("newOutputFallback"), fallback);
    }
    root.insert(QLatin1String("display"), display);

    const auto setList = [&root](QLatin1StringView key, const QJsonArray& list) {
        if (list.isEmpty()) {
            root.remove(key);
        } else {
            root.insert(key, list);
        }
    };
    setList(QLatin1StringView("outputs"),
            withOutputs(root.value(QLatin1String("outputs")).toArray(), m_saved.savedOutputs, state.savedOutputs));

    const auto inFile = [](const DisplayProfileEntry& profile) {
        QJsonObject object = profile.rawObject;
        if (object.value(QLatin1String("name")).toString().trimmed() != profile.name) {
            object.insert(QLatin1String("name"), profile.name);
        }
        const QJsonArray outputs = profile.rawObject.value(QLatin1String("outputs")).toArray();
        const QJsonArray next = withOutputs(outputs, shownOutputs(outputs), profile.outputs);
        if (next != outputs || !object.contains(QLatin1String("outputs"))) {
            object.insert(QLatin1String("outputs"), next);
        }
        return QJsonValue(object);
    };
    const auto nameOf = [](const QJsonValue& profile) {
        return profile.toObject().value(QLatin1String("name")).toString().trimmed();
    };
    QJsonArray shown;
    for (const DisplayProfileEntry& profile : m_saved.displayProfiles) {
        shown.append(profile.rawObject);
    }
    QJsonArray edited;
    for (const DisplayProfileEntry& profile : state.displayProfiles) {
        const bool isUnchanged = m_saved.displayProfiles.contains(profile);
        edited.append(isUnchanged ? QJsonValue(profile.rawObject) : inFile(profile));
    }
    setList(QLatin1StringView("displayProfiles"),
            withEntries(
                root.value(QLatin1String("displayProfiles")).toArray(), shown, edited,
                [&nameOf](const QJsonValue& profile) {
                    return isProfileName(nameOf(profile));
                },
                nameOf));

    if (state.activeDisplayProfile.isEmpty()) {
        root.remove(QLatin1String("activeDisplayProfile"));
    } else {
        root.insert(QLatin1String("activeDisplayProfile"), state.activeDisplayProfile);
    }
}

QList<OutputsPageController::SavedOutputEntry> OutputsPageController::shownOutputs(const QJsonArray& list)
{
    QList<SavedOutputEntry> shown;
    for (const QJsonValue& entry : list) {
        const QVariantMap normalized = normalizeSavedOutput(entry.toObject().toVariantMap());
        if (!normalized.isEmpty()) {
            shown.append(SavedOutputEntry{normalized, entry.toObject()});
        }
    }
    return shown;
}

QJsonArray OutputsPageController::withOutputs(const QJsonArray& before, const QList<SavedOutputEntry>& shown,
                                              const QList<SavedOutputEntry>& edited)
{
    const auto inFile = [](const QList<SavedOutputEntry>& entries) {
        QJsonArray list;
        for (const SavedOutputEntry& entry : entries) {
            list.append(mergeEntryJson(entry.rawObject, entry.normalized));
        }
        return list;
    };
    return withEntries(
        before, inFile(shown), inFile(edited),
        [](const QJsonValue& entry) {
            return !normalizeSavedOutput(entry.toObject().toVariantMap()).isEmpty();
        },
        [](const QJsonValue& entry) {
            const auto textOf = [keys = entry.toObject()](QLatin1StringView key) {
                return keys.value(key).toString().trimmed();
            };
            // With a serial number, the connector does not count (matchesSavedOutputKey()).
            const QString serial = textOf(QLatin1StringView("serial"));
            return QStringList{textOf(QLatin1StringView("make")), textOf(QLatin1StringView("model")), serial,
                               serial.isEmpty() ? textOf(QLatin1StringView("name")) : QString()}
                .join(QLatin1Char('\n'));
        });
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
    if (obj.value(QLatin1String("newOutputFallback")).isObject()) {
        const QJsonObject fbObj = obj.value(QLatin1String("newOutputFallback")).toObject();
        outState.namesFallbackPlacement = fbObj.contains(QLatin1String("placement"));
        if (fbObj.value(QLatin1String("placement")).isString()) {
            outState.fallbackPlacement = normalizeFallbackPlacement(fbObj.value(QLatin1String("placement")).toString());
        }
        if (fbObj.value(QLatin1String("scale")).isDouble()) {
            const double s = fbObj.value(QLatin1String("scale")).toDouble();
            if (std::isfinite(s) && s >= 0.1 && s <= 16.0) {
                outState.fallbackScale = s;
            }
        }
        if (fbObj.value(QLatin1String("vrr")).isString()) {
            outState.fallbackVrr = normalizeOptionalVrrMode(fbObj.value(QLatin1String("vrr")).toString());
        }
        if (fbObj.value(QLatin1String("hdr")).isBool()) {
            outState.fallbackHdr =
                fbObj.value(QLatin1String("hdr")).toBool() ? QStringLiteral("on") : QStringLiteral("off");
        }
    }
    outState.savedOutputs = shownOutputs(root.value(QLatin1String("outputs")).toArray());
    if (root.value(QLatin1String("activeDisplayProfile")).isString()) {
        outState.activeDisplayProfile = root.value(QLatin1String("activeDisplayProfile")).toString().trimmed();
    }
    if (root.value(QLatin1String("displayProfiles")).isArray()) {
        for (const QJsonValue& pv : root.value(QLatin1String("displayProfiles")).toArray()) {
            if (!pv.isObject()) {
                continue;
            }
            const QJsonObject pObj = pv.toObject();
            const QString pName = pObj.value(QLatin1String("name")).toString().trimmed();
            if (!isProfileName(pName)) {
                continue;
            }
            DisplayProfileEntry prof;
            prof.name = pName;
            prof.rawObject = pObj;
            prof.outputs = shownOutputs(pObj.value(QLatin1String("outputs")).toArray());
            outState.displayProfiles.append(std::move(prof));
        }
    }
    return true;
}

QString OutputsPageController::normalizeVrrMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("on") || lower == QLatin1String("fullscreen") || lower == QLatin1String("on-demand")
        || lower == QLatin1String("off")) {
        return lower;
    }
    if (lower == QLatin1String("ondemand") || lower == QLatin1String("on_demand")) {
        return QStringLiteral("on-demand");
    }
    return QStringLiteral("off");
}

QString OutputsPageController::normalizeOptionalVrrMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("on") || lower == QLatin1String("fullscreen") || lower == QLatin1String("on-demand")
        || lower == QLatin1String("off")) {
        return lower;
    }
    if (lower == QLatin1String("ondemand") || lower == QLatin1String("on_demand")) {
        return QStringLiteral("on-demand");
    }
    return QStringLiteral("inherit");
}

QString OutputsPageController::normalizeOptionalTriState(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("on") || lower == QLatin1String("true") || lower == QLatin1String("yes")) {
        return QStringLiteral("on");
    }
    if (lower == QLatin1String("off") || lower == QLatin1String("false") || lower == QLatin1String("no")) {
        return QStringLiteral("off");
    }
    return QStringLiteral("inherit");
}

QString OutputsPageController::normalizeFallbackPlacement(const QString& placement)
{
    const QString lower = placement.trimmed().toLower();
    if (lower == QLatin1String("left") || lower == QLatin1String("above") || lower == QLatin1String("below")
        || lower == QLatin1String("mirror-primary")) {
        return lower;
    }
    return QStringLiteral("right");
}

QString OutputsPageController::normalizeTransform(const QVariant& transform)
{
    static constexpr std::array<const char*, 8> names{"normal",  "90",         "180",         "270",
                                                      "flipped", "flipped-90", "flipped-180", "flipped-270"};
    std::int32_t number = 0;
    return QLatin1String(names.at(
        parseOutputTransformValue(QJsonValue::fromVariant(transform), number) ? static_cast<std::size_t>(number) : 0));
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
    if (raw.contains(QLatin1String("primary"))) {
        const QVariant pVal = raw.value(QLatin1String("primary"));
        if (pVal.metaType().id() == QMetaType::Bool) {
            out.insert(QStringLiteral("primary"), pVal.toBool());
        }
    }
    if (raw.contains(QLatin1String("mirrorOf"))) {
        const QString mStr = raw.value(QLatin1String("mirrorOf")).toString().trimmed();
        if (!mStr.isEmpty()) {
            out.insert(QStringLiteral("mirrorOf"), mStr);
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
    if (raw.contains(QLatin1String("vrr"))) {
        const QString v = normalizeOptionalVrrMode(raw.value(QLatin1String("vrr")).toString());
        if (v != QLatin1String("inherit")) {
            out.insert(QStringLiteral("vrr"), v);
        }
    }
    if (raw.contains(QLatin1String("directScanout"))) {
        const QVariant dsVal = raw.value(QLatin1String("directScanout"));
        if (dsVal.metaType().id() == QMetaType::Bool) {
            out.insert(QStringLiteral("directScanout"), dsVal.toBool());
        }
    }
    if (raw.contains(QLatin1String("vfrIdle"))) {
        const QVariant vfrVal = raw.value(QLatin1String("vfrIdle"));
        if (vfrVal.metaType().id() == QMetaType::Bool) {
            out.insert(QStringLiteral("vfrIdle"), vfrVal.toBool());
        }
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
    if (raw.contains(QLatin1String("hdrMinLuminance"))) {
        bool ok = false;
        const double v = raw.value(QLatin1String("hdrMinLuminance")).toDouble(&ok);
        if (ok && std::isfinite(v) && v >= 0.0 && v <= 100.0) {
            out.insert(QStringLiteral("hdrMinLuminance"), v);
        }
    }
    if (raw.contains(QLatin1String("hdrMaxLuminance"))) {
        bool ok = false;
        const double v = raw.value(QLatin1String("hdrMaxLuminance")).toDouble(&ok);
        if (ok && std::isfinite(v) && v >= 0.0 && v <= 10000.0) {
            out.insert(QStringLiteral("hdrMaxLuminance"), v);
        }
    }
    if (raw.contains(QLatin1String("nightLight"))) {
        const QVariant nlVal = raw.value(QLatin1String("nightLight"));
        if (nlVal.metaType().id() == QMetaType::Bool) {
            out.insert(QStringLiteral("nightLight"), nlVal.toBool());
        }
    }
    if (raw.contains(QLatin1String("customModes"))) {
        const QVariantList rawModes = raw.value(QLatin1String("customModes")).toList();
        QVariantList cleanModes;
        for (const QVariant& mv : rawModes) {
            const QVariantMap mo = mv.toMap();
            bool okW = false;
            bool okH = false;
            bool okR = false;
            const double mw = mo.value(QLatin1String("width")).toDouble(&okW);
            const double mh = mo.value(QLatin1String("height")).toDouble(&okH);
            const double mr = mo.value(QLatin1String("refreshMilliHz"), 60000.0).toDouble(&okR);
            if (okW && okH && okR && std::isfinite(mw) && std::isfinite(mh) && std::isfinite(mr) && mw >= 320.0
                && mw <= 16384.0 && mh >= 200.0 && mh <= 16384.0 && mr >= 1000.0 && mr <= 1000000.0) {
                cleanModes.append(QVariantMap{
                    {QStringLiteral("width"), static_cast<int>(std::lround(mw))},
                    {QStringLiteral("height"), static_cast<int>(std::lround(mh))},
                    {QStringLiteral("refreshMilliHz"), static_cast<int>(std::lround(mr))},
                });
            }
        }
        if (!cleanModes.isEmpty()) {
            out.insert(QStringLiteral("customModes"), cleanModes);
        }
    }
    return out;
}

QJsonObject OutputsPageController::mergeEntryJson(const QJsonObject& base, const QVariantMap& normalized)
{
    QJsonObject merged = base;
    const QVariantMap before = normalizeSavedOutput(base.toVariantMap());
    for (const char* key : kKnownOutputKeys) {
        const QLatin1String k(key);
        // A setting that the user did not change stays as it is in the file, also when it is wrong.
        if (before.value(k) == normalized.value(k)) {
            continue;
        }
        if (normalized.contains(k)) {
            merged.insert(k, QJsonValue::fromVariant(normalized.value(k)));
        } else {
            merged.remove(k);
        }
    }
    return merged;
}

QJsonObject OutputsPageController::replacedEntryJson(const QJsonObject& base, const QVariantMap& normalized)
{
    QJsonObject entry = mergeEntryJson(base, normalized);
    if (listEntryMistake(QLatin1StringView("outputs"), entry).isEmpty()) {
        return entry;
    }
    // The compositor takes no entry with a mistake, and the user gave a value for each setting.
    for (const char* key : kKnownOutputKeys) {
        entry.remove(QLatin1String(key));
    }
    return mergeEntryJson(entry, normalized);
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
