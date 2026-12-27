// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <backend/VrrMode.h>
#include <core/Handle.h>
#include <core/OutputConfigStore.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Phosphor {

/// The new values for one output. A value that is not set stays as it is.
struct OutputChange
{
    OutputId output;
    std::optional<bool> enabled;
    std::optional<OutputModeInfo> mode;
    std::optional<double> scale;
    /// Also ends the mirror of the output.
    std::optional<std::pair<std::int32_t, std::int32_t>> position;
    std::optional<std::int32_t> transform;
    /// An inner value of nothing takes the VRR mode of all outputs.
    std::optional<std::optional<VrrMode>> vrr;
    /// The adaptive sync that a display tool can set. With it, a new VRR mode does not end that adaptive sync.
    std::optional<bool> adaptiveSync;
    std::optional<bool> hdr;
    std::optional<float> sdrBrightnessNits;
    /// The output that this one mirrors. An invalid one ends the mirror.
    std::optional<OutputId> mirrorOf;
    bool primary = false;
};

struct OutputChangeOptions
{
    /// Check the changes and apply nothing.
    bool isTest = false;
    /// The changes end with revertOutputChanges(), unless confirmOutputChanges() comes before.
    bool waitsForConfirm = false;
    /// Keep the changes for the present set of monitors, after the confirmation if one is necessary.
    bool save = false;
    /// The changes take the place of those that wait for a confirmation, so these are not saved.
    bool replacesUnconfirmed = false;
    /// An output that refuses its new HDR state keeps the rest of the changes, as with the configuration file.
    bool isHdrOptional = false;
};

/// Why a list of changes does not apply. No output changed then.
struct OutputChangeProblem
{
    enum class Kind : std::uint8_t {
        Invalid, ///< The changes contradict each other, or leave no output on.
        NotSupported, ///< The monitor or the hardware cannot do it.
        Unavailable, ///< The hardware takes no configuration now.
    };

    Kind kind = Kind::Invalid;
    OutputId output;
    std::string_view field; ///< The name of the member as outputs.configure has it, or empty
    std::string reason;
};

enum class OutputChangeResult : std::uint8_t {
    Done,
    /// The changes are in use, but the file cannot keep them.
    NotSaved,
    /// Only for a confirmation: no change waits for one.
    NothingToConfirm,
    /// Only for a confirmation: a monitor went or came after the change, so the file does not keep the change.
    MonitorsChanged,
};

/// All that an OutputChange can set on one output.
struct OutputState
{
    OutputId output;
    /// With no position, the coordinates are 0.
    StoredOutputEntry entry;
    std::optional<VrrMode> vrr;
    bool hdr = false;
    float sdrBrightnessNits = 0.0f;

    [[nodiscard]] bool operator==(const OutputState&) const = default;
};

/// Changes that end unless the user confirms them.
struct UnconfirmedOutputChanges
{
    std::vector<OutputState> before;
    std::vector<OutputState> applied;
    OutputId primaryBefore;
    OutputId primaryApplied;
    /// The changes to keep after the confirmation, for this set of monitors.
    std::vector<OutputChange> toSave;
    std::string monitorSetKey;
    bool save = false;
    /// The time is over, but another virtual terminal is active.
    bool isRevertDue = false;
};

} // namespace Phosphor
