// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensdomain.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"
#include "screenentries.h"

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
constexpr int kMinOutputPos = -65536;
constexpr int kMaxOutputPos = 65536;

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

bool ScreensDomain::DisplayState::operator==(const DisplayState& other) const noexcept
{
    return vrrMode == other.vrrMode && allowTearing == other.allowTearing && directScanout == other.directScanout
        && vfrIdle == other.vfrIdle && hdr == other.hdr && std::abs(sdrBrightnessNits - other.sdrBrightnessNits) < 1e-3
        && namesFallbackPlacement == other.namesFallbackPlacement && fallbackPlacement == other.fallbackPlacement
        && std::abs(fallbackScale - other.fallbackScale) < 1e-3 && fallbackValues == other.fallbackValues
        && savedOutputs == other.savedOutputs && activeDisplayProfile == other.activeDisplayProfile
        && displayProfiles == other.displayProfiles;
}

QString ScreensDomain::vrrMode() const
{
    return m_staged.vrrMode;
}

void ScreensDomain::setVrrMode(const QString& mode)
{
    DisplayState next = m_staged;
    next.vrrMode = normalizeVrrMode(mode);
    setStaged(next);
}

bool ScreensDomain::allowTearing() const noexcept
{
    return m_staged.allowTearing;
}

void ScreensDomain::setAllowTearing(bool allow)
{
    DisplayState next = m_staged;
    next.allowTearing = allow;
    setStaged(next);
}

bool ScreensDomain::directScanout() const noexcept
{
    return m_staged.directScanout;
}

void ScreensDomain::setDirectScanout(bool enabled)
{
    DisplayState next = m_staged;
    next.directScanout = enabled;
    setStaged(next);
}

bool ScreensDomain::vfrIdle() const noexcept
{
    return m_staged.vfrIdle;
}

void ScreensDomain::setVfrIdle(bool enabled)
{
    DisplayState next = m_staged;
    next.vfrIdle = enabled;
    setStaged(next);
}

bool ScreensDomain::hdr() const noexcept
{
    return m_staged.hdr;
}

void ScreensDomain::setHdr(bool enabled)
{
    DisplayState next = m_staged;
    next.hdr = enabled;
    setStaged(next);
}

double ScreensDomain::sdrBrightnessNits() const noexcept
{
    return m_staged.sdrBrightnessNits;
}

void ScreensDomain::setSdrBrightnessNits(double nits)
{
    DisplayState next = m_staged;
    next.sdrBrightnessNits = normalizeSdrBrightness(nits);
    setStaged(next);
}

QString ScreensDomain::fallbackPlacement() const
{
    return m_staged.fallbackPlacement;
}

void ScreensDomain::setFallbackPlacement(const QString& placement)
{
    DisplayState next = m_staged;
    next.fallbackPlacement = normalizeFallbackPlacement(placement);
    // A placement that the file names stays named. Only a reset takes it out.
    next.namesFallbackPlacement =
        m_saved.namesFallbackPlacement || next.fallbackPlacement != DisplayState{}.fallbackPlacement;
    setStaged(next);
}

double ScreensDomain::fallbackScale() const noexcept
{
    return m_staged.fallbackScale;
}

void ScreensDomain::setFallbackScale(double scale)
{
    DisplayState next = m_staged;
    if (!std::isfinite(scale) || scale <= 0.0) {
        next.fallbackScale = 0.0;
    } else {
        next.fallbackScale = std::clamp(scale, 0.1, 16.0);
    }
    setStaged(next);
}

int ScreensDomain::minSdrBrightnessNits() const noexcept
{
    return static_cast<int>(kMinSdrNits);
}

int ScreensDomain::maxSdrBrightnessNits() const noexcept
{
    return static_cast<int>(kMaxSdrNits);
}

QVariantMap ScreensDomain::snapshotLiveOutput(const QVariantMap& m)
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

void ScreensDomain::writeState(QJsonObject& root, const DisplayState& state) const
{
    QJsonObject display = root.value(QLatin1String("display")).toObject();
    display.insert(QLatin1String("vrr"), state.vrrMode);
    display.insert(QLatin1String("allowTearing"), state.allowTearing);
    display.insert(QLatin1String("hdr"), state.hdr);
    display.insert(QLatin1String("sdrBrightnessNits"), state.sdrBrightnessNits);
    QJsonObject fallback = display.value(QLatin1String("newOutputFallback")).toObject();
    fallback.remove(QLatin1String("placement"));
    fallback.remove(QLatin1String("scale"));
    if (state.namesFallbackPlacement) {
        fallback.insert(QLatin1String("placement"), state.fallbackPlacement);
    }
    if (state.fallbackScale > 0.0) {
        fallback.insert(QLatin1String("scale"), state.fallbackScale);
    }
    if (fallback.isEmpty()) {
        display.remove(QLatin1String("newOutputFallback"));
    } else {
        display.insert(QLatin1String("newOutputFallback"), fallback);
    }
    root.insert(QLatin1String("display"), display);

    QJsonObject render = root.value(QLatin1String("render")).toObject();
    const auto setSwitch = [&render](QLatin1StringView key, bool value, bool defaultValue) {
        if (value == defaultValue) {
            render.remove(key);
        } else {
            render.insert(key, value);
        }
    };
    setSwitch(QLatin1StringView("directScanout"), state.directScanout, DisplayState{}.directScanout);
    setSwitch(QLatin1StringView("vfrIdle"), state.vfrIdle, DisplayState{}.vfrIdle);
    setSection(root, QLatin1StringView("render"), render);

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
                nameOf,
                [](const QJsonValue& inFile, const QJsonValue& shownOne, const QJsonValue& editedOne) {
                    if (shownOne.isUndefined()) {
                        return editedOne;
                    }
                    const QLatin1StringView key("outputs");
                    QJsonObject profile = withChanges(inFile.toObject(), shownOne.toObject(), editedOne.toObject());
                    profile.insert(key,
                                   withOutputs(inFile.toObject().value(key).toArray(),
                                               shownOutputs(shownOne.toObject().value(key).toArray()),
                                               shownOutputs(editedOne.toObject().value(key).toArray())));
                    return QJsonValue(profile);
                }));

    if (state.activeDisplayProfile.isEmpty()) {
        root.remove(QLatin1String("activeDisplayProfile"));
    } else {
        root.insert(QLatin1String("activeDisplayProfile"), state.activeDisplayProfile);
    }
}

QList<ScreensDomain::SavedOutputEntry> ScreensDomain::shownOutputs(const QJsonArray& list)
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

QJsonArray ScreensDomain::withOutputs(const QJsonArray& before, const QList<SavedOutputEntry>& shown,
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
        },
        // For example `nightLight`, which the page Night light writes
        &withUserChanges);
}

bool ScreensDomain::loadFromStore(DisplayState& outState, QString& errorOut) const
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
        const QString vrr = normalizeOptionalVrrMode(fbObj.value(QLatin1String("vrr")).toString());
        if (vrr != QLatin1String("inherit")) {
            outState.fallbackValues.insert(QStringLiteral("vrr"), vrr);
        }
        if (const QJsonValue hdr = fbObj.value(QLatin1String("hdr")); hdr.isBool()) {
            outState.fallbackValues.insert(QStringLiteral("hdr"), hdr.toBool());
        }
    }
    const QJsonObject render = root.value(QLatin1String("render")).toObject();
    outState.directScanout = render.value(QLatin1String("directScanout")).toBool(outState.directScanout);
    outState.vfrIdle = render.value(QLatin1String("vfrIdle")).toBool(outState.vfrIdle);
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

QString ScreensDomain::normalizeVrrMode(const QString& mode)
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

QString ScreensDomain::normalizeOptionalVrrMode(const QString& mode)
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

QString ScreensDomain::normalizeOptionalTriState(const QString& mode)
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

QString ScreensDomain::normalizeFallbackPlacement(const QString& placement)
{
    const QString lower = placement.trimmed().toLower();
    if (lower == QLatin1String("left") || lower == QLatin1String("above") || lower == QLatin1String("below")
        || lower == QLatin1String("mirror-primary")) {
        return lower;
    }
    return QStringLiteral("right");
}

QString ScreensDomain::normalizeTransform(const QVariant& transform)
{
    static constexpr std::array<const char*, 8> names{"normal",  "90",         "180",         "270",
                                                      "flipped", "flipped-90", "flipped-180", "flipped-270"};
    std::int32_t number = 0;
    return QLatin1String(names.at(
        parseOutputTransformValue(QJsonValue::fromVariant(transform), number) ? static_cast<std::size_t>(number) : 0));
}

QVariantMap ScreensDomain::normalizeSavedOutput(const QVariantMap& raw)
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

QJsonObject ScreensDomain::mergeEntryJson(const QJsonObject& base, const QVariantMap& normalized)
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

QJsonObject ScreensDomain::replacedEntryJson(const QJsonObject& base, const QVariantMap& normalized)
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

bool ScreensDomain::matchesSavedOutputKey(const QVariantMap& a, const QVariantMap& b)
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

double ScreensDomain::normalizeSdrBrightness(double nits)
{
    if (!std::isfinite(nits)) {
        return kDefaultSdrNits;
    }
    return std::clamp(nits, kMinSdrNits, kMaxSdrNits);
}

} // namespace Phosphor::ControlModule
