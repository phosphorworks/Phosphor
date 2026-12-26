// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1StringView>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <span>

namespace Phosphor {

/// One setting of config.json that has one value. The entries of a list, for example of `binds`, are no settings.
struct ConfigKey
{
    enum class Type : std::uint8_t {
        Bool,
        WholeNumber,
        Number,
        Text,
        Word,
        /// isGood() decides.
        Other,
    };

    /// The names from the root to the key: "input.mouse.accelSpeed"
    QLatin1StringView path;
    Type type = Type::Bool;
    double min = 0;
    double max = 0;
    /// The allowed words of a Word, with ", " between them. isGood() also takes other forms of some of them.
    QLatin1StringView words{};
    bool (*isGood)(const QJsonValue& value) = nullptr;
    /// What an Other must be: "a list of texts"
    QLatin1StringView form{};
};

[[nodiscard]] std::span<const ConfigKey> configKeys();

/// Why @p value is wrong for @p key, with the path of the key: "render.vfrIdle must be true or false". It is empty for
/// a good value.
[[nodiscard]] QString wrongValueReason(const ConfigKey& key, const QJsonValue& value);

struct ConfigMistake
{
    /// What the program does without the wrong part
    enum class Remedy : std::uint8_t {
        /// It uses the value from before, or the default.
        Value,
        /// It keeps the version of the list entry from before.
        KeepsEntry,
        /// It leaves the list entry out, because there is no version from before.
        LeavesOut,
    };

    /// The keys from the root, with the number of a list entry from 0: "binds[2]"
    QString path;
    QString reason;
    Remedy remedy = Remedy::Value;

    bool operator==(const ConfigMistake&) const = default;
};

struct CheckedConfig
{
    /// The settings with no wrong value
    QJsonObject root;
    QList<ConfigMistake> mistakes;
};

/// Checks each key of the table in @p root. A wrong value gives way to the one in @p used, which is the root of the
/// check before. When that has none, the key goes away and its default counts. A good value in another spelling of the
/// key, for example `startup.exec_once`, comes before both. The same goes for a wrong entry of a
/// list and for a variable of `startup.environment`. An entry finds its version from before by its own key, for example
/// the shortcut or the name of the output, and not by its place. Each wrong entry gives one mistake.
[[nodiscard]] CheckedConfig checkConfig(const QJsonObject& root, const QJsonObject& used);

/// The keys of @p root that no part of the table names, also those in the entries of the lists
[[nodiscard]] QStringList unknownConfigKeys(const QJsonObject& root);

/// The JSON Schema of the keys, by section: the `properties` of the root
[[nodiscard]] QVariantMap configKeysSchema();

/// The number of an output transform (0 to 7) from its number or its name.
[[nodiscard]] bool parseOutputTransformValue(const QJsonValue& value, std::int32_t& outTransform);

} // namespace Phosphor
