// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Changes of several outputs in one step, and the power of the outputs.

#include <core/Compositor.h>

#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>
#include <tuple>
#include <utility>

namespace Phosphor {

namespace {

[[nodiscard]] std::unexpected<OutputChangeProblem> problem(OutputChangeProblem::Kind kind, OutputId output,
                                                           std::string_view field, std::string reason)
{
    return std::unexpected(OutputChangeProblem{kind, output, field, std::move(reason)});
}

[[nodiscard]] std::unexpected<OutputChangeProblem> invalid(OutputId output, std::string_view field, std::string reason)
{
    return problem(OutputChangeProblem::Kind::Invalid, output, field, std::move(reason));
}

[[nodiscard]] std::unexpected<OutputChangeProblem> notSupported(OutputId output, std::string_view field,
                                                                std::string reason)
{
    return problem(OutputChangeProblem::Kind::NotSupported, output, field, std::move(reason));
}

[[nodiscard]] const OutputState* stateByName(std::span<const OutputState> states, std::string_view name)
{
    const auto it = std::ranges::find(states, name, [](const OutputState& state) -> std::string_view {
        return state.entry.name;
    });
    return it != states.end() && !name.empty() ? &*it : nullptr;
}

[[nodiscard]] bool isMirrorCircle(std::span<const OutputState> states, const OutputState& start)
{
    const OutputState* state = &start;
    for (std::size_t steps = 0; state && steps < states.size(); ++steps) {
        state = stateByName(states, state->entry.mirrorOf);
        if (state == &start) {
            return true;
        }
    }
    return false;
}

/// The value of @p before for each member that still has the value of the change. A later choice of the user stays.
[[nodiscard]] OutputState withoutChange(const OutputState& now, const OutputState& applied, const OutputState& before)
{
    OutputState target = now;
    const auto take = [&](auto... members) {
        if (((now.entry.*members == applied.entry.*members) && ...)) {
            ((target.entry.*members = before.entry.*members), ...);
        }
    };
    using Entry = StoredOutputEntry;
    take(&Entry::enabled);
    take(&Entry::width, &Entry::height, &Entry::refreshMilliHz);
    take(&Entry::hasPosition, &Entry::x, &Entry::y, &Entry::mirrorOf);
    take(&Entry::scale);
    take(&Entry::transform);
    take(&Entry::adaptiveSync);
    if (now.vrr == applied.vrr) {
        target.vrr = before.vrr;
    }
    if (now.hdr == applied.hdr) {
        target.hdr = before.hdr;
    }
    if (now.sdrBrightnessNits == applied.sdrBrightnessNits) {
        target.sdrBrightnessNits = before.sdrBrightnessNits;
    }
    return target;
}

} // namespace

std::vector<OutputState> Compositor::outputStates() const
{
    std::vector<OutputState> states;
    states.reserve(m_outputs.size());
    for (const OutputId id : m_outputs.ids()) {
        std::optional<StoredOutputEntry> entry = currentOutputEntry(id);
        if (!entry) {
            continue;
        }
        if (!entry->hasPosition) {
            entry->x = 0;
            entry->y = 0;
        }
        const OutputHot& hot = *m_outputs.hot(id);
        states.push_back(OutputState{id, std::move(*entry), hot.vrrOverride, hot.hdrEnabled, hot.sdrBrightnessNits});
    }
    return states;
}

std::expected<std::vector<OutputState>, OutputChangeProblem>
Compositor::planOutputChanges(std::span<const OutputChange> changes) const
{
    const std::vector<OutputState> now = outputStates();
    std::vector<OutputState> next = now;
    std::vector<OutputId> seen;
    OutputId primary;
    for (const OutputChange& change : changes) {
        const auto state = std::ranges::find(next, change.output, &OutputState::output);
        if (state == next.end()) {
            return invalid(change.output, "output", "There is no such output");
        }
        if (std::ranges::contains(seen, change.output)) {
            return invalid(change.output, "output", "The list has this output two times");
        }
        seen.push_back(change.output);
        const OutputHot& hot = *m_outputs.hot(change.output);
        StoredOutputEntry& entry = state->entry;
        const bool wasEnabled = entry.enabled;
        entry.enabled = change.enabled.value_or(entry.enabled);
        if (change.mode) {
            if (!entry.enabled) {
                return notSupported(change.output, "mode", "The output is off, so its mode cannot change");
            }
            const std::optional<OutputModeInfo> mode = m_backend
                ? m_backend->findOutputMode(change.output, change.mode->width, change.mode->height,
                                            change.mode->refreshMilliHz)
                : change.mode;
            if (!mode || !isNearRefresh(mode->refreshMilliHz, change.mode->refreshMilliHz)) {
                return notSupported(change.output, "mode", "The monitor does not have this mode");
            }
            if (wasEnabled && !hot.powerOn
                && (entry.width != mode->width || entry.height != mode->height
                    || entry.refreshMilliHz != mode->refreshMilliHz)) {
                // The hardware checks no mode for it, and a wrong one would keep it dark.
                return notSupported(change.output, "mode", "The output is dark. outputs.setPower turns it on");
            }
            entry.width = mode->width;
            entry.height = mode->height;
            entry.refreshMilliHz = mode->refreshMilliHz;
        } else if (entry.enabled && !wasEnabled) {
            if (const std::optional<OutputModeInfo> mode = storedOutputMode(change.output)) {
                entry.width = mode->width;
                entry.height = mode->height;
                entry.refreshMilliHz = mode->refreshMilliHz;
            }
            state->hdr = dueOutputHdr(change.output).value_or(state->hdr);
        }
        entry.scale = change.scale.value_or(entry.scale);
        entry.transform = change.transform.value_or(entry.transform);
        if (change.position && change.mirrorOf && change.mirrorOf->isValid()) {
            return invalid(change.output, "position", "A mirror has the position of the output that it shows");
        }
        if (change.position || change.mirrorOf) {
            entry.hasPosition = true;
            entry.mirrorOf.clear();
            entry.x = hot.logicalGeometry.x;
            entry.y = hot.logicalGeometry.y;
        }
        if (change.position) {
            std::tie(entry.x, entry.y) = *change.position;
        }
        if (change.mirrorOf && change.mirrorOf->isValid()) {
            const OutputCold* const source = m_outputs.cold(*change.mirrorOf);
            if (!source || *change.mirrorOf == change.output) {
                return invalid(change.output, "mirror", "An output can only mirror another output");
            }
            entry.hasPosition = false;
            entry.x = 0;
            entry.y = 0;
            entry.mirrorOf = source->name;
        }
        if (change.hdr.value_or(false) && !(hot.hdrCapable && entry.enabled)) {
            return notSupported(change.output, "hdr", "The output has no HDR, or it is off");
        }
        if (change.hdr.value_or(false) && !hot.hdrEnabled && wasEnabled && !hot.powerOn) {
            return notSupported(change.output, "hdr", "The output is dark. outputs.setPower turns it on");
        }
        state->hdr = change.hdr.value_or(state->hdr);
        if (change.vrr) {
            state->vrr = *change.vrr;
            // A display tool can have set adaptive sync, which would win over each mode.
            entry.adaptiveSync = entry.adaptiveSync && !*change.vrr;
        }
        entry.adaptiveSync = change.adaptiveSync.value_or(entry.adaptiveSync);
        state->sdrBrightnessNits = change.sdrBrightnessNits.value_or(state->sdrBrightnessNits);
        if (change.primary) {
            if (primary.isValid() || !entry.enabled) {
                return invalid(change.output, "primary",
                               primary.isValid() ? "Only one output can be the primary one"
                                                 : "An output that is off cannot be the primary one");
            }
            primary = change.output;
        }
    }
    if (std::ranges::none_of(next, [](const OutputState& state) {
            return state.entry.enabled;
        })) {
        const auto off = std::ranges::find_if(changes, [](const OutputChange& change) {
            return change.enabled.has_value();
        });
        return invalid(off != changes.end() ? off->output : OutputId{}, "enabled", "At least one output must stay on");
    }
    for (const OutputState& state : next) {
        const auto old = std::ranges::find(now, state.output, &OutputState::output);
        if (state.entry.mirrorOf != old->entry.mirrorOf && isMirrorCircle(next, state)) {
            return invalid(state.output, "mirror", "The outputs would mirror each other in a circle");
        }
    }
    return next;
}

bool Compositor::commitOutputStates(std::span<const OutputState> states, bool commit)
{
    const std::vector<OutputState> now = outputStates();
    std::vector<StoredOutputEntry> entries;
    for (const OutputState& state : states) {
        const auto old = std::ranges::find(now, state.output, &OutputState::output);
        if (old != now.end() && old->entry != state.entry) {
            entries.push_back(state.entry);
        }
    }
    return commitStoredEntries(entries, commit);
}

std::vector<OutputId> Compositor::takeOutputStates(std::span<const OutputState> states)
{
    const OutputChangeScope changes(*this);
    const std::vector<OutputState> now = outputStates();
    std::vector<StoredOutputEntry> entries;
    for (const OutputState& state : states) {
        const auto old = std::ranges::find(now, state.output, &OutputState::output);
        if (old == now.end() || *old == state) {
            continue;
        }
        forgetDueOutputConfiguration(state.output);
        if (old->entry != state.entry) {
            entries.push_back(state.entry);
        }
    }
    applyStoredEntries(entries);
    std::vector<OutputId> refused;
    for (const OutputState& state : states) {
        (void)setOutputVrrMode(state.output, state.vrr);
        (void)setOutputSdrBrightness(state.output, state.sdrBrightnessNits);
        if (!setOutputHdr(state.output, state.hdr) && m_outputs.alive(state.output)) {
            refused.push_back(state.output);
        }
    }
    return refused;
}

std::expected<OutputChangeResult, OutputChangeProblem> Compositor::changeOutputs(std::span<const OutputChange> changes,
                                                                                 const OutputChangeOptions& options)
{
    const auto next = planOutputChanges(changes);
    if (!next) {
        return std::unexpected(next.error());
    }
    if (m_backend && !m_backend->canConfigureOutputs()) {
        return problem(OutputChangeProblem::Kind::Unavailable, {}, {},
                       "Another virtual terminal is active, so the outputs cannot change now");
    }
    if (!commitOutputStates(*next, !options.isTest)) {
        // The hardware does not tell which monitor is the reason. Often one of them alone does not work either.
        const auto wrong = std::ranges::find_if(changes, [&](const OutputChange& change) {
            const auto state = std::ranges::find(*next, change.output, &OutputState::output);
            return !commitOutputStates({&*state, 1}, /*commit=*/false);
        });
        if (wrong == changes.end()) {
            return notSupported({}, {}, "The hardware cannot use these changes together");
        }
        return notSupported(wrong->output, wrong->mode ? "mode" : (wrong->enabled ? "enabled" : "output"),
                            "The hardware refused the change");
    }
    if (options.isTest) {
        return OutputChangeResult::Done;
    }

    const std::vector<OutputState> old = outputStates();
    const std::string monitorSetKey = currentMonitorSetKey();
    UnconfirmedOutputChanges unconfirmed;
    unconfirmed.before = old;
    unconfirmed.primaryBefore = primaryOutput();
    if (m_unconfirmedOutputs) {
        // The state to go back to is the last one that the user confirmed, with the choices since then.
        unconfirmed = *m_unconfirmedOutputs;
        unconfirmed.before = revertedOutputStates();
        unconfirmed.primaryBefore = revertedPrimary();
        unconfirmed.isRevertDue = false;
        if (options.replacesUnconfirmed || unconfirmed.monitorSetKey != monitorSetKey) {
            unconfirmed.toSave.clear();
            unconfirmed.save = false;
        }
    }
    unconfirmed.monitorSetKey = monitorSetKey;
    const std::vector<OutputId> refused = takeOutputStates(*next);
    // An output that goes on can also refuse HDR that it had before. It stays on without HDR then.
    const auto wrongHdr = std::ranges::find_if(changes, [&](const OutputChange& change) {
        return !options.isHdrOptional && change.hdr && std::ranges::contains(refused, change.output);
    });
    if (wrongHdr != changes.end()) {
        (void)restoreOutputStates(old);
        return notSupported(wrongHdr->output, "hdr",
                            *wrongHdr->hdr ? "The hardware refused HDR" : "The hardware refused to end HDR");
    }
    if (const auto primary = std::ranges::find_if(changes, &OutputChange::primary); primary != changes.end()) {
        (void)setOutputPrimary(primary->output);
    }
    for (const OutputChange& change : changes) {
        // An output with a place of its own can still have the link to the one that it showed before.
        if ((change.mirrorOf || change.position) && !change.mirrorOf.value_or(OutputId{}).isValid()) {
            (void)setOutputMirror(change.output, {});
        }
    }
    unconfirmed.applied = outputStates();
    unconfirmed.primaryApplied = primaryOutput();
    if (options.save) {
        unconfirmed.save = true;
        unconfirmed.toSave.insert(unconfirmed.toSave.end(), changes.begin(), changes.end());
    }
    m_unconfirmedOutputs = std::move(unconfirmed);
    return options.waitsForConfirm ? OutputChangeResult::Done : confirmOutputChanges();
}

OutputChangeResult Compositor::confirmOutputChanges()
{
    if (!m_unconfirmedOutputs) {
        return OutputChangeResult::NothingToConfirm;
    }
    const UnconfirmedOutputChanges changes = *std::exchange(m_unconfirmedOutputs, std::nullopt);
    if (!changes.save) {
        return OutputChangeResult::Done;
    }
    if (changes.monitorSetKey != currentMonitorSetKey()
        || !std::ranges::all_of(changes.toSave, [this](const OutputChange& change) {
               return m_outputs.alive(change.output);
           })) {
        return OutputChangeResult::MonitorsChanged;
    }
    std::vector<OutputId> turnedOff;
    for (const OutputState& state : changes.before) {
        if (const OutputHot* const hot = m_outputs.hot(state.output); hot && state.entry.enabled && !hot->enabled) {
            turnedOff.push_back(state.output);
        }
    }
    return saveCurrentOutputConfigProfile(turnedOff, changes.toSave) ? OutputChangeResult::Done
                                                                     : OutputChangeResult::NotSaved;
}

void Compositor::acceptOutputEntries()
{
    if (!m_unconfirmedOutputs) {
        return;
    }
    for (const OutputState& now : outputStates()) {
        for (std::vector<OutputState>* const states : {&m_unconfirmedOutputs->before, &m_unconfirmedOutputs->applied}) {
            if (const auto state = std::ranges::find(*states, now.output, &OutputState::output);
                state != states->end()) {
                state->entry = now.entry;
            }
        }
    }
}

std::vector<OutputState> Compositor::restoreOutputStates(std::vector<OutputState> target)
{
    const std::vector<OutputState> now = outputStates();
    for (const OutputState& state : target) {
        // The HDR of an output that is on is a part of each request. When the hardware refuses it, it would keep the
        // old mode away too.
        if (!state.hdr) {
            (void)setOutputHdr(state.output, false);
        }
    }
    if (!commitOutputStates(target, /*commit=*/true)) {
        reportStoredProblem({}, StoredOutputProblem::Refused);
        // One monitor that cannot go back must not keep the others from it. An output goes off only when one is on.
        std::ranges::stable_partition(target, [](const OutputState& state) {
            return state.entry.enabled;
        });
        bool isOneOn = false;
        for (OutputState& state : target) {
            if ((!state.entry.enabled && !isOneOn) || !commitOutputStates({&state, 1}, /*commit=*/true)) {
                // Only the values of the hardware stay.
                const StoredOutputEntry& present = std::ranges::find(now, state.output, &OutputState::output)->entry;
                state.entry.enabled = present.enabled;
                state.entry.width = present.width;
                state.entry.height = present.height;
                state.entry.refreshMilliHz = present.refreshMilliHz;
                state.entry.adaptiveSync = present.adaptiveSync;
            }
            isOneOn |= state.entry.enabled;
        }
    }
    (void)takeOutputStates(target);
    return target;
}

std::vector<OutputState> Compositor::revertedOutputStates() const
{
    const std::vector<OutputState> now = outputStates();
    if (!m_unconfirmedOutputs) {
        return now;
    }
    std::vector<OutputState> target;
    target.reserve(now.size());
    for (const OutputState& state : now) {
        const auto before = std::ranges::find(m_unconfirmedOutputs->before, state.output, &OutputState::output);
        const auto applied = std::ranges::find(m_unconfirmedOutputs->applied, state.output, &OutputState::output);
        target.push_back(before != m_unconfirmedOutputs->before.end() && applied != m_unconfirmedOutputs->applied.end()
                             ? withoutChange(state, *applied, *before)
                             : state);
    }
    const auto isOn = [](const OutputState& state) {
        return state.entry.enabled;
    };
    if (std::ranges::none_of(target, isOn)) {
        // The monitor that was on before is gone.
        const bool isOneOn = std::ranges::any_of(now, isOn);
        for (const auto& [state, present] : std::views::zip(target, now)) {
            state.entry.enabled = present.entry.enabled || !isOneOn;
        }
    }
    return target;
}

OutputId Compositor::revertedPrimary() const
{
    const OutputId now = primaryOutput();
    return m_unconfirmedOutputs && now == m_unconfirmedOutputs->primaryApplied
            && m_outputs.alive(m_unconfirmedOutputs->primaryBefore)
        ? m_unconfirmedOutputs->primaryBefore
        : now;
}

void Compositor::revertOutputChanges()
{
    if (!m_unconfirmedOutputs) {
        return;
    }
    if (m_backend && !m_backend->canConfigureOutputs()) {
        m_unconfirmedOutputs->isRevertDue = true;
        return;
    }
    const std::vector<OutputState> now = outputStates();
    std::vector<OutputState> target = revertedOutputStates();
    const OutputId oldPrimary = primaryOutput();
    const OutputId primary = revertedPrimary();
    m_unconfirmedOutputs.reset();
    target = restoreOutputStates(std::move(target));
    if (primary.isValid()) {
        (void)setOutputPrimary(primary);
    }
    std::vector<OutputId> reverted;
    for (const OutputState& state : now) {
        const bool changedPrimary = primary != oldPrimary && (state.output == primary || state.output == oldPrimary);
        if (*std::ranges::find(target, state.output, &OutputState::output) != state || changedPrimary) {
            reverted.push_back(state.output);
        }
    }
    if (m_displayPolicyObserver.onOutputChangesReverted) {
        m_displayPolicyObserver.onOutputChangesReverted(m_displayPolicyObserver.userData, reverted);
    }
}

void Compositor::forgetDarkOutput(OutputId id)
{
    std::erase(m_outputsOffUntilInput, id);
    std::erase(m_outputsOffUntilCommand, id);
    std::erase(m_outputsOffByIdle, id);
    std::erase(m_outputsOffByLock, id);
}

void Compositor::forgetOutputWake(OutputId id)
{
    std::erase(m_outputsOffUntilInput, id);
    std::erase(m_outputsOffByIdle, id);
}

void Compositor::wakeOutputOnInput(OutputId id)
{
    const OutputHot* const hot = m_outputs.hot(id);
    if (hot && !hot->powerOn && !std::ranges::contains(m_outputsOffUntilInput, id)
        && !std::ranges::contains(m_outputsOffUntilCommand, id)) {
        m_outputsOffUntilInput.push_back(id);
    }
}

void Compositor::turnOutputsOffByIdle()
{
    const std::vector<OutputId> outputs(m_outputs.ids().begin(), m_outputs.ids().end());
    for (const OutputId id : outputs) {
        const OutputHot* const hot = m_outputs.hot(id);
        if (hot && hot->powerOn && setOutputPowerMode(id, false)) {
            m_outputsOffByIdle.push_back(id);
        }
    }
}

bool Compositor::turnOutputOff(OutputId id, bool wakesOnInput)
{
    if (!setOutputPowerMode(id, false)) {
        return false;
    }
    // An output that the lock keeps dark stays one.
    forgetOutputWake(id);
    std::erase(m_outputsOffUntilCommand, id);
    (wakesOnInput || m_sessionLocked ? m_outputsOffUntilInput : m_outputsOffUntilCommand).push_back(id);
    return true;
}

void Compositor::turnOutputsOnFor(std::span<const OutputId> outputs)
{
    for (const OutputId id : outputs) {
        if (std::ranges::contains(m_outputsOffByLock, id)) {
            continue;
        }
        if (!setOutputPowerMode(id, true) && m_outputs.alive(id)) {
            m_outputsToTurnOnTriedNs = currentMonotonicNs();
            if (!std::ranges::contains(m_outputsToTurnOn, id)) {
                m_outputsToTurnOn.push_back(id);
            }
        }
    }
}

void Compositor::turnOutputsOnForInput()
{
    std::vector<OutputId> outputs = std::exchange(m_outputsOffUntilInput, {});
    if (m_sessionLocked) {
        // These wait for the first input after the unlock.
        std::ranges::copy_if(outputs, std::back_inserter(m_outputsOffUntilInput), [this](OutputId id) {
            return std::ranges::contains(m_outputsOffByLock, id);
        });
        for (const OutputId id : m_outputs.ids()) {
            const OutputHot& hot = *m_outputs.hot(id);
            if (hot.enabled && !hot.powerOn && !std::ranges::contains(m_outputsToTurnOn, id)
                && !std::ranges::contains(outputs, id)) {
                outputs.push_back(id);
            }
        }
    }
    turnOutputsOnFor(outputs);
}

void Compositor::turnAllOutputsOn()
{
    const std::vector<OutputId> outputs(m_outputs.ids().begin(), m_outputs.ids().end());
    m_outputsOffByLock.clear();
    turnOutputsOnFor(outputs);
}

void Compositor::turnOutputsOnAfterIdle()
{
    std::vector<OutputId> outputs = m_outputsOffByIdle;
    std::erase_if(outputs, [this](OutputId id) {
        // Real input turned these on already, or tried it.
        return std::ranges::contains(m_outputsOffUntilInput, id) || std::ranges::contains(m_outputsOffUntilCommand, id)
            || std::ranges::contains(m_outputsToTurnOn, id);
    });
    turnOutputsOnFor(outputs);
}

void Compositor::keepOneOutputLit()
{
    if (!std::exchange(m_litOutputWentAway, false) || m_shuttingDown) {
        return;
    }
    std::vector<OutputId> dark;
    for (const OutputId id : m_outputs.ids()) {
        const OutputHot& hot = *m_outputs.hot(id);
        if (!hot.enabled) {
            continue;
        }
        if (hot.powerOn || std::ranges::contains(m_outputsOffByIdle, id)) {
            return; // The next input turns the ones on that the idle time made dark.
        }
        dark.push_back(id);
    }
    turnOutputsOnFor(dark);
}

void Compositor::applyKeptOutputValues(std::span<const StoredOutputEntry> entries)
{
    for (const StoredOutputEntry& entry : entries) {
        const OutputId id = outputByName(entry.name);
        const OutputHot* const hot = m_outputs.hot(id);
        if (!hot) {
            continue;
        }
        // Another set of monitors can have set a value that this one does not have.
        const KeptOutputValues old = keptOutputValues(id);
        if (entry.vrr || old.hasVrr) {
            (void)setOutputVrrMode(id, entry.vrr.value_or(std::nullopt));
        }
        if (entry.sdrBrightnessNits || old.hasSdrBrightness) {
            (void)setOutputSdrBrightness(id, entry.sdrBrightnessNits.value_or(m_globalSdrBrightnessNits));
        }
        // An output that is off gets HDR when it goes on. The hardware could refuse to turn it on with HDR.
        const bool wantsHdr = entry.hdr.value_or(m_globalHdrEnabled) && hot->hdrCapable;
        if ((entry.hdr || old.hasHdr) && (hot->enabled || !wantsHdr)) {
            (void)setOutputHdr(id, wantsHdr);
        }
        if (hot->enabled && entry.primary) {
            (void)setOutputPrimary(id);
        }
        rememberKeptOutputValues(KeptOutputValues{.output = id,
                                                  .hasVrr = entry.vrr.has_value(),
                                                  .hasHdr = entry.hdr || (old.hasHdr && wantsHdr && !hot->enabled),
                                                  .hasSdrBrightness = entry.sdrBrightnessNits.has_value()});
    }
}

KeptOutputValues Compositor::keptOutputValues(OutputId id) const
{
    const auto known = std::ranges::find(m_keptOutputValues, id, &KeptOutputValues::output);
    return known != m_keptOutputValues.end() ? *known : KeptOutputValues{.output = id};
}

std::optional<bool> Compositor::dueOutputHdr(OutputId id) const
{
    std::optional<bool> hdr;
    if (const std::optional<StoredOutputEntry> stored = storedOutputEntry(id)) {
        hdr = stored->hdr;
    }
    if (!hdr && keptOutputValues(id).hasHdr) {
        hdr = m_globalHdrEnabled; // The value that the output has is one of another set of monitors.
    }
    const OutputHot* const hot = m_outputs.hot(id);
    return hdr && hot ? std::optional(*hdr && hot->hdrCapable) : std::nullopt;
}

void Compositor::rememberKeptOutputValues(const KeptOutputValues& values)
{
    std::erase_if(m_keptOutputValues, [&](const KeptOutputValues& old) {
        return old.output == values.output;
    });
    m_keptOutputValues.push_back(values);
}

std::expected<void, CustomModeProblem>
Compositor::removeCustomOutputMode(OutputId id, std::int32_t width, std::int32_t height, std::int32_t refreshMilliHz)
{
    OutputCold* const cold = m_outputs.cold(id);
    if (!cold) {
        return std::unexpected(CustomModeProblem::NoSuchMode);
    }
    const auto hasSize = [&](const OutputModeInfo& mode) {
        return mode.width == width && mode.height == height && isNearRefresh(mode.refreshMilliHz, refreshMilliHz);
    };
    // The refresh rate of a custom mode is the one of the hardware, which can differ from the one that the user gave.
    auto found = std::ranges::find_if(cold->modes, [&](const OutputModeInfo& mode) {
        return mode.isCustom && hasSize(mode) && mode.refreshMilliHz == refreshMilliHz;
    });
    if (found == cold->modes.end()) {
        found = std::ranges::find_if(cold->modes, [&](const OutputModeInfo& mode) {
            return mode.isCustom && hasSize(mode);
        });
    }
    if (found == cold->modes.end()) {
        return std::unexpected(std::ranges::any_of(cold->modes, hasSize) ? CustomModeProblem::ModeOfMonitor
                                                                         : CustomModeProblem::NoSuchMode);
    }
    const auto uses = [&](const std::vector<OutputState>& states) {
        const auto state = std::ranges::find(states, id, &OutputState::output);
        return state != states.end() && state->entry.width == found->width && state->entry.height == found->height
            && state->entry.refreshMilliHz == found->refreshMilliHz;
    };
    // An output can go back to its mode when nobody confirms the present one.
    if (uses(outputStates()) || uses(revertedOutputStates())) {
        return std::unexpected(CustomModeProblem::InUse);
    }
    cold->modes.erase(found);
    m_wlrOutputManagement.notifyOutputsChanged();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    return {};
}

} // namespace Phosphor
