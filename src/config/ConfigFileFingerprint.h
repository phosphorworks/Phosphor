// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

#include <ctime>
#include <sys/types.h>

namespace Phosphor {

/// The stat data that tells one version of the config file from another.
struct ConfigFileFingerprint
{
    bool exists = false;
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    time_t mtimeSec = 0;
    long mtimeNsec = 0;

    bool operator==(const ConfigFileFingerprint&) const noexcept = default;

    /// The fingerprint of the file at @p path now. A missing file and an empty path give the default value.
    [[nodiscard]] static ConfigFileFingerprint read(const QString& path);
};

} // namespace Phosphor
