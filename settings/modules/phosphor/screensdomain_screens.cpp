// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The connected screens of ScreensDomain: the changes of the user, the question whether to keep them, and the saved
// arrangements. screensdomain.cpp reads and writes config.json.

#include "screensdomain.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"
#include "screenentries.h"

#include <PhosphorIpc/IpcClient.h>

#include <QCoreApplication>
#include <QStringList>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iterator>
#include <utility>

namespace Phosphor::ControlModule {

namespace {

constexpr int ConfirmSeconds = 15;
/// How long the event of the old state can take after the time is over
constexpr int WentBackSeconds = 3;
constexpr int MaxProfileName = 64;

// The settings of an entry that change the picture or its place. Phosphor shows them before the file gets them.
constexpr std::array PictureKeys{"enabled", "mirrorOf", "width", "height",    "refreshMilliHz",
                                 "x",       "y",        "scale", "transform", "primary"};
constexpr std::array RefreshKeys{"vrr", "directScanout", "vfrIdle"};
constexpr std::array ColorKeys{"hdr", "sdrBrightnessNits", "hdrMinLuminance", "hdrMaxLuminance"};
constexpr std::array IdentityKeys{"name", "make", "model", "serial"};

[[nodiscard]] bool isOneOf(const auto& keys, const QString& key)
{
    return std::ranges::any_of(keys, [&key](const char* name) {
        return key == QLatin1String(name);
    });
}

[[nodiscard]] bool hasOneOf(const QVariantMap& values, const auto& keys)
{
    return std::ranges::any_of(keys, [&values](const char* name) {
        return values.value(QLatin1String(name)).isValid();
    });
}

/// The user changed one of @p keys, or takes it out of the entry.
[[nodiscard]] bool editsOneOf(const QVariantMap& edits, const auto& keys)
{
    return std::ranges::any_of(keys, [&edits](const char* name) {
        return edits.contains(QLatin1String(name));
    });
}

/// The rule for new screens counts no longer when an entry has a setting other than `nightLight`.
[[nodiscard]] bool isFullEntry(const QVariantMap& entry)
{
    return std::ranges::any_of(entry.keys(), [](const QString& key) {
        return !isOneOf(IdentityKeys, key) && key != QLatin1String("nightLight");
    });
}

[[nodiscard]] bool isSameScale(double a, double b)
{
    return std::abs(a - b) < 1e-3;
}

[[nodiscard]] bool isSameValue(const QVariant& a, const QVariant& b)
{
    if (!a.isValid() || !b.isValid()) {
        return a.isValid() == b.isValid();
    }
    if (a.metaType().id() == QMetaType::Double || b.metaType().id() == QMetaType::Double) {
        return isSameScale(a.toDouble(), b.toDouble());
    }
    return a == b;
}

[[nodiscard]] QString nameOf(const QVariantMap& screen)
{
    return screen.value(QLatin1String("name")).toString();
}

[[nodiscard]] QString notConnected()
{
    return QCoreApplication::translate("phosphor", "Phosphor is not connected.");
}

/// The request failed because the connection ended. connectedChanged() comes after this answer and ends the step.
[[nodiscard]] bool isConnectionEnd(const PhosphorIpc::IpcReply& reply)
{
    return reply.fromClient
        && (reply.errorCode == QLatin1String(PhosphorIpc::ClientErrorCode::ConnectionClosed)
            || reply.errorCode == QLatin1String(PhosphorIpc::ClientErrorCode::NotConnected));
}

} // namespace

ScreensDomain::ScreensDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc, QObject* parent)
    : StagingDomain(parent)
    , m_store(store)
    , m_ipc(ipc)
{
    QString error;
    DisplayState initial;
    if (loadFromStore(initial, error)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    m_confirmTimer.setInterval(std::chrono::seconds(1));
    connect(&m_confirmTimer, &QTimer::timeout, this, &ScreensDomain::countDown);

    if (m_store) {
        connect(m_store, &PhosphorConfigStore::fileWritten, this, [this](const QString& section) {
            if (section == QLatin1String("outputs")) {
                followFile();
            }
        });
    }
    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this] {
            if (!isIpcConnected()) {
                ++m_refreshGen;
                if (std::exchange(m_isApplyDue, false)) {
                    Q_EMIT applyResult(false, notConnected());
                }
                if (m_step == Step::Reading && !m_usedArrangement.isEmpty()) {
                    endArrangement();
                } else if (m_step == Step::Reading || (m_step == Step::Keeping && m_usedArrangement.isEmpty())) {
                    // The user kept the change, or has the old state. Only the file is left.
                    writeFile();
                } else if (m_step != Step::Idle) {
                    finish(false, notConnected());
                }
                m_connected.clear();
                pruneEdits();
                publish();
            } else {
                // The events of Phosphor did not come while there was no connection.
                followFile();
                DisplayState inFile;
                QString error;
                if (loadFromStore(inFile, error) && inFile.activeDisplayProfile != m_saved.activeDisplayProfile) {
                    readArrangementInUse();
                }
            }
            Q_EMIT ipcConnectedChanged();
            refreshScreens();
        });
        connect(m_ipc, &PhosphorIpcBridge::eventReceived, this,
                [this](const QString& target, const QString& signalName, const QJsonArray&) {
                    const bool isOutputs = target == QLatin1String("outputs");
                    if (!isOutputs && target != QLatin1String("config")) {
                        return;
                    }
                    if (isOutputs && signalName == QLatin1String("configurationReverted")
                        && (m_step == Step::Asking || m_step == Step::GoingBack)) {
                        onWentBack();
                        return;
                    }
                    if (signalName == QLatin1String("profileChanged") || signalName == QLatin1String("reloaded")) {
                        followFile();
                    }
                    refreshScreens();
                });
        refreshScreens();
    }
    publish();
}

bool ScreensDomain::isIpcConnected() const noexcept
{
    return !m_ipc.isNull() && m_ipc->isConnected();
}

QVariantList ScreensDomain::screens() const
{
    return m_shownScreens;
}

QVariantList ScreensDomain::savedScreens() const
{
    return m_shownSavedScreens;
}

QVariantList ScreensDomain::arrangements() const
{
    return m_shownArrangements;
}

int ScreensDomain::confirmSeconds() const noexcept
{
    return m_confirmSeconds;
}

bool ScreensDomain::isQuestionShown() const noexcept
{
    return m_questionShown;
}

void ScreensDomain::setQuestionShown(bool shown)
{
    if (std::exchange(m_questionShown, shown) != shown) {
        Q_EMIT questionShownChanged();
    }
}

QString ScreensDomain::actionError() const
{
    return m_actionError;
}

bool ScreensDomain::isDirty() const
{
    return m_dirty;
}

bool ScreensDomain::supportsReset() const
{
    return true;
}

void ScreensDomain::refreshScreens()
{
    if (!isIpcConnected()) {
        return;
    }
    const quint64 gen = ++m_refreshGen;
    const QPointer<ScreensDomain> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("list"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || gen != guard->m_refreshGen) {
                        return;
                    }
                    guard->setConnectedScreens(!reply.isError() && reply.result.isArray()
                                                   ? reply.result.toArray().toVariantList()
                                                   : guard->m_connected);
                });
}

void ScreensDomain::setConnectedScreens(const QVariantList& screens)
{
    m_connected = screens;
    if (m_step == Step::Reading && !m_usedArrangement.isEmpty()) {
        endArrangement();
        return;
    }
    if (m_step == Step::Reading) {
        writeFile();
        return;
    }
    pruneEdits();
    publish();
}

QList<ScreensDomain::SavedOutputEntry>& ScreensDomain::entriesInUse(DisplayState& state)
{
    const auto profile =
        std::ranges::find(state.displayProfiles, state.activeDisplayProfile, &DisplayProfileEntry::name);
    return profile == state.displayProfiles.end() ? state.savedOutputs : profile->outputs;
}

const QList<ScreensDomain::SavedOutputEntry>& ScreensDomain::entriesInUse(const DisplayState& state)
{
    const auto profile =
        std::ranges::find(state.displayProfiles, state.activeDisplayProfile, &DisplayProfileEntry::name);
    return profile == state.displayProfiles.end() ? state.savedOutputs : profile->outputs;
}

QVariantMap ScreensDomain::connectedScreen(const QString& name) const
{
    for (const QVariant& item : m_connected) {
        if (const QVariantMap live = item.toMap(); !name.isEmpty() && nameOf(live) == name) {
            return live;
        }
    }
    return {};
}

QVariantMap ScreensDomain::entryOf(const QVariantMap& live) const
{
    const QList<SavedOutputEntry>& entries = entriesInUse(m_staged);
    QList<ScreenIdentity> identities;
    for (const SavedOutputEntry& entry : entries) {
        identities.append(screenIdentityOf(entry.normalized));
    }
    const qsizetype index = matchingScreenEntry(identities, screenIdentityOf(live));
    return index < 0 ? QVariantMap() : entries.at(index).normalized;
}

QVariant ScreensDomain::uneditedValue(const QVariantMap& live, const QVariantMap& entry, const QString& key) const
{
    const auto liveText = [&live](QLatin1StringView name) {
        const QString text = live.value(name).toString().trimmed();
        return text.isEmpty() ? QVariant() : QVariant(text);
    };
    if (key == QLatin1String("enabled")) {
        return live.value(key, true).toBool();
    }
    if (key == QLatin1String("primary")) {
        return live.value(key).toBool() ? QVariant(true) : QVariant();
    }
    if (key == QLatin1String("mirrorOf")) {
        return liveText(QLatin1StringView("mirrorOf"));
    }
    if (key == QLatin1String("width")) {
        return live.value(QLatin1String("pixelWidth")).toInt();
    }
    if (key == QLatin1String("height")) {
        return live.value(QLatin1String("pixelHeight")).toInt();
    }
    if (key == QLatin1String("refreshMilliHz") || key == QLatin1String("x") || key == QLatin1String("y")) {
        return live.value(key).toInt();
    }
    if (key == QLatin1String("transform")) {
        return normalizeTransform(live.value(key, QStringLiteral("normal")));
    }
    if (key == QLatin1String("scale")) {
        const double scale = live.value(key, 1.0).toDouble();
        const double automatic = !isFullEntry(entry) && m_saved.fallbackScale > 0.0 ? m_saved.fallbackScale : 1.0;
        return !entry.contains(key) && isSameScale(scale, automatic) ? QVariant() : QVariant(scale);
    }
    return entry.value(key);
}

QVariantMap ScreensDomain::shownScreen(const QVariantMap& live) const
{
    const QVariantMap entry = entryOf(live);
    const QVariantMap edits = m_edits.value(nameOf(live));
    const auto value = [&](QLatin1StringView key) {
        const auto edited = edits.constFind(key);
        return edited != edits.cend() ? *edited : uneditedValue(live, entry, key);
    };
    QVariantMap shown = live;
    shown.insert(QStringLiteral("enabled"), value(QLatin1StringView("enabled")));
    const bool choosesPrimary = std::ranges::any_of(m_edits, [](const QVariantMap& other) {
        return other.contains(QLatin1String("primary"));
    });
    shown.insert(QStringLiteral("primary"),
                 choosesPrimary ? edits.contains(QLatin1String("primary"))
                                : value(QLatin1StringView("primary")).toBool());
    shown.insert(QStringLiteral("mirrorOf"), value(QLatin1StringView("mirrorOf")).toString());
    const int pixelWidth = value(QLatin1StringView("width")).toInt();
    const int pixelHeight = value(QLatin1StringView("height")).toInt();
    shown.insert(QStringLiteral("pixelWidth"), pixelWidth);
    shown.insert(QStringLiteral("pixelHeight"), pixelHeight);
    for (const QLatin1StringView key :
         {QLatin1StringView("refreshMilliHz"), QLatin1StringView("x"), QLatin1StringView("y")}) {
        shown.insert(key, value(key));
    }
    const QString transform = value(QLatin1StringView("transform")).toString();
    shown.insert(QStringLiteral("transform"), transform);
    const QVariant ownScale = value(QLatin1StringView("scale"));
    const double automaticScale = !isFullEntry(entry) && m_saved.fallbackScale > 0.0 ? m_saved.fallbackScale : 1.0;
    const double scale = ownScale.isValid() ? ownScale.toDouble() : automaticScale;
    shown.insert(QStringLiteral("scale"), scale);
    shown.insert(QStringLiteral("automaticScale"), !ownScale.isValid());
    if (editsOneOf(edits, std::array{"width", "height", "scale", "transform"}) && pixelWidth > 0 && pixelHeight > 0) {
        int width = static_cast<int>(std::lround(pixelWidth / scale));
        int height = static_cast<int>(std::lround(pixelHeight / scale));
        if (transform.endsWith(QLatin1String("90")) || transform.endsWith(QLatin1String("270"))) {
            std::swap(width, height);
        }
        shown.insert(QStringLiteral("width"), width);
        shown.insert(QStringLiteral("height"), height);
    }

    const auto setting = [&](QLatin1StringView key, const QVariant& forAll) {
        QVariant own = value(key);
        if (!own.isValid() && !isFullEntry(entry)) {
            own = m_staged.fallbackValues.value(key);
        }
        return own.isValid() ? own : forAll;
    };
    shown.insert(QStringLiteral("vrr"), setting(QLatin1StringView("vrr"), m_staged.vrrMode));
    shown.insert(QStringLiteral("directScanout"), setting(QLatin1StringView("directScanout"), m_staged.directScanout));
    shown.insert(QStringLiteral("vfrIdle"), setting(QLatin1StringView("vfrIdle"), m_staged.vfrIdle));
    shown.insert(QStringLiteral("hdr"), setting(QLatin1StringView("hdr"), m_staged.hdr));
    shown.insert(QStringLiteral("sdrBrightnessNits"),
                 setting(QLatin1StringView("sdrBrightnessNits"), m_staged.sdrBrightnessNits));
    shown.insert(
        QStringLiteral("hdrMinLuminance"),
        setting(QLatin1StringView("hdrMinLuminance"), live.value(QLatin1String("hdrMinLuminanceNits")).toDouble()));
    shown.insert(
        QStringLiteral("hdrMaxLuminance"),
        setting(QLatin1StringView("hdrMaxLuminance"), live.value(QLatin1String("hdrMaxLuminanceNits")).toDouble()));

    QVariantMap own = entry;
    own.insert(edits);
    shown.insert(QStringLiteral("ownRefresh"), hasOneOf(own, RefreshKeys));
    shown.insert(QStringLiteral("ownColor"), hasOneOf(own, ColorKeys));
    return shown;
}

void ScreensDomain::edit(const QString& name, const QVariantMap& values)
{
    // The question is about the changes as Phosphor shows them now.
    if (m_step != Step::Idle || connectedScreen(name).isEmpty()) {
        return;
    }
    if (values.contains(QLatin1String("primary"))) {
        for (QVariantMap& edits : m_edits) {
            edits.remove(QStringLiteral("primary"));
        }
    }
    m_edits[name].insert(values);
    pruneEdits();
    publish();
}

void ScreensDomain::pruneEdits()
{
    if (m_step != Step::Idle) {
        return;
    }
    m_edits.removeIf([this](const std::pair<const QString&, QVariantMap&>& item) {
        const QVariantMap live = connectedScreen(item.first);
        if (live.isEmpty()) {
            return true;
        }
        const QVariantMap entry = entryOf(live);
        item.second.removeIf([&](const std::pair<const QString&, QVariant&>& value) {
            return isSameValue(uneditedValue(live, entry, value.first), value.second);
        });
        return item.second.isEmpty();
    });
}

void ScreensDomain::dropArrangementEdits()
{
    for (QVariantMap& edits : m_edits) {
        edits.removeIf([](const std::pair<const QString&, QVariant&>& value) {
            return isOneOf(PictureKeys, value.first);
        });
    }
    m_edits.removeIf([](const std::pair<const QString&, QVariantMap&>& item) {
        return item.second.isEmpty();
    });
}

void ScreensDomain::setPrimaryScreen(const QString& name)
{
    edit(name, {{QStringLiteral("primary"), true}});
}

void ScreensDomain::setScreenEnabled(const QString& name, bool enabled)
{
    edit(name, {{QStringLiteral("enabled"), enabled}});
}

void ScreensDomain::setScreenMode(const QString& name, int width, int height, int refreshMilliHz)
{
    edit(name,
         {{QStringLiteral("width"), width},
          {QStringLiteral("height"), height},
          {QStringLiteral("refreshMilliHz"), refreshMilliHz}});
}

void ScreensDomain::setScreenScale(const QString& name, double scale)
{
    const bool isAutomatic = !std::isfinite(scale) || scale <= 0.0;
    edit(name, {{QStringLiteral("scale"), isAutomatic ? QVariant() : QVariant(std::clamp(scale, 0.1, 16.0))}});
}

void ScreensDomain::setScreenTransform(const QString& name, const QString& transform)
{
    edit(name, {{QStringLiteral("transform"), normalizeTransform(transform)}});
}

void ScreensDomain::setScreenPosition(const QString& name, int x, int y)
{
    edit(name, {{QStringLiteral("x"), x}, {QStringLiteral("y"), y}});
}

void ScreensDomain::setScreenMirror(const QString& name, const QString& source)
{
    const QVariantMap live = connectedScreen(name);
    const QString wanted = source.trimmed();
    QVariantMap values{{QStringLiteral("mirrorOf"), wanted.isEmpty() ? QVariant() : QVariant(wanted)}};
    if (wanted.isEmpty() && !live.value(QLatin1String("mirrorOf")).toString().isEmpty()) {
        // A mirror has the place of its source. It goes to the right of all screens, and the user can move it.
        int right = 0;
        for (const QVariant& item : std::as_const(m_shownScreens)) {
            const QVariantMap other = item.toMap();
            if (nameOf(other) != name && other.value(QLatin1String("enabled")).toBool()) {
                right = std::max(right,
                                 other.value(QLatin1String("x")).toInt() + other.value(QLatin1String("width")).toInt());
            }
        }
        values.insert(QStringLiteral("x"), right);
        values.insert(QStringLiteral("y"), live.value(QLatin1String("y")).toInt());
    }
    edit(name, values);
}

void ScreensDomain::setScreenVrr(const QString& name, const QString& mode)
{
    edit(name, {{QStringLiteral("vrr"), normalizeVrrMode(mode)}});
}

void ScreensDomain::setScreenDirectScanout(const QString& name, bool enabled)
{
    edit(name, {{QStringLiteral("directScanout"), enabled}});
}

void ScreensDomain::setScreenVfrIdle(const QString& name, bool enabled)
{
    edit(name, {{QStringLiteral("vfrIdle"), enabled}});
}

void ScreensDomain::setScreenHdr(const QString& name, bool enabled)
{
    edit(name, {{QStringLiteral("hdr"), enabled}});
}

void ScreensDomain::setScreenSdrBrightness(const QString& name, double nits)
{
    edit(name, {{QStringLiteral("sdrBrightnessNits"), normalizeSdrBrightness(nits)}});
}

void ScreensDomain::setScreenLuminance(const QString& name, double minimum, double maximum)
{
    edit(name,
         {{QStringLiteral("hdrMinLuminance"), std::clamp(minimum, 0.0, 100.0)},
          {QStringLiteral("hdrMaxLuminance"), std::clamp(maximum, 0.0, 10000.0)}});
}

void ScreensDomain::resetScreenRefresh(const QString& name)
{
    QVariantMap values;
    for (const char* key : RefreshKeys) {
        values.insert(QLatin1String(key), QVariant());
    }
    edit(name, values);
}

void ScreensDomain::resetScreenColor(const QString& name)
{
    QVariantMap values;
    for (const char* key : ColorKeys) {
        values.insert(QLatin1String(key), QVariant());
    }
    edit(name, values);
}

void ScreensDomain::addScreenMode(const QString& name, int width, int height, int refreshMilliHz)
{
    if (!isIpcConnected()) {
        setActionError(notConnected());
        return;
    }
    const QVariantMap mode{{QStringLiteral("width"), width},
                           {QStringLiteral("height"), height},
                           {QStringLiteral("refreshMilliHz"), refreshMilliHz}};
    const QPointer<ScreensDomain> guard(this);
    m_ipc->call(
        QStringLiteral("outputs"), QStringLiteral("addCustomMode"), {name, width, height, refreshMilliHz},
        [guard, name, mode](const PhosphorIpc::IpcReply& reply) {
            if (!guard) {
                return;
            }
            if (reply.isError()) {
                guard->setActionError(reply.errorMessage);
                return;
            }
            guard->setActionError(QString());
            const QString key = QStringLiteral("customModes");
            const QVariantMap edits = guard->m_edits.value(name);
            QVariantList modes =
                (edits.contains(key) ? edits : guard->entryOf(guard->connectedScreen(name))).value(key).toList();
            if (!modes.contains(mode)) {
                modes.append(mode);
            }
            guard->edit(name, {{key, modes}});
            guard->refreshScreens();
        });
}

bool ScreensDomain::removeSavedScreen(int index)
{
    if (index < 0 || index >= m_staged.savedOutputs.size()) {
        return false;
    }
    DisplayState next = m_staged;
    next.savedOutputs.removeAt(index);
    setStaged(next);
    return true;
}

bool ScreensDomain::saveArrangement(const QString& name)
{
    const QString wanted = name.trimmed();
    if (wanted.isEmpty() || wanted.size() > MaxProfileName || m_step != Step::Idle) {
        return false;
    }
    const auto replaced = std::ranges::find(m_staged.displayProfiles, wanted, &DisplayProfileEntry::name);
    QList<SavedOutputEntry> known =
        replaced == m_staged.displayProfiles.cend() ? QList<SavedOutputEntry>() : replaced->outputs;
    known.append(entriesInUse(m_staged));
    QList<SavedOutputEntry> entries;
    // The changes of the user stay changes: they go into this arrangement when the user keeps them.
    for (const QVariant& item : std::as_const(m_connected)) {
        QVariantMap values = normalizeSavedOutput(snapshotLiveOutput(item.toMap()));
        if (values.isEmpty()) {
            continue;
        }
        QJsonObject base;
        const auto old = std::ranges::find_if(known, [&values](const SavedOutputEntry& entry) {
            return matchesSavedOutputKey(entry.normalized, values);
        });
        if (old != known.cend()) {
            base = old->rawObject;
            if (old->normalized.contains(QLatin1String("customModes"))) {
                values.insert(QStringLiteral("customModes"), old->normalized.value(QLatin1String("customModes")));
            }
        }
        entries.append(SavedOutputEntry{values, replacedEntryJson(base, values)});
    }
    if (m_connected.isEmpty()) {
        for (const SavedOutputEntry& entry : entriesInUse(m_staged)) {
            entries.append(SavedOutputEntry{entry.normalized, replacedEntryJson(entry.rawObject, entry.normalized)});
        }
    }

    DisplayState next = m_staged;
    auto profile = std::ranges::find(next.displayProfiles, wanted, &DisplayProfileEntry::name);
    if (profile == next.displayProfiles.end()) {
        next.displayProfiles.append(DisplayProfileEntry{.name = wanted, .outputs = {}, .rawObject = {}});
        profile = std::prev(next.displayProfiles.end());
    }
    profile->outputs = std::move(entries);
    next.activeDisplayProfile = wanted;
    setStaged(next);
    return true;
}

bool ScreensDomain::renameArrangement(const QString& name, const QString& newName)
{
    const QString wanted = newName.trimmed();
    DisplayState next = m_staged;
    const auto profile = std::ranges::find(next.displayProfiles, name, &DisplayProfileEntry::name);
    if (profile == next.displayProfiles.end() || wanted.isEmpty() || wanted.size() > MaxProfileName
        || m_step != Step::Idle) {
        return false;
    }
    if (wanted != name && std::ranges::contains(next.displayProfiles, wanted, &DisplayProfileEntry::name)) {
        return false;
    }
    profile->name = wanted;
    if (next.activeDisplayProfile == name) {
        next.activeDisplayProfile = wanted;
    }
    setStaged(next);
    return true;
}

QList<ScreensDomain::SavedOutputEntry> ScreensDomain::withPictureOf(QList<SavedOutputEntry> entries,
                                                                    const QList<SavedOutputEntry>& arrangement) const
{
    struct Screen
    {
        ScreenIdentity identity;
        QVariantMap values;
        bool isConnected = false;
    };
    QList<ScreenIdentity> known;
    for (const SavedOutputEntry& entry : arrangement) {
        known.append(screenIdentityOf(entry.normalized));
    }
    QList<Screen> screens;
    QList<qsizetype> used;
    for (const QVariant& item : std::as_const(m_connected)) {
        const ScreenIdentity identity = screenIdentityOf(item.toMap());
        const qsizetype index = matchingScreenEntry(known, identity);
        used.append(index);
        QVariantMap values = index < 0 ? QVariantMap() : arrangement.at(index).normalized;
        const QVariantMap live = normalizeSavedOutput(snapshotLiveOutput(item.toMap()));
        for (const char* key : PictureKeys) {
            values.remove(QLatin1String(key));
            if (live.contains(QLatin1String(key))) {
                values.insert(QLatin1String(key), live.value(QLatin1String(key)));
            }
        }
        screens.append({identity, values, true});
    }
    for (qsizetype i = 0; i < arrangement.size(); ++i) {
        if (!used.contains(i)) {
            screens.append({known.at(i), arrangement.at(i).normalized});
        }
    }

    QList<ScreenIdentity> all;
    for (const Screen& screen : std::as_const(screens)) {
        all.append(screen.identity);
    }
    for (SavedOutputEntry& entry : entries) {
        // The screens that are connected, or the arrangement, have the primary one.
        QVariantMap values = entry.normalized;
        if (!screens.isEmpty() && values.remove(QStringLiteral("primary")) > 0) {
            entry = SavedOutputEntry{values, replacedEntryJson(entry.rawObject, values)};
        }
    }
    QList<qsizetype> taken;
    for (const Screen& screen : std::as_const(screens)) {
        QList<ScreenIdentity> identities;
        for (const SavedOutputEntry& entry : std::as_const(entries)) {
            identities.append(screenIdentityOf(entry.normalized));
        }
        ScreenEntryPlace place = screenEntryPlace(identities, screen.identity, all);
        if (!screen.isConnected && taken.contains(place.index)) {
            // The entry is for a connected screen now. Another monitor at the same connector needs its own.
            if (identities.at(place.index) == screen.identity) {
                continue;
            }
            place = ScreenEntryPlace{.index = -1, .sharedIndex = -1, .identity = screen.identity};
        }
        if (screen.isConnected) {
            taken.append(place.index < 0 ? entries.size() : place.index);
        }
        const ScreenIdentity identity = place.index < 0 ? place.identity : identities.at(place.index);
        // The list keeps what it has for a screen that the arrangement does not have.
        QVariantMap values = screen.values;
        if (place.index >= 0 && screen.isConnected && matchingScreenEntry(known, screen.identity) < 0) {
            values = entries.at(place.index).normalized;
            for (const char* key : PictureKeys) {
                values.remove(QLatin1String(key));
            }
            values.insert(screen.values);
        }
        const qsizetype shownIndex = matchingScreenEntry(known, screen.identity);
        const bool wasFull = (place.index >= 0 && isFullEntry(entries.at(place.index).normalized))
            || (shownIndex >= 0 && isFullEntry(arrangement.at(shownIndex).normalized));
        if (screen.isConnected && !wasFull) {
            // The rule for new screens ends for this screen, so its values go into the entry.
            for (const auto& [key, value] : m_staged.fallbackValues.asKeyValueRange()) {
                if (!values.contains(key)) {
                    values.insert(key, value);
                }
            }
        }
        for (const auto& [key, text] : {std::pair{"name", identity.name}, std::pair{"make", identity.make},
                                        std::pair{"model", identity.model}, std::pair{"serial", identity.serial}}) {
            values.remove(QLatin1String(key));
            if (!text.isEmpty()) {
                values.insert(QLatin1String(key), text);
            }
        }
        if (place.index >= 0) {
            SavedOutputEntry& entry = entries[place.index];
            entry = SavedOutputEntry{values, replacedEntryJson(entry.rawObject, values)};
        } else {
            entries.append(SavedOutputEntry{values, replacedEntryJson(QJsonObject{}, values)});
        }
    }
    return entries;
}

bool ScreensDomain::removeArrangement(const QString& name)
{
    DisplayState next = m_staged;
    const auto profile = std::ranges::find(next.displayProfiles, name, &DisplayProfileEntry::name);
    if (profile == next.displayProfiles.end() || m_step != Step::Idle) {
        return false;
    }
    const QList<SavedOutputEntry> outputs = profile->outputs;
    next.displayProfiles.erase(profile);
    if (next.activeDisplayProfile == name) {
        next.activeDisplayProfile.clear();
        next.savedOutputs = withPictureOf(next.savedOutputs, outputs);
    }
    setStaged(next);
    return true;
}

bool ScreensDomain::isUsable(const DisplayProfileEntry& profile) const
{
    return isIpcConnected() && m_saved.displayProfiles.contains(profile);
}

void ScreensDomain::useArrangement(const QString& name)
{
    const auto profile = std::ranges::find(m_staged.displayProfiles, name, &DisplayProfileEntry::name);
    if (profile == m_staged.displayProfiles.cend() || m_step != Step::Idle || !isUsable(*profile)) {
        return;
    }
    setActionError(QString());
    m_usedArrangement = name;
    m_step = Step::Changing;
    const quint64 gen = ++m_stepGen;
    const QPointer<ScreensDomain> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("applyProfile"), {name, ConfirmSeconds},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (guard && gen == guard->m_stepGen) {
                        guard->startAsking(reply);
                    }
                });
}

QJsonArray ScreensDomain::arrangementChanges() const
{
    QJsonArray changes;
    for (const QVariant& item : m_connected) {
        const QVariantMap live = item.toMap();
        const QString name = nameOf(live);
        const QVariantMap edits = m_edits.value(name);
        if (!editsOneOf(edits, PictureKeys)) {
            continue;
        }
        const QVariantMap shown = shownScreen(live);
        const auto jsonOf = [&shown](QLatin1StringView key) {
            return QJsonValue::fromVariant(shown.value(key));
        };
        QJsonObject change{{QStringLiteral("output"), name}};
        if (edits.contains(QLatin1String("enabled"))) {
            change.insert(QLatin1StringView("enabled"), jsonOf(QLatin1StringView("enabled")));
        }
        if (shown.value(QLatin1String("enabled")).toBool()) {
            if (editsOneOf(edits, std::array{"width", "height", "refreshMilliHz"})) {
                change.insert(
                    QLatin1StringView("mode"),
                    QJsonObject{{QStringLiteral("width"), jsonOf(QLatin1StringView("pixelWidth"))},
                                {QStringLiteral("height"), jsonOf(QLatin1StringView("pixelHeight"))},
                                {QStringLiteral("refreshMilliHz"), jsonOf(QLatin1StringView("refreshMilliHz"))}});
            }
            const double scale = shown.value(QLatin1String("scale")).toDouble();
            if (!isSameScale(scale, live.value(QLatin1String("scale"), 1.0).toDouble())) {
                change.insert(QLatin1StringView("scale"), scale);
            }
            if (edits.contains(QLatin1String("transform"))) {
                change.insert(QLatin1StringView("transform"), jsonOf(QLatin1StringView("transform")));
            }
            const bool isMirror = !shown.value(QLatin1String("mirrorOf")).toString().isEmpty();
            if (edits.contains(QLatin1String("mirrorOf"))) {
                change.insert(QLatin1StringView("mirror"), jsonOf(QLatin1StringView("mirrorOf")));
            }
            if (!isMirror && editsOneOf(edits, std::array{"x", "y"})) {
                change.insert(QLatin1StringView("position"),
                              QJsonObject{{QStringLiteral("x"), jsonOf(QLatin1StringView("x"))},
                                          {QStringLiteral("y"), jsonOf(QLatin1StringView("y"))}});
            }
            if (edits.contains(QLatin1String("primary"))) {
                change.insert(QLatin1StringView("primary"), true);
            }
        }
        if (change.size() > 1) {
            changes.append(change);
        }
    }
    return changes;
}

ScreensDomain::DisplayState ScreensDomain::stateWithEdits() const
{
    DisplayState next = m_staged;
    if (m_edits.isEmpty()) {
        return next;
    }
    QList<ScreenIdentity> connected;
    for (const QVariant& item : m_connected) {
        connected.append(screenIdentityOf(item.toMap()));
    }
    // Each screen gets its place when one screen gets another place or size. Without one, Phosphor puts it beside the
    // others at the next start.
    const bool isArranged = std::ranges::any_of(m_edits, [](const QVariantMap& edits) {
        return editsOneOf(edits, std::array{"enabled", "mirrorOf", "width", "height", "x", "y", "scale", "transform"});
    });

    QList<SavedOutputEntry>& entries = entriesInUse(next);
    const auto placeOf = [&entries, &connected](const ScreenIdentity& screen) {
        QList<ScreenIdentity> identities;
        for (const SavedOutputEntry& entry : std::as_const(entries)) {
            identities.append(screenIdentityOf(entry.normalized));
        }
        return screenEntryPlace(identities, screen, connected);
    };
    const auto replace = [&entries](qsizetype index, const QVariantMap& values) {
        SavedOutputEntry& entry = entries[index];
        if (entry.normalized != values) {
            entry = SavedOutputEntry{values, replacedEntryJson(entry.rawObject, values)};
        }
    };

    for (const QVariant& item : m_connected) {
        const QVariantMap live = item.toMap();
        const QVariantMap edits = m_edits.value(nameOf(live));
        const QVariantMap shown = shownScreen(live);
        const bool isOn = shown.value(QLatin1String("enabled")).toBool();
        if (edits.isEmpty() && !(isArranged && isOn)) {
            continue;
        }
        const ScreenEntryPlace place = placeOf(screenIdentityOf(live));
        QVariantMap values;
        if (place.index >= 0) {
            values = entries.at(place.index).normalized;
        } else {
            if (place.sharedIndex >= 0) {
                // The entry of the equal screen counted for this one too, so its settings stay.
                values = entries.at(place.sharedIndex).normalized;
                for (const char* key : {"make", "model", "serial", "x", "y", "primary", "mirrorOf"}) {
                    values.remove(QLatin1String(key));
                }
            }
            values.insert(QStringLiteral("name"), place.identity.name);
            const auto insertText = [&values](const QString& key, const QString& text) {
                if (!text.isEmpty()) {
                    values.insert(key, text);
                }
            };
            insertText(QStringLiteral("make"), place.identity.make);
            insertText(QStringLiteral("model"), place.identity.model);
            insertText(QStringLiteral("serial"), place.identity.serial);
        }

        const bool wasFull = isFullEntry(values);
        for (const auto& [key, value] : edits.asKeyValueRange()) {
            if (isOneOf(PictureKeys, key)) {
                continue;
            }
            if (value.isValid()) {
                values.insert(key, value);
            } else {
                values.remove(key);
            }
        }
        if (!wasFull) {
            // The rule for new screens ends for this screen, so its values go into the entry.
            for (const auto& [key, value] : m_staged.fallbackValues.asKeyValueRange()) {
                if (!edits.contains(key) && !values.contains(key)) {
                    values.insert(key, value);
                }
            }
        }

        if (edits.isEmpty() && place.index >= 0 && wasFull) {
            // Only the place counts. The rest of the entry can be newer than what the screen shows.
            if (!values.contains(QLatin1String("mirrorOf"))
                && shown.value(QLatin1String("mirrorOf")).toString().isEmpty()) {
                values.insert(QStringLiteral("x"), shown.value(QLatin1String("x")));
                values.insert(QStringLiteral("y"), shown.value(QLatin1String("y")));
            }
            replace(place.index, normalizeSavedOutput(values));
            continue;
        }

        // Phosphor applies all of a changed entry, so each setting of the picture that it has must be the present one.
        const auto before = m_entriesBefore.constFind(nameOf(live));
        const auto isNewer = [&](QLatin1StringView key) {
            return before != m_entriesBefore.cend() && !edits.contains(key)
                && !isSameValue(before->value(key), values.value(key));
        };
        const auto isWritten = [&](QLatin1StringView key) {
            return edits.contains(key) || (values.contains(key) && !isNewer(key));
        };
        if (isWritten(QLatin1StringView("enabled"))) {
            values.insert(QStringLiteral("enabled"), isOn);
        }
        if (isOn) {
            // The three are one mode.
            const bool isModeNewer = !editsOneOf(edits, std::array{"width", "height", "refreshMilliHz"})
                && (isNewer(QLatin1StringView("width")) || isNewer(QLatin1StringView("height"))
                    || isNewer(QLatin1StringView("refreshMilliHz")));
            if (isModeNewer) {
                // The entry has the newer mode.
            } else if (isWritten(QLatin1StringView("width")) || isWritten(QLatin1StringView("height"))
                       || edits.contains(QLatin1String("refreshMilliHz"))) {
                values.insert(QStringLiteral("width"), shown.value(QLatin1String("pixelWidth")));
                values.insert(QStringLiteral("height"), shown.value(QLatin1String("pixelHeight")));
                if (isWritten(QLatin1StringView("refreshMilliHz"))
                    || editsOneOf(edits, std::array{"width", "height", "refreshMilliHz"})) {
                    values.insert(QStringLiteral("refreshMilliHz"), shown.value(QLatin1String("refreshMilliHz")));
                }
            }
            if (edits.contains(QLatin1String("scale")) && !edits.value(QLatin1String("scale")).isValid()) {
                values.remove(QStringLiteral("scale"));
            } else if (isWritten(QLatin1StringView("scale"))) {
                values.insert(QStringLiteral("scale"), shown.value(QLatin1String("scale")));
            }
            if (!wasFull && !values.contains(QLatin1String("scale"))
                && !isSameScale(shown.value(QLatin1String("scale")).toDouble(), 1.0)) {
                values.insert(QStringLiteral("scale"), shown.value(QLatin1String("scale")));
            }
            const QString transform = shown.value(QLatin1String("transform")).toString();
            if (isWritten(QLatin1StringView("transform")) || (!wasFull && transform != QLatin1String("normal"))) {
                values.insert(QStringLiteral("transform"), transform);
            }
            const QString mirrorOf = shown.value(QLatin1String("mirrorOf")).toString();
            if (isNewer(QLatin1StringView("mirrorOf"))) {
                // The entry has the newer source, or none.
            } else if (!mirrorOf.isEmpty()) {
                if (!wasFull || isWritten(QLatin1StringView("mirrorOf"))) {
                    values.insert(QStringLiteral("mirrorOf"), mirrorOf);
                }
            } else {
                values.remove(QStringLiteral("mirrorOf"));
                if (!wasFull || isArranged || values.contains(QLatin1String("x"))) {
                    values.insert(QStringLiteral("x"), shown.value(QLatin1String("x")));
                    values.insert(QStringLiteral("y"), shown.value(QLatin1String("y")));
                }
            }
        }
        values = normalizeSavedOutput(values);
        if (place.index >= 0) {
            replace(place.index, values);
        } else {
            entries.append(SavedOutputEntry{values, replacedEntryJson(QJsonObject{}, values)});
        }
    }

    const auto primary = std::ranges::find_if(m_edits, [](const QVariantMap& edits) {
        return edits.contains(QLatin1String("primary"));
    });
    if (primary != m_edits.cend()) {
        for (const ScreenIdentity& screen : std::as_const(connected)) {
            const qsizetype index = placeOf(screen).index;
            if (index < 0) {
                continue;
            }
            QVariantMap values = entries.at(index).normalized;
            if (screen.name == primary.key()) {
                values.insert(QStringLiteral("primary"), true);
            } else {
                values.remove(QStringLiteral("primary"));
            }
            replace(index, values);
        }
    }
    return next;
}

void ScreensDomain::apply()
{
    if (m_step != Step::Idle) {
        // An apply() that runs gives the result itself.
        m_isApplyDue = m_isApplyDue || !m_usedArrangement.isEmpty();
        return;
    }
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }
    const QJsonArray changes = arrangementChanges();
    if (changes.isEmpty() || !isIpcConnected()) {
        writeFile();
        return;
    }
    for (const QVariant& item : std::as_const(m_connected)) {
        m_entriesBefore.insert(nameOf(item.toMap()), entryOf(item.toMap()));
    }
    m_step = Step::Changing;
    const quint64 gen = ++m_stepGen;
    const QPointer<ScreensDomain> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("configure"), {changes, false, false, ConfirmSeconds},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (guard && gen == guard->m_stepGen) {
                        guard->startAsking(reply);
                    }
                });
}

void ScreensDomain::startAsking(const PhosphorIpc::IpcReply& reply)
{
    if (isConnectionEnd(reply)) {
        return;
    }
    if (reply.isError()) {
        finish(false, reply.errorMessage);
        return;
    }
    m_step = Step::Asking;
    setConfirmSeconds(reply.result.toObject().value(QLatin1String("revertsInSeconds")).toInt(ConfirmSeconds));
    m_confirmTimer.start();
    refreshScreens();
}

void ScreensDomain::countDown()
{
    if (m_step == Step::Asking && m_confirmSeconds > 1) {
        setConfirmSeconds(m_confirmSeconds - 1);
        return;
    }
    if (m_step == Step::Asking) {
        // Phosphor goes back now and tells it.
        m_step = Step::GoingBack;
        setConfirmSeconds(0);
        m_confirmTimer.start(std::chrono::seconds(WentBackSeconds));
        return;
    }
    if (m_step == Step::GoingBack) {
        onWentBack();
    }
}

void ScreensDomain::keepSettings()
{
    if (m_step != Step::Asking) {
        return;
    }
    m_confirmTimer.stop();
    m_step = Step::Keeping;
    m_isKept = true;
    setConfirmSeconds(0);
    const quint64 gen = ++m_stepGen;
    const QPointer<ScreensDomain> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("confirm"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || gen != guard->m_stepGen || isConnectionEnd(reply)) {
                        return;
                    }
                    if (reply.isError()) {
                        if (guard->m_usedArrangement.isEmpty()) {
                            guard->finish(false, reply.errorMessage);
                            return;
                        }
                        // Phosphor can still show the arrangement until the time ends. A save that waits needs the old
                        // picture.
                        guard->m_isKept = false;
                        guard->m_keepError = reply.errorMessage;
                        guard->m_step = Step::Asking;
                        guard->goBack();
                        return;
                    }
                    guard->m_step = Step::Reading;
                    guard->refreshScreens();
                });
}

void ScreensDomain::goBack()
{
    if (m_step != Step::Asking) {
        return;
    }
    m_step = Step::GoingBack;
    setConfirmSeconds(0);
    // Phosphor has the old state until the user confirms. A change of nothing only shortens the time.
    const QJsonObject nothing{{QStringLiteral("output"), nameOf(m_connected.value(0).toMap())}};
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("configure"), {QJsonArray{nothing}, false, false, 1}, {});
    m_confirmTimer.start(std::chrono::seconds(1 + WentBackSeconds));
}

void ScreensDomain::onWentBack()
{
    m_confirmTimer.stop();
    setConfirmSeconds(0);
    if (m_usedArrangement.isEmpty()) {
        dropArrangementEdits();
    }
    m_step = Step::Reading;
    refreshScreens();
}

void ScreensDomain::writeFile()
{
    const DisplayState next = stateWithEdits();
    QString error;
    const auto write = [this](const DisplayState& state) {
        return [this, &state](QJsonObject& root) {
            writeState(root, state);
        };
    };
    if (!(next == m_saved) && !m_store->saveChanges(write(m_saved), write(next), QStringLiteral("display"), error)) {
        if (m_isKept) {
            stageKeptPicture();
        }
        finish(false, error);
        return;
    }
    // The file can have entries that came after the page read it.
    DisplayState reloaded;
    m_saved = loadFromStore(reloaded, error) ? reloaded : next;
    m_edits.clear();
    setStaged(m_saved);
    finish(true, QString());
}

void ScreensDomain::stageKeptPicture()
{
    // The screens have the picture already, so it would no longer be a change, and the file would never get it.
    const QMap<QString, QVariantMap> edits = m_edits;
    for (QVariantMap& values : m_edits) {
        values.removeIf([](const std::pair<const QString&, QVariant&>& value) {
            return !isOneOf(PictureKeys, value.first);
        });
    }
    m_staged = stateWithEdits();
    m_edits = edits;
}

void ScreensDomain::finish(bool ok, const QString& error)
{
    ++m_stepGen;
    m_isKept = false;
    m_keepError.clear();
    m_entriesBefore.clear();
    m_confirmTimer.stop();
    setConfirmSeconds(0);
    // Without a question, Phosphor tells itself when it has read the file.
    const bool hasAsked = std::exchange(m_step, Step::Idle) != Step::Idle;
    const bool isArrangement = !std::exchange(m_usedArrangement, QString()).isEmpty();
    pruneEdits();
    publish();
    if (hasAsked) {
        refreshScreens();
    }
    if (isArrangement) {
        setActionError(error);
        if (std::exchange(m_isApplyDue, false)) {
            apply();
        }
    } else {
        Q_EMIT applyResult(ok, error);
    }
}

void ScreensDomain::readArrangementInUse()
{
    dropArrangementEdits();
    DisplayState reloaded;
    QString error;
    if (!loadFromStore(reloaded, error)) {
        return;
    }
    const bool hadChanges = !(m_staged == m_saved);
    DisplayState next = hadChanges ? m_staged : reloaded;
    next.activeDisplayProfile = reloaded.activeDisplayProfile;
    m_saved = hadChanges ? m_saved : reloaded;
    m_saved.activeDisplayProfile = reloaded.activeDisplayProfile;
    setStaged(next);
}

void ScreensDomain::reloadFromStore()
{
    DisplayState reloaded;
    QString error;
    if (!loadFromStore(reloaded, error)) {
        return;
    }
    m_saved = std::move(reloaded);
    setStaged(m_saved);
}

void ScreensDomain::endArrangement()
{
    if (m_isKept) {
        readArrangementInUse();
    }
    const QString error = std::exchange(m_keepError, QString());
    finish(error.isEmpty(), error);
}

void ScreensDomain::followFile()
{
    if (m_staged == m_saved) {
        reloadFromStore();
    }
}

void ScreensDomain::discard()
{
    if (std::exchange(m_isApplyDue, false)) {
        Q_EMIT applyResult(false, QString());
    }
    if (m_step != Step::Idle) {
        goBack();
        finish(false, QString());
    }
    DisplayState reloaded;
    QString error;
    if (!loadFromStore(reloaded, error)) {
        Q_EMIT discardResult(false, error);
        return;
    }
    m_saved = reloaded;
    m_edits.clear();
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void ScreensDomain::resetToDefaults()
{
    if (m_step != Step::Idle) {
        return;
    }
    DisplayState next;
    next.fallbackValues = m_staged.fallbackValues;
    m_edits.clear();
    setStaged(next);
}

void ScreensDomain::clearActionError()
{
    setActionError(QString());
}

void ScreensDomain::setStaged(const DisplayState& next)
{
    const bool isChanged = !(m_staged == next);
    m_staged = next;
    pruneEdits();
    publish();
    if (isChanged) {
        Q_EMIT valuesChanged();
    }
}

void ScreensDomain::setConfirmSeconds(int seconds)
{
    if (std::exchange(m_confirmSeconds, seconds) != seconds) {
        Q_EMIT confirmSecondsChanged();
    }
}

void ScreensDomain::setActionError(const QString& error)
{
    if (std::exchange(m_actionError, error) != error) {
        Q_EMIT actionErrorChanged();
    }
}

void ScreensDomain::publish()
{
    QVariantList screens;
    QList<qsizetype> connectedEntries;
    QList<ScreenIdentity> identities;
    for (const SavedOutputEntry& entry : std::as_const(m_staged.savedOutputs)) {
        identities.append(screenIdentityOf(entry.normalized));
    }
    for (const QVariant& item : std::as_const(m_connected)) {
        const QVariantMap live = item.toMap();
        screens.append(shownScreen(live));
        connectedEntries.append(matchingScreenEntry(identities, screenIdentityOf(live)));
    }
    QVariantList savedScreens;
    for (qsizetype i = 0; i < m_staged.savedOutputs.size(); ++i) {
        if (!connectedEntries.contains(i)) {
            QVariantMap entry = m_staged.savedOutputs.at(i).normalized;
            entry.insert(QStringLiteral("index"), i);
            savedScreens.append(entry);
        }
    }
    QVariantList arrangements;
    for (const DisplayProfileEntry& profile : std::as_const(m_staged.displayProfiles)) {
        arrangements.append(QVariantMap{{QStringLiteral("name"), profile.name},
                                        {QStringLiteral("active"), profile.name == m_staged.activeDisplayProfile},
                                        {QStringLiteral("usable"), isUsable(profile)}});
    }
    const bool dirty = !(m_staged == m_saved) || !m_edits.isEmpty();
    const bool isDirtyChanged = std::exchange(m_dirty, dirty) != dirty;
    if (std::exchange(m_shownScreens, screens) != screens) {
        Q_EMIT screensChanged();
    }
    if (std::exchange(m_shownSavedScreens, savedScreens) != savedScreens) {
        Q_EMIT savedScreensChanged();
    }
    if (std::exchange(m_shownArrangements, arrangements) != arrangements) {
        Q_EMIT arrangementsChanged();
    }
    if (isDirtyChanged) {
        Q_EMIT dirtyChanged();
    }
}

} // namespace Phosphor::ControlModule
